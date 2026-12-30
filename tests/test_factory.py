# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the captured FiiO SPL from board_init (after DDR) to the Linux entry.

Only peripheral state is modeled. Both images execute their own SFC driver,
partition lookup, boot decision, loader, argument fixup and kernel handoff.
"""
from contextlib import redirect_stdout
import io
import itertools
import os
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest

from unicorn import Uc, UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN, UC_MODE_MIPS32
from unicorn.mips_const import (UC_MIPS_REG_A0, UC_MIPS_REG_A1, UC_MIPS_REG_A2,
                               UC_MIPS_REG_K0, UC_MIPS_REG_PC, UC_MIPS_REG_RA, UC_MIPS_REG_SP)

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'spl'))
import factory
import run

MAIN, REC, OTA = 0x00200000, 0x08a00000, 0x0ab00000
ENTRY = 0x80f00000
PLAY = 1 << 15


class UsbRom:
    """Capture exactly what the host transfers and starts, including readback."""
    def __init__(self, corrupt=False):
        self.started = None
        self.corrupt = corrupt

    def ctrl_transfer(self, kind, cmd, hi, lo, data, timeout):
        assert kind == 0x40 and self.started is None
        value = hi << 16 | lo
        if cmd == 1:
            assert value == run.BASE
        elif cmd == 2:
            assert 0 < value <= 20 * 1024
            self.size = value
        else:
            assert cmd == 4
            self.started = value
        return 0

    def write(self, ep, data, timeout):
        assert ep == 1 and len(data) == self.size
        self.stage = data
        return len(data)

    def read(self, ep, size, timeout):
        assert ep == 0x81 and size == self.size
        return self.stage[:-1] + bytes([self.stage[-1] ^ 1]) if self.corrupt else self.stage


class FactoryBoard:
    def __init__(self, boot, kernels, flag, keys, table=None, usb=None, chip=0xc892):
        self.chip = chip
        u = self.uc = Uc(UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN | UC_MODE_MIPS32)
        u.mem_map(0x12400000, 0x6000)  # TCSM: stack, SPL, zero-initialized BSS
        u.mem_map(0, 0x1400000)        # DDR through the end of both uImages
        u.mem_map(0x10000000, 0x1000)  # CPM
        u.mem_map(0x12000000, 0x1000)  # system timer
        u.mem_map(0x10033000, 0x1000)  # UART3
        u.mmio_map(0x10010000, 0x1000, self.pin, None, self.configure, None)
        u.mmio_map(0x13440000, 0x2000, self.read, None, self.write, None)
        if usb is None:
            u.mem_write(0x12401000, bytes(boot[:factory.body_end(boot)]))
            u.reg_write(UC_MIPS_REG_SP, 0xb2401000)
        else:
            u.mem_write(0x12401000, usb.stage)
            self.run(usb.started, 0xb2401800)
            assert u.reg_read(UC_MIPS_REG_SP) == 0xb2401000
        u.mem_write(0x10033014, b'\x60')  # transmitter empty
        u.mem_write(0x124049b0, struct.pack('<I', 0xb0033000))
        u.mem_write(0x12404a88, struct.pack('<I', 0xb24049d0))
        u.reg_write(UC_MIPS_REG_K0, 0xb2404a10)
        u.reg_write(UC_MIPS_REG_RA, 0xb2401000)
        # Execute FiiO's DDR-profile selection on the captured board ID. Do
        # not pretend to model clocks, PHY training or the NAND mask ROM.
        self.run(0xb2402b64, 0xb2401000)
        self.parts = {0x5800: table if table is not None else boot[0x5800:0x5c00],
                      OTA: flag.ljust(256, b' '), **kernels}
        self.regs, self.features, self.pins = {}, [], []
        self.keys = keys
        self.samples = 0
        self.loads = set()
        self.markers = {}

    def run(self, start, stop):
        # The USB diagnostic also hashes the complete uImage on the modeled CPU.
        self.uc.emu_start(start, stop, count=800_000_000)
        pc = self.uc.reg_read(UC_MIPS_REG_PC)
        if pc != stop:
            raise AssertionError(f'Factory SPL stopped at {pc:#x}, expected {stop:#x}')

    def configure(self, uc, offset, size, value, data):
        assert size == 4 and value == PLAY
        self.pins.append(offset)

    def pin(self, uc, offset, size, data):
        assert size == 4 and offset == 0x100
        assert self.pins == [0x134, 0x124, 0x118, 0x198, 0x184]
        self.samples += 1
        return 0xffefe007 ^ next(self.keys)

    def read(self, uc, offset, size, data):
        if offset == 0x68:
            return 0x1c  # END | TREQ | RREQ
        if offset == 0x1000:
            return next(self.fifo)
        return self.regs.get(offset, 0)

    def write(self, uc, offset, size, value, data):
        reg = self.regs
        reg[offset] = value
        if offset == 0x1000:
            assert reg[0x14] & 0xff == 0x1f
            self.features.append((reg[0x30], value))
        if offset != 0x64 or value != 1:
            return
        command, addr, length = reg[0x14] & 0xff, reg[0x30], reg[0x2c]
        if command == 0x9f:
            self.fifo = iter([int.from_bytes(self.chip.to_bytes(2, 'big'), 'little')])
        elif command == 0x1f:
            assert addr in (0xa0, 0xb0)  # stock protection and ECC register setup
        elif command == 0x13:
            self.page = addr * 2048
        elif command == 0x0f:
            assert addr == 0xc0
            self.fifo = iter([0])  # ready, ECC clean
        elif command == 0x6b:
            assert (reg[0x14] >> 26) & 7 == (3 if self.chip == 0xc8b2 else 2)
            # FiiO selects the column plane by device byte alone. Some
            # single-plane parts ignore bit 12; dual-plane parts require it.
            if self.chip in (0x2c24, 0xba72, 0xc222, 0xe522, 0xe572, 0xe5f2):
                assert bool(addr & 4096) == bool(self.page & 0x20000)
            addr &= ~4096
            if addr == 2048:
                self.fifo = iter([self.markers.get(self.page, 0xffffffff)])
                return
            for base, part in self.parts.items():
                start = self.page + addr - base
                if 0 <= start and start + length <= len(part):
                    self.loads.add(base)
                    self.fifo = iter(memoryview(part)[start:start+length].cast('I'))
                    return
            raise AssertionError(f'Outside captured data: {self.page + addr:#x}, {length}')
        else:
            raise AssertionError(f'Unexpected factory NAND command: {command:#x}')


class Format(unittest.TestCase):
    def test_crc7_mmc(self):
        self.assertEqual(factory.crc7(b'123456789'), 0x75)

    def test_foreign_dump_refused(self):
        with self.assertRaisesRegex(ValueError, 'Unrecognized'):
            factory.patch(bytes(factory.MTD0_SIZE), factory.SELECTOR.read_bytes())


class Factory(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not os.environ.get('SPL_CAPTURE'):
            raise RuntimeError('Set SPL_CAPTURE to the local 2.73 NAND dump directory for factory replay')
        directory = Path(os.environ['SPL_CAPTURE'])
        if 'SPL_STOCK' in os.environ:
            cls.source = Path(os.environ['SPL_STOCK'])
        else:
            cls.source, = directory.glob('boot_*.bin')
        cls.original = factory.read_dump(cls.source)
        cls.overlay = factory.SELECTOR.read_bytes()
        cls.patched = factory.patch(cls.original, cls.overlay)
        cls.kernels = {}
        for name, offset, size in [('main', MAIN, 0x438040), ('recovery', REC, 0x3dd040)]:
            path, = directory.glob(f'kernel_{name}_*.bin')
            with path.open('rb') as f:
                cls.kernels[offset] = f.read(size)

    def test_stock_kernel_loading_skips_page_zero_spare_markers(self):
        for target, flag in ((MAIN, b'ota:kernel'), (REC, b'ota:kernel2')):
            block = 128 << 10
            image = bytearray(self.kernels[target][:3 * block])
            struct.pack_into('>I', image, 12, len(image) - 64)
            physical = bytes(block) + image[:block] + bytes(block) + image[block:]
            board = FactoryBoard(self.original, {target: physical}, flag, itertools.repeat(0))
            board.markers = {target: 0xfffffffe, target + block + 2048: 0,
                             target + 2 * block: 0xffffff00}
            board.run(0x92403120, ENTRY)
            self.assertEqual(board.uc.mem_read(0xefffc0, len(image)), image)

    def test_patch_scope_and_idempotence(self):
        for image in (self.original, self.patched):
            self.assertEqual(image[14], 0x3e)
            factory.check_crcs(image)
        # Reproduce the old candidate: body CRC updated, header CRC stale.
        stale = bytearray(self.patched)
        stale[15] = self.original[15]
        with self.assertRaisesRegex(ValueError, 'header CRC7'):
            factory.check_crcs(stale)
        with self.assertRaisesRegex(ValueError, 'Unrecognized'):
            factory.patch(stale, self.overlay)
        for a, b in [(0, 9), (10, 15), (16, 0x2940), (0x2a0c, factory.MTD0_SIZE)]:
            self.assertEqual(memoryview(self.original)[a:b], memoryview(self.patched)[a:b])
        self.assertIsNone(factory.patch(self.patched, self.overlay))
        for offset in (9, 0x2940, 0x5800, factory.MTD0_SIZE - 1):
            changed = bytearray(self.patched)
            changed[offset] ^= 1
            with self.assertRaisesRegex(ValueError, 'Unrecognized'):
                factory.patch(changed, self.overlay)
        with self.assertRaisesRegex(ValueError, 'Candidate SHA-256'):
            factory.patch(self.original, bytes(len(self.overlay)))

    def test_private_export_never_overwrites(self):
        with tempfile.TemporaryDirectory() as d, redirect_stdout(io.StringIO()):
            out = Path(d) / 'candidate.bin'
            args = [str(self.source), '--output', str(out)]
            factory.main(args)
            self.assertEqual(out.stat().st_mode & 0o077, 0)
            self.assertEqual(out.read_bytes(), self.patched)
            with self.assertRaises(FileExistsError):
                factory.main(args)
            other = Path(d) / 'second.bin'
            factory.main([str(out), '--output', str(other)])
            self.assertFalse(other.exists())
            other.symlink_to(self.source)
            with self.assertRaises(ValueError):
                factory.read_dump(other)
            with self.assertRaises(FileExistsError):
                factory.main([str(self.source), '--output', str(other)])
            short = Path(d) / 'short.bin'
            short.write_bytes(self.original[:factory.body_end(self.original)])
            with self.assertRaisesRegex(ValueError, 'regular 2 MiB'):
                factory.main([str(short), '--output', str(out)])

    def upload(self, baseline=False):
        usb = UsbRom()
        args = SimpleNamespace(boot_factory=None if baseline else self.source,
                               factory_baseline=self.source if baseline else None)
        with redirect_stdout(io.StringIO()):
            run.run(run.Rom(usb), args)
        return usb

    def test_factory_usb_diagnostic(self):
        for baseline, key, flag, target in [
            (True, PLAY, b'ota:kernel', MAIN),
            (False, 0, b'ota:kernel', MAIN),
            (False, PLAY, b'ota:kernel', REC),
            (False, 0, b'ota:kernel2', REC),
        ]:
            with self.subTest(baseline=baseline, key=key, flag=flag):
                usb = self.upload(baseline)
                source = self.original if baseline else self.patched
                limit = factory.body_end(source)
                self.assertEqual(usb.started, run.FACTORY_START)
                self.assertEqual(usb.stage[limit:0x4150], bytes(0x4150 - limit))
                for a, end in [(0, 0x2140), (0x2148, 0x2894), (0x2898, limit)]:
                    self.assertEqual(usb.stage[a:end], source[a:end])
                b = FactoryBoard(self.original, self.kernels, flag, itertools.repeat(key), usb=usb)
                b.run(0x92403120, ENTRY)
                self.assertEqual(b.loads, {0x5800, OTA, target})
                self.assertEqual(b.uc.mem_read(0xefffc0, len(self.kernels[target])), self.kernels[target])
                self.assertEqual(b.uc.reg_read(UC_MIPS_REG_A1), 0x80000800)
                ptr, = struct.unpack('<I', b.uc.mem_read(0x804, 4))
                tail = bytes(b.uc.mem_read(ptr & 0x1fffffff, min(1024, 0xb2406000 - ptr)))
                cmd = tail[:tail.index(0)]  # require NUL before the Linux command-line limit
                opts, init = cmd.split(b' -- ')
                root = b'root=/dev/mtdblock_bbt_ro2' if target == MAIN else b'root=/dev/mtdblock_bbt_ro4'
                self.assertIn(root, opts.split())
                self.assertIn(b'ro', opts.split())
                self.assertNotIn(b'rw', opts.split())
                self.assertIn(b'init=/bin/sh', opts.split())
                self.assertNotIn(b'linuxrc', cmd)
                self.assertIn(b'cmd_fb display', init)
                self.assertIn(b'sleep 2', init)

    def test_usb_refuses_corrupt_or_unexpected_images(self):
        usb = UsbRom(corrupt=True)
        rom = run.Rom(usb)
        with self.assertRaisesRegex(RuntimeError, 'transfer mismatch'):
            rom.boot_factory(self.source, False)
        with self.assertRaisesRegex(ValueError, 'Outside'):
            rom.load(run.BASE, usb.stage)
        with tempfile.TemporaryDirectory() as d:
            wrong = Path(d) / 'not-stock.bin'
            wrong.write_bytes(self.patched)
            for baseline in (True, False):
                with self.assertRaisesRegex(ValueError, 'original'):
                    rom.boot_factory(wrong, baseline)
        self.assertIsNone(usb.started)

    def test_usb_invalid_header_or_digest_halts(self):
        usb = self.upload()
        for offset in (0, 12, 16, 20, 28, len(self.kernels[MAIN]) - 1):
            with self.subTest(corrupt_byte=offset):
                image = bytearray(self.kernels[MAIN])
                image[offset] ^= 1
                b = FactoryBoard(self.original, {MAIN: image}, b'ota:kernel', itertools.repeat(0), usb=usb)
                b.run(0x92403120, 0x92404060)
                if offset < 64:
                    self.assertEqual(b.uc.mem_read(0xefffc0, 4), bytes(4))

    def test_factory_usb_rejects_damaged_recovery_with_play(self):
        image = bytearray(self.kernels[REC])
        image[-1] ^= 1
        b = FactoryBoard(self.original, {REC: image}, b'ota:kernel',
                         itertools.repeat(PLAY), usb=self.upload())
        b.run(0x92403120, 0x92404060)
        self.assertEqual(b.loads, {0x5800, OTA, REC})

    def test_boot_pairs(self):
        for image, key, flag, target in [
            (self.original, PLAY, b'ota:kernel', MAIN),
            (self.original, 0, b'ota:backup', MAIN),
            (self.original, 0, b'ota:kernel2', REC),
            (self.patched, 0, b'ota:backup', MAIN),
            (self.patched, 0, b'ota:kernel', MAIN),
            (self.patched, PLAY, b'ota:kernel', REC),
            (self.patched, 0, b'ota:kernel2', REC),
        ]:
            with self.subTest(patched=image is self.patched, key=key, flag=flag):
                b = FactoryBoard(image, self.kernels, flag, itertools.repeat(key))
                b.run(0x92403120, ENTRY)
                self.assertEqual(b.features, [(0xa0, 0), (0xb0, 0x19)])
                self.assertEqual(b.loads, {0x5800, OTA, target})
                self.assertEqual(b.uc.mem_read(0xefffc0, len(self.kernels[target])), self.kernels[target])
                regs = (UC_MIPS_REG_A0, UC_MIPS_REG_A1, UC_MIPS_REG_A2)
                self.assertEqual([b.uc.reg_read(r) for r in regs], [2, 0x80000800, 0])
                ptr, = struct.unpack('<I', b.uc.mem_read(0x804, 4))
                cmd = bytes(b.uc.mem_read(ptr & 0x1fffffff, 256)).split(b'\0', 1)[0].split()
                root = b'root=/dev/mtdblock_bbt_ro2' if target == MAIN else b'root=/dev/mtdblock_bbt_ro4'
                self.assertIn(root, cmd)
                self.assertIn(b'init=/linuxrc', cmd)
                self.assertIn(b'ro', cmd)
                if image is self.original or flag == b'ota:kernel2':
                    self.assertEqual(b.pins, [])

    def test_key_and_ota_edges(self):
        for flag, keys, expected in [
            (b'ota:backup', itertools.repeat(0), MAIN),
            (b'ota:backup', itertools.repeat(PLAY), REC),
            (b'ota:kernel2-extra', iter(()), REC),
            (b'ota:kernel', itertools.repeat(1 << 13), MAIN),
            (b'ota:kernel', itertools.repeat(1 << 14), MAIN),
            (b'ota:kernel', itertools.chain(itertools.repeat(PLAY, 32767), [0]), MAIN),
        ]:
            with self.subTest(flag=flag, expected=expected):
                b = FactoryBoard(self.patched, self.kernels, flag, keys)
                b.run(0x92403120, 0x92403870)
                self.assertEqual(b.uc.reg_read(UC_MIPS_REG_A0), expected)

    def test_stock_missing_partition_paths(self):
        table = self.original[0x5800:0x5c00]
        for image in (self.original, self.patched):
            missing_ota = table.replace(b'ota\0', b'---\0')
            b = FactoryBoard(image, self.kernels, b'ota:kernel2', iter(()), missing_ota)
            b.run(0x92403120, 0x92403870)
            self.assertEqual(b.uc.reg_read(UC_MIPS_REG_A0), MAIN)
            missing_rec = table.replace(b'kernel2\0', b'-------\0')
            b = FactoryBoard(image, self.kernels, b'ota:kernel2', iter(()), missing_rec)
            b.run(0x92403120, 0x92404060)
            self.assertEqual(b.loads, {0x5800, OTA})


if __name__ == '__main__':
    unittest.main(verbosity=2)
