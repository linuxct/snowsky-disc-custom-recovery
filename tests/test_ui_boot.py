# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the two read-only RAM probes up to (not through) Linux entry."""
from contextlib import redirect_stdout
import hashlib
import io
import os
from pathlib import Path
import struct
import tarfile
import unittest
from unittest.mock import patch

from test_spl import Board, run


class UiBoot(unittest.TestCase):
    def setUp(self):
        self.enterContext(patch.object(run.time, 'sleep', lambda seconds: None))
        self.enterContext(redirect_stdout(io.StringIO()))
        self.board = Board()
        self.board.uc.mem_map(0x04000000, 3 << 20)
        self.rom = run.Rom(self.board)

    def test_refuse_pending_recovery(self):
        self.board.block[:] = run.record(run.RECOVERY)
        for test in (False, True):
            with self.assertRaisesRegex(RuntimeError, 'pending recovery'):
                run.boot_ui(self.rom, test)
            self.assertFalse(self.board.jumped or self.board.changes)

    def test_unknown_nand_never_loads_kernel(self):
        self.board.id = 0x1234
        with self.assertRaisesRegex(RuntimeError, 'unsupported'):
            run.boot_ui(self.rom, True)
        self.assertNotIn(0x13, self.board.commands)
        self.assertFalse(self.board.jumped or self.board.changes)

    def test_reject_swapped_archive_before_transfer(self):
        with patch.object(run, 'built_image', return_value=run.built_image('trace-ui')):
            with self.assertRaisesRegex(ValueError, 'RAM archive'):
                run.boot_ui(self.rom, True)
        self.assertFalse(self.board.commands)

    def kernel(self):
        source, = Path(os.environ['SPL_CAPTURE']).glob('kernel_recovery_*.bin')
        with source.open('rb') as f:
            image = f.read(run.IMAGE_BYTES)
        self.assertIn(hashlib.sha256(image).hexdigest(), (run.KERNEL_SHA, run.SDCR_KERNEL_SHA))
        return image

    def test_corrupt_recovery_never_starts_linux(self):
        image = bytearray(self.kernel())
        image[-1] ^= 1
        self.board.set_kernel(image)
        with self.assertRaisesRegex(RuntimeError, 'recovery kernel SHA-256 mismatch'):
            run.boot_ui(self.rom, True)
        self.assertFalse(self.board.jumped or self.board.changes)

    def handoff(self, test):
        b = self.board
        image = self.kernel()
        b.set_kernel(image)
        b.block[:] = run.record(run.BACKUP)
        run.boot_ui(self.rom, test)
        self.assertTrue(b.jumped)
        self.assertFalse(set(b.commands) - {0xff, 0x9f, 0x0f, 0x13, 0x0b})
        self.assertEqual(b.block, run.record(run.BACKUP))
        self.assertEqual(b.uc.mem_read(0xefffc0, len(image)), image)
        ptr, = struct.unpack('<I', b.uc.mem_read(0x804, 4))
        args = bytes(b.uc.mem_read(ptr & 0x1fffffff, 1024)).split(b'\0', 1)[0].decode()
        opts, init = args.split(' -- ')
        self.assertIn('root=/dev/mtdblock_bbt_ro4', opts.split())
        self.assertIn('ro', opts.split())
        self.assertIn('init=/bin/sh', opts.split())
        self.assertNotIn('linuxrc', init)
        archive = run.BUILD / ('test.tar' if test else 'trace.tar')
        data = b.uc.mem_read(0x04000000, archive.stat().st_size)
        self.assertIn(hashlib.sha256(data).hexdigest(), init)
        with tarfile.open(fileobj=io.BytesIO(data)) as tar:
            self.assertTrue(tar.getmember('start.sh').isfile())
            if test:
                for name in ('test_menu', 'usr/bin/recovery-ui'):
                    expected = run.ROOT / '.build/recovery' / Path(name).name
                    self.assertEqual(tar.extractfile(name).read(), expected.read_bytes())
                self.assertNotIn('test_fb.so', tar.getnames())

    def test_candidate_handoff(self):
        self.board.id = 0x0b12
        self.handoff(True)

    def test_trace_handoff(self):
        self.board.id = 0xe5f2
        self.handoff(False)


if __name__ == '__main__':
    unittest.main(verbosity=2)
