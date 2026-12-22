"""Run the linked RAM SPL, including the SFC driver, on a MIPS32 CPU model."""
from contextlib import redirect_stdout
import errno
import hashlib
import io
import itertools
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

from unicorn import Uc, UC_ARCH_MIPS, UC_MODE_MIPS32, UC_MODE_LITTLE_ENDIAN, UC_HOOK_CODE
from unicorn.mips_const import (UC_MIPS_REG_A0, UC_MIPS_REG_A1, UC_MIPS_REG_A2, UC_MIPS_REG_A3,
                               UC_MIPS_REG_PC, UC_MIPS_REG_RA, UC_MIPS_REG_SP)

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'spl'))
import run

OTA = 0xab00000 // 2048
MTD1, MTD3 = 0x00200000 // 2048, 0x08a00000 // 2048
KERNEL_PAGES = (8 << 20) // 2048
LINUX = 0x80f00000
ERASED = b'\xff' * run.BLOCK
TABLE = b'nand\x08\0\0\0' + b''.join(
    struct.pack('<32sIIII', name, size << 20, start << 20, 0, int(start == 173))
    for name, size, start in [(b'uboot', 2, 0), (b'kernel', 8, 2), (b'rootfs', 128, 10),
                              (b'kernel2', 8, 138), (b'rootfs2', 25, 146), (b'ota', 1, 171),
                              (b'mac', 1, 172), (b'userdata', 83, 173)])

# Independent of the probe and host tables: C0 field width (starting at bit
# 4) and status values rejected by the stock driver. Only the GD5F2GQ4UC
# reads a third column byte; dual-plane parts select with block bit 0.
ECC = dict.fromkeys((0x0bf2, 0xa1e2, 0xa1e5, 0xba72, 0xc222, 0xc226, 0xc2a6, 0xc832,
                     0xc852, 0xc892, 0xc8d2, 0xc952, 0xcd72, 0xe522, 0xe572), (2, (2, 3))) | {
    0x0b12: (4, (15,)),
    0x2c24: (3, (2,)),
    0x9ca1: (2, (3,)),
    0xc8b2: (3, (7,)),
    0xe5b2: (3, (2, 4, 6, 7)),
    0xe5f2: (3, (2, 4, 6, 7)),
}
TWO_PLANE = {0x2c24, 0xba72, 0xc222, 0xe522, 0xe572, 0xe5f2}


def raw_step(rom, command, expected, chip):
    """Send an otherwise host-forbidden mailbox request to the linked probe."""
    args = (1, command, expected, chip)
    rom.load(run.BASE, run.MESSAGE.pack(run.REQUEST, *args, *([0] * 8), b''))
    rom.control(4, run.ENTRY)
    reply = run.MESSAGE.unpack(rom.read(run.BASE, run.MESSAGE.size))
    assert reply[:5] == (run.DONE, *args)
    return run.Result(*reply[5:])


class Board:
    def __init__(self):
        self.uc = u = Uc(UC_ARCH_MIPS, UC_MODE_MIPS32 | UC_MODE_LITTLE_ENDIAN)
        u.mem_map(0x12401000, 0x4000)   # TCSM
        u.mem_map(0x00a00000, run.BLOCK)
        u.mem_map(0x10000000, 0x1000)   # CPM
        u.mmio_map(0x10010000, 0x1000, self.gpio_read, None, self.gpio_write, None)
        u.mmio_map(0x13440000, 0x2000, self.sfc_read, None, self.sfc_write, None)
        self.keys = itertools.repeat(0)
        self.block = bytearray(run.record(run.MAIN))
        self.table, self.id = TABLE, 0xc892
        self.addrless_id = False
        self.regs, self.features = {}, {0xa0: 0x38, 0xb0: 0x10, 0xc0: 0}
        self.marker, self.ecc, self.failure = 0xff, 0, ''
        self.commands, self.changes = [], []
        self.enabled = False
        self.kernel = None
        self.kernel_start = MTD3
        self.bad, self.bad_ecc = set(), None
        self.jumped = False

    def set_kernel(self, data, bad=(), start=MTD3):
        self.kernel_start = start
        self.uc.mem_map(0, 0x80000)
        self.uc.mem_map(0x00eff000, 0x500000)
        self.uc.hook_add(UC_HOOK_CODE, lambda uc, *args: uc.emu_stop(), begin=LINUX, end=LINUX)
        self.bad = set(bad)
        self.kernel = bytearray(b'\xff') * (8 << 20)
        src = memoryview(data)
        for block in range(64):
            if block not in self.bad and src:
                start = block * run.BLOCK
                n = min(len(src), run.BLOCK)
                self.kernel[start:start+n] = src[:n]
                src = src[n:]

    def gpio_read(self, uc, offset, size, data):
        assert offset in (0x100, 0x400)
        return 0xffffffff ^ next(self.keys) if offset == 0x100 else 0xffffffff

    def gpio_write(self, uc, offset, size, val, data):
        # Never drive a button as output or alter the power key.
        if offset < 0x400:
            assert val == 0xe000 and offset in (0x134, 0x124, 0x118, 0x198, 0x184)
        else:
            assert val == 0x3f0000 and offset in (0x418, 0x428, 0x438, 0x448)

    def sfc_read(self, uc, offset, size, data):
        if offset == 0x68:
            return 0x1c  # END | TREQ | RREQ
        if offset == 0x1000:
            return next(self.fifo)
        return self.regs.get(offset, 0)

    def column(self, width):
        # Decode the argument selected by the command descriptor, not just
        # ARG0: the CPU can populate ARG0 while the SFC transmits ARG2.
        cdt = 0x800 + (self.regs[0x7c] & 63) * 16
        assert self.regs[cdt + 4] >> 26 == width
        return self.regs[0x80 + (self.regs[cdt] & 15) * 4]

    def plane(self, page):
        return 4096 if self.id in TWO_PLANE and page & 64 else 0

    def cache_column(self):
        col = self.column(3 if self.id == 0xc8b2 else 2)
        assert col & 4096 == self.plane(self.page)
        return col & ~4096

    def check_program(self, page):
        # PROGRAM LOAD selects the column before EXECUTE supplies the row.
        assert self.load_column == self.plane(page) and len(self.load) == 2048

    def sfc_write(self, uc, offset, size, val, data):
        reg = self.regs
        reg[offset] = val
        if offset == 0x1000 and self.commands:
            if self.commands[-1] == 0x1f:
                self.features[reg[0x88]] = val
            elif self.commands[-1] == 0x02:
                self.load += struct.pack('<I', val)
        if offset != 0x64 or val != 1:
            return
        xfer = reg[0x804 + (reg[0x7c] & 63) * 16]
        cmd = xfer & 0xff
        self.commands.append(cmd)
        page = reg[0x84]
        start = self.kernel_start
        if cmd == 0xff:
            self.features[0xc0] = 0
        elif cmd == 0x9f:
            width = xfer >> 26
            assert width in (0, 1)
            chip = 0xffff if width and self.addrless_id else self.id
            self.fifo = iter([int.from_bytes(chip.to_bytes(2, 'big'), 'little')])
        elif cmd == 0x0f:
            self.fifo = iter([self.features[reg[0x88]]])
        elif cmd == 0x13:
            assert (page in (0, 11) or OTA <= page < OTA + 64 or
                    (self.kernel is not None and start <= page < start + KERNEL_PAGES))
            self.page = page
            self.features[0xc0] = self.ecc if page == OTA else 0
            if page == self.bad_ecc:
                self.features[0xc0] = ECC[self.id][1][0] << 4
        elif cmd == 0x0b:
            col = self.cache_column()
            if start <= self.page < start + KERNEL_PAGES:
                block = (self.page - start) // 64
                if col == 2048:
                    assert self.page % 64 == 0
                    self.fifo = iter([0 if block in self.bad else 255])
                else:
                    assert col == 0 and block not in self.bad
                    i = (self.page - start) * 2048
                    self.fifo = iter(memoryview(self.kernel)[i:i+2048].cast('I'))
            elif col == 2048:
                self.fifo = iter([self.marker if self.page == OTA else 255])
            elif self.page == 11:
                assert col == 0
                self.fifo = iter(memoryview(self.table).cast('I'))
            else:
                assert col == 0
                i = (self.page - OTA) * 2048
                self.fifo = iter(memoryview(self.block)[i:i+2048].cast('I'))
        elif cmd == 0x06:
            assert not self.features[0xa0] & 0x7e and self.features[0xb0] & 0x10
            self.enabled = True
        elif cmd == 0x02:
            assert self.enabled
            self.load_column = self.column(2)
            self.load = bytearray()
        elif cmd in (0xd8, 0x10):
            assert page == OTA and self.enabled
            self.enabled = False
            self.changes.append((cmd, page))
            if cmd == 0xd8:
                self.block[:] = ERASED
                self.features[0xc0] = 4 if self.failure == 'erase' else 0
            else:
                self.check_program(page)
                assert self.block == ERASED
                self.block[:2048] = self.load
                if self.failure == 'readback':
                    self.block[-1] = 0
                self.features[0xc0] = 8 if self.failure == 'program' else 0
        else:
            assert cmd == 0x1f

    def ctrl_transfer(self, kind, cmd, hi, lo, data, timeout):
        assert kind == 0x40
        value = hi << 16 | lo
        if cmd == 1:
            self.address = value & 0x1fffffff
        elif cmd == 2:
            self.size = value
        else:
            assert cmd == 4 and value == run.ENTRY
            self.uc.reg_write(UC_MIPS_REG_SP, 0xb2404100)
            self.uc.reg_write(UC_MIPS_REG_RA, 0xb2404000)
            # Allow the full 4 MiB SHA-256 pass, without a timer thread racing
            # the kernel-entry stop hook.
            self.uc.emu_start(value, 0xb2404000, count=800_000_000)
            pc = self.uc.reg_read(UC_MIPS_REG_PC)
            if pc == LINUX:
                self.jumped = True
                raise run.usb.core.USBError('ROM no longer running', errno=errno.ENODEV)
            assert pc == 0xb2404000, hex(pc)
            assert self.uc.reg_read(UC_MIPS_REG_SP) == 0xb2404100
        return 0

    def write(self, ep, data, timeout):
        assert ep == 1 and self.size == len(data)
        self.uc.mem_write(self.address, data)
        if self.address == 0x12401800:
            self.uc.ctl_flush_tb()
        return len(data)

    def read(self, ep, size, timeout):
        assert ep == 0x81 and size == self.size
        return self.uc.mem_read(self.address, size)


class Spl(unittest.TestCase):
    def setUp(self):
        self.board = Board()
        self.rom = run.Rom(self.board)
        self.rom.install_probe('probe')
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))

    def test_buttons_and_selector_in_sram(self):
        for flag, normal in [(1, b'ota:kernel'), (2, b'ota:kernel2'), (3, b'ota:backup')]:
            for mask in range(8):
                self.board.keys = itertools.repeat(mask << 13)
                r = self.rom.step(run.SAMPLE, flag)
                self.assertEqual((r.held, r.bouncing), (mask << 13, 0))
                self.assertEqual(r.selected.rstrip(b'\0'), b'ota:kernel2' if mask & 4 else normal)
        self.board.keys = itertools.cycle([0, run.PLAY])
        r = self.rom.step(run.SAMPLE, 1)
        self.assertEqual((r.held, r.bouncing, r.selected.rstrip(b'\0')), (0, run.PLAY, b'ota:kernel'))
        self.assertEqual(self.board.commands, [])

    def test_single_poll_taps(self):
        # DISC USB traces, including one mixed VOL+ release sample.
        idle = 0xffefe007
        for bounce in (True, False):
            pins = [idle, 0xffef6007, idle, 0xffefc007, idle, 0xffefa007, idle]
            samples = [pin for pin in pins for _ in range(8)]
            if bounce:
                samples[32:32] = [0xffefc007] + [idle] * 7
            self.board.keys = (pin ^ 0xffffffff for pin in samples)
            output = io.StringIO()
            with redirect_stdout(output):
                run.watch(self.rom, run.MAIN)
            self.assertIn('All three button presses and releases observed', output.getvalue())
            self.assertEqual(self.board.commands, [])

    def test_short_play_cannot_arm_write(self):
        # Four released polls, one PLAY tap, then idle until the deadline.
        self.board.keys = itertools.chain([0] * 32, [run.PLAY] * 8, itertools.repeat(0))
        with patch.object(run.time, 'monotonic', side_effect=itertools.count(0, 6)):
            with self.assertRaisesRegex(RuntimeError, 'no write requested'):
                run.watch(self.rom, run.MAIN, 'write mtd5')

    def test_read_only(self):
        self.board.keys = itertools.repeat(run.PLAY)
        self.assertEqual(self.rom.step(run.INSPECT).flag, run.MAIN)
        with self.assertRaisesRegex(RuntimeError, 'invalid request'):
            self.rom.step(run.SET, run.MAIN, self.board.id)
        self.assertFalse(set(self.board.commands) & {0x06, 0x02, 0x10, 0xd8, 0x1f})

    def test_id_without_address(self):
        b = self.board
        b.id, b.addrless_id = 0x0b12, True
        self.assertEqual(self.rom.step(run.INSPECT).chip, b.id)
        self.assertEqual(b.commands.count(0x9f), 2)

    def test_host_rejects_unknown_chip_in_success_reply(self):
        read = self.board.read

        def spoof(*args, **kwargs):
            data = read(*args, **kwargs)
            fields = list(run.MESSAGE.unpack(data))
            if fields[0] == run.DONE:
                fields[9] = 0x1234
                return run.MESSAGE.pack(*fields)
            return data

        with patch.object(self.board, 'read', spoof), self.assertRaisesRegex(RuntimeError, '(?i)unsupported'):
            self.rom.step(run.INSPECT)

    def test_boot_kernel_handoff(self):
        # Distinct page data crosses a bad block and both planes; the final
        # 64 bytes belong to the image, the remainder of that page does not.
        b = self.board
        b.id = 0xc222
        image = b''.join(struct.pack('<I', n) * 512 for n in range(1979))[:0x3dd040]
        b.set_kernel(image, bad=[2])
        b.keys = itertools.chain([0] * 40, itertools.repeat(run.PLAY))
        with patch.object(run, 'KERNEL_SHA', hashlib.sha256(image).hexdigest()):
            run.boot_recovery(self.rom)
        self.assertTrue(b.jumped)
        self.assertEqual(bytes(b.uc.mem_read(0xefffc0, len(image))), image)
        self.assertEqual(bytes(b.uc.mem_read(0xefffc0 + len(image), 4)), bytes(4))
        regs = [b.uc.reg_read(r) for r in (UC_MIPS_REG_A0, UC_MIPS_REG_A1, UC_MIPS_REG_A2, UC_MIPS_REG_A3)]
        self.assertEqual(regs, [2, 0x80000800, 0, 0])
        zero, ptr, end = struct.unpack('<3I', b.uc.mem_read(0x800, 12))
        self.assertEqual((zero, end), (0, 0))
        cmd = bytes(b.uc.mem_read(ptr & 0x1fffffff, 1024)).split(b'\0', 1)[0].decode()
        opts, init = cmd.split(' -- ')
        self.assertIn('root=/dev/mtdblock_bbt_ro4', opts.split())
        self.assertIn('ro', opts.split())
        self.assertNotIn('rw', opts.split())
        self.assertEqual([x for x in opts.split() if x.startswith('init=')], ['init=/bin/sh'])
        self.assertRegex(init, r'^-c "[^"]+\"$')
        self.assertNotIn('linuxrc', init)
        self.assertFalse(set(b.commands) & {0x1f, 0x06, 0x02, 0xd8, 0x10})

    def test_wrong_kernel_never_arms(self):
        b = self.board
        image = bytearray(run.IMAGE_BYTES)
        expected = hashlib.sha256(image).hexdigest()
        image[-1] = 1
        b.set_kernel(image)
        b.keys = iter([0] * 8)  # No button polling after LOAD.
        with patch.object(run, 'KERNEL_SHA', expected), self.assertRaisesRegex(RuntimeError, 'No jump'):
            run.boot_recovery(self.rom)
        self.assertFalse(b.jumped)

    def test_boot_rechecks_play_and_consumes_staging(self):
        b = self.board
        b.set_kernel(b'')
        self.rom.install_probe('boot-recovery')
        self.rom.step(run.LOAD)
        b.keys = itertools.chain([run.PLAY] * 8, itertools.repeat(run.PLAY | run.UP))
        with self.assertRaisesRegex(RuntimeError, 'button not held alone'):
            self.rom.step(run.BOOT, run.MAIN, b.id)
        b.keys = itertools.repeat(run.PLAY)
        with self.assertRaisesRegex(RuntimeError, 'no staged kernel'):
            self.rom.step(run.BOOT, run.MAIN, b.id)
        self.assertFalse(b.jumped)

    def test_boot_refusals(self):
        b = self.board
        self.rom.install_probe('boot-recovery')
        b.keys = itertools.repeat(run.PLAY)
        with self.assertRaisesRegex(RuntimeError, 'invalid request'):
            self.rom.step(run.SET, run.MAIN, b.id)
        with patch.object(b, 'block', run.record(run.RECOVERY)):
            with self.assertRaisesRegex(RuntimeError, 'pending recovery'):
                self.rom.step(run.LOAD)
        b.set_kernel(b'', bad=range(64))
        with self.assertRaisesRegex(RuntimeError, 'insufficient good blocks'):
            self.rom.step(run.LOAD)
        b.bad.clear()
        b.bad_ecc = MTD3 + 1
        with self.assertRaisesRegex(RuntimeError, 'uncorrectable ECC'):
            self.rom.step(run.LOAD)
        with self.assertRaisesRegex(RuntimeError, 'no staged kernel'):
            self.rom.step(run.BOOT, run.MAIN, b.id)
        self.assertFalse(b.jumped)
        self.assertFalse(set(b.commands) & {0x1f, 0x06, 0x02, 0xd8, 0x10})

    def test_auto_selection(self):
        # Only the expected partition is mapped. Fail its first data page to
        # verify that a read failure cannot switch targets or start a write.
        self.rom.install_probe('boot-auto')
        b = self.board
        b.set_kernel(b'')
        for flag, keys, start in [(run.MAIN, 0, MTD1), (run.BACKUP, 0, MTD1),
                                  (run.MAIN, run.PLAY, MTD3), (run.BACKUP, run.PLAY, MTD3),
                                  (run.RECOVERY, 0, MTD3), (run.RECOVERY, run.PLAY, MTD3)]:
            with self.subTest(flag=flag, keys=keys):
                b.kernel_start, b.bad_ecc = start, start + 1
                b.block[:] = run.record(flag)
                b.keys = itertools.repeat(keys)
                with self.assertRaisesRegex(RuntimeError, 'uncorrectable ECC'):
                    self.rom.step(run.AUTO)
                self.assertEqual(b.page, start + 1)
                self.assertEqual(b.block, run.record(flag))
        self.assertFalse(b.jumped)
        self.assertFalse(set(b.commands) & {0x1f, 0x06, 0x02, 0xd8, 0x10})

    @unittest.skipUnless(os.environ.get('SPL_CAPTURE'), 'set SPL_CAPTURE to a local 2.73 NAND dump')
    def test_auto_real_kernels(self):
        # The production SHA-256 anchors stay intact. Never check firmware into git.
        directory = Path(os.environ['SPL_CAPTURE'])
        for flag, keys, start, root in [(run.MAIN, 0, MTD1, 2), (run.MAIN, run.PLAY, MTD3, 4),
                                        (run.RECOVERY, 0, MTD3, 4)]:
            with self.subTest(flag=flag, keys=keys):
                pattern = 'kernel_main_*.bin' if start == MTD1 else 'kernel_recovery_*.bin'
                source, = directory.glob(pattern)
                with source.open('rb') as f:
                    image = f.read(0x438040 if start == MTD1 else 0x3dd040)
                b = Board()
                b.set_kernel(image, bad=[2] if keys else [], start=start)
                b.keys = itertools.repeat(keys)
                b.block[:] = run.record(flag)
                rom = run.Rom(b)
                rom.install_probe('boot-auto')
                rom.step(run.AUTO)
                self.assertTrue(b.jumped)
                self.assertEqual(b.uc.mem_read(0xefffc0, len(image)), image)
                ptr, = struct.unpack('<I', b.uc.mem_read(0x804, 4))
                cmd = bytes(b.uc.mem_read(ptr & 0x1fffffff, 1024)).split(b'\0', 1)[0].decode()
                opts, init = cmd.split(' -- ')
                self.assertIn(f'root=/dev/mtdblock_bbt_ro{root}', opts.split())
                self.assertIn('ro', opts.split())
                self.assertNotIn('rw', opts.split())
                self.assertIn('init=/bin/sh', opts.split())
                self.assertNotIn('linuxrc', init)
                self.assertEqual(b.block, run.record(flag))
                self.assertFalse(set(b.commands) - {0xff, 0x9f, 0x0f, 0x13, 0x0b})

    def test_auto_unstable_play_and_pending_recovery(self):
        b = self.board
        self.rom.install_probe('boot-auto')
        for samples in ([0]*8 + [run.PLAY]*8, [run.PLAY]*8 + [0]*8,
                        [0, run.PLAY]*4 + [0]*8, [0]*8 + [run.PLAY, 0]*4):
            b.keys = iter(samples)
            with self.assertRaisesRegex(RuntimeError, 'PLAY changed'):
                self.rom.step(run.AUTO)
        b.block[:] = run.record(run.RECOVERY)
        b.keys = itertools.cycle([0, run.PLAY])
        b.set_kernel(b'', bad=range(64))
        with self.assertRaisesRegex(RuntimeError, 'insufficient good blocks in mtd3'):
            self.rom.step(run.AUTO)
        self.assertFalse(b.jumped)

    def test_auto_rejects_bad_image_and_write_requests(self):
        b = self.board
        self.rom.install_probe('boot-auto')
        b.keys = itertools.repeat(run.PLAY)
        with self.assertRaisesRegex(RuntimeError, 'invalid request'):
            self.rom.step(run.SET, run.MAIN, b.id)
        b.set_kernel(b'', bad=range(64))
        b.kernel_start = MTD1
        b.keys = itertools.repeat(0)
        with self.assertRaisesRegex(RuntimeError, 'insufficient good blocks in mtd1'):
            self.rom.step(run.AUTO)
        b.bad.clear()
        with self.assertRaisesRegex(RuntimeError, 'mtd1 MainOS kernel SHA-256 mismatch'):
            self.rom.step(run.AUTO)
        self.assertFalse(b.jumped)
        self.assertFalse(set(b.commands) & {0x1f, 0x06, 0x02, 0xd8, 0x10})

    def test_real_flag_protocol(self):
        b = self.board
        b.block[:] = run.record(run.BACKUP)
        before = self.rom.step(run.INSPECT)
        self.assertEqual(before.flag, run.BACKUP)
        # An initially held PLAY must not count. Release and then hold PLAY.
        b.keys = itertools.chain([run.PLAY] * 40, [0] * 40, itertools.repeat(run.PLAY))
        with tempfile.TemporaryDirectory() as d, patch('builtins.input', return_value='SET RECOVERY'):
            backup = Path(d) / 'ota.bin'
            run.set_recovery(self.rom, before, backup)
            self.assertEqual(backup.read_bytes(), run.record(run.BACKUP))
        self.assertEqual(b.block, b'ota:kernel2'.ljust(256, b' ') + ERASED[256:])
        self.assertEqual(b.changes, [(0xd8, OTA), (0x10, OTA)])
        self.assertEqual(b.features[0xa0], 0x38)
        self.rom.install_probe('set-recovery')
        result = self.rom.step(run.SET, run.MAIN, b.id)
        self.assertEqual((result.flag, result.erased, len(b.changes)), (2, 0, 2))

    def test_refusals(self):
        b = self.board
        before = self.rom.step(run.INSPECT)
        self.rom.install_probe('set-recovery')
        for pins in (0, run.UP, run.DOWN, run.PLAY | run.UP):
            b.keys = itertools.repeat(pins)
            with self.assertRaisesRegex(RuntimeError, 'button not held alone'):
                self.rom.step(run.SET, run.MAIN, b.id)
        b.keys = itertools.repeat(run.PLAY)
        for field, value, why in [('table', bytes(len(TABLE)), 'partition table'),
                                  ('id', 0x1234, 'unsupported'), ('id', 0xc222, 'flag or chip changed'),
                                  ('marker', 0, 'bad physical'),
                                  ('ecc', 0x20, 'uncorrectable'), ('block', ERASED, 'unrecognized'),
                                  ('block', b.block[:-1] + b'X', 'extra data'),
                                  ('block', run.record(run.BACKUP), 'changed')]:
            with self.subTest(field=field), patch.object(b, field, value):
                with self.assertRaisesRegex(RuntimeError, why + '.*erase_attempted=0'):
                    self.rom.step(run.SET, before.flag, before.chip)
        self.assertFalse(set(b.commands) & {0x1f, 0x06, 0xd8, 0x10})

    def test_write_failures_restore_protection(self):
        self.rom.install_probe('set-recovery')
        b = self.board
        b.keys = itertools.repeat(run.PLAY)
        for error in ('erase', 'program', 'readback'):
            b.failure = error
            b.block[:] = run.record(run.MAIN)
            with self.assertRaisesRegex(RuntimeError, error + '.*erase_attempted=1'):
                self.rom.step(run.SET, run.MAIN, b.id)
            self.assertEqual(b.features[0xa0], 0x38)


if __name__ == '__main__':
    unittest.main(verbosity=2)
