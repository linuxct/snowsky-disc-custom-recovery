# SPDX-License-Identifier: AGPL-3.0-or-later
"""Boot the packaged MIPS self-extractor; stop before Linux's first instruction."""
import itertools
import os
from pathlib import Path
import struct
import unittest
import zlib

from PIL import Image
from unicorn import Uc, UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN, UC_MODE_MIPS32
from unicorn.mips_const import UC_MIPS_REG_PC

import branding
import kernel_nand
from ota import STOCK_KERNEL


class Kernel(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.original = STOCK_KERNEL.read_bytes()
        cls.image = branding.KERNEL.read_bytes()
        cls.start, _, cls.stock = kernel_nand.unpack(cls.original)
        cls.pos = branding.bitmap(cls.stock)

    def test_self_extractor_and_panel(self):
        cpu = Uc(UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN | UC_MODE_MIPS32)
        cpu.mem_map(0, 24 << 20)
        cpu.mem_map(0x10030000, 0xa000)  # UART search, no console selected
        cpu.mem_write(kernel_nand.LOAD & 0x1fffffff, self.image[64:])
        # The wrapper jumps through k0 after returning from inflate. Check the
        # target load instructions before using that address as the stop PC.
        hi, lo, jump = struct.unpack_from('<3I', self.image, 64 + 0x70)
        self.assertEqual((hi >> 16, lo >> 16, jump), (0x3c1a, 0x375a, 0x03400008))
        entry = (hi & 0xffff) << 16 | (lo & 0xffff)
        self.assertTrue(kernel_nand.DEST <= entry < kernel_nand.DEST + len(self.stock))
        cpu.emu_start(kernel_nand.LOAD, entry, timeout=15_000_000)
        self.assertEqual(cpu.reg_read(UC_MIPS_REG_PC), entry)
        actual = cpu.mem_read(kernel_nand.DEST & 0x1fffffff, len(self.stock))
        end = self.pos + branding.FRAME
        self.assertTrue(actual[:self.pos] == self.stock[:self.pos] and actual[end:] == self.stock[end:])
        self.assertTrue(actual == zlib.decompress(self.image[self.start:], 31))
        frame = Image.frombytes('RGBA', (360, 360), bytes(actual[self.pos:end]), 'raw', 'BGRA')
        upright = frame.transpose(Image.Transpose.ROTATE_180)
        self.assertEqual(upright, branding.artwork())
        self.assertIn((255, 192, 75, 255), upright.getdata())
        # The wordmark is white, not a second mint accent under the icon.
        letters = upright.crop((80, 227, 280, 286))
        self.assertIn((255, 255, 255, 255), letters.getdata())
        self.assertFalse(any(g - r > 8 for r, g, b, a in letters.getdata()))
        upright.save('.build/recovery/mips-splash.png')

    def test_wrong_region_and_damaged_images(self):
        body = bytearray(self.stock)
        body[self.pos] ^= 1
        with self.assertRaisesRegex(ValueError, 'Unrecognized'):
            branding.bitmap(body)
        with self.assertRaisesRegex(ValueError, 'ambiguous'):
            branding.bitmap(self.stock + self.stock[self.pos:self.pos + branding.FRAME])
        for offset in (4, 24, 64, self.start + 100):
            bad = bytearray(self.image)
            bad[offset] ^= 1
            with self.assertRaisesRegex(ValueError, 'CRC'):
                kernel_nand.unpack(bad)
        # Even a CRC-correct alteration of the boot stub must be rejected.
        bad = bytearray(self.image)
        bad[64] ^= 1
        struct.pack_into('>I', bad, 24, zlib.crc32(bad[64:]))
        struct.pack_into('>I', bad, 4, 0)
        struct.pack_into('>I', bad, 4, zlib.crc32(bad[:64]))
        with self.assertRaisesRegex(ValueError, 'boot stub'):
            branding.verify(self.original, bad, branding.artwork())

    @unittest.skipUnless(os.environ.get('SPL_STOCK'), 'No local SPL for factory boot replay')
    def test_factory_and_custom_spl_load_the_branded_image(self):
        from test_factory import ENTRY, FactoryBoard, PLAY, REC, factory
        boot = factory.read_stock(Path(os.environ['SPL_STOCK']))
        patched = factory.patch(boot, factory.SELECTOR.read_bytes())
        cases = ((boot, b'ota:kernel2', 0), (patched, b'ota:kernel', PLAY))
        chips = {0xc892, 0x0b12, 0xe5b2} & factory.boot_chips(boot)
        for chip, (spl, flag, key) in itertools.product(chips, cases):
            board = FactoryBoard(spl, {REC: self.image}, flag, itertools.repeat(key), chip=chip)
            board.run(0x92403120, ENTRY)
            self.assertTrue(board.uc.mem_read(0xefffc0, len(self.image)) == self.image)
            ptr, = struct.unpack('<I', board.uc.mem_read(0x804, 4))
            args = bytes(board.uc.mem_read(ptr & 0x1fffffff, 256)).split(b'\0', 1)[0].split()
            self.assertIn(b'root=/dev/mtdblock_bbt_ro4', args)
            self.assertIn(b'init=/linuxrc', args)
