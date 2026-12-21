# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage the raw Recovery filesystem and a portable, offline PLAY patcher."""
from hashlib import file_digest, sha256
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZipFile, ZipInfo

from spl import factory

# The exact 204-byte selector verified with the stock SPL on the DISC.
SELECTOR_SHA = '5ee1a9f0861a69571a3e353f343f7a30f78197d06465b436db5e95c0c836beae'


def digest(path):
    with path.open('rb') as f:
        return file_digest(f, 'sha256').hexdigest()


def stage(directory, ota, ota_sha, stock_sha):
    selector = factory.SELECTOR.read_bytes()
    if len(selector) != factory.END - factory.START or sha256(selector).hexdigest() != SELECTOR_SHA:
        raise ValueError('SPL selector differs from the verified PLAY patch')
    patcher = directory / 'disc-play-spl.pyz'
    with ZipFile(patcher, 'w') as archive:
        archive.writestr(ZipInfo('__main__.py'), Path(factory.__file__).read_bytes())
        archive.writestr(ZipInfo('factory-play.bin'), selector)

    # Exercise the distributed entry point outside the source tree. No
    # factory dump is required or permitted in the public build inputs.
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / 'unknown.bin'
        with source.open('xb') as f:
            f.truncate(factory.MTD0_SIZE)
        output = Path(work) / 'candidate.bin'
        result = subprocess.run([sys.executable, '-I', patcher.resolve(), source, '--output', output],
                                cwd=work, capture_output=True, text=True)
        if result.returncode != 1 or 'Unrecognized mtd0 SHA-256' not in result.stderr or output.exists():
            raise ValueError(f'Packaged patcher did not reject an unknown SPL: {result.stderr}')

    image = directory / 'recovery-rootfs.squashfs'
    shutil.copyfile(Path('recovery') / image.name, image)
    image_sha = digest(image)
    if image_sha != Path('.build/recovery/recovery.sha256').read_text().split()[0]:
        raise ValueError('Staged Recovery is not the tested image')
    info = directory / 'build-info.txt'
    info.write_text(f'SOURCE_COMMIT={os.environ.get("GITHUB_SHA", "local")}\n'
                    f'FIRMWARE_TAG=2.73\nRECOVERY_VERSION=18\nOTA_URL={ota}\nOTA_SHA256={ota_sha}\n'
                    f'STOCK_RECOVERY_SHA256={stock_sha}\nSTOCK_SPL_SHA256={factory.STOCK_SHA}\n'
                    f'PLAY_SPL_SHA256={factory.PATCHED_SHA}\nSELECTOR_SHA256={SELECTOR_SHA}\n')
    with (directory / 'SHA256SUMS').open('w') as f:
        print(f'{image_sha}  {image.name}', file=f)
        for path in (patcher, info):
            print(f'{digest(path)}  {path.name}', file=f)


if __name__ == '__main__':
    dest = Path('.build/dist')
    dest.mkdir(exist_ok=True)
    stage(dest, *sys.argv[1:])
