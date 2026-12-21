# SPDX-License-Identifier: GPL-3.0-or-later
"""Share the offline factory patch's identities, not a copy of the SPL."""
from spl import factory

selector = factory.SELECTOR.read_bytes()
if len(selector) != factory.END - factory.START:
    raise SystemExit('Wrong selector size')
print(f'#define STOCK_BOOT_SHA "{factory.STOCK_SHA}"')
print(f'#define CUSTOM_BOOT_SHA "{factory.PATCHED_SHA}"')
print('static const unsigned char custom_spl_patch[] = {')
for i in range(0, len(selector), 12):
    print('    ' + ', '.join(f'0x{x:02x}' for x in selector[i:i + 12]) + ',')
print('};')
