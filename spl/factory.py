#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Apply the Custom SPL patch to a local DISC 2.73 SPL dump. Offline only; no USB or flashing."""
import argparse
import hashlib
import os
from pathlib import Path
import stat
import struct
import sys

SELECTOR = Path(__file__).resolve().parents[1] / '.build/spl/custom-spl-patch.bin'
MTD0_SIZE = 2 << 20
STOCK_SHA = '55653576e5fc4dbd680203f4250ecd77d249d37ed775377453ea2f164f263a27'
PATCHED_SHA = '89b8c943b1ea27a4e85262a3ae72ee77fb1d941253b64ba3a770b7619c01c2e0'
# File offsets in this exact build, relative to the TCSM load base 0xb2401000.
START, END = 0x2940, 0x2a0c
BODY = slice(0x800, 0x40e4)
# X2000 Programming Manual, table 40-4. The header covers both other CRCs.
CODE_CRC, ENV_CRC, HEAD_CRC = 9, 14, 15


def boot_chips(image):
    """IDs in the verified factory SPL's 2048-byte page table."""
    entries = struct.iter_unpack('<HHHH4x', memoryview(image)[0x3e50:BODY.stop])
    return {vendor << 8 | device for page, vendor, device, _ in entries
            if page == 2048 and vendor < 256 and device < 256}


def crc7(data):
    """Ingenic spi_checksum: unshifted CRC-7/MMC."""
    value = 0
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = ((value << 1) & 255) ^ (0x12 if value & 0x80 else 0)
    return value >> 1


def check_crcs(image):
    data = memoryview(image)
    for offset, region, name in ((CODE_CRC, BODY, 'code'),
                                 (ENV_CRC, slice(0x100, 0x200), 'environment'),
                                 (HEAD_CRC, slice(0, HEAD_CRC), 'header')):
        if crc7(data[region]) != image[offset]:
            raise ValueError(f'Bad SPI NAND {name} CRC7')


def read_stock(path):
    image = read_dump(path)
    if hashlib.sha256(image).hexdigest() != STOCK_SHA:
        raise ValueError('Expected the original DISC factory mtd0 capture')
    check_crcs(image)
    return image


def read_dump(path):
    # Never open a device, pipe or symlink as a firmware source.
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size != MTD0_SIZE:
        raise ValueError('Expected a regular 2 MiB mtd0 dump')
    with path.open('rb') as f:
        return f.read(MTD0_SIZE + 1)


def patch(image, selector):
    """Return a new candidate or None if this exact patch is already present."""
    identity = hashlib.sha256(image).hexdigest()
    if identity == PATCHED_SHA:
        return None
    if identity != STOCK_SHA:
        raise ValueError(f'Unrecognized mtd0 SHA-256: {identity}; refusing to patch')
    if len(selector) != END - START:
        raise ValueError('Wrong selector size')
    result = bytearray(image)
    result[START:END] = selector
    result[CODE_CRC] = crc7(memoryview(result)[BODY])
    result[HEAD_CRC] = crc7(result[:HEAD_CRC])
    check_crcs(result)
    if hashlib.sha256(result).hexdigest() != PATCHED_SHA:
        raise ValueError('Candidate SHA-256 mismatch; check the selector build')
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('dump', type=Path, help='original 2 MiB factory boot partition capture')
    parser.add_argument('--output', type=Path, help='new private analysis file (default: in memory only)')
    args = parser.parse_args(argv)
    image = read_dump(args.dump)
    candidate = patch(image, SELECTOR.read_bytes())
    if candidate is None:
        print('Custom SPL already present. No output written.')
        return
    print(f'Known factory SPL. Patched candidate SHA-256: {PATCHED_SHA}')
    print('Offline analysis only. Not validated for NAND boot or USB launch. Do not flash.')
    if args.output is not None:
        fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'wb') as f:
            f.write(candidate)
        if hashlib.sha256(read_dump(args.output)).hexdigest() != PATCHED_SHA:
            raise ValueError('Output readback mismatch')
        print(f'Wrote private candidate: {args.output}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as err:
        sys.exit(f'Stopped: {err}')
