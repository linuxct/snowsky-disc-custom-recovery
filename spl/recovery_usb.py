#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Read and back up DISC Recovery over mask ROM. --write requires the exact build SHA-256."""
import argparse
from hashlib import sha256
import os
import struct
import sys
import time

import usb.core
import usb.util

import run

BLOCK = run.BLOCK
COUNT = 200
BATCH = 8
READBACK = 0xa0400000
INCOMING = 0xa0600000
OUTPUT = run.ROOT / '.build/recovery'


def package(approved):
    image = run.ROOT / 'recovery/recovery-rootfs.squashfs'
    data = image.read_bytes()
    if not 96 <= len(data) <= 24 << 20 or data[:4] != b'hsqs':
        raise ValueError('Invalid Recovery size or superblock')
    digest = sha256(data).hexdigest()
    recorded = (OUTPUT / 'recovery.sha256').read_text().split()[0]
    if digest != recorded or (approved is not None and approved != digest):
        raise ValueError('Recovery does not match the authorized build')
    print(f'Recovery: {len(data)} bytes, SHA-256={digest}', flush=True)
    return data.ljust(COUNT * BLOCK, b'\xff')


def check_device(result, flag, chip):
    if result.chip != chip or result.flag != flag or flag not in (run.MAIN, run.BACKUP):
        raise RuntimeError('Unexpected DISC NAND or boot record')


def check_boot(rom, chip=0):
    result, _, digest = run.read_mtd0(rom, chip, preserve=True)
    # The verified Custom SPL treats the exact factory backup record as
    # MainOS, never as a pending Recovery request. Do not normalize the flag.
    if result.flag == run.BACKUP and not any(digest == rev.custom for rev in run.factory.PROFILES):
        raise RuntimeError('Factory backup record requires the verified Custom SPL')
    flag, chip = result.flag, result.chip
    check_device(result, flag, chip)
    rom.install_probe('boot-recovery')
    check_device(rom.step(run.LOAD, flag, chip), flag, chip)  # load and read only; never jump to Linux
    kernel = sha256()
    for pos in range(0, run.IMAGE_BYTES, BLOCK):
        kernel.update(rom.read(run.KERNEL + pos, min(BLOCK, run.IMAGE_BYTES - pos)))
    if kernel.hexdigest() != run.KERNEL_SHA:
        raise RuntimeError('Unexpected Recovery kernel')
    print('Verified SPL, Recovery kernel, layout and MainOS boot selection.', flush=True)
    return digest, flag, chip


def read_slot(rom, flag, chip):
    rom.install_probe('read-recovery')
    data = bytearray()
    corrected = set()
    for index in range(0, COUNT, BATCH):
        result = rom.step(run.READ_ROOT, index, chip)
        check_device(result, flag, chip)
        for offset in range(BATCH):
            data.extend(rom.read(READBACK + offset * BLOCK, BLOCK))
        if result.pb:
            print(f'Recovery blocks {index}–{index+BATCH-1}: {result.pe} ECC-corrected pages. '
                  'Checking a second physical read.', flush=True)
            again = rom.step(run.READ_ROOT, index, chip)
            check_device(again, flag, chip)
            for offset in range(BATCH):
                start = (index + offset) * BLOCK
                if rom.read(READBACK + offset * BLOCK, BLOCK) != data[start:start+BLOCK]:
                    raise RuntimeError(f'Unstable Recovery block {index + offset}')
                if (result.pb | again.pb) & (1 << offset):
                    corrected.add(index + offset)
    return data, corrected


def preserve(data, name):
    path = OUTPUT / f'{name}-{sha256(data).hexdigest()}.bin'
    if not path.exists():
        with path.open('xb') as f:
            if f.write(data) != len(data):
                raise OSError('Short write saving Recovery')
            f.flush()
            os.fsync(f.fileno())
    fd = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)
    if path.read_bytes() != data:
        raise RuntimeError('Recovery file did not verify on disk')
    print(f'Verified {path.name}', flush=True)


def write_block(rom, index, old, new, flag, chip):
    if not 0 <= index < COUNT or len(new) != BLOCK or len(old) != BLOCK:
        raise ValueError('Invalid Recovery block operation')
    approval = struct.pack('<III32s32s', index, index ^ 0xffffffff, flag,
                           sha256(old).digest(), sha256(new).digest())
    rom._transfer(INCOMING, new)
    rom.load(run.BASE + run.MESSAGE.size, approval)
    result = rom.step(run.WRITE_ROOT, index, chip)
    check_device(result, flag, chip)
    if result.pe:
        print(f'Recovery block {index}: corrected ECC; both on-device hashes verified.', flush=True)
    if rom.read(READBACK, BLOCK) != new:
        raise RuntimeError('Recovery physical block did not verify over USB')


def install(rom, target, authorized):
    boot, flag, chip = check_boot(rom)
    current, corrected = read_slot(rom, flag, chip)
    preserve(current, 'previous-recovery')
    if len(current) != COUNT * BLOCK or len(target) != len(current):
        raise RuntimeError('Unexpected slot length')
    old, new = memoryview(current), memoryview(target)
    # Write the superblock last. Skip only clean, identical blocks.
    todo = [i for i in reversed(range(COUNT))
            if i in corrected or old[i*BLOCK:(i+1)*BLOCK] != new[i*BLOCK:(i+1)*BLOCK]]
    print(f'{COUNT} readable Recovery blocks; {len(corrected)} corrected; {len(todo)} to write.', flush=True)
    if not authorized or not todo:
        print('No erase or program requested.')
        return
    rom.install_probe('write-recovery')
    try:
        for number, index in enumerate(todo, 1):
            span = slice(index * BLOCK, (index + 1) * BLOCK)
            write_block(rom, index, old[span], bytes(new[span]), flag, chip)
            if number % 16 == 0 or number == len(todo):
                print(f'Programmed and verified {number}/{len(todo)} changed blocks.', flush=True)
        print('Independent full Recovery readback with the read-only probe...', flush=True)
        actual, corrected = read_slot(rom, flag, chip)
        if actual != target:
            raise RuntimeError('Whole Recovery readback mismatch')
        print(f'Final read: {len(corrected)} blocks needed ECC correction, all verified.', flush=True)
        if check_boot(rom, chip) != (boot, flag, chip):
            raise RuntimeError('SPL, NAND or boot record changed during Recovery installation')
    except (Exception, KeyboardInterrupt):
        print(f'STOP at Recovery block {index}. Keep USB connected. No automatic retry.', file=sys.stderr)
        raise
    print(f'All {COUNT} Recovery blocks match. Padded SHA-256={sha256(target).hexdigest()}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--write', metavar='SHA256', help='replace only Recovery after a verified backup')
    args = parser.parse_args()
    target = package(args.write)
    preserve(target, 'recovery-partition')
    devices = list(usb.core.find(find_all=True, idVendor=0xa108, idProduct=0xeaef))
    if len(devices) != 1:
        raise RuntimeError(f'Expected one DISC in mask ROM, found {len(devices)}')
    dev = devices[0]
    try:
        usb.util.claim_interface(dev, 0)
        if bytes(dev.ctrl_transfer(0xc0, 0, 0, 0, 5, 1000)) != b'X2000':
            raise RuntimeError('Unexpected mask-ROM CPU identity')
        rom = run.Rom(dev)
        rom.load(run.BASE, run.checked_image(run.DDR, run.DDR_SHA))
        rom.control(4, run.ENTRY)
        time.sleep(2)
        install(rom, target, args.write is not None)
    finally:
        usb.util.dispose_resources(dev)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, KeyboardInterrupt) as exc:
        sys.exit(f'Stopped: {exc}')
