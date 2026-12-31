# SPDX-License-Identifier: AGPL-3.0-or-later
"""Exercise the complete SDCR release checks with synthetic DISC images, offline."""
from base64 import b64encode
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import Mock, call, patch, sentinel
from zipfile import ZipFile
from zlib import crc32

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import web_install as web
from spl import factory

REVISION = 'a' * 40
TAG = 'v1.2.3'


def digest(data):
    return sha256(data).hexdigest()


def kernel(byte):
    body = byte * ((128 << 10) - 64)
    header = bytearray(64)
    struct.pack_into('>8I', header, 0, 0x27051956, 0, 0, len(body), 0x80f00000, 0x80f00000, crc32(body), 0x05050200)
    struct.pack_into('>I', header, 4, crc32(header))
    return bytes(header) + body


def squashfs(label):
    header = bytearray(96)
    header[:4] = b'hsqs'
    struct.pack_into('<HH', header, 28, 4, 0)
    struct.pack_into('<Q', header, 40, len(header) + len(label))
    return bytes(header) + label


class Release(unittest.TestCase):
    def setUp(self):
        work = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.dest = work / 'install'
        (self.dest / 'data').mkdir(parents=True)
        self.publish = Mock(side_effect=[sentinel.root, sentinel.kernel])
        self.enterContext(patch.object(web, 'download', self.download))
        # Synthetic uImages in this release-format fixture contain no MIPS driver.
        self.enterContext(patch.object(web, 'reviewed_ids', return_value=[0xc892]))
        self.selector = b'X' * (factory.END - factory.START)
        self.enterContext(patch.object(factory, 'SELECTOR', work / web.PATCH))
        factory.SELECTOR.write_bytes(self.selector)
        boot = bytearray(factory.MTD0_SIZE)
        struct.pack_into('<H', boot, 12, factory.JUL.end)
        boot[15] = factory.crc7(boot[:15])
        self.boot = work / 'stock.bin'
        candidate = bytearray(boot)
        candidate[factory.START:factory.END] = self.selector
        candidate[factory.CODE_CRC] = factory.crc7(candidate[0x800:factory.JUL.end])
        candidate[factory.HEAD_CRC] = factory.crc7(candidate[:factory.HEAD_CRC])
        july = factory.JUL._replace(stock=digest(boot), custom=digest(candidate))
        self.enterContext(patch.object(factory, 'JUL', july))
        self.enterContext(patch.object(factory, 'PROFILES', (factory.DEC, factory.MAR, july)))

        self.files = {web.ROOTFS: squashfs(b'custom'), web.KERNEL: kernel(b'C'),
                      web.STOCK_KERNEL: kernel(b'S'), web.PATCH: self.selector}
        self.original = squashfs(b'stock')
        self.info = dict(SOURCE_COMMIT=REVISION, FIRMWARE_TAG='2.73', RECOVERY_VERSION='18',
                         OTA_URL='https://github.com/linuxct/snowsky-disc-firmware-archive/releases/download/2.73/'
                                 'SNOWSKY_DISC_update_20261216_v273.zip',
                         OTA_SHA256='b' * 64, STOCK_RECOVERY_SHA256=digest(self.original),
                         STOCK_RECOVERY_SIZE=str(len(self.original)),
                         RECOVERY_KERNEL_SHA256=digest(self.files[web.STOCK_KERNEL]),
                         SDCR_KERNEL_SHA256=digest(self.files[web.KERNEL]),
                         NAND_PROFILES_SHA256=digest(web.PROFILES.read_bytes()),
                         RECOVERY_NAND_IDS='c892',
                         STOCK_SPL_SHA256=july.stock, CUSTOM_SPL_SHA256=july.custom,
                         SELECTOR_SHA256=digest(self.selector), SELECTOR_OFFSET=hex(factory.START),
                         SELECTOR_SIZE=str(len(self.selector)), **factory.patch_metadata())
        self.kit = {'stock-boot.bin': boot, 'stock-recovery.squashfs': self.original,
                    web.STOCK_KERNEL: self.files[web.STOCK_KERNEL], 'spl/nand_profiles.h': web.PROFILES.read_bytes(),
                    'sources.txt': f'SDCR: {web.REPO}/tree/{REVISION}\nFiiO Recovery v18: {self.info["OTA_URL"]}\n'
                                   f'OTA SHA-256: {self.info["OTA_SHA256"]}\n'}
        self.package()

    def package(self):
        archive = BytesIO()
        with ZipFile(archive, 'w') as kit:
            for name, data in self.kit.items():
                kit.writestr(name, data)
        self.files[web.KIT] = archive.getvalue()
        self.files[web.KIT + '.sha256'] = f'{digest(archive.getvalue())}  {web.KIT}\n'.encode()

    def download(self, url, size, path):
        path.write_bytes(self.files[path.name])

    def release(self, *, extra='', **changes):
        fields = dict(self.info, **changes)
        self.files[web.INFO] = (''.join(f'{key}={value}\n' for key, value in fields.items()) + extra).encode()
        names = (web.INFO, web.ROOTFS, web.KERNEL, web.STOCK_KERNEL, web.PATCH)
        self.files['SHA256SUMS'] = ''.join(f'{digest(self.files[n])}  {n}\n' for n in names).encode()
        return self.metadata()

    def metadata(self):
        assets = [dict(name=name, state='uploaded', size=len(data), digest='sha256:' + digest(data),
                       browser_download_url=f'{web.REPO}/releases/download/{TAG}/{name}')
                  for name, data in self.files.items()]
        return dict(tag_name=TAG, draft=False, prerelease=False, assets=assets)

    def reject(self, release, revision=REVISION):
        with self.assertRaises(ValueError):
            web.stage(release, revision, self.dest, self.publish, self.boot)
        self.publish.assert_not_called()
        self.assertFalse(self.boot.exists())

    def test_only_the_custom_pair_is_published(self):
        version, profile = web.stage(self.release(), REVISION, self.dest, self.publish, self.boot)
        self.assertEqual(self.boot.read_bytes(), self.kit['stock-boot.bin'])
        images = {'recovery': sentinel.root, 'recoveryKernel': sentinel.kernel}
        self.assertEqual(version, dict(tag=TAG, firmware='2.73', recovery=18, images=images))
        stock = {'recovery': dict(size=len(self.original), sha256=digest(self.original)),
                 'recoveryKernel': dict(size=len(self.files[web.STOCK_KERNEL]),
                                        sha256=digest(self.files[web.STOCK_KERNEL]))}
        self.assertEqual(profile, dict(images, stock=stock, selector=b64encode(self.selector).decode(),
                                       nandIds={'recovery': [0xc892]}))
        self.assertEqual(self.publish.call_args_list, [call(self.files[name], self.dest / 'data')
                                                       for name in (web.ROOTFS, web.KERNEL)])
        self.assertEqual(list(self.dest.rglob('*')), [self.dest / 'data'])

    def test_requires_stable_tag_commit_and_unambiguous_github_assets(self):
        release = self.release()
        assets = release['assets']
        for fields in (dict(prerelease=True), dict(draft=True), dict(tag_name='main'),
                       dict(assets=assets[1:]), dict(assets=assets + [assets[0]])):
            with self.subTest(field=next(iter(fields))):
                self.reject(dict(release, **fields))
        for fields in (dict(digest=None), dict(state='new'), dict(size=25 << 20),
                       dict(browser_download_url='https://example.org/recovery-rootfs.squashfs')):
            with self.subTest(field=next(iter(fields))):
                self.reject(dict(release, assets=[dict(assets[0], **fields), *assets[1:]]))
        self.reject(release, 'main')
        self.reject(release, 'f' * 40)

    def test_transport_substitution_and_stale_manifests(self):
        release = self.release()
        self.files[web.ROOTFS] = squashfs(b'forged')
        self.reject(release)
        self.reject(self.metadata())
        self.release()
        self.files['SHA256SUMS'] += self.files['SHA256SUMS'].splitlines(keepends=True)[0]
        self.reject(self.metadata())
        self.files[web.KIT + '.sha256'] = b'0' * 64 + b'  sdcr-rescue.zip\n'
        self.reject(self.release())

    def test_inconsistent_release_even_with_new_github_digests_and_sums(self):
        self.reject(self.release(extra='SOURCE_COMMIT=' + REVISION + '\n'))
        self.reject(self.release(FIRMWARE_TAG='2.74'))
        self.reject(self.release(RECOVERY_VERSION='19'))
        self.reject(self.release(RECOVERY_NAND_IDS='c892,e5b2'))
        for key in ('STOCK_RECOVERY_SHA256', 'RECOVERY_KERNEL_SHA256', 'SDCR_KERNEL_SHA256',
                    'NAND_PROFILES_SHA256', 'STOCK_SPL_SHA256', 'CUSTOM_SPL_SHA256', 'SELECTOR_SHA256',
                    'SELECTOR_OFFSET', 'SELECTOR_SIZE', 'STOCK_RECOVERY_SIZE', 'OTA_SHA256',
                    *factory.patch_metadata()):
            with self.subTest(key=key):
                self.reject(self.release(**{key: '0' * 64}))

    def test_current_release_cannot_omit_march_or_substitute_the_july_patch(self):
        del self.info['SPL_20260327_CUSTOM_SHA256']
        self.reject(self.release())
        self.reject(self.release(SPL_20260327_CUSTOM_SHA256=self.info['SPL_20260724_CUSTOM_SHA256']))

    def test_changed_selector_must_match_local_build_and_patched_identity(self):
        self.files[web.PATCH] = b'Y' * len(self.selector)
        release = self.release(SELECTOR_SHA256=digest(self.files[web.PATCH]))
        self.reject(release)
        factory.SELECTOR.write_bytes(self.files[web.PATCH])
        self.reject(release)

    def test_bad_image_headers_and_indistinguishable_pairs(self):
        for name, data in ((web.KERNEL, self.files[web.STOCK_KERNEL]), (web.ROOTFS, self.original),
                           (web.KERNEL, self.files[web.KERNEL][:-1] + b'!'), (web.ROOTFS, bytes(96))):
            with self.subTest(name=name), patch.dict(self.files, {name: data}):
                self.reject(self.release(SDCR_KERNEL_SHA256=digest(self.files[web.KERNEL])))

    def test_rescue_kit_cannot_supply_different_stock_or_nand_profiles(self):
        for name, data in self.kit.items():
            with self.subTest(name=name), patch.dict(self.kit, {name: b'!' * len(data)}):
                self.package()
                self.reject(self.release())


if __name__ == '__main__':
    unittest.main(verbosity=2)
