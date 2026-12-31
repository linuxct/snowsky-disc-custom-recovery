#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Apply the Custom SPL patch to a verified DISC boot partition. Offline only."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import stat
import struct
import sys
from typing import NamedTuple

SELECTOR = Path(__file__).resolve().parents[1] / '.build/spl/custom-spl-patch.bin'
MTD0_SIZE = 2 << 20


class Profile(NamedTuple):
    date: str
    end: int
    stock: str
    custom: str
    stock_block: str
    custom_block: str
    code_crc: int
    head_crc: int


# Ordered oldest first. Dates are labels, never evidence of compatibility.
DEC = Profile('20251219', 0x40e4,
              '55653576e5fc4dbd680203f4250ecd77d249d37ed775377453ea2f164f263a27',
              '89b8c943b1ea27a4e85262a3ae72ee77fb1d941253b64ba3a770b7619c01c2e0',
              'fe425319de192ce1bbefe1065e419ad7fb054343d48e98db7bdfac9d98d93123',
              '932d6712987c736eaf49dec096785cf8bbde138bbf99668cb4ec6aa449d91237',
              0x20, 0x24)
MAR = Profile('20260327', 0x4114,
              'a877bdb11f738cbcfca3a1d5721b06713cb9ca44193fbfc78bd5358a2fd10e8c',
              '589b30c4401b4455844417124e9d3bda195c2798085648edd396dfc7079439e0',
              '7d1b3acebff8c0f782c21d226a8177bdf25ab448b268ce168bd9d93226d3134b',
              'f1361790dca9fcb76962981c4a95ffc09f38ab87205a305c6f2e5fb44e2587db',
              0x44, 0x41)
JUL = Profile('20260724', 0x4114,
              '3a3c248bacb69556cb8cb38e4a85414e81ef34fc9fdb506d23f3207dcd1719bc',
              'eaff1050385e78cc4f8a99294d0c8507b2def7dc49167d370a3135b095c0875a',
              '4e39b12b5f6162194bf68b3e443ac2e89db527a916d5c1f9667874dc87ff29f2',
              '728832ceaa969d1c2ad1cb3c5cc1e9e3ff1efe08c30d53086483c08e55050a6b',
              0x50, 0x3f)
PROFILES = DEC, MAR, JUL
# The selector, its callees and its inputs are unchanged. March and July
# have four extra NAND descriptors and differ only in timestamp and CRCs.
START, END = 0x2940, 0x2a0c
# X2000 Programming Manual, table 40-4. The header covers both other CRCs.
CODE_CRC, ENV_CRC, HEAD_CRC = 9, 14, 15


def _read_matrix():
    # The same positive allowlist is compiled into both RAM writers and Linux.
    text = Path(__file__).with_name('boot-matrix.h').read_text('ascii')
    masks = re.findall(r'^#define DISC_SPL_(0x[0-9a-f]{4}) (\d+)u$', text, re.M)
    coverage = {int(chip, 16): int(mask) for chip, mask in masks}
    names = ('DEC', 'MAR', 'JUL')
    bits = dict(re.findall(r'^#define DISC_([A-Z]+) (\d+)u$', text, re.M))
    layouts = dict(re.findall(r'^#define DISC_([A-Z]+)_LAYOUT \{([^}]+)\}$', text, re.M))
    fingerprints = tuple(bytes(int(b, 16) for b in layouts[name].split(',')) for name in names)
    if (any(int(bits[name]) != 1 << i for i, name in enumerate(names))
            or any(mask >= 1 << len(PROFILES) for mask in coverage.values())
            or not masks or len(masks) != len(coverage) or len(set(fingerprints)) != len(PROFILES)
            or any(len(digest) != 32 for digest in fingerprints)):
        raise ValueError('Invalid SPL compatibility matrix')
    return coverage, fingerprints


COVERAGE, LAYOUTS = _read_matrix()


def support_mask(chip):
    return COVERAGE.get(chip, 0)


def supports(rev, chip):
    return bool(support_mask(chip) & (1 << PROFILES.index(rev)))


def layout_hash(first):
    """Fingerprint immutable boot metadata, not executable code or the two CRCs it changes."""
    data = memoryview(first)
    header = bytearray(data[:0x800])
    header[CODE_CRC] = header[HEAD_CRC] = 0
    digest = hashlib.sha256(header)
    digest.update(data[0x3809:0x3834])  # complete build signature
    digest.update(data[0x3e50:0x20000])  # READID, Cloner layout and padding
    return digest.digest()


def derivative(first, chip):
    """Classify a boot block only for retaining it. Never authorize a patch or restore."""
    if len(first) != 0x20000:
        return None
    try:
        check_crcs(first)
    except ValueError:
        return None
    fingerprint = layout_hash(first)
    for rev, expected in zip(PROFILES, LAYOUTS):
        if fingerprint == expected and supports(rev, chip):
            return rev
    return None


def patch_metadata(profiles=None):
    fields = {}
    for rev in PROFILES if profiles is None else profiles:
        prefix = f'SPL_{rev.date}_'
        fields[prefix + 'STOCK_SHA256'] = rev.stock
        fields[prefix + 'CUSTOM_SHA256'] = rev.custom
        fields[prefix + 'CODE_END'] = hex(rev.end)
    return fields


def profile(digest):
    for revision in PROFILES:
        if digest in (revision.stock, revision.custom):
            return revision
    raise ValueError(f'Unrecognized SPL SHA-256: {digest}')


def body_end(image):
    end = int.from_bytes(image[12:14], 'little')
    if end > len(image) or not any(p.end == end for p in PROFILES):
        raise ValueError('Unrecognized SPI NAND code length')
    return end


def boot_widths(image):
    """READ FROM CACHE address width for each 2048-byte-page READID entry."""
    widths = {}
    for page, vendor, device, flags in struct.iter_unpack('<HHHH4x', memoryview(image)[0x3e50:body_end(image)]):
        if page != 2048 or vendor >= 256 or device >= 256:
            continue
        chip = vendor << 8 | device
        if chip in widths:
            raise ValueError(f'Ambiguous SPL READID {chip:04x}')
        widths[chip] = flags & 3
    return widths


def boot_chips(image):
    return set(boot_widths(image))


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
    for offset, region, name in ((CODE_CRC, slice(0x800, body_end(image)), 'code'),
                                 (ENV_CRC, slice(0x100, 0x200), 'environment'),
                                 (HEAD_CRC, slice(0, HEAD_CRC), 'header')):
        if crc7(data[region]) != image[offset]:
            raise ValueError(f'Bad SPI NAND {name} CRC7')


def read_stock(path):
    image = read_dump(path)
    digest = hashlib.sha256(image).hexdigest()
    if not any(digest == rev.stock for rev in PROFILES):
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
    revision = profile(identity)
    if identity == revision.custom:
        return None
    if len(selector) != END - START:
        raise ValueError('Wrong selector size')
    result = bytearray(image)
    result[START:END] = selector
    result[CODE_CRC] = crc7(memoryview(result)[0x800:revision.end])
    result[HEAD_CRC] = crc7(result[:HEAD_CRC])
    check_crcs(result)
    if hashlib.sha256(result).hexdigest() != revision.custom:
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
    revision = profile(hashlib.sha256(image).hexdigest())
    print(f'Factory SPL {revision.date}. Patched candidate SHA-256: {revision.custom}')
    print('Offline analysis only. Not validated for NAND boot or USB launch. Do not flash.')
    if args.output is not None:
        fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'wb') as f:
            f.write(candidate)
        if hashlib.sha256(read_dump(args.output)).hexdigest() != revision.custom:
            raise ValueError('Output readback mismatch')
        print(f'Wrote private candidate: {args.output}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as err:
        sys.exit(f'Stopped: {err}')
