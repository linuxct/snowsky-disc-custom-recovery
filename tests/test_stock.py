# SPDX-License-Identifier: GPL-3.0-or-later
import configparser
import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'spl'))
import factory
import stock


class Rescue(unittest.TestCase):
    def setUp(self):
        self.source, = Path(os.environ['SPL_CAPTURE']).glob('boot_*.bin')
        self.template = Path(os.environ['SPL_CLONER'])
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.out = directory / 'rescue'

    def test_isolated_restore_and_readback(self):
        original = self.source.read_bytes()
        stock.prepare(self.source, self.template, self.out)
        self.assertEqual((self.out / 'stock-mtd0.bin').read_bytes(), original)
        for name, kind, size in [('restore-stock-block0.cfg', '0', 0x20000),
                                 ('read-mtd0.cfg', '11', 0x200000)]:
            c = configparser.ConfigParser(interpolation=None)
            c.read(self.out / name)
            self.assertEqual([s for s in c if s.startswith('policy')], ['policy', 'policy0'])
            self.assertEqual(c['policy0']['type'], kind)
            self.assertEqual(c['policy0']['offset'], '0x0')
            self.assertEqual(c['policy0']['ops'], '"13,6,1"')
            self.assertEqual(c['spiPartition']['count'], '1')
            self.assertEqual(c['spiPartition']['Partition0'], f'"uboot,0x0,{size:#x},0,MTD_MODE"')
            self.assertEqual(c['sfc']['download_params'], '0')
            self.assertEqual(c['sfc']['force_erase'], '0')
            self.assertEqual(c['info']['force_reset'], '0')
            self.assertEqual(c['debug']['read_back_chk'], '1')
            target = Path(c['policy0']['attribute'])
            self.assertEqual(target.parent, self.out)
            if kind == '0':
                self.assertEqual(target.read_bytes(), original[:size])
                self.assertEqual(original[size:], b'\xff' * (factory.MTD0_SIZE - size))
            else:
                self.assertFalse(target.exists())
        with self.assertRaises(FileExistsError):
            stock.prepare(self.source, self.template, self.out)

    def test_foreign_inputs_are_not_restore_sources(self):
        other = self.out.parent / 'other.bin'
        other.write_bytes(factory.patch(self.source.read_bytes(), factory.SELECTOR.read_bytes()))
        with self.assertRaisesRegex(ValueError, 'original'):
            stock.prepare(other, self.template, self.out)
        with self.assertRaisesRegex(ValueError, 'LPDDR3'):
            stock.prepare(self.source, Path(__file__), self.out)
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main(verbosity=2)
