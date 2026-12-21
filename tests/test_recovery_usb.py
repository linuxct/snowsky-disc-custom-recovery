# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the ROM reader and writer on the MIPS SFC model, including both slot boundaries."""
import unittest
from unittest.mock import patch

from test_spl import Board, ERASED, OTA, run
import recovery_usb as rec

FIRST = 0x09200000 // 2048
DATA = bytes(range(256)) * 8 + ERASED[2048:]


class RecoveryBoard(Board):
    def __init__(self):
        super().__init__()
        self.uc.mem_map(rec.READBACK & 0x1fffffff, 8 * rec.BLOCK)
        self.uc.mem_map(rec.INCOMING & 0x1fffffff, rec.BLOCK)
        self.pages = {}
        self.bad_page = None
        self.corrected = set()

    def sfc_write(self, uc, offset, size, val, data):
        if offset == 0x64 and val == 1:
            r = self.regs
            cmd = r[0x804 + (r[0x7c] & 63) * 16] & 0xff
            page = r[0x84]
            if cmd == 0x13 and FIRST <= page < OTA:
                self.page = page
                if page == self.bad_ecc or (self.changes and self.failure == 'hard-ecc'):
                    self.features[0xc0] = 0x20
                else:
                    self.features[0xc0] = 0x10 if page in self.corrected else 0
                if page == FIRST and self.changes and self.failure == 'unstable':
                    self.after_reads += 1
                    if self.after_reads == 2:
                        self.pages[page] = bytes(2048)
                return
            if cmd == 0x0b and FIRST <= self.page < OTA:
                if r[0x80] == 2048:
                    assert self.page % 64 < 2
                    self.fifo = iter([0 if self.page == self.bad_page else 255])
                else:
                    assert r[0x80] == 0
                    self.fifo = iter(memoryview(self.pages.get(self.page, ERASED[:2048])).cast('I'))
                return
            if cmd in (0x10, 0xd8):
                assert self.enabled and FIRST <= page < OTA
                self.enabled = False
                self.changes.append((cmd, page))
                if cmd == 0xd8:
                    assert page % 64 == 0
                    for p in range(page, page + 64):
                        self.pages.pop(p, None)
                    self.features[0xc0] = 4 if self.failure == 'erase' else 0
                else:
                    assert page not in self.pages and len(self.load) == 2048
                    self.pages[page] = self.load if self.failure != 'readback' else bytes(2048)
                    self.features[0xc0] = 8 if self.failure == 'program' else 0
                return
        super().sfc_write(uc, offset, size, val, data)


class Recovery(unittest.TestCase):
    def setUp(self):
        self.b = RecoveryBoard()
        self.rom = run.Rom(self.b)
        self.rom.install_probe('write-recovery')
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))

    def test_ends_and_independent_read(self):
        for i in (0, 199):
            rec.write_block(self.rom, i, ERASED, DATA, run.MAIN)
        self.assertEqual(self.b.changes, [(0xd8, FIRST), (0x10, FIRST), (0xd8, OTA-64), (0x10, OTA-64)])
        self.assertEqual(self.b.block, run.record(run.MAIN))
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.rom.install_probe('read-recovery')
        self.rom.step(run.READ_ROOT, 192, rec.CHIP)
        self.assertEqual(self.rom.read(rec.READBACK + 7 * rec.BLOCK, rec.BLOCK), DATA)
        with self.assertRaisesRegex(RuntimeError, 'invalid request'):
            self.rom.step(run.WRITE_ROOT, 199, rec.CHIP)
        self.assertEqual(len(self.b.changes), 4)

    def test_backup_record_is_preserved_and_changes_rejected(self):
        self.b.block[:] = run.record(run.BACKUP)
        with self.assertRaisesRegex(RuntimeError, 'flag or chip changed.*erase_attempted=0'):
            rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN)
        self.assertNotIn(0x1f, self.b.commands)
        rec.write_block(self.rom, 0, ERASED, DATA, run.BACKUP)
        self.assertEqual(self.b.block, run.record(run.BACKUP))
        self.assertEqual(self.b.changes, [(0xd8, FIRST), (0x10, FIRST)])

    def test_target_bounds_and_approval(self):
        with self.assertRaisesRegex(RuntimeError, 'changed since backup'):
            rec.write_block(self.rom, 0, DATA, ERASED, run.MAIN)
        for index in (1, 200, 0xffffffff):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(run.WRITE_ROOT, index, rec.CHIP)
        with patch.object(self.rom, '_transfer', side_effect=lambda a, d: run.Rom._transfer(
                self.rom, a, ERASED if a == rec.INCOMING else d)):
            with self.assertRaisesRegex(RuntimeError, 'transfer SHA-256 mismatch'):
                rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN)
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_no_erase_on_bad_layout_chip_marker_ecc_or_pending_update(self):
        for name, value in [('id', 0xc222), ('table', bytes(392)), ('bad_page', FIRST),
                            ('bad_page', FIRST+1), ('bad_ecc', FIRST+63), ('block', run.record(run.RECOVERY))]:
            with self.subTest(field=name), patch.object(self.b, name, value):
                with self.assertRaisesRegex(RuntimeError, 'erase_attempted=0'):
                    rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN)
        self.assertNotIn(0x1f, self.b.commands)
        self.assertFalse(self.b.changes)

    def test_corrected_source_and_both_new_reads_must_match(self):
        self.b.corrected.add(FIRST + 1)
        self.rom.install_probe('read-recovery')
        result = self.rom.step(run.READ_ROOT, 0, rec.CHIP)
        self.assertEqual((result.pb, result.pe), (1, 1))
        self.rom.install_probe('write-recovery')
        with self.assertRaisesRegex(RuntimeError, 'changed since backup.*erase_attempted=0'):
            rec.write_block(self.rom, 0, DATA, ERASED, run.MAIN)
        rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN)
        self.b.after_reads = 0
        self.b.changes.clear()
        self.b.failure = 'unstable'
        with self.assertRaisesRegex(RuntimeError, 'readback mismatch.*erase_attempted=1'):
            rec.write_block(self.rom, 0, DATA, ERASED, run.MAIN)
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.b.failure = 'hard-ecc'
        self.b.pages.clear()
        self.b.changes.clear()
        with self.assertRaisesRegex(RuntimeError, 'ECC not clean at page 0 C0=0x20.*erase_attempted=1'):
            rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN)
        self.assertEqual(self.b.features[0xa0], 0x38)

    def test_relock_on_failure_without_retry(self):
        for failure in ('erase', 'program', 'readback'):
            self.b.failure = failure
            self.b.changes.clear()
            self.b.pages.clear()
            with self.assertRaisesRegex(RuntimeError, failure + '.*erase_attempted=1'):
                rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN)
            self.assertEqual(self.b.changes.count((0xd8, FIRST)), 1)
            self.assertEqual(self.b.features[0xa0], 0x38)


if __name__ == '__main__':
    unittest.main(verbosity=2)
