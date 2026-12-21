# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage the raw Recovery filesystem and its embedded Custom SPL patch."""
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from ota import METADATA, digest
from spl import factory

# The exact 204-byte selector verified with the stock SPL on the DISC.
SELECTOR_SHA = '5ee1a9f0861a69571a3e353f343f7a30f78197d06465b436db5e95c0c836beae'


def stage(directory, stock):
    source = json.loads(METADATA.read_text())
    stock_sha = digest(stock)
    if stock_sha != source['stock_sha']:
        raise ValueError('Stock Recovery no longer matches the verified OTA')
    selector = factory.SELECTOR.read_bytes()
    if len(selector) != factory.END - factory.START or sha256(selector).hexdigest() != SELECTOR_SHA:
        raise ValueError('Selector differs from the verified Custom SPL patch')

    image = directory / 'recovery-rootfs.squashfs'
    shutil.copyfile(Path('recovery') / image.name, image)
    image_sha = digest(image)
    if image_sha != Path('.build/recovery/recovery.sha256').read_text().split()[0]:
        raise ValueError('Staged Recovery is not the tested image')
    # Check the final SquashFS, not just the generated header.
    ui = subprocess.check_output(['unsquashfs', '-cat', image, 'usr/bin/recovery-ui'])
    if selector not in ui:
        raise ValueError('Recovery does not embed the published Custom SPL patch')
    payload = directory / factory.SELECTOR.name
    payload.write_bytes(selector)

    info = directory / 'build-info.txt'
    info.write_text(f'SOURCE_COMMIT={os.environ.get("GITHUB_SHA", "local")}\n'
                    f'FIRMWARE_TAG={source["tag"]}\nRECOVERY_VERSION={source["recovery_version"]}\n'
                    f'OTA_URL={source["url"]}\nOTA_SHA256={source["ota_sha"]}\n'
                    f'STOCK_RECOVERY_SHA256={stock_sha}\nRECOVERY_KERNEL_SHA256={source["kernel_sha"]}\n'
                    f'SPL_SOURCE={source["spl_source"]}\nSTOCK_SPL_SHA256={factory.STOCK_SHA}\n'
                    f'CUSTOM_SPL_SHA256={factory.PATCHED_SHA}\nSELECTOR_SHA256={SELECTOR_SHA}\n'
                    f'SELECTOR_OFFSET={factory.START:#x}\nSELECTOR_SIZE={len(selector)}\n')
    with (directory / 'SHA256SUMS').open('w') as f:
        print(f'{image_sha}  {image.name}', file=f)
        print(f'{SELECTOR_SHA}  {payload.name}', file=f)
        print(f'{digest(info)}  {info.name}', file=f)


if __name__ == '__main__':
    dest = Path('.build/dist')
    dest.mkdir(exist_ok=True)
    stage(dest, Path(sys.argv[1]))
