#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepare private X2000 Cloner profiles, never launch Cloner or change its defaults."""
import argparse
import hashlib
from pathlib import Path
import re
import sys

import factory

BLOCK = 128 * 1024
# DISC LPDDR3 profile through [info], without counters, reset or local paths.
BOARD_SHA = '05dbd2e9486daa113a4d7c2264b5ef6c41c5ea828a1a377cb417215893cf4a55'


def board_settings(template):
    prefix = template.read_text().split('[policy]', 1)[0]
    prefix = re.sub(r'(?m)^(complete|count|force_reset)=\d+$', r'\1=0', prefix)
    prefix = prefix.replace('read_back_chk=0', 'read_back_chk=1')
    if hashlib.sha256(prefix.encode()).hexdigest() != BOARD_SHA:
        raise ValueError('Not the reviewed DISC X2000 LPDDR3 Cloner configuration')
    return prefix


def profile(board, target, readback):
    # MTD_MODE erases the entire declared partition. Expose one eraseblock
    # for restoration, NOT the whole boot partition. download_params would
    # replace the embedded FiiO table at 0x5800 with this temporary layout.
    size = factory.MTD0_SIZE if readback else BLOCK
    if any(c in str(target) for c in '\n\r";\\'):
        raise ValueError('Unsafe Cloner file name')
    return board + f'''[policy]
policy_count=1

[policy0]
attribute={target}
enabled=1
label=uboot
offset=0x0
ops="13,6,1"
type={11 if readback else 0}

[sfc]
blocksize=32768
boot_quad=1
burn_quad=1
download_params=0
download_params_offset=0x5800
force_erase=0
reserve_space=0
reserve_space_protect=0
sfc_frequency=-1

[spiPartition]
Partition0="uboot,0x0,{size:#x},0,MTD_MODE"
count=1
'''


def prepare(source, template, output):
    image = factory.read_stock(source)
    board = board_settings(template)
    output = output.absolute()
    block = output / 'stock-block0.bin'
    restore = profile(board, block, False)
    readback = profile(board, output / 'readback.bin', True)
    output.mkdir(mode=0o700)
    full = output / 'stock-mtd0.bin'
    full.write_bytes(image)
    block.write_bytes(memoryview(image)[:BLOCK])
    factory.read_stock(full)
    if block.read_bytes() != memoryview(image)[:BLOCK]:
        raise ValueError('Stock block readback mismatch')
    block.chmod(0o400)
    full.chmod(0o400)
    (output / 'read-mtd0.cfg').write_text(readback)
    (output / 'restore-stock-block0.cfg').write_text(restore)


def verify_bundle(directory, original):
    """Do not arm the writer if the rescue kit is stale, moved or incomplete."""
    directory = directory.absolute()
    if factory.read_stock(directory / 'stock-mtd0.bin') != original:
        raise ValueError('Stock rescue image differs from the live mtd0')
    block = directory / 'stock-block0.bin'
    if block.is_symlink() or block.read_bytes() != memoryview(original)[:BLOCK]:
        raise ValueError('Stock block-zero rescue image mismatch')
    for name, target, readback in [('restore-stock-block0.cfg', block, False),
                                   ('read-mtd0.cfg', directory / 'readback.bin', True)]:
        path = directory / name
        if path.read_text() != profile(board_settings(path), target, readback):
            raise ValueError(f'Unexpected rescue policy: {name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('dump', type=Path, help='factory mtd0 capture or independent Cloner readback')
    parser.add_argument('--prepare', type=Path, metavar='DISC_CFG',
                        help='use board settings only from the reviewed Cloner template')
    parser.add_argument('--output', type=Path, metavar='NEW_DIRECTORY')
    args = parser.parse_args()
    if bool(args.prepare) != bool(args.output):
        parser.error('specify --prepare and --output together, or neither to verify stock')
    if args.prepare:
        prepare(args.dump, args.prepare, args.output)
        print('Prepared offline profiles only. No flash or defaults changed.')
        print('Restore only on the matching DISC with a known-good physical block 0.')
        print('Verify the full 2 MiB via a separate read before normal boot.')
    else:
        factory.read_stock(args.dump)
    print(f'Verified original DISC mtd0: {factory.STOCK_SHA}')


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError) as exc:
        sys.exit(f'Stopped: {exc}')
