# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage the raw Recovery filesystem and its embedded PLAY selector."""
from hashlib import file_digest, sha256
import os
from pathlib import Path
import shutil
import subprocess
import sys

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

    image = directory / 'recovery-rootfs.squashfs'
    shutil.copyfile(Path('recovery') / image.name, image)
    image_sha = digest(image)
    if image_sha != Path('.build/recovery/recovery.sha256').read_text().split()[0]:
        raise ValueError('Staged Recovery is not the tested image')
    # Check the final SquashFS, not just the intermediate generated play.h.
    ui = subprocess.check_output(['unsquashfs', '-cat', image, 'usr/bin/recovery-ui'])
    if selector not in ui:
        raise ValueError('Recovery does not embed the published PLAY selector')
    payload = directory / factory.SELECTOR.name
    payload.write_bytes(selector)

    info = directory / 'build-info.txt'
    info.write_text(f'SOURCE_COMMIT={os.environ.get("GITHUB_SHA", "local")}\n'
                    f'FIRMWARE_TAG=2.73\nRECOVERY_VERSION=18\nOTA_URL={ota}\nOTA_SHA256={ota_sha}\n'
                    f'STOCK_RECOVERY_SHA256={stock_sha}\nSTOCK_SPL_SHA256={factory.STOCK_SHA}\n'
                    f'PLAY_SPL_SHA256={factory.PATCHED_SHA}\nSELECTOR_SHA256={SELECTOR_SHA}\n'
                    f'SELECTOR_OFFSET={factory.START:#x}\nSELECTOR_SIZE={len(selector)}\n')
    with (directory / 'SHA256SUMS').open('w') as f:
        print(f'{image_sha}  {image.name}', file=f)
        print(f'{SELECTOR_SHA}  {payload.name}', file=f)
        print(f'{digest(info)}  {info.name}', file=f)


if __name__ == '__main__':
    dest = Path('.build/dist')
    dest.mkdir(exist_ok=True)
    stage(dest, *sys.argv[1:])
