# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare DISC profiles with FiiO's actual registered SFC devices, not part names."""
from hashlib import sha256
import itertools
import os
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import kernel_nand
from ota import MAIN_KERNEL, STOCK_KERNEL
from test_factory import ENTRY, FactoryBoard, MAIN, PLAY, REC, factory, run


class StockNand(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.profiles = kernel_nand.profiles()

    def test_ota_drivers(self):
        for kernel in MAIN_KERNEL, STOCK_KERNEL:
            with self.subTest(kernel=kernel):
                self.assertEqual(set(kernel_nand.reviewed_ids(kernel.read_bytes())), run.CHIPS)

    def test_unreviewed_kernel_is_not_published(self):
        image = STOCK_KERNEL.read_bytes()
        # Independently change what we support relative to the real kernel.
        chip = 0xc892
        for field, reason in ((None, 'Unreviewed or duplicate'), (0, 'geometry'), (3, 'ECC')):
            profiles = kernel_nand.profiles()
            if field is None:
                del profiles[chip]
            else:
                profiles[chip][field] ^= 1
            with self.subTest(reason=reason), patch.object(kernel_nand, 'profiles', return_value=profiles):
                with self.assertRaisesRegex(ValueError, reason):
                    kernel_nand.reviewed_ids(image)

    @unittest.skipUnless(os.environ.get('SPL_CAPTURE'), 'No local MainOS kernel')
    def test_main_driver(self):
        kernel, = Path(os.environ['SPL_CAPTURE']).glob('kernel_main_*.bin')
        image = kernel.read_bytes()
        size = 64 + int.from_bytes(image[12:16], 'big')
        self.assertEqual(set(kernel_nand.reviewed_ids(image[:size])), run.CHIPS)

    @unittest.skipUnless(os.environ.get('SPL_STOCK'), 'No verified factory SPL')
    def test_stock_and_custom_selector_load_across_planes(self):
        for key in ('SPL_STOCK', 'SPL_STOCK_DEC', 'SPL_STOCK_MAR'):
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
        self.assertEqual({chip for chip in self.profiles if factory.supports(revision, chip)},
                         self.profiles.keys() & widths.keys())
        self.assertFalse(factory.supports(revision, 0xffff))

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
