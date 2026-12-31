# SPDX-License-Identifier: GPL-3.0-or-later
"""Share the offline factory patch's identities, not a copy of the SPL."""
from spl import factory

selector = factory.SELECTOR.read_bytes()
if len(selector) != factory.END - factory.START:
    raise SystemExit('Wrong selector size')
print('static const struct { const char *sha; unsigned end, revision; enum boot_image partner; } spl_pins[] = {')
for profile in factory.PROFILES:
    name = {factory.DEC.date: 'DEC', factory.MAR.date: 'MAR', factory.JUL.date: 'JUL'}[profile.date]
    stock, custom = f'BOOT_{name}_STOCK', f'BOOT_{name}_CUSTOM'
    print(f'    [{stock}] = {{"{profile.stock}", {profile.end:#x}, DISC_{name}, {custom}}},')
    print(f'    [{custom}] = {{"{profile.custom}", {profile.end:#x}, DISC_{name}, {stock}}},')
print('};')
print('static const unsigned char custom_spl_patch[] = {')
for i in range(0, len(selector), 12):
    print('    ' + ', '.join(f'0x{x:02x}' for x in selector[i:i + 12]) + ',')
print('};')
