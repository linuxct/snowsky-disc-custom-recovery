# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the ROM reader and writer on the MIPS SFC model, including both slot boundaries."""
from hashlib import sha256
import unittest
from unittest.mock import patch

from test_boot_block import BootBoard
from test_spl import Board, ECC, ERASED, OTA, TWO_PLANE, raw_step, run
from test_stock import source_for
import recovery_usb as rec

FIRST = 0x09200000 // 2048
EMPTY_PAGE = ERASED[:2048]
DATA = bytes(range(256)) * 8 + ERASED[2048:]


class RecoveryBoard(Board):
    def __init__(self):
        super().__init__()
        self.uc.mem_map(rec.READBACK & 0x1fffffff, 8 * rec.BLOCK)
        self.uc.mem_map(rec.INCOMING & 0x1fffffff, rec.BLOCK)
        self.pages = {}
        self.bad_page = None
        self.status = {}

    def sfc_write(self, uc, offset, size, val, data):
        if offset == 0x64 and val == 1:
            r = self.regs
            cmd = r[0x804 + (r[0x7c] & 63) * 16] & 0xff
            page = r[0x84]
            if cmd == 0x13 and FIRST <= page < OTA:
                self.page = page
                if page == self.bad_ecc or (self.changes and self.failure == 'hard-ecc'):
                    self.features[0xc0] = ECC[self.id][1][0] << 4
                else:
                    self.features[0xc0] = self.status.get(page, 0)
                if page == FIRST and self.changes and self.failure == 'unstable':
                    self.after_reads += 1
                    if self.after_reads == 2:
                        self.pages[page] = bytes(2048)
                return
            if cmd == 0x0b and FIRST <= self.page < OTA:
                col = self.cache_column()
                if col == 2048:
                    assert self.page % 64 < 2
                    self.fifo = iter([0 if self.page == self.bad_page else 255])
                else:
                    assert col == 0
                    self.fifo = iter(memoryview(self.pages.get(self.page, EMPTY_PAGE)).cast('I'))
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
                    self.check_program(page)
                    assert page not in self.pages
                    self.pages[page] = self.load if self.failure != 'readback' else bytes(2048)
                    self.features[0xc0] = 8 if self.failure == 'program' else 0
                return
        super().sfc_write(uc, offset, size, val, data)


class BootSelection(unittest.TestCase):
    def test_modified_factory_code_is_accepted_only_for_preservation(self):
        image = bytes(run.IMAGE_BYTES)
        self.enterContext(patch.object(run, 'KERNEL_SHA', sha256(image).hexdigest()))
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))
        for rev in run.factory.PROFILES:
            original = run.factory.read_stock(source_for(rev))
            b = BootBoard(original)
            b.set_kernel(image)
            b.boot[0x1840] ^= 1
            b.boot[9] = run.factory.crc7(b.boot[0x800:rev.end])
            b.boot[15] = run.factory.crc7(b.boot[:15])
            rom = run.Rom(b)
            with self.assertRaisesRegex(RuntimeError, 'Unknown mtd0'):
                run.read_mtd0(rom)
            self.assertEqual(rec.check_boot(rom), (sha256(b.boot).hexdigest(), run.MAIN, b.id))
            b.boot[-1] = 0
            with self.assertRaises(RuntimeError):
                rec.check_boot(rom)
            self.assertFalse(b.changes)

    def test_backup_record_requires_the_correct_custom_selector(self):
        image = bytes(run.IMAGE_BYTES)
        self.enterContext(patch.object(run, 'KERNEL_SHA', sha256(image).hexdigest()))
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))
        for version in run.factory.PROFILES:
            chip = 0x0b12 if version == run.factory.DEC else 0xe5b2
            with self.subTest(version=version.date):
                original = run.factory.read_stock(source_for(version))
                board = BootBoard(original)
                board.id = chip
                board.block[:] = run.record(run.BACKUP)
                rom = run.Rom(board)
                with self.assertRaisesRegex(RuntimeError, 'requires the verified Custom SPL'):
                    rec.check_boot(rom)
                board.boot[:] = run.factory.patch(original, run.factory.SELECTOR.read_bytes())
                board.set_kernel(image)
                self.assertEqual(rec.check_boot(rom), (version.custom, run.BACKUP, chip))
                self.assertEqual(board.block, run.record(run.BACKUP))
                self.assertFalse(board.changes)


class Recovery(unittest.TestCase):
    def setUp(self):
        self.b = RecoveryBoard()
        self.rom = run.Rom(self.b)
        self.rom.install_probe('write-recovery')
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))

    def test_ends_and_independent_read(self):
        self.b.id = 0xc222
        for i in (0, 199):
            rec.write_block(self.rom, i, ERASED, DATA, run.MAIN, self.b.id)
        self.assertEqual(self.b.changes, [(0xd8, FIRST), (0x10, FIRST), (0xd8, OTA-64), (0x10, OTA-64)])
        self.assertEqual(self.b.block, run.record(run.MAIN))
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.rom.install_probe('read-recovery')
        self.rom.step(run.READ_ROOT, 192, self.b.id)
        self.assertEqual(self.rom.read(rec.READBACK + 7 * rec.BLOCK, rec.BLOCK), DATA)
        with self.assertRaisesRegex(RuntimeError, 'invalid request'):
            self.rom.step(run.WRITE_ROOT, 199, self.b.id)
        self.assertEqual(len(self.b.changes), 4)

    def test_uncorrectable_statuses_stop_the_reader(self):
        self.rom.install_probe('read-recovery')
        for chip, (_, failed) in ECC.items():
            self.b.id = chip
            for code in failed:
                with self.subTest(chip=hex(chip), code=code):
                    self.b.status[FIRST] = code << 4
                    reason = f'ECC not clean at page 0 C0={code << 4:#04x}.*erase_attempted=0'
                    with self.assertRaisesRegex(RuntimeError, reason):
                        self.rom.step(run.READ_ROOT, 0, chip)
        self.assertNotIn(0x1f, self.b.commands)

    def test_corrected_codes_and_odd_plane_programs(self):
        # Exercise every distinct decoder and all two-plane chips. One
        # programmed page per chip, with all correctable codes in its block.
        b = self.b
        for chip in sorted(TWO_PLANE | {0x0b12, 0x9ca1, 0xc8b2, 0xe5b2}):
            with self.subTest(chip=hex(chip)):
                b.id = chip
                b.pages.clear()
                b.changes.clear()
                page = FIRST + 64
                width, failed = ECC[chip]
                b.status = {page + n: n << 4 for n in range(1, 1 << width) if n not in failed}
                rec.write_block(self.rom, 1, ERASED, DATA, run.MAIN, chip)
                self.assertEqual(b.changes, [(0xd8, page), (0x10, page)])
                self.assertEqual(b.features[0xa0], 0x38)
                # The writer must report both independent physical reads.
                reply = run.MESSAGE.unpack(self.rom.read(run.BASE, run.MESSAGE.size))
                result = run.Result(*reply[5:])
                self.assertEqual((result.pb, result.pe), (1, 2 * len(b.status)))

    def test_discovered_chip_is_required_even_if_replacement_is_supported(self):
        b = self.b
        b.id = 0x0b12
        before = self.rom.step(run.INSPECT)
        b.id = 0xc8b2
        with self.assertRaisesRegex(RuntimeError, 'invalid request.*erase_attempted=0'):
            rec.write_block(self.rom, 1, ERASED, DATA, before.flag, before.chip)
        for chip in (0, 0x1234):
            count = len(b.commands)
            with self.assertRaisesRegex(RuntimeError, '(?i)unsupported'):
                self.rom.step(run.WRITE_ROOT, 1, chip)
            self.assertEqual(len(b.commands), count)
            # Reuse the valid approval and payload, bypassing host-side ID checks.
            result = raw_step(self.rom, run.WRITE_ROOT, 1, chip)
            self.assertEqual((run.ERRORS[result.error], result.erased), ('invalid request', 0))
        self.rom.install_probe('read-recovery')
        with self.assertRaisesRegex(RuntimeError, 'invalid request.*erase_attempted=0'):
            self.rom.step(run.READ_ROOT, 0, before.chip)
        self.assertNotIn(0x1f, b.commands)
        self.assertFalse(b.changes)

    def test_backup_record_is_preserved_and_changes_rejected(self):
        self.b.block[:] = run.record(run.BACKUP)
        with self.assertRaisesRegex(RuntimeError, 'flag or chip changed.*erase_attempted=0'):
            rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN, self.b.id)
        self.assertNotIn(0x1f, self.b.commands)
        rec.write_block(self.rom, 0, ERASED, DATA, run.BACKUP, self.b.id)
        self.assertEqual(self.b.block, run.record(run.BACKUP))
        self.assertEqual(self.b.changes, [(0xd8, FIRST), (0x10, FIRST)])

    def test_target_bounds_and_approval(self):
        with self.assertRaisesRegex(RuntimeError, 'changed since backup'):
            rec.write_block(self.rom, 0, DATA, ERASED, run.MAIN, self.b.id)
        for index in (1, 200, 0xffffffff):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(run.WRITE_ROOT, index, self.b.id)
        with patch.object(self.rom, '_transfer', side_effect=lambda a, d: run.Rom._transfer(
                self.rom, a, ERASED if a == rec.INCOMING else d)):
            with self.assertRaisesRegex(RuntimeError, 'transfer SHA-256 mismatch'):
                rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN, self.b.id)
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_no_erase_on_bad_layout_chip_marker_ecc_or_pending_update(self):
        before = self.rom.step(run.INSPECT)
        for name, value in [('id', 0x1234), ('table', bytes(392)), ('bad_page', FIRST),
                            ('bad_page', FIRST+1), ('bad_ecc', FIRST+63), ('block', run.record(run.RECOVERY))]:
            with self.subTest(field=name), patch.object(self.b, name, value):
                with self.assertRaisesRegex(RuntimeError, 'erase_attempted=0'):
                    rec.write_block(self.rom, 0, ERASED, DATA, before.flag, before.chip)
        self.assertNotIn(0x1f, self.b.commands)
        self.assertFalse(self.b.changes)

    def test_corrected_source_and_both_new_reads_must_match(self):
        self.b.status[FIRST + 1] = 0x10
        self.rom.install_probe('read-recovery')
        result = self.rom.step(run.READ_ROOT, 0, self.b.id)
        self.assertEqual((result.pb, result.pe), (1, 1))
        self.rom.install_probe('write-recovery')
        with self.assertRaisesRegex(RuntimeError, 'changed since backup.*erase_attempted=0'):
            rec.write_block(self.rom, 0, DATA, ERASED, run.MAIN, self.b.id)
        rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN, self.b.id)
        self.b.after_reads = 0
        self.b.changes.clear()
        self.b.failure = 'unstable'
        with self.assertRaisesRegex(RuntimeError, 'readback mismatch.*erase_attempted=1'):
            rec.write_block(self.rom, 0, DATA, ERASED, run.MAIN, self.b.id)
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.b.failure = 'hard-ecc'
        self.b.pages.clear()
        self.b.changes.clear()
        with self.assertRaisesRegex(RuntimeError, 'ECC not clean at page 0 C0=0x20.*erase_attempted=1'):
            rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN, self.b.id)
        self.assertEqual(self.b.features[0xa0], 0x38)

    def test_relock_on_failure_without_retry(self):
        for failure in ('erase', 'program', 'readback'):
            self.b.failure = failure
            self.b.changes.clear()
            self.b.pages.clear()
            with self.assertRaisesRegex(RuntimeError, failure + '.*erase_attempted=1'):
                rec.write_block(self.rom, 0, ERASED, DATA, run.MAIN, self.b.id)
            self.assertEqual(self.b.changes.count((0xd8, FIRST)), 1)
            self.assertEqual(self.b.features[0xa0], 0x38)


if __name__ == '__main__':
    unittest.main(verbosity=2)
