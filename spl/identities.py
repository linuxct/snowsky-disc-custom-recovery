# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the USB probes' block-zero identities, or verify all three captures."""
from hashlib import sha256
from pathlib import Path
import sys

import factory
from interrupted import INTERRUPTED


def verify(december, march, july):
    seen = set()
    selector = factory.SELECTOR.read_bytes()
    widths = {}
    for row in Path(__file__).with_name('nand_profiles.h').read_text().splitlines():
        if row.startswith('NAND('):
            chip, _, _, _, _, width, _ = map(lambda value: int(value, 0), row[5:row.index(')')].split(','))
            if chip in widths:
                raise ValueError(f'Duplicate NAND profile {chip:04x}')
            widths[chip] = width
    if widths.keys() != factory.COVERAGE.keys():
        raise ValueError('Missing or obsolete SPL support masks')
    for rev, path in zip(factory.PROFILES, (december, march, july), strict=True):
        stock = factory.read_stock(path)
        if sha256(stock).hexdigest() != rev.stock or factory.body_end(stock) != rev.end:
            raise ValueError(f'Expected the {rev.date} factory SPL')
        custom = factory.patch(stock, selector)
        table = factory.boot_widths(stock)
        for chip, width in widths.items():
            if factory.supports(rev, chip) != (table.get(chip) == width):
                raise ValueError(f'{rev.date} READID/cache width mismatch for {chip:04x}')
        if (custom[9], custom[15]) != (rev.code_crc, rev.head_crc):
            raise ValueError(f'Unexpected patched CRCs for {rev.date}')
        for image, expected in ((stock, rev.stock_block), (custom, rev.custom_block)):
            if factory.layout_hash(image) != factory.LAYOUTS[factory.PROFILES.index(rev)]:
                raise ValueError(f'Unexpected boot metadata for {rev.date}')
            if sha256(memoryview(image)[:131072]).hexdigest() != expected:
                raise ValueError(f'Unexpected first block for {rev.date}')
            for end in range(0, 0x5801, 2048):
                seen.add(sha256(image[:end].ljust(131072, b'\xff')).hexdigest())
    if seen != INTERRUPTED:
        raise ValueError('Interrupted SPL fingerprints do not match the reviewed images')


def initializer(digest):
    return '{' + ','.join(f'0x{x:02x}' for x in bytes.fromhex(digest)) + '}'


def header():
    print('static const struct boot_pin { u8 stock[32], custom[32], mask, code_crc, head_crc; } pins[] = {')
    for i, rev in enumerate(factory.PROFILES):
        print(f'    {{{initializer(rev.stock_block)}, {initializer(rev.custom_block)}, '
              f'{1 << i}, {rev.code_crc:#04x}, {rev.head_crc:#04x}}},')
    print('};')
    print(f'#define JUL_STOCK_BLOCK pins[{factory.PROFILES.index(factory.JUL)}].stock')
    print('#ifdef WRITE_RESCUE\nstatic const u8 interrupted[][32] = {')
    for digest in sorted(INTERRUPTED):
        print(f'    {initializer(digest)},')
    print('};\n#endif')


if __name__ == '__main__':
    if len(sys.argv) == 1:
        header()
    else:
        verify(*map(Path, sys.argv[1:]))
