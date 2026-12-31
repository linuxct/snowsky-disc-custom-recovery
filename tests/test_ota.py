# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the archive format offline, without redistributing any FiiO bytes."""
from hashlib import sha256
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import zipfile

from fiio_extract_rootfs import OTA_KEY
from check_snowsky_ota import OtaCheckError
from ota import MAIN_KERNEL, MAIN_ROOT, OTA_SPL, REPO, STOCK_KERNEL, extract, select_asset


def asset(name):
    return dict(name=name, state='uploaded', digest='sha256:' + 'a' * 64,
                browser_download_url=f'https://github.com/{REPO}/releases/download/3.05/{name}')


def encrypt(data):
    return subprocess.check_output(['openssl', 'enc', '-aes-256-cbc', '-pbkdf2',
                                    '-pass', 'pass:' + OTA_KEY], input=data)


class Release(unittest.TestCase):
    def setUp(self):
        name = 'SNOWSKY_DISC_update_20270501_v305.zip'
        self.ota = asset(name)
        self.release = dict(tag_name='3.05', draft=False, prerelease=False,
                            assets=[asset(name.replace('.zip', '_decrypted.zip')), self.ota])

    def test_only_encrypted_asset_for_current_tag(self):
        self.assertEqual(select_asset(self.release), ('3.05', self.ota['browser_download_url'], 'a' * 64))
        self.release['assets'].pop()
        with self.assertRaises(ValueError):
            select_asset(self.release)

    def test_no_ambiguous_stale_or_unverified_asset(self):
        for fields in (dict(prerelease=True), dict(draft=True), dict(tag_name='3.06'),
                       dict(assets=[self.ota, asset('SNOWSKY_DISC_update_20270502_v305.zip')]),
                       dict(assets=[dict(self.ota, digest=None)]),
                       dict(assets=[dict(self.ota, browser_download_url='https://example.org/ota.zip')])):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                select_asset(dict(self.release, **fields))


class Components(unittest.TestCase):
    def setUp(self):
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory()))
        src = self.work / 'root'
        src.mkdir()
        (src / 'version').write_text('new recovery')
        fs = self.work / 'stock'
        subprocess.run(['mksquashfs', src, fs, '-noappend', '-no-progress', '-quiet'], check=True)
        self.image = fs.read_bytes()

    def unpack(self, *, extra=None, corrupt=False, configured=29):
        archive = self.work / 'ota.zip'
        images = {'kernel': b'recovery' * 128, 'rootfs': self.image}
        if extra:
            images.update(extra)
        with zipfile.ZipFile(archive, 'w') as z:
            z.writestr('ota_config.in', f'current_version=305\nrecovery_version={configured}\n')
            for component, version in (('main_os', 305), ('recovery', 29)):
                prefix = f'{component}/ota_v{version}/'
                manifest = f'ota_version={version}\n'
                for kind, data in images.items():
                    if component == 'main_os' and kind not in ('kernel', 'rootfs'):
                        continue
                    if component == 'main_os' and kind == 'kernel':
                        data = b'main' * 128
                    sha = sha256(data).hexdigest()
                    manifest += (f'\nimg_type={kind}\nimg_name={kind}.bin\nimg_size={len(data)}\n'
                                 f'img_sha256={sha}\n')
                    z.writestr(f'{prefix}ota_sha256_{kind}.bin.{sha}.enc', encrypt(sha.encode()))
                    chunk = b'wrong' if corrupt == component and kind == 'rootfs' else data
                    z.writestr(f'{prefix}{kind}.bin.0000.{sha}.enc', encrypt(chunk))
                z.writestr(prefix + 'ota_update.in.enc', encrypt(manifest.encode()))
        return extract(archive, self.work, '3.05')

    def test_new_recovery_without_bootloader(self):
        image, info = self.unpack()
        self.assertEqual(image.read_bytes(), self.image)
        self.assertEqual(info['stock_sha'], sha256(self.image).hexdigest())
        self.assertEqual((self.work / STOCK_KERNEL.name).read_bytes(), b'recovery' * 128)
        self.assertEqual(info['kernel_sha'], sha256(b'recovery' * 128).hexdigest())
        self.assertEqual(info['main_kernel_sha'], sha256(b'main' * 128).hexdigest())
        self.assertEqual(info['main_kernel_size'], 512)
        self.assertEqual((self.work / MAIN_KERNEL.name).read_bytes(), b'main' * 128)
        self.assertEqual((self.work / MAIN_ROOT.name).read_bytes(), self.image)
        self.assertEqual(info['main_root_sha'], sha256(self.image).hexdigest())
        self.assertEqual(info['recovery_version'], 29)
        self.assertEqual(info['spl_source'], 'verified-factory-profile')

    def test_mismatched_component(self):
        with self.assertRaisesRegex(ValueError, 'components'):
            self.unpack(configured=30)

    def test_bad_chunk(self):
        with self.assertRaisesRegex(OtaCheckError, 'chunk SHA-256 mismatch'):
            self.unpack(corrupt='recovery')

    def test_bad_main_chunk(self):
        with self.assertRaisesRegex(OtaCheckError, 'chunk SHA-256 mismatch'):
            self.unpack(corrupt='main_os')

    @unittest.skipUnless(os.getenv('SPL_STOCK_DEC'), 'No December stock capture')
    def test_verified_older_ota_boot_cannot_become_a_rescue_target(self):
        _, info = self.unpack(extra={'uboot': Path(os.environ['SPL_STOCK_DEC']).read_bytes()})
        self.assertEqual(info['spl_source'], 'verified-factory-profile')
        self.assertFalse((self.work / OTA_SPL.name).exists())

    @unittest.skipUnless(os.getenv('SPL_STOCK_MAR'), 'No March stock capture')
    def test_march_ota_cannot_replace_the_july_rescue_payload(self):
        _, info = self.unpack(extra={'uboot': Path(os.environ['SPL_STOCK_MAR']).read_bytes()})
        self.assertEqual(info['spl_source'], 'verified-factory-profile')
        self.assertFalse((self.work / OTA_SPL.name).exists())

    @unittest.skipUnless(os.getenv('SPL_STOCK'), 'No July stock capture')
    def test_verified_current_ota_boot_can_become_a_rescue_target(self):
        boot = Path(os.environ['SPL_STOCK']).read_bytes()
        _, info = self.unpack(extra={'uboot': boot})
        self.assertEqual(info['spl_source'], 'ota/recovery/uboot')
        self.assertEqual((self.work / OTA_SPL.name).read_bytes(), boot)

    def test_unknown_bootloader_cannot_inherit_factory_patch(self):
        with self.assertRaisesRegex(ValueError, 'factory mtd0'):
            self.unpack(extra={'uboot': bytes(2 << 20)})
