# SPDX-License-Identifier: AGPL-3.0-or-later
"""Seal the latest published SDCR pair and its matching stock identities for WebUSB."""
from base64 import b64encode
from hashlib import file_digest, sha256
from pathlib import Path
import re
import subprocess
import tempfile
from zipfile import ZipFile

from kernel_nand import id_list, reviewed_ids
from rescue import rescue
from spl import factory

REPO = 'https://github.com/linuxct/snowsky-disc-custom-recovery'
ARCHIVE = 'https://github.com/linuxct/snowsky-disc-firmware-archive'
ROOTFS = 'recovery-rootfs.squashfs'
KERNEL = 'recovery-kernel.bin'
STOCK_KERNEL = 'stock-recovery-kernel.bin'
PATCH = factory.SELECTOR.name
INFO = 'build-info.txt'
KIT = 'sdcr-rescue.zip'
LIMITS = {ROOTFS: 24 << 20, KERNEL: 8 << 20, STOCK_KERNEL: 8 << 20,
          PATCH: factory.END - factory.START, INFO: 4096, 'SHA256SUMS': 4096,
          KIT: 192 << 20, KIT + '.sha256': 256}
PROFILES = Path(__file__).resolve().parent / 'spl/nand_profiles.h'
# The first release predates dual-SPL support. Validate its own exact metadata
# and rescue files; never use its December kit as the website's rescue payload.
FIRST_RELEASE = '81d062529c61a75de416e03e2a612b8daf93f689'
FIRST_PROFILES = '5c7d3f54ed509642a80bbf5a83972c0dd99a57d96b46ddd4732ad1f9dabe8dca'
# The early dual-SPL kits used the same drivers but a chip-specific SPL exception.
DUAL_PROFILES = 'f75a42dd56cb9962e2ded256a0a5ca64d0d6d76d04040309c03b585500f383fa'


def download(url, size, path):
    subprocess.run(['curl', '-q', '-fsSL', '--proto', '=https', '--max-time', '300',
                    '--max-filesize', str(size), url, '-o', path], check=True)


def assets(release, directory):
    tag = release['tag_name']
    if release['draft'] or release['prerelease'] or not re.fullmatch(r'v[0-9]+\.[0-9]+\.[0-9]+', tag):
        raise ValueError('Expected a stable SDCR version tag')
    wanted = {}
    for asset in release['assets']:
        name = asset['name']
        if name not in LIMITS:
            continue
        size = asset.get('size')
        if (name in wanted or asset['state'] != 'uploaded' or
                asset['browser_download_url'] != f'{REPO}/releases/download/{tag}/{name}' or
                type(size) is not int or not 0 < size <= LIMITS[name] or
                not re.fullmatch('sha256:[0-9a-f]{64}', asset.get('digest') or '')):
            raise ValueError(f'Invalid SDCR asset: {name}')
        wanted[name] = asset
    if wanted.keys() != LIMITS.keys():
        raise ValueError('Incomplete SDCR release')

    hashes = {}
    for name, asset in wanted.items():
        path = directory / name
        download(asset['browser_download_url'], asset['size'], path)
        hashes[name] = asset['digest'][7:]
        if path.stat().st_size != asset['size']:
            raise ValueError(f'GitHub size mismatch: {name}')
        # check_pair verifies the three raw images against these GitHub digests.
        if name not in (ROOTFS, KERNEL, STOCK_KERNEL):
            with path.open('rb') as src:
                if file_digest(src, 'sha256').hexdigest() != hashes[name]:
                    raise ValueError(f'GitHub digest mismatch: {name}')
    expected = [f'{hashes[name]}  {name}' for name in (ROOTFS, KERNEL, STOCK_KERNEL, PATCH, INFO)]
    if sorted((directory / 'SHA256SUMS').read_text().splitlines()) != sorted(expected):
        raise ValueError('SDCR SHA256SUMS mismatch')
    if (directory / (KIT + '.sha256')).read_text().splitlines() != [f'{hashes[KIT]}  {KIT}']:
        raise ValueError('SDCR rescue ZIP checksum mismatch')
    return hashes


def stock_profile(directory, info, hashes, kernel_size):
    # Use this release's originals, not whichever OTA happens to be latest today.
    size = int(info['STOCK_RECOVERY_SIZE'])
    root_sha = info['STOCK_RECOVERY_SHA256']
    if (not 96 <= size <= LIMITS[ROOTFS] or root_sha == hashes[ROOTFS] or
            info['RECOVERY_KERNEL_SHA256'] != hashes[STOCK_KERNEL] or hashes[KERNEL] == hashes[STOCK_KERNEL] or
            (directory / STOCK_KERNEL).stat().st_size != kernel_size):
        raise ValueError('Invalid stock Recovery identities')
    with ZipFile(directory / KIT) as kit:
        names = kit.namelist()
        required = {'sources.txt', 'spl/nand_profiles.h', 'stock-boot.bin', STOCK_KERNEL, 'stock-recovery.squashfs'}
        if (len(set(names)) != len(names) or not required.issubset(names) or
                kit.getinfo('sources.txt').file_size > 4096):
            raise ValueError('Invalid SDCR rescue kit inventory')
        sources = kit.read('sources.txt').decode().splitlines()
        # The first kit predates MainOS support and names only Recovery.
        recovery = f'Recovery v{info["RECOVERY_VERSION"]}: {info["OTA_URL"]}'
        if (f'SDCR: {REPO}/tree/{info["SOURCE_COMMIT"]}' not in sources or
                not {f'FiiO {recovery}', f'FiiO {info["FIRMWARE_TAG"]}, {recovery}'}.intersection(sources) or
                f'OTA SHA-256: {info["OTA_SHA256"]}' not in sources):
            raise ValueError('Rescue kit does not match SDCR revision and OTA')
        if kit.getinfo('stock-boot.bin').file_size != factory.MTD0_SIZE:
            raise ValueError('Unexpected factory SPL size')
        (directory / 'stock-boot.bin').write_bytes(kit.read('stock-boot.bin'))
        profile_size = {FIRST_PROFILES: 1823, DUAL_PROFILES: 1731}.get(info['NAND_PROFILES_SHA256'],
                                                                     PROFILES.stat().st_size)
        for name, length, digest in (('spl/nand_profiles.h', profile_size, info['NAND_PROFILES_SHA256']),
                                     (STOCK_KERNEL, kernel_size, hashes[STOCK_KERNEL])):
            with kit.open(name) as src:
                if kit.getinfo(name).file_size != length or file_digest(src, 'sha256').hexdigest() != digest:
                    raise ValueError(f'Unexpected rescue kit asset: {name}')
        root = 'stock-recovery.squashfs'
        if kit.getinfo(root).file_size != size:
            raise ValueError('Stock Recovery size mismatch')
        rescue.check_pair('Recovery', (directory / STOCK_KERNEL).read_bytes(), kit.read(root),
                          LIMITS[ROOTFS], hashes[STOCK_KERNEL], root_sha)
    return {'recovery': {'size': size, 'sha256': root_sha},
            'recoveryKernel': {'size': kernel_size, 'sha256': hashes[STOCK_KERNEL]}}


def stage(release, revision, dest, publish, stock_boot):
    if not re.fullmatch('[0-9a-f]{40}', revision):
        raise ValueError('Invalid SDCR tag commit')
    with tempfile.TemporaryDirectory(dir=stock_boot.parent) as tmp:
        directory = Path(tmp)
        hashes = assets(release, directory)
        lines = (directory / INFO).read_text().splitlines()
        info = dict(line.split('=', 1) for line in lines)
        if len(info) != len(lines) or info['SOURCE_COMMIT'] != revision:
            raise ValueError('SDCR build metadata does not match the selected commit')
        firmware = info['FIRMWARE_TAG']
        recovery = int(info['RECOVERY_VERSION'])
        legacy = revision == FIRST_RELEASE and release['tag_name'] == 'v0.1.0'
        expected = factory.DEC if legacy else factory.JUL
        if legacy:
            nand = FIRST_PROFILES
        elif release['tag_name'] in ('v0.2.0', 'v0.2.1'):
            nand = DUAL_PROFILES
        else:
            nand = sha256(PROFILES.read_bytes()).hexdigest()
        # Released 0.2.x manifests predate March support. The selector is
        # identical and is checked against every capture in web_rescue.py.
        revisions = (factory.DEC, factory.JUL) if nand == DUAL_PROFILES else factory.PROFILES
        if not legacy and any(info.get(k) != v for k, v in factory.patch_metadata(revisions).items()):
            raise ValueError('SDCR release is missing a verified SPL profile')
        if (not re.fullmatch(r'[0-9]+\.[0-9]{2}', firmware) or recovery <= 0 or
                not info['OTA_URL'].startswith(f'{ARCHIVE}/releases/download/{firmware}/') or
                not re.fullmatch('[0-9a-f]{64}', info['OTA_SHA256']) or
                info['NAND_PROFILES_SHA256'] != nand):
            raise ValueError('Invalid SDCR firmware or NAND profiles')
        selector = (directory / PATCH).read_bytes()
        if (info['STOCK_SPL_SHA256'] != expected.stock or info['CUSTOM_SPL_SHA256'] != expected.custom or
                info['SELECTOR_SHA256'] != hashes[PATCH] or info['SELECTOR_OFFSET'] != f'{factory.START:#x}' or
                info['SELECTOR_SIZE'] != str(len(selector)) or selector != factory.SELECTOR.read_bytes()):
            raise ValueError('SDCR selector or SPL identity mismatch')
        kernel = (directory / KERNEL).read_bytes()
        stock = stock_profile(directory, info, hashes, len(kernel))
        # The factory SPL in this release must still produce the reviewed candidate.
        boot = directory / 'stock-boot.bin'
        original = factory.read_stock(boot)
        if sha256(original).hexdigest() != expected.stock:
            raise ValueError('SPL does not match the release rescue kit')
        factory.patch(original, selector)
        root = (directory / ROOTFS).read_bytes()
        if info['SDCR_KERNEL_SHA256'] != hashes[KERNEL]:
            raise ValueError('SDCR kernel identity mismatch')
        rescue.check_pair('SDCR', kernel, root, LIMITS[ROOTFS], hashes[KERNEL], hashes[ROOTFS])
        ids = reviewed_ids(kernel)
        if (ids != reviewed_ids((directory / STOCK_KERNEL).read_bytes()) or
                (nand not in (FIRST_PROFILES, DUAL_PROFILES) and info.get('RECOVERY_NAND_IDS') != id_list(ids))):
            raise ValueError('SDCR NAND coverage disagrees with stock Recovery or release manifest')
        boot.replace(stock_boot)

    images = {'recovery': publish(root, dest / 'data'), 'recoveryKernel': publish(kernel, dest / 'data')}
    version = {'tag': release['tag_name'], 'firmware': firmware, 'recovery': recovery, 'images': images}
    return version, {**images, 'stock': stock, 'selector': b64encode(selector).decode('ascii'),
                     'nandIds': {'recovery': ids}}
