# SPDX-License-Identifier: GPL-3.0-or-later
import configparser
from hashlib import sha256
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'spl'))
import factory
import stock


def source_for(version):
    variable = {factory.DEC: 'SPL_STOCK_DEC', factory.MAR: 'SPL_STOCK_MAR', factory.JUL: 'SPL_STOCK'}[version]
    if os.environ.get(variable):
        return Path(os.environ[variable])
    if version == factory.DEC and os.environ.get('SPL_CAPTURE'):
        source, = Path(os.environ['SPL_CAPTURE']).glob('boot_*.bin')
        return source
    raise unittest.SkipTest(f'No local {version.date} factory SPL')


def board_template(test, directory):
    if os.environ.get('SPL_CLONER'):
        return Path(os.environ['SPL_CLONER'])
    # Exercise normalization and verification in CI without shipping a Cloner
    # installation. Only the approved board prefix changes, never an SPL hash.
    template = directory / 'template.cfg'
    template.write_text('[debug]\nread_back_chk=0\n[info]\nforce_reset=1\n[policy]\npolicy_count=8\n')
    approved = b'[debug]\nread_back_chk=1\n[info]\nforce_reset=0\n'
    test.enterContext(patch.object(stock, 'BOARD_SHA', sha256(approved).hexdigest()))
    return template


class Rescue(unittest.TestCase):
    def setUp(self):
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.template = board_template(self, directory)
        self.out = directory / 'rescue'

    def test_isolated_restore_and_readback(self):
        source = source_for(factory.JUL)
        original = source.read_bytes()
        self.assertEqual(stock.prepare(source, self.template, self.out), factory.JUL)
        stock.verify_bundle(self.out, original)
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
            stock.prepare(source, self.template, self.out)

    def test_december_preserves_originals_but_never_arms_cloner(self):
        self.check_read_only(factory.DEC)

    def test_march_preserves_originals_but_never_arms_cloner(self):
        self.check_read_only(factory.MAR)

    def check_read_only(self, revision):
        source = source_for(revision)
        original = source.read_bytes()
        self.assertEqual(stock.prepare(source, self.template, self.out), revision)
        stock.verify_bundle(self.out, original)
        self.assertEqual([p.name for p in self.out.glob('*.cfg')], ['read-mtd0.cfg'])
        c = configparser.ConfigParser(interpolation=None)
        c.read(self.out / 'read-mtd0.cfg')
        self.assertEqual(c['policy0']['type'], '11')
        block = self.out / 'stock-block0.bin'
        self.assertEqual(block.read_bytes(), original[:stock.BLOCK])
        self.assertEqual((self.out / 'stock-mtd0.bin').read_bytes(), original)
        with self.assertRaisesRegex(ValueError, 'July stock'):
            stock.profile(stock.board_settings(self.template), block, False)
        (self.out / 'restore-stock-block0.cfg').touch()
        with self.assertRaisesRegex(ValueError, 'pre-July Cloner writer'):
            stock.verify_bundle(self.out, original)

    def test_foreign_inputs_are_not_restore_sources(self):
        source = source_for(factory.JUL if os.environ.get('SPL_STOCK') else factory.DEC)
        other = self.out.parent / 'other.bin'
        other.write_bytes(factory.patch(source.read_bytes(), factory.SELECTOR.read_bytes()))
        with self.assertRaisesRegex(ValueError, 'original'):
            stock.prepare(other, self.template, self.out)
        with self.assertRaisesRegex(ValueError, 'LPDDR3'):
            stock.prepare(source, Path(__file__), self.out)
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main(verbosity=2)
