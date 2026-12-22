# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the two linked mtd0 probes through the host's mask-ROM protocol."""
from contextlib import redirect_stdout, redirect_stderr
import io
import itertools
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from test_spl import Board, ECC, ERASED, raw_step, run
import factory
import stock


class BootBoard(Board):
    def __init__(self, source):
        super().__init__()
        self.uc.mem_map(0x00400000, factory.MTD0_SIZE)
        self.boot = bytearray(source)
        self.bad_marker = None
        self.boot_ecc = {}
        self.reads = []

    def sfc_write(self, uc, offset, size, val, data):
        if offset == 0x64 and val == 1:
            r = self.regs
            cmd = r[0x804 + (r[0x7c] & 63) * 16] & 0xff
            page = r[0x84]
            if cmd == 0x13 and page < 1024:
                self.page = page
                self.reads.append(page)
                self.features[0xc0] = self.boot_ecc.get(page, 0)
                return
            if cmd == 0x0b and self.page < 1024:
                col = self.cache_column()
                if col == 2048:
                    assert self.page % 64 < 2
                    self.fifo = iter([0 if self.page == self.bad_marker else 255])
                else:
                    assert col == 0
                    i = self.page * 2048
                    self.fifo = iter(memoryview(self.boot)[i:i+2048].cast('I'))
                return
            if cmd in (0xd8, 0x10):
                assert self.enabled and page < 64
                self.enabled = False
                self.changes.append((cmd, page))
                if cmd == 0xd8:
                    assert page == 0
                    self.boot[:run.BLOCK] = ERASED
                    self.features[0xc0] = 4 if self.failure == 'erase' else 0
                else:
                    i = page * 2048
                    self.check_program(page)
                    assert self.boot[i:i+2048] == ERASED[:2048]
                    self.boot[i:i+2048] = self.load
                    self.features[0xc0] = 8 if self.failure == 'program' and page == 3 else 0
                    if self.failure == 'readback' and page == 11:
                        self.boot[run.BLOCK - 1] = 0
                    if self.failure == 'outside' and page == 11:
                        self.boot[-1] = 0
                return
        super().sfc_write(uc, offset, size, val, data)


class Install(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source, = Path(os.environ['SPL_CAPTURE']).glob('boot_*.bin')
        cls.stock = factory.read_stock(cls.source)
        cls.candidate = factory.patch(cls.stock, factory.SELECTOR.read_bytes())

    def setUp(self):
        self.board = BootBoard(self.stock)
        self.rom = run.Rom(self.board)
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))
        self.messages = self.enterContext(redirect_stdout(io.StringIO()))
        self.errors = self.enterContext(redirect_stderr(io.StringIO()))
        d = self.enterContext(tempfile.TemporaryDirectory())
        self.rescue = Path(d) / 'stock'
        stock.prepare(self.source, Path(os.environ['SPL_CLONER']), self.rescue)

    def request(self, confirmation='INSTALL CUSTOM SPL'):
        self.board.keys = itertools.chain([0] * 40, itertools.repeat(run.PLAY))
        with patch('builtins.input', return_value=confirmation):
            run.install_custom_spl(self.rom, self.rescue)

    def test_only_first_block_then_independent_read_and_skip(self):
        b = self.board
        b.id = 0x0b12
        b.block[:] = run.record(run.BACKUP)
        self.request()
        self.assertIn('all 2 MiB match', self.messages.getvalue())
        self.assertEqual(b.boot, self.candidate)
        self.assertEqual(b.block, run.record(run.BACKUP))
        self.assertEqual(b.features[0xa0], 0x38)
        self.assertEqual(b.changes, [(0xd8, 0)] + [(0x10, p) for p in (*range(9), 11)])
        self.assertEqual(b.reads[-1024:], list(range(1024)))
        b.commands.clear()
        self.request()
        self.assertIn('already installed', self.messages.getvalue())
        self.assertFalse(set(b.commands) & {0x1f, 0x06, 0x02, 0xd8, 0x10})

    def test_read_only_probe_rejects_all_flash_commands(self):
        self.board.id = 0xc8b2
        run.install_custom_spl(self.rom, None)
        for command in (run.WRITE_CUSTOM_SPL, run.SET):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(command, run.MAIN, self.board.id)
        self.assertFalse(self.board.changes)
        self.assertFalse(set(self.board.commands) & {0x1f, 0x06, 0x02, 0xd8, 0x10})

    def test_read_boot_requires_clean_ecc_on_every_chip(self):
        b = self.board
        self.rom.install_probe('check-spl')
        for chip, (width, _) in ECC.items():
            with self.subTest(chip=hex(chip)):
                b.id = chip
                # Ignore unrelated bits, but stop at the most significant
                # ECC bit, just past the odd block's two spare markers.
                b.boot_ecc = {2: (0xff << (4 + width)) & 255, 66: 1 << (3 + width)}
                b.reads.clear()
                with self.assertRaisesRegex(RuntimeError, 'mtd0 ECC not clean.*erase_attempted=0'):
                    self.rom.step(run.READ_BOOT)
                self.assertEqual(b.reads[-1], 66)
        self.assertNotIn(0x1f, b.commands)

    def test_linux_only_chip_can_read_but_not_install(self):
        b = self.board
        b.id = 0xe5b2
        with self.assertRaisesRegex(RuntimeError, 'factory SPL has no NAND entry'):
            self.request()
        self.assertEqual(b.reads[-1024:], list(range(1024)))
        self.rom.install_probe('install-custom-spl')
        b.keys = itertools.repeat(run.PLAY)
        result = raw_step(self.rom, run.WRITE_CUSTOM_SPL, run.MAIN, b.id)
        self.assertIn('unsupported', run.ERRORS[result.error])
        self.assertEqual((result.chip, result.erased), (b.id, 0))
        self.assertNotIn(0x1f, b.commands)
        self.assertFalse(b.changes)

    def test_host_gate(self):
        b = self.board
        self.request('NO')
        b.boot[-1] = 0
        with self.assertRaisesRegex(RuntimeError, 'Unknown mtd0'):
            self.request()
        b.boot[-1] = 255
        b.block[:] = run.record(run.RECOVERY)
        with self.assertRaisesRegex(RuntimeError, 'Pending recovery'):
            self.request()
        b.block[:] = run.record(run.MAIN)
        path = self.rescue / 'restore-stock-block0.cfg'
        path.write_text(path.read_text().replace('download_params=0', 'download_params=1'))
        with self.assertRaisesRegex(ValueError, 'rescue policy'):
            self.request()
        self.assertFalse(b.changes)
        self.assertNotIn(0x1f, b.commands)

    def test_writer_independently_rechecks_before_erase(self):
        b = self.board
        self.rom.install_probe('check-spl')
        before = self.rom.step(run.INSPECT)
        self.rom.install_probe('install-custom-spl')
        b.keys = itertools.repeat(run.PLAY)
        for field, value, reason in [('id', 0x1234, 'unsupported'), ('id', 0xc222, 'flag or chip changed'),
                                     ('bad_marker', 1, 'bad physical'),
                                     ('bad_marker', 64, 'bad physical'), ('block', run.record(run.RECOVERY), 'pending'),
                                     ('block', run.record(run.BACKUP), 'flag or chip changed')]:
            with self.subTest(field=field, value=reason), patch.object(b, field, value):
                with self.assertRaisesRegex(RuntimeError, reason + '.*erase_attempted=0'):
                    self.rom.step(run.WRITE_CUSTOM_SPL, before.flag, before.chip)
        result = raw_step(self.rom, run.WRITE_CUSTOM_SPL, before.flag, 0)
        self.assertEqual((run.ERRORS[result.error], result.erased), ('flag or chip changed', 0))
        for chip, page, status in [(b.id, 2, 0x10), (b.id, 100, 0x20), (b.id, 77, 0x30),
                                   (0x0b12, 65, 0x80), (0xc8b2, 64, 0x40), (0xe5f2, 66, 0x50)]:
            with patch.object(b, 'id', chip), patch.dict(b.boot_ecc, {page: status}):
                with self.assertRaisesRegex(RuntimeError, 'ECC not clean.*erase_attempted=0'):
                    self.rom.step(run.WRITE_CUSTOM_SPL, run.MAIN, b.id)
                self.assertEqual(b.reads[-1], page)
        for index in (15, 0x2940, -1):
            b.boot[index] ^= 1
            with self.assertRaisesRegex(RuntimeError, 'no longer stock.*erase_attempted=0'):
                self.rom.step(run.WRITE_CUSTOM_SPL, run.MAIN, b.id)
            b.boot[index] ^= 1
        b.keys = itertools.chain([run.PLAY] * 8, itertools.repeat(0))
        with self.assertRaisesRegex(RuntimeError, 'button not held.*erase_attempted=0'):
            self.rom.step(run.WRITE_CUSTOM_SPL, run.MAIN, b.id)
        b.keys = itertools.repeat(run.PLAY)
        b.features[0xa0] = 0
        with self.assertRaisesRegex(RuntimeError, 'protection already off.*erase_attempted=0'):
            self.rom.step(run.WRITE_CUSTOM_SPL, run.MAIN, b.id)
        self.assertFalse(b.changes)
        self.assertNotIn(0x1f, b.commands)

    def test_erase_program_and_readback_failures_stop_without_retry(self):
        b = self.board
        self.rom.install_probe('install-custom-spl')
        b.keys = itertools.repeat(run.PLAY)
        for error, writes in [('erase', 0), ('program', 4), ('readback', 10)]:
            b.changes.clear()
            b.boot[:] = self.stock
            b.failure = error
            with self.assertRaisesRegex(RuntimeError, error + '.*erase_attempted=1'):
                self.rom.step(run.WRITE_CUSTOM_SPL, run.MAIN, b.id)
            self.assertEqual(b.features[0xa0], 0x38)
            self.assertEqual(b.changes.count((0xd8, 0)), 1)
            self.assertEqual(len(b.changes), writes + 1)
            self.assertEqual(b.block, run.record(run.MAIN))

    def test_independent_readback_detects_other_block_corruption(self):
        self.board.failure = 'outside'
        with self.assertRaisesRegex(RuntimeError, 'Unknown mtd0'):
            self.request()
        self.assertIn('do not retry', self.errors.getvalue())
        self.assertNotIn('all 2 MiB match', self.messages.getvalue())
        self.assertEqual(self.board.changes.count((0xd8, 0)), 1)


if __name__ == '__main__':
    unittest.main(verbosity=2)
