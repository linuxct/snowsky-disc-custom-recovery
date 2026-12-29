# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the USB probes' block-zero identities, or check them against both captures."""
from hashlib import sha256
from pathlib import Path
import sys

import factory
from interrupted import INTERRUPTED


def verify(december, july):
    seen = set()
    selector = factory.SELECTOR.read_bytes()
    for rev, path in zip(factory.PROFILES, (december, july)):
        stock = factory.read_stock(path)
        if sha256(stock).hexdigest() != rev.stock or factory.body_end(stock) != rev.end:
            raise ValueError(f'Expected the {rev.date} factory SPL')
        custom = factory.patch(stock, selector)
        if (custom[9], custom[15]) != (rev.code_crc, rev.head_crc):
            raise ValueError(f'Unexpected patched CRCs for {rev.date}')
        for image, expected in ((stock, rev.stock_block), (custom, rev.custom_block)):
            if sha256(memoryview(image)[:131072]).hexdigest() != expected:
                raise ValueError(f'Unexpected first block for {rev.date}')
            for end in range(0, 0x5801, 2048):
                seen.add(sha256(image[:end].ljust(131072, b'\xff')).hexdigest())
    if seen != INTERRUPTED:
        raise ValueError('Interrupted SPL fingerprints do not match the reviewed images')


def initializer(digest):
    return '{' + ','.join(f'0x{x:02x}' for x in bytes.fromhex(digest)) + '}'


def header():
    for name, rev in (('dec', factory.DEC), ('jul', factory.JUL)):
        for field in ('stock_block', 'custom_block'):
            print(f'static const u8 {name}_{field}[32] = {initializer(getattr(rev, field))};')
        print(f'#define {name.upper()}_CODE_CRC {rev.code_crc:#04x}')
        print(f'#define {name.upper()}_HEAD_CRC {rev.head_crc:#04x}')
    print('#ifdef WRITE_RESCUE\nstatic const u8 interrupted[][32] = {')
    for digest in sorted(INTERRUPTED):
        print(f'    {initializer(digest)},')
    print('};\n#endif')


if __name__ == '__main__':
    if len(sys.argv) == 1:
        header()
    else:
        verify(*map(Path, sys.argv[1:]))
