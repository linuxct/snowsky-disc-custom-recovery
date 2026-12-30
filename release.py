# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage the matching Recovery kernel, filesystem and embedded Custom SPL patch."""
from hashlib import sha256
import os
from pathlib import Path
import shutil
import subprocess
import sys

import branding
from kernel_nand import id_list
from ota import STOCK_KERNEL, digest, verified_inputs
from spl import factory

# The exact 204-byte selector verified with the stock SPL on the DISC.
SELECTOR_SHA = '5ee1a9f0861a69571a3e353f343f7a30f78197d06465b436db5e95c0c836beae'


def stage(directory, stock):
    source = verified_inputs(stock)
    stock_sha = source['stock_sha']
    kernel = directory / branding.KERNEL.name
    original = directory / STOCK_KERNEL.name
    shutil.copyfile(branding.KERNEL, kernel)
    shutil.copyfile(STOCK_KERNEL, original)
    if digest(original) != source['kernel_sha']:
        raise ValueError('Staged factory kernel does not match the OTA')
    branding.verify(original.read_bytes(), kernel.read_bytes(), branding.artwork())
    kernel_sha = digest(kernel)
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
    for rev in factory.PROFILES:
        if rev.stock.encode() not in ui or rev.custom.encode() not in ui:
            raise ValueError(f'Recovery does not recognize both {rev.date} SPL identities')
    payload = directory / factory.SELECTOR.name
    payload.write_bytes(selector)

    info = directory / 'build-info.txt'
    info.write_text(f'SOURCE_COMMIT={os.environ.get("GITHUB_SHA", "local")}\n'
                    f'FIRMWARE_TAG={source["tag"]}\nRECOVERY_VERSION={source["recovery_version"]}\n'
                    f'OTA_URL={source["url"]}\nOTA_SHA256={source["ota_sha"]}\n'
                    f'STOCK_RECOVERY_SHA256={stock_sha}\nSTOCK_RECOVERY_SIZE={stock.stat().st_size}\n'
                    f'RECOVERY_KERNEL_SHA256={source["kernel_sha"]}\nSDCR_KERNEL_SHA256={kernel_sha}\n'
                    f'NAND_PROFILES_SHA256={digest(Path("spl/nand_profiles.h"))}\n'
                    f'RECOVERY_NAND_IDS={id_list(source["recovery_nand"])}\n'
                    f'MAIN_NAND_IDS={id_list(source["main_nand"])}\n'
                    f'SPL_SOURCE={source["spl_source"]}\nSTOCK_SPL_SHA256={factory.JUL.stock}\n'
                    f'CUSTOM_SPL_SHA256={factory.JUL.custom}\nSELECTOR_SHA256={SELECTOR_SHA}\n'
                    f'SELECTOR_OFFSET={factory.START:#x}\nSELECTOR_SIZE={len(selector)}\n' +
                    ''.join(f'{key}={value}\n' for key, value in factory.patch_metadata().items()))
    with (directory / 'SHA256SUMS').open('w') as f:
        print(f'{image_sha}  {image.name}', file=f)
        print(f'{kernel_sha}  {kernel.name}', file=f)
        print(f'{source["kernel_sha"]}  {original.name}', file=f)
        print(f'{SELECTOR_SHA}  {payload.name}', file=f)
        print(f'{digest(info)}  {info.name}', file=f)


if __name__ == '__main__':
    dest = Path('.build/dist')
    dest.mkdir(exist_ok=True)
    stage(dest, Path(sys.argv[1]))
