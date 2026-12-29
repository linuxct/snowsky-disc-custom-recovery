# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare DISC profiles with FiiO's actual registered SFC devices, not part names."""
from hashlib import sha256
import itertools
import os
from pathlib import Path
import re
import struct
import unittest

from unicorn import Uc, UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN, UC_MODE_MIPS32
from unicorn.mips_const import UC_MIPS_REG_A1, UC_MIPS_REG_A2, UC_MIPS_REG_PC, UC_MIPS_REG_RA, UC_MIPS_REG_V0

import branding
from ota import STOCK_KERNEL
from test_factory import ENTRY, FactoryBoard, MAIN, PLAY, REC, factory, run


def registrations(body):
    # FiiO's MIPS initcalls store vendor, device list, count and the two
    # callbacks in a freshly allocated manufacturer record. One compiler
    # variant reloads the record pointer into a0 instead of retaining v0.
    for match in re.finditer(rb'..[\x03\x04]\x24\x00\x00[\x43\x44]\xa0', body, re.S):
        start = match.start()
        if start % 4:
            continue
        words = struct.unpack_from('<14I', body, start)
        slot = 4 if words[1] == 0xa0430000 else 5
        base = 0xac430000 if slot == 4 else 0xac820000
        if (words[slot], words[slot+5], words[slot+8]) != (base+4, base+12, base+16):
            continue

        def pointer(i):
            # lui + addiu (signed low half), pointing into this kernel.
            return ((words[i-2] & 65535) << 16) + ((words[i-1] & 65535) ^ 32768) - 32768

        vendor, count = words[0] & 255, words[slot+1] & 255
        devices = pointer(slot) - branding.DEST
        for i in range(count):
            device, _, params = struct.unpack_from('<III', body, devices + 12*i)
            page, block, spare, size, plane, ecc = struct.unpack_from('<4I14xBB', body, params - branding.DEST)
            if size == 256 << 20:
                yield vendor << 8 | device, (page, block, spare, ecc, plane), pointer(slot+8)


class StockNand(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.profiles = {}
        for row in Path('spl/nand_profiles.h').read_text().splitlines():
            if row.startswith('NAND('):
                chip, *profile = (int(field, 0) for field in row[5:row.index(')')].split(','))
                cls.profiles[chip] = profile

    def check_driver(self, body):
        cpu = Uc(UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN | UC_MODE_MIPS32)
        cpu.mem_map(0, 16 << 20)
        cpu.mem_write(branding.DEST & 0x1fffffff, body)
        stop = 0x80000000
        seen = set()
        for chip, geometry, callback in registrations(body):
            with self.subTest(chip=f'{chip:04x}'):
                self.assertNotIn(chip, seen)
                seen.add(chip)
                spare, ecc, bits, failures, _, plane = self.profiles[chip]
                self.assertEqual(geometry, (2048, 131072, spare, ecc, plane))
                # Execute the manufacturer's deal_ecc_status routine for
                # every high nibble, including reserved and ignored bits.
                for status in range(16):
                    cpu.reg_write(UC_MIPS_REG_RA, stop)
                    cpu.reg_write(UC_MIPS_REG_A1, chip & 255)
                    cpu.reg_write(UC_MIPS_REG_A2, status << 4)
                    cpu.emu_start(callback, stop, count=120)
                    self.assertEqual(cpu.reg_read(UC_MIPS_REG_PC), stop)
                    failed = cpu.reg_read(UC_MIPS_REG_V0) >= 1 << 31
                    self.assertEqual(failed, bool(failures & (1 << (status % (1 << bits)))), status)
        self.assertEqual(seen, self.profiles.keys())
        self.assertEqual(seen, run.CHIPS)

    def test_ota_recovery_driver(self):
        self.check_driver(branding.unpack(STOCK_KERNEL.read_bytes())[2])

    @unittest.skipUnless(os.environ.get('SPL_CAPTURE'), 'No local MainOS kernel')
    def test_main_driver(self):
        kernel, = Path(os.environ['SPL_CAPTURE']).glob('kernel_main_*.bin')
        image = kernel.read_bytes()
        self.check_driver(branding.unpack(image[:64 + int.from_bytes(image[12:16], 'big')])[2])

    @unittest.skipUnless(os.environ.get('SPL_STOCK'), 'No verified factory SPL')
    def test_stock_and_custom_selector_load_across_planes(self):
        for key in ('SPL_STOCK', 'SPL_STOCK_DEC'):
            if os.environ.get(key):
                stock = factory.read_stock(Path(os.environ[key]))
                revision = factory.profile(sha256(stock).hexdigest())
                with self.subTest(revision=revision.date):
                    self.check_selector(stock, revision)

    def check_selector(self, stock, revision):
        custom = factory.patch(stock, factory.SELECTOR.read_bytes())
        self.assertIsNone(factory.patch(custom, factory.SELECTOR.read_bytes()))
        self.assertEqual(sha256(stock[:131072]).hexdigest(), revision.stock_block)
        self.assertEqual(sha256(custom[:131072]).hexdigest(), revision.custom_block)
        self.assertEqual((custom[9], custom[15]), (revision.code_crc, revision.head_crc))
        self.assertEqual(stock[0x5800:], custom[0x5800:])
        table = slice(0x3e50, revision.end)
        self.assertEqual(stock[table], custom[table])
        widths = {(vendor << 8) | dev: flags & 3 for page, vendor, dev, flags in
                  struct.iter_unpack('<HHHH4x', stock[table]) if page == 2048 and dev < 256}
        self.assertEqual(self.profiles.keys() - widths.keys(),
                         {0xe5b2} if revision == factory.DEC else set())

        # Load two eraseblocks, stopping at (not executing) the Linux entry.
        # The full branded image is exercised separately in test_kernel.py.
        image = bytearray(STOCK_KERNEL.read_bytes()[:2 * 131072])
        struct.pack_into('>I', image, 12, len(image) - 64)
        for chip in sorted(self.profiles.keys() & widths.keys()):
            self.assertEqual(widths[chip], self.profiles[chip][4])
            for spl, key, flag, target in ((stock, PLAY, b'ota:kernel', MAIN),
                                           (custom, 0, b'ota:kernel', MAIN),
                                           (custom, PLAY, b'ota:kernel', REC),
                                           (custom, 0, b'ota:kernel2', REC)):
                with self.subTest(chip=f'{chip:04x}', patched=spl is custom, target=target, key=key):
                    board = FactoryBoard(spl, {target: image}, flag, itertools.repeat(key), chip=chip)
                    board.run(0x92403120, ENTRY)
                    self.assertEqual(board.features, [(0xa0, 0), (0xb0, 0x19)])
                    self.assertTrue(board.uc.mem_read(0xefffc0, len(image)) == image)
