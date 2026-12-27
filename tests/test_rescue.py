# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the linked rescue probes via ROM mailbox, MIPS CPU and physical SFC commands."""
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import replace
from hashlib import sha256
import io
import itertools
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

from test_spl import Board, ECC, ERASED, MTD1, MTD3, OTA, raw_step, run

sys.path.insert(0, str(run.ROOT / 'rescue'))
import rescue as r

PAGE = ERASED[:r.PAGE]
MAIN = b'\x27\x05\x19\x56' + ERASED[4:]
KERNEL = bytes(range(256)) * 8
ROOTFS = b'hsqs' + bytes(r.PAGE - 4)
ROOT = MTD3 + r.KERNEL_BLOCKS * 64
EMPTY = sha256(ERASED).digest()


class RescueBoard(Board):
    def __init__(self):
        super().__init__()
        self.uc.mem_map(0x00400000, 2 << 20)
        self.uc.mem_map(0x00600000, r.BLOCK)
        self.pages = {MTD1: MAIN[:r.PAGE]}
        self.markers = {}
        self.status = {}
        self.reads = []
        self.watchdog = []
        self.uc.mmio_map(0x10002000, 0x1000, self.tcu_read, None, self.tcu_write, None)

    def tcu_write(self, uc, offset, size, val, data):
        assert size == 4 and offset in (0x3c, 0, 4, 8, 12)
        assert not int.from_bytes(uc.mem_read(0x10000020, 4), 'little') & (1 << 18)
        self.watchdog.append((offset, val))

    def tcu_read(self, uc, offset, size, data):
        assert offset == 4 and size == 4
        return 0 if self.failure == 'watchdog' else dict(self.watchdog)[4]

    def sfc_write(self, uc, offset, size, val, data):
        if offset == 0x64 and val == 1:
            regs = self.regs
            cmd = regs[0x804 + (regs[0x7c] & 63) * 16] & 255
            page = regs[0x84]
            if cmd == 0x13:
                assert 0 <= page < OTA + 64
                self.page = page
                self.reads.append(page)
                code = self.status.get(page, 0)
                self.features[0xc0] = code if isinstance(code, int) else next(code)
                if self.failure == 'first-ecc' and page == ROOT + 3 and self.changes.count((0xd8, ROOT)) == 1:
                    self.features[0xc0] = 0x20
                return
            if cmd == 0x0b:
                p = self.page
                col = self.cache_column()
                if col == r.PAGE:
                    assert p % 64 < 2
                    self.fifo = iter([next(self.markers[p]) if p in self.markers else 255])
                else:
                    assert col == 0
                    if p >= OTA:
                        i = (p - OTA) * r.PAGE
                        value = memoryview(self.block)[i:i + r.PAGE]
                    else:
                        value = self.pages.get(p, PAGE)
                    if self.failure == 'unstable' and p == MTD3 and self.reads.count(p) >= 4:
                        value = bytes(r.PAGE)
                    if self.failure == 'final-drift' and p == ROOT + 64 and self.changes:
                        value = bytes(r.PAGE)
                    self.fifo = iter(memoryview(value).cast('I'))
                return
            if cmd in (0x10, 0xd8):
                assert self.enabled and (page < 64 or MTD1 <= page < OTA)
                if cmd == 0x10:
                    self.check_program(page)
                self.enabled = False
                self.changes.append((cmd, page))
                if cmd == 0xd8:
                    assert page % 64 == 0
                    for p in range(page, page + 64):
                        self.pages.pop(p, None)
                    self.features[0xc0] = 4 if self.failure == 'erase' else 0
                else:
                    assert page not in self.pages and len(self.load) == r.PAGE
                    self.pages[page] = self.load if self.failure != 'readback' else bytes(r.PAGE)
                    self.features[0xc0] = 8 if self.failure == 'program' else 0
                return
        super().sfc_write(uc, offset, size, val, data)


class RescueTests(unittest.TestCase):
    def setUp(self):
        self.b = RescueBoard()
        self.rom = run.Rom(self.b)
        boot = KERNEL.ljust(0x3e50, b'\xff') + struct.pack('<HBBH6x', r.PAGE, 0xc8, 0, 0x92)
        boot += struct.pack('<HBBH6x', r.PAGE, 0xc2, 0, 0x22)
        self.kit = r.Kit(b'', run.built_image('rescue-read'), run.built_image('rescue-write'),
                         boot.ljust(r.BOOT_BLOCKS * r.BLOCK, b'\xff'), KERNEL, ROOTFS,
                         MAIN, ROOTFS, run.built_image('rescue-main'))
        self.session = r.Rescue(self.rom, self.kit)
        self.session.boot_hash = EMPTY
        self.session.kernel_prefix = sha256(MAIN).digest()
        self.session.identity_slot = run.MAIN
        self.session.chip = self.b.id
        self.session.flag = run.MAIN
        self.rom.load(run.ENTRY, self.kit.writer)
        self.enterContext(patch.object(run.time, 'sleep', lambda delay: None))
        self.output = self.enterContext(redirect_stdout(io.StringIO()))
        self.errors = self.enterContext(redirect_stderr(io.StringIO()))

    def test_writer_boundaries_and_pending_recovery_preserved(self):
        self.b.block[:] = run.record(run.RECOVERY)
        self.session.flag = run.RECOVERY
        for index in (0, 63, 64, 263):
            page = MTD3 + index * 64
            self.b.pages[page] = bytes(r.PAGE)
            self.session.write(index, self.kit.target(index), sha256(bytes(r.PAGE) + ERASED[r.PAGE:]).digest())
        self.assertEqual(self.b.changes, [(0xd8, MTD3), (0x10, MTD3), (0xd8, ROOT - 64),
                                          (0xd8, ROOT), (0x10, ROOT), (0xd8, OTA - 64)])
        self.assertEqual(self.b.block, run.record(run.RECOVERY))
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.rom.load(run.ENTRY, self.kit.reader)
        self.assertEqual(next(self.session.read(range(8))), self.kit.target(0))
        self.assertEqual(list(self.session.read(range(256, 264)))[-1], ERASED)
        for command in (run.WRITE_RESCUE, run.SET, run.WRITE_CUSTOM_SPL, run.WRITE_ROOT):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(command, 263, self.session.chip)
        self.assertEqual(len(self.b.changes), 6)

    def test_reject_out_of_bounds_or_stale_approval(self):
        for i in (0, r.BOOT + 1, r.MAIN, 0xffffffff):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(run.WRITE_RESCUE, i, self.session.chip)
        self.rom.load(run.ENTRY, self.kit.reader)
        for i in (1, r.MAIN + r.MAIN_BLOCKS, 0xfffffff8, 255 << 16, (1 << 16) | r.BOOT):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(run.READ_RESCUE, i, self.session.chip)
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_disjoint_writers_and_main_boundaries(self):
        # The approved boot write and both Recovery and MainOS writes use
        # the same command. Check valid approvals with the wrong writer.
        self.b.pages[MTD3] = MAIN[:r.PAGE]
        del self.b.pages[MTD1]
        self.session.identity_slot = run.RECOVERY
        with self.assertRaisesRegex(RuntimeError, 'invalid request'):
            self.session.write(r.MAIN, self.session.kit.target(r.MAIN), EMPTY)
        self.rom.load(run.ENTRY, self.kit.main_writer)
        for i in (0, r.BOOT - 1, r.BOOT):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.session.write(i, self.kit.target(i), EMPTY)
        for i in (r.MAIN - 1, r.MAIN + r.MAIN_BLOCKS, 0xffffffff):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.rom.step(run.WRITE_RESCUE, i, self.session.chip)
        self.assertFalse(self.b.changes)
        for offset in (0, 63, 64, 1087):
            self.b.pages[MTD1 + offset * 64] = bytes(r.PAGE)
            self.session.write(r.MAIN + offset, self.kit.target(r.MAIN + offset),
                               sha256(bytes(r.PAGE) + ERASED[r.PAGE:]).digest())
        self.assertEqual(self.b.changes, [(0xd8, MTD1), (0x10, MTD1), (0xd8, MTD1 + 63*64),
                                          (0xd8, MTD1 + 4096), (0x10, MTD1 + 4096), (0xd8, MTD3 - 64)])
        self.assertEqual(self.b.pages[MTD3], MAIN[:r.PAGE])
        self.assertEqual(self.b.block, run.record(run.MAIN))
        self.rom.load(run.ENTRY, self.kit.reader)
        self.assertEqual(next(self.session.read([r.MAIN + 64])), self.kit.target(r.MAIN + 64))
        self.assertEqual(list(self.session.read([r.MAIN + 1087])), [ERASED])

    def test_torn_boot_with_damaged_main_can_use_intact_stock_recovery(self):
        self.b.pages = {MTD3: MAIN[:r.PAGE]}
        self.session.kit = replace(self.kit, kernel=MAIN)
        self.rom.load(run.ENTRY, self.kit.reader)
        self.assertEqual(self.session.identify(), 'interrupted')
        self.assertEqual(self.session.identity_slot, run.RECOVERY)
        self.rom.load(run.ENTRY, self.kit.writer)
        with self.assertRaisesRegex(RuntimeError, 'identity mismatch'):
            self.session.write(0, self.session.kit.target(0), EMPTY)
        self.rom.load(run.ENTRY, self.kit.main_writer)
        del self.b.pages[MTD3]
        with self.assertRaisesRegex(RuntimeError, 'identity mismatch'):
            self.session.write(r.MAIN, self.session.kit.target(r.MAIN), EMPTY)
        self.assertFalse(self.b.changes)

    def test_torn_boot_discovers_two_plane_nand_and_pins_readback(self):
        self.b.id = 0xc222
        kit = replace(self.kit, kernel=ERASED + KERNEL)
        session = r.Rescue(self.rom, kit)
        self.rom.load(run.ENTRY, kit.reader)
        self.assertEqual(session.identify(), 'interrupted')
        self.assertEqual((session.chip, session.flag), (self.b.id, run.MAIN))
        self.rom.load(run.ENTRY, kit.writer)
        session.write(1, kit.target(1), EMPTY)
        self.assertEqual(self.b.changes, [(0xd8, MTD3 + 64), (0x10, MTD3 + 64)])
        self.rom.load(run.ENTRY, kit.reader)
        self.assertEqual(list(session.read(range(r.BATCH)))[1], kit.target(1))
        self.b.id = 0xc892
        with self.assertRaisesRegex(RuntimeError, 'erase_attempted=0'):
            session.read_boot()

    def test_unknown_nand_cannot_start_rescue(self):
        self.rom.load(run.ENTRY, self.kit.reader)
        session = r.Rescue(self.rom, self.kit)
        for chip in (0, 0xffff, 0x1234):
            self.b.id = chip
            with self.subTest(chip=chip), self.assertRaisesRegex(RuntimeError, 'unsupported'):
                session.identify()
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_changed_chip_and_missing_expected_id_cannot_arm_erase(self):
        session = r.Rescue(self.rom, self.kit)
        self.rom.load(run.ENTRY, self.kit.reader)
        session.identify()
        self.b.id = 0xc8b2  # Supported, but not the device that passed preflight.
        self.rom.load(run.ENTRY, self.kit.writer)
        with self.assertRaisesRegex(RuntimeError, 'erase_attempted=0'):
            session.write(0, self.kit.target(0), EMPTY)
        for chip in (0, 0xffff, 0x1234):
            with self.subTest(chip=chip), self.assertRaisesRegex(RuntimeError, 'unsupported'):
                self.rom.step(run.WRITE_RESCUE, 0, chip)

        # Bypass the host guard with a valid approval still in SRAM. Discovery
        # must not be a wildcard for writes or reads of other boot batches.
        for command, index in ((run.WRITE_RESCUE, 0), (run.READ_RESCUE, r.BOOT + r.BATCH)):
            if command == run.READ_RESCUE:
                self.rom.load(run.ENTRY, self.kit.reader)
            reply = raw_step(self.rom, command, index, 0)
            self.assertEqual(reply.erased, 0)
            self.assertNotEqual(reply.error, 0)
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_missing_factory_entry_stops_torn_restore_before_recovery_writes(self):
        self.b.id = 0xe5b2
        session = r.Rescue(self.rom, self.kit)
        with self.assertRaisesRegex(RuntimeError, 'factory SPL has no NAND entry for e5b2'):
            session.restore(mainos=True)
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)
        # Host rejected before creating any approvals. Bypass it with the
        # fixture's valid torn-boot evidence and check both SRAM writers.
        self.session.chip = self.b.id
        for writer, index in ((self.kit.writer, 0), (self.kit.main_writer, r.MAIN + 64)):
            self.rom.load(run.ENTRY, writer)
            with self.assertRaisesRegex(RuntimeError, 'unsupported.*erase_attempted=0'):
                self.session.write(index, self.kit.target(index), EMPTY)
        self.assertFalse(self.b.changes)

    def test_no_unlock_on_device_identity_or_block_faults(self):
        b = self.b
        for key, value, reason in [('id', 0x1234, 'unsupported'),
                                   ('block', run.record(run.BACKUP), 'flag or chip changed'),
                                   ('block', run.record(run.RECOVERY)[:-1] + b'X', 'unrecognized'),
                                   ('markers', {OTA+1: iter([255, 0])}, 'inconsistent'),
                                   ('markers', {MTD3+1: itertools.repeat(0)}, 'bad physical'),
                                   ('markers', {1: iter([0])}, 'bad physical'),
                                   ('status', {OTA+3: 0x20}, 'Uncorrectable NAND ECC'),
                                   ('status', {MTD3+63: 0x20}, 'Uncorrectable NAND ECC'),
                                   ('status', {MTD1: 0x20}, 'Uncorrectable NAND ECC'),
                                   ('status', {0: 0x10}, 'mtd0 ECC'),
                                   ('pages', {MTD1: PAGE}, 'kernel identity'),
                                   ('pages', {0: KERNEL}, 'boot changed')]:
            with self.subTest(field=key, reason=reason), patch.object(b, key, value):
                with self.assertRaisesRegex(RuntimeError, reason + '.*erase_attempted=0'):
                    self.session.write(0, self.session.kit.target(0), EMPTY)
        with patch.dict(b.features, {0xa0: 0}):
            with self.assertRaisesRegex(RuntimeError, 'protection already off'):
                self.session.write(0, self.session.kit.target(0), EMPTY)
        with self.assertRaisesRegex(RuntimeError, 'changed since backup'):
            self.session.write(0, self.kit.target(0), bytes(32))
        with self.assertRaisesRegex(RuntimeError, 'not eligible'):
            self.session.write(r.BOOT, self.session.kit.target(r.BOOT), EMPTY)  # Host cannot substitute a boot payload.
        self.assertFalse(b.changes)
        self.assertNotIn(0x1f, b.commands)

    def test_bounded_same_block_attempts_and_relock_on_failure(self):
        for failure in ('erase', 'program', 'readback'):
            with self.subTest(failure=failure):
                self.b.failure = failure
                self.b.pages.pop(MTD3, None)
                self.b.changes.clear()
                with self.assertRaisesRegex(RuntimeError, failure + '.*erase_attempted=1'):
                    self.session.write(0, self.session.kit.target(0), EMPTY)
                self.assertEqual([p for cmd, p in self.b.changes if cmd == 0xd8], [MTD3] * 3)
                self.assertEqual(self.b.features[0xa0], 0x38)

    def test_retry_just_programmed_block_not_an_unreadable_source(self):
        self.b.status[ROOT + 3] = 0x20
        with self.assertRaisesRegex(RuntimeError, 'Uncorrectable NAND ECC.*erase_attempted=0'):
            self.session.write(64, self.kit.target(64), EMPTY)
        self.assertFalse(self.b.changes)
        self.b.status.clear()
        self.b.failure = 'first-ecc'
        self.session.write(64, self.kit.target(64), EMPTY)
        self.assertEqual(self.b.changes, [(0xd8, ROOT), (0x10, ROOT)] * 2)
        self.assertEqual(self.b.pages[ROOT], ROOTFS)
        self.assertEqual(self.b.features[0xa0], 0x38)

    def test_new_marker_after_erase_stops_before_program_or_retry(self):
        self.b.markers[ROOT] = iter([255, 255, 0, 0])
        with self.assertRaisesRegex(RuntimeError, 'bad physical.*erase_attempted=1'):
            self.session.write(64, self.kit.target(64), EMPTY)
        self.assertEqual(self.b.changes, [(0xd8, ROOT)])
        self.assertEqual(self.b.features[0xa0], 0x38)

    def test_correctable_ecc_on_either_marker_sample_across_profiles(self):
        self.rom.load(run.ENTRY, self.kit.reader)
        page = ROOT + 64 + 1
        self.b.pages[page] = ROOTFS
        for chip in sorted(run.CHIPS - {0xe5b2}):
            self.b.id = self.session.chip = chip
            width, failed = ECC[chip]
            valid = max(code for code in range(1 << width) if code not in failed) << 4
            with self.subTest(chip=hex(chip)):
                self.b.status[page] = iter([0, valid, valid, 0])
                self.b.reads.clear()
                block, = self.session.read([65])
                self.assertEqual(block[r.PAGE:2*r.PAGE], ROOTFS)
                self.assertEqual(self.b.reads.count(page), 4)
                self.b.status[page] = iter([valid, failed[0] << 4])
                with self.assertRaisesRegex(RuntimeError, f'Uncorrectable NAND ECC at page {page} .*erase_attempted=0'):
                    next(self.session.read([65]))
        self.assertFalse(self.b.changes)

    def test_verified_corrections_in_selector_anchor_and_written_data(self):
        self.b.status = {OTA + 3: 0x10, MTD1 + 1: 0x10, ROOT + 1: itertools.cycle([0, 0x10])}
        self.session.write(64, self.kit.target(64), EMPTY)
        self.assertEqual(self.b.changes, [(0xd8, ROOT), (0x10, ROOT)])
        self.assertEqual(self.b.reads.count(ROOT + 1), 6)
        self.assertEqual(self.b.block, run.record(run.MAIN))

    def test_map_rejects_unstable_or_changed_markers_before_unlock(self):
        self.rom.load(run.ENTRY, self.kit.reader)
        for start in (8, r.BOOT, r.MAIN+8):
            with self.assertRaisesRegex(RuntimeError, 'invalid request'):
                self.session.scan(start)
        self.b.markers[ROOT] = iter([0, 1])
        with self.assertRaisesRegex(RuntimeError, 'inconsistent'):
            self.session.scan(0)
        self.b.markers[ROOT] = iter([0, 0, 255, 255])
        self.assertEqual(self.session.scan(0)[8], 1)
        with self.assertRaisesRegex(RuntimeError, 'map changed'):
            self.session.scan(0)
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_bad_blocks_exhaust_one_partition_without_borrowing_space(self):
        self.b.markers = {ROOT+i*64: itertools.repeat(0) for i in range(r.ROOT_BLOCKS)}
        with self.assertRaisesRegex(RuntimeError, 'Not enough good NAND blocks for Recovery filesystem'):
            self.session.restore()
        self.assertFalse(self.b.changes)
        self.assertNotIn(0x1f, self.b.commands)

    def test_unstable_corrected_read_is_not_authorization(self):
        self.b.failure = 'unstable'
        self.b.status[MTD3] = 0x10
        self.rom.load(run.ENTRY, self.kit.reader)
        with self.assertRaisesRegex(RuntimeError, 'Unstable ECC'):
            next(self.session.read(range(8)))
        self.assertFalse(self.b.changes)

    def test_unknown_data_or_untrusted_anchor_is_not_interruption(self):
        with self.assertRaisesRegex(RuntimeError, 'Unknown boot'):
            r.classify(bytes(r.BLOCK), self.kit.boot)
        self.rom.load(run.ENTRY, self.kit.reader)
        self.b.pages[MTD1 + 1] = bytes(r.PAGE)
        with self.assertRaisesRegex(RuntimeError, 'MainOS identity'):
            self.session.identify()
        self.b.pages[MTD1-1] = bytes(r.PAGE)
        with self.assertRaisesRegex(RuntimeError, 'boot tail'):
            self.session.identify()
        self.assertFalse(self.b.changes)

    def test_streams_tail_before_earlier_batch_fault_without_reboot(self):
        # The first eight blocks cannot be read. The ninth is in the next
        # physical batch and must already be restored, not just queued.
        self.session.kit = replace(self.kit, rootfs=ERASED * 8 + ROOTFS)
        self.b.status[ROOT + 3] = 0x20
        with self.assertRaisesRegex(RuntimeError, 'Uncorrectable NAND ECC'):
            self.session.restore(mainos=True)
        self.assertEqual(self.b.changes, [(0xd8, ROOT+512), (0x10, ROOT+512)])
        self.assertEqual(self.b.pages[ROOT+512], ROOTFS)
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.assertFalse(self.b.watchdog)
        self.assertIn('do not retry', self.errors.getvalue().lower())
        with self.assertRaisesRegex(RuntimeError, 'already used'):
            self.session.restore()

    def test_reboot_rejects_wrong_selector_chip_or_writer(self):
        for probe, flag, chip in [(self.kit.reader, run.BACKUP, self.b.id),
                                  (self.kit.reader, run.MAIN, 0),
                                  (self.kit.reader, run.MAIN, 0xc222),
                                  (self.kit.writer, run.MAIN, self.b.id),
                                  (self.kit.main_writer, run.MAIN, self.b.id)]:
            self.rom.load(run.ENTRY, probe)
            result = raw_step(self.rom, run.REBOOT_RESCUE, flag, chip)
            self.assertNotEqual(result.error, 0)
        self.assertFalse(self.b.watchdog)
        self.assertNotIn(0x1f, self.b.commands)

    def test_stock_noop_arms_watchdog_only_after_verification(self):
        self.b.pages = {p: self.kit.boot[p*r.PAGE:(p+1)*r.PAGE] for p in range(8)}
        self.b.pages.update({MTD3: KERNEL, ROOT: ROOTFS})
        self.b.block[:] = run.record(run.BACKUP)
        self.b.uc.mem_write(0x10000020, struct.pack('<I', 1 << 18))
        r.Rescue(self.rom, self.kit).restore()
        self.assertEqual(self.b.watchdog, [(0x3c, 1 << 16), (4, 0), (8, 0), (0, 1024), (12, 0x1a), (4, 1)])
        self.assertEqual(self.b.block, run.record(run.BACKUP))
        self.assertIn('No NAND writes', self.output.getvalue())
        self.assertNotIn(0x1f, self.b.commands)
        self.b.failure = 'watchdog'
        with self.assertRaisesRegex(RuntimeError, 'Images verified.*watchdog did not start'):
            r.Rescue(self.rom, self.kit).restore()
        self.assertFalse(self.b.changes)

    def test_independent_pair_failure_stops_before_boot(self):
        self.session.kit = replace(self.kit, rootfs=ROOTFS.ljust(r.BLOCK, b'\xff') + PAGE)
        self.b.failure = 'final-drift'
        with self.assertRaisesRegex(RuntimeError, 'Independent full Recovery'):
            self.session.restore()
        self.assertEqual(self.b.changes, [(0xd8, ROOT), (0x10, ROOT), (0xd8, MTD3), (0x10, MTD3)])
        self.assertIn('do not retry', self.errors.getvalue().lower())
        self.assertFalse(self.b.watchdog)

    @unittest.skipUnless(os.environ.get('SPL_STOCK'), 'set SPL_STOCK to exercise a complete restore')
    def test_single_session_restore_both_scopes_with_buttons_released(self):
        stock = run.factory.read_stock(Path(os.environ['SPL_STOCK']))
        root_main = MTD1 + 4096
        self.session.kit = replace(self.kit, boot=stock, kernel=MAIN,
                                   rootfs=ROOTFS.ljust(r.BLOCK, b'\xff') + KERNEL)
        self.b.id = 0xc222  # the mapping must change the plane as well as the row
        self.session = r.Rescue(self.rom, self.session.kit)
        bad = (MTD3, ROOT, ROOT + 128, MTD1, root_main, OTA - 64)
        self.b.markers = {p: itertools.repeat(0xfe) for p in bad}
        self.b.status = {p: 0x20 for p in bad}
        self.b.status[ROOT + 4*64 + 5] = 0x20  # unused, unmarked tail
        self.b.pages = {MTD3+64: MAIN[:r.PAGE]}
        self.session.restore()
        self.assertNotIn(root_main + 65, self.b.reads)
        self.assertEqual([p for cmd, p in self.b.changes if cmd == 0xd8], [ROOT+192, ROOT+64, 0])
        self.assertEqual(self.b.pages[ROOT+192], KERNEL)
        self.assertEqual(self.b.pages[ROOT+64], ROOTFS)
        self.assertEqual(self.session.read_boot(), stock[:r.BLOCK])
        self.assertEqual(self.b.watchdog.count((4, 1)), 1)
        self.b.pages = {MTD3+64: MAIN[:r.PAGE]}
        self.b.changes.clear()
        self.session = r.Rescue(self.rom, self.session.kit)
        self.session.restore(mainos=True)
        self.assertEqual(self.b.watchdog.count((4, 1)), 2)
        self.assertEqual([p for cmd, p in self.b.changes if cmd == 0xd8],
                         [ROOT+192, ROOT+64, root_main+64, MTD1+64, 0])
        self.assertEqual(self.b.pages[MTD1+64], MAIN[:r.PAGE])
        self.assertEqual(self.b.pages[root_main+64], ROOTFS)
        self.assertEqual(self.session.read_boot(), stock[:r.BLOCK])
        self.assertFalse(set(self.b.reads).intersection(p+1 for p in bad))
        self.assertNotIn(ROOT + 4*64 + 5, self.b.reads)
        self.b.changes.clear()
        r.Rescue(self.rom, self.session.kit).restore(mainos=True)
        self.assertFalse(self.b.changes)
        self.assertEqual(self.b.watchdog.count((4, 1)), 3)

    @unittest.skipUnless(os.environ.get('SPL_STOCK'), 'set SPL_STOCK to test all factory NAND IDs')
    def test_actual_factory_table_and_all_probe_ids(self):
        stock = run.factory.read_stock(Path(os.environ['SPL_STOCK']))
        self.assertEqual(run.CHIPS - run.factory.boot_chips(stock), {0xe5b2})
        for chip in sorted(run.CHIPS - {0xe5b2}):
            with self.subTest(chip=f'{chip:04x}'):
                run.require_boot_support(stock, chip)
                self.session.chip = self.b.id = chip
                self.b.pages.pop(MTD3, None)
                self.session.write(0, self.session.kit.target(0), EMPTY)
                self.assertEqual(self.b.pages[MTD3], KERNEL)
        with self.assertRaisesRegex(RuntimeError, 'refusing'):
            run.require_boot_support(stock, 0xe5b2)

    @unittest.skipUnless(os.environ.get('SPL_CAPTURE'), 'set SPL_CAPTURE for physical stock block zero')
    def test_stock_restore_requires_clean_tail_and_independent_read(self):
        capture = Path(os.environ['SPL_CAPTURE'])
        source, = capture.glob('boot_*.bin')
        stock = run.factory.read_stock(source)
        self.session.kit = replace(self.kit, boot=stock)
        for page in (0, 1, 5, 6, 9):
            end = page * r.PAGE
            self.assertEqual(r.classify(stock[:end] + ERASED[end:], stock), 'interrupted')
        with patch.object(self.b, 'id', 0xe5b2), patch.object(self.session, 'chip', 0xe5b2):
            with self.assertRaisesRegex(RuntimeError, 'erase_attempted=0'):
                self.session.write(r.BOOT, self.session.kit.target(r.BOOT), EMPTY)
        self.b.pages[MTD1-1] = bytes(r.PAGE)
        with self.assertRaisesRegex(RuntimeError, 'boot changed.*erase_attempted=0'):
            self.session.write(r.BOOT, self.session.kit.target(r.BOOT), EMPTY)
        del self.b.pages[MTD1-1]
        self.assertFalse(self.b.changes)
        self.session.write(r.BOOT, self.session.kit.target(r.BOOT), EMPTY)
        self.assertEqual(self.b.changes, [(0xd8, 0)] + [(0x10, i) for i in (*range(9), 11)])
        self.rom.load(run.ENTRY, self.kit.reader)
        self.assertEqual(self.session.read_boot(), stock[:r.BLOCK])
        self.assertEqual(self.b.features[0xa0], 0x38)
        self.assertEqual(self.b.block, run.record(run.MAIN))


class PackageTests(unittest.TestCase):
    def test_manifest_validation_before_loading_modules(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            rows = []
            for name in sorted(r.REQUIRED):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'raise AssertionError()')
                rows.append(f'{sha256(path.read_bytes()).hexdigest()}  {name}\n')
            manifest = root / 'SHA256SUMS'
            for entries in [rows[:-1], rows + rows[:1], rows + [f'{EMPTY.hex()}  ../outside']]:
                manifest.write_text(''.join(entries))
                with self.assertRaisesRegex(ValueError, 'package file|SHA256SUMS'):
                    r.verify(root)
            manifest.write_text(''.join(rows))
            for name in ('spl/nand_profiles.h', r.WRITER, r.MAIN_WRITER, 'stock-main.squashfs'):
                path = root / name
                original = path.read_bytes()
                path.write_bytes(b'corrupt')
                with self.assertRaisesRegex(ValueError, 'SHA-256 mismatch'):
                    r.verify(root)
                path.write_bytes(original)

    def test_wrong_cpu_and_multiple_devices_rejected_before_ddr(self):
        with patch.object(run.usb.core, 'find', return_value=[object(), object()]):
            with self.assertRaisesRegex(RuntimeError, 'exactly one'):
                r.connect(None, True)
        class Other:
            def ctrl_transfer(self, *args):
                return b'X1000'
        with patch.object(run.usb.core, 'find', return_value=[Other()]), \
             patch.object(run.usb.util, 'claim_interface'), patch.object(run.usb.util, 'dispose_resources'):
            with self.assertRaisesRegex(RuntimeError, 'CPU identity'):
                r.connect(None, True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
