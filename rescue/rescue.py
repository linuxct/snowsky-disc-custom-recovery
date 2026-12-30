#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""DISC Mask ROM rescue. Select a restore scope, or pass --restore to start immediately."""
import argparse
import ast
from dataclasses import dataclass
from hashlib import sha256
from itertools import groupby
from pathlib import Path
import re
import stat
import struct
import sys
import time
from zlib import crc32

ROOT = Path(__file__).resolve().parent
BLOCK, PAGE, BATCH = 128 << 10, 2048, 8
KERNEL_BLOCKS, ROOT_BLOCKS, BOOT_BLOCKS = 64, 200, 16
BOOT = KERNEL_BLOCKS + ROOT_BLOCKS
AFTER = {'reboot': 'Reboot', 'poweroff': 'Power off', 'maskrom': 'Restart in Mask ROM'}
MAIN = BOOT + BOOT_BLOCKS
MAIN_BLOCKS = KERNEL_BLOCKS + 1024
READBACK, INCOMING = 0xa0400000, 0xa0600000
DDR = 'disc_spl_lpddr3.bin'
DDR_SHA = '907f4c924d5d5a733e532cd07efec58f24baa566f104ab058f59686808579fb9'
PROBES = tuple(f'.build/spl/rescue-{mode}.bin' for mode in ('read', 'write', 'main'))
READER, WRITER, MAIN_WRITER = PROBES
REQUIRED = {'rescue.py', 'rescue.sh', 'rescue.cmd', 'stock_hashes.py', 'stock-boot.bin',
            'stock-recovery-kernel.bin', 'stock-recovery.squashfs', 'stock-main-kernel.bin',
            'stock-main.squashfs', DDR, *PROBES, *(name + '.sha256' for name in PROBES),
            'spl/run.py', 'spl/factory.py', 'spl/interrupted.py', 'spl/stock.py',
            'spl/nand_profiles.h', 'spl/boot-matrix.h'}


@dataclass(frozen=True)
class Kit:
    ddr: bytes
    reader: bytes
    writer: bytes
    boot: bytes
    kernel: bytes
    rootfs: bytes
    main_kernel: bytes
    main_rootfs: bytes
    main_writer: bytes
    recovery_nand_ids: frozenset[int]
    main_nand_ids: frozenset[int]

    def __post_init__(self):
        # Even a complete December installation is a source, never a rescue
        # destination. Pin the entire immutable target before any partition I/O.
        import factory
        if len(self.boot) != BOOT_BLOCKS * BLOCK or sha256(self.boot).hexdigest() != factory.JUL.stock:
            raise ValueError('Expected the exact July 2026 DISC factory boot partition')
        factory.check_crcs(self.boot)

    def target(self, index):
        if index == BOOT:
            return self.boot[:BLOCK]
        if 0 <= index < BOOT:
            kernel, root = self.kernel, self.rootfs
        elif MAIN <= index < MAIN + MAIN_BLOCKS:
            index -= MAIN
            kernel, root = self.main_kernel, self.main_rootfs
        else:
            raise ValueError('Not a rescue destination')
        data = kernel if index < KERNEL_BLOCKS else root
        offset = (index if index < KERNEL_BLOCKS else index - KERNEL_BLOCKS) * BLOCK
        return data[offset:offset + BLOCK].ljust(BLOCK, b'\xff')


def files(root):
    # Compare against an inventory, never resolve a path supplied by SHA256SUMS.
    paths = {}
    for path in root.rglob('*'):
        mode = path.lstat().st_mode
        if stat.S_ISDIR(mode):
            continue
        if not stat.S_ISREG(mode):
            raise ValueError(f'Not a regular package file: {path}')
        if path.name in ('.DS_Store', 'desktop.ini'):
            continue  # Finder and Explorer may create these on opening the folder.
        paths[path.relative_to(root).as_posix()] = path
    if not REQUIRED | {'SHA256SUMS'} <= paths.keys():
        raise ValueError('Incomplete kit. Extract the entire ZIP, including .build/spl.')
    manifest = paths.pop('SHA256SUMS').read_text(encoding='utf-8')
    assets = {}
    for line in manifest.splitlines():
        digest, sep, name = line.partition('  ')
        if not sep or name not in paths or not re.fullmatch('[a-f0-9]{64}', digest):
            raise ValueError(f'Invalid, missing or duplicate SHA256SUMS entry: {name}')
        data = paths.pop(name).read_bytes()
        if sha256(data).hexdigest() != digest:
            raise ValueError(f'SHA-256 mismatch: {name}')
        if name in REQUIRED:
            assets[name] = data
    if paths:
        raise ValueError(f'Unlisted package file: {next(iter(paths))}')
    return assets


def release_ids(source):
    # Read constants as data, not executable Python. Verify the trusted ZIP
    # separately: the enclosed manifest detects corruption, not substitution.
    ids = {}
    for node in ast.parse(source).body:
        if (not isinstance(node, ast.Assign) or len(node.targets) != 1 or
                not isinstance(node.targets[0], ast.Name) or node.targets[0].id in ids):
            raise ValueError('Invalid stock_hashes.py')
        ids[node.targets[0].id] = ast.literal_eval(node.value)
    for key in ('KERNEL_SHA', 'ROOTFS_SHA', 'MAIN_KERNEL_SHA', 'MAIN_ROOT_SHA'):
        if not isinstance(ids.get(key), str) or not re.fullmatch('[0-9a-f]{64}', ids[key]):
            raise ValueError(f'Invalid release ID: {key}')
    size = ids.get('MAIN_KERNEL_SIZE')
    if type(size) is not int or not BLOCK <= size <= KERNEL_BLOCKS * BLOCK:
        raise ValueError('Invalid MainOS identity extent')
    for key in ('RECOVERY_NAND_IDS', 'MAIN_NAND_IDS'):
        value = ids.get(key)
        if not isinstance(value, str) or not re.fullmatch('[0-9a-f]{4}(?:,[0-9a-f]{4})*', value):
            raise ValueError(f'Invalid release ID: {key}')
        chips = [int(chip, 16) for chip in value.split(',')]
        ids[key] = frozenset(chips)
        if chips != sorted(ids[key]) or 0 in ids[key] or 0xffff in ids[key]:
            raise ValueError(f'Invalid release ID: {key}')
    return ids


def check_pair(label, kernel, rootfs, limit, kernel_sha, root_sha):
    if not BLOCK <= len(kernel) <= KERNEL_BLOCKS * BLOCK or sha256(kernel).hexdigest() != kernel_sha:
        raise ValueError(f'Unexpected stock {label} kernel')
    magic, hcrc, _, size, load, entry, dcrc, kind = struct.unpack_from('>8I', kernel)
    if (magic != 0x27051956 or size != len(kernel) - 64 or load != 0x80f00000 or
            entry != load or kind != 0x05050200 or crc32(memoryview(kernel)[64:]) != dcrc or
            crc32(kernel[:4] + bytes(4) + kernel[8:64]) != hcrc):
        raise ValueError(f'Invalid DISC {label} uImage')
    if (not 96 <= len(rootfs) <= limit or rootfs[:4] != b'hsqs' or
            struct.unpack_from('<HH', rootfs, 28) != (4, 0) or
            not 96 <= struct.unpack_from('<Q', rootfs, 40)[0] <= len(rootfs) or
            sha256(rootfs).hexdigest() != root_sha):
        raise ValueError(f'Unexpected stock {label} SquashFS')


def verify(root):
    data = files(root)
    ids = release_ids(data['stock_hashes.py'])
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(root / 'spl'))
    if sha256(data[DDR]).hexdigest() != DDR_SHA:
        raise ValueError('Unexpected DISC DDR bootstrap')
    for name in PROBES:
        image = data[name]
        if (not 0 < len(image) <= 0x2800 or len(image) % 4 or
                data[name + '.sha256'].split() != [sha256(image).hexdigest().encode(), name.encode()]):
            raise ValueError(f'Invalid SRAM probe: {name}')
    kernel = data['stock-recovery-kernel.bin']
    rootfs = data['stock-recovery.squashfs']
    main_kernel = data['stock-main-kernel.bin']
    main_rootfs = data['stock-main.squashfs']
    if len(main_kernel) != ids['MAIN_KERNEL_SIZE']:
        raise ValueError('Unexpected MainOS kernel size')
    check_pair('Recovery', kernel, rootfs, 24 << 20, ids['KERNEL_SHA'], ids['ROOTFS_SHA'])
    check_pair('MainOS', main_kernel, main_rootfs, 120 << 20, ids['MAIN_KERNEL_SHA'], ids['MAIN_ROOT_SHA'])
    return Kit(data[DDR], data[READER], data[WRITER], data['stock-boot.bin'], kernel, rootfs,
               main_kernel, main_rootfs, data[MAIN_WRITER], ids['RECOVERY_NAND_IDS'], ids['MAIN_NAND_IDS'])


def classify(first, chip, keep_spl):
    """Classify physical block zero only after checking the entire erased tail."""
    import factory
    from interrupted import INTERRUPTED
    digest = sha256(first).digest()
    block = digest.hex()
    for revision in factory.PROFILES:
        if block == revision.stock_block:
            return digest, revision, f'factory {revision.date}'
        if block == revision.custom_block:
            return digest, revision, f'custom {revision.date}'
    if block in INTERRUPTED:
        if keep_spl:
            raise RuntimeError('Cannot keep an interrupted SPL')
        return digest, None, 'interrupted'
    if keep_spl:
        revision = factory.derivative(first, chip)
        if revision is not None:
            return digest, revision, f'third-party {revision.date} (code not authenticated)'
    raise RuntimeError('Unknown boot image or partition table; refusing rescue')


def good_blocks(start, markers, offset, size):
    """Match the boot stream within one partition, never borrow from the next."""
    end = KERNEL_BLOCKS if offset == 0 else len(markers) * BATCH
    needed = (size + BLOCK - 1) // BLOCK
    positions = []
    for i in range(offset, end):
        if not markers[i // BATCH] & (1 << (i % BATCH)):
            positions.append(start + i)
            if len(positions) == needed:
                break
    return positions


class Rescue:
    def __init__(self, rom, kit):
        import run
        self.run = run
        self.rom = rom
        self.kit = kit
        self.chip = 0
        self.flag = None
        self.maps = {}
        self.loaded = None
        self.started = False
        self.may_have_written = False
        self.identity_slot = 0
        self.kernel_prefix = bytes(32)

    def use(self, probe):
        if self.loaded is not probe:
            self.rom.load(self.run.ENTRY, probe)
            self.loaded = probe

    def step(self, command, index):
        if not self.chip and (command != self.run.READ_RESCUE or index != BOOT):
            raise RuntimeError('Read the boot block first to identify the NAND')
        result = self.rom.step(command, index, self.chip)
        if not self.chip:
            self.chip, self.flag = result.chip, result.flag
        elif result.chip != self.chip or result.flag != self.flag:
            raise RuntimeError('NAND or boot selection changed')
        return result

    def scan(self, start):
        self.use(self.kit.reader)
        status = self.step(self.run.SCAN_RESCUE, start)
        if status.pb or status.pe:
            raise RuntimeError('Invalid marker scan status')
        count = MAIN_BLOCKS if start == MAIN else BOOT
        markers = self.rom.read(READBACK, ((count + 31) // 32) * 4)[:count // BATCH]
        if self.maps.setdefault(start, markers) != markers:
            raise RuntimeError('NAND block map changed')
        return markers

    def read(self, positions, descending=False):
        # The probe always packs in ascending order. Fetch the entire batch
        # before yielding: each write reuses the device's readback window.
        order = reversed(positions) if descending else positions
        for group, items in groupby(order, lambda i: i // BATCH):
            self.use(self.kit.reader)
            indices = list(items)
            if descending:
                indices.reverse()
            base = group * BATCH
            omit = 0xff
            for index in indices:
                omit &= ~(1 << (index - base))
            request = base | (omit << 16)
            status = self.step(self.run.READ_RESCUE, request)
            fixes = bin(status.pb).count('1')
            if status.pb >= 1 << len(indices) or not fixes <= status.pe <= fixes * 64:
                raise RuntimeError('Invalid read ECC status')
            batch = [self.rom.read(READBACK + i * BLOCK, BLOCK) for i in range(len(indices))]
            if status.pb:
                if BOOT <= base < MAIN:
                    raise RuntimeError('ECC correction in boot data')
                self.step(self.run.READ_RESCUE, request)
                for i, block in enumerate(batch):
                    if self.rom.read(READBACK + i * BLOCK, BLOCK) != block:
                        raise RuntimeError(f'Unstable ECC data at rescue index {indices[i]}')
            yield from (reversed(batch) if descending else batch)

    def read_boot(self):
        blocks = self.read(range(BOOT, MAIN))
        first = next(blocks)
        for block in blocks:
            if block.count(255) != BLOCK:
                raise RuntimeError('Unexpected data in boot tail; no safe stock restore')
        return first

    def match_kernel(self, start, kernel):
        # A missing layout page requires an independent, complete factory
        # kernel. No guessing from USB VID/PID, NAND ID or uImage magic.
        remaining = memoryview(kernel)
        positions = good_blocks(start, self.scan(start), 0, len(kernel))
        for block in self.read(positions):
            n = min(BLOCK, len(remaining))
            if remaining[:n] != memoryview(block)[:n]:
                return False
            remaining = remaining[n:]
            if not remaining:
                self.kernel_prefix = sha256(memoryview(kernel)[:BLOCK]).digest()
                self.identity_slot = self.run.MAIN if start == MAIN else self.run.RECOVERY
                return True
        return False

    def identify(self, *, mainos=False, keep_spl=False):
        first = self.read_boot()
        if self.chip not in self.run.CHIPS:
            raise RuntimeError(f'Unsupported USB NAND: {self.chip:04x}')
        if self.chip not in self.kit.recovery_nand_ids:
            raise RuntimeError(f'Recovery kernel does not support NAND {self.chip:04x}')
        if mainos and self.chip not in self.kit.main_nand_ids:
            raise RuntimeError(f'MainOS kernel does not support NAND {self.chip:04x}')
        factory = self.run.factory
        if not keep_spl:
            self.run.require_boot_support(self.kit.boot, self.chip)
            if not factory.supports(factory.JUL, self.chip):
                raise RuntimeError(f'Factory SPL does not support NAND {self.chip:04x}')
        self.boot_hash, source, state = classify(first, self.chip, keep_spl)
        self.repair_first = source is not None and not factory.supports(source, self.chip)
        if keep_spl and self.repair_first:
            raise RuntimeError(f'Cannot keep the {source.date} SPL on NAND {self.chip:04x}')
        self.identity_slot = 0
        self.kernel_prefix = bytes(32)
        if state == 'interrupted':
            print('Interrupted boot. Checking for an intact stock kernel...', flush=True)
            if not (self.match_kernel(MAIN, self.kit.main_kernel) or self.match_kernel(0, self.kit.kernel)):
                raise RuntimeError('MainOS identity mismatch and no stock Recovery kernel; cannot establish DISC layout')
        print(f'{self.chip:04X} DISC: {state} boot, selector {self.run.FLAGS[self.flag]} (preserved).')
        if self.flag == self.run.RECOVERY:
            print('WARNING: Recovery remains pending. The next boot can run the stock updater!')
        return state

    def partitions(self, name, start):
        markers = self.scan(start)
        kernel, root = ((self.kit.kernel, self.kit.rootfs) if start == 0
                        else (self.kit.main_kernel, self.kit.main_rootfs))
        parts = []
        for label, offset, data in (('kernel', 0, kernel), ('filesystem', KERNEL_BLOCKS, root)):
            physical = good_blocks(start, markers, offset, len(data))
            if len(physical) * BLOCK < len(data):
                raise RuntimeError(f'Not enough good NAND blocks for {name} {label}')
            parts.append((offset, physical))
        skipped = sum(bin(byte).count('1') for byte in markers)
        print(f'{name}: {skipped} bad blocks skipped.', flush=True)
        return parts

    def process(self, name, start, parts, writer=None):
        verify = writer is None
        slot = self.run.MAIN if start == MAIN else self.run.RECOVERY
        total = sum(len(indices) for _, indices in parts)
        action = 'Verifying' if verify else 'Restoring'
        print(f'{action} {name}; keep USB connected.', flush=True)
        done = kernels = filesystems = 0
        # Program the filesystem first and each header last. The independent
        # check traverses the frozen map in the order the Disc will boot it.
        for offset, positions in (parts if verify else reversed(parts)):
            for n, block in enumerate(self.read(positions, descending=not verify)):
                i = n if verify else len(positions) - n - 1
                logical = start + offset + i
                target = self.kit.target(logical)
                if block != target:
                    if verify:
                        raise RuntimeError(f'Independent full {name} readback failed at block {offset+i}')
                    if logical == start and slot == self.identity_slot:
                        raise RuntimeError('Kernel identity changed')
                    self.use(writer)
                    self.write(positions[i], target, sha256(block).digest())
                    if offset:
                        filesystems += 1
                    else:
                        kernels += 1
                done += 1
                if done % 16 == 0 or done == total:
                    print(f'{action} {name}: {done}/{total} blocks.', flush=True)
        if not verify:
            print(f'{name}: {kernels} kernel and {filesystems} filesystem blocks written.')
        return kernels + filesystems

    def write(self, index, target, before):
        if len(target) != BLOCK:
            raise ValueError('Expected one 128 KiB block')
        approval = struct.pack('<III32s32s32s32sI', index, ~index & 0xffffffff, self.flag, before,
                               sha256(target).digest(), self.boot_hash, self.kernel_prefix, self.identity_slot)
        self.rom._transfer(INCOMING, target)
        self.rom.load(self.run.BASE + self.run.MESSAGE.size, approval)
        self.may_have_written = True
        self.step(self.run.WRITE_RESCUE, index)
        if self.rom.read(READBACK, BLOCK) != target:
            raise RuntimeError(f'USB verification failed at rescue index {index}')

    def _restore_boot(self):
        print('Restoring the factory SPL. Keep USB connected.', flush=True)
        self.use(self.kit.writer)
        stock = self.kit.target(BOOT)
        self.write(BOOT, stock, self.boot_hash)
        if self.read_boot() != stock:
            raise RuntimeError('Independent full boot readback failed')
        self.boot_hash = bytes.fromhex(self.run.factory.JUL.stock_block)

    def restore(self, mainos=False, after='reboot', *, keep_spl=False):
        if after not in AFTER:
            raise ValueError(f'Invalid action after verification: {after}')
        if self.started:
            raise RuntimeError('Rescue session already used')
        self.started = True
        self.identify(mainos=mainos, keep_spl=keep_spl)
        boot_needed = not keep_spl and self.boot_hash.hex() != self.run.factory.JUL.stock_block
        pairs = [('Recovery', 0, self.kit.writer)]
        if mainos:
            pairs.append(('MainOS', MAIN, self.kit.main_writer))
        print('Checking bad blocks and available space.', flush=True)
        plan = [(name, start, writer, self.partitions(name, start)) for name, start, writer in pairs]
        if self.repair_first:
            # An incompatible exact SPL authorizes only a July repair. Check
            # every selected extent before moving that erase ahead of the pairs.
            for name, _, _, parts in plan:
                print(f'Checking {name} readability before SPL repair.', flush=True)
                for _, positions in parts:
                    for _ in self.read(positions):
                        pass
        for start in self.maps:
            self.scan(start)
        try:
            if self.repair_first:
                self._restore_boot()
            for name, start, writer, parts in plan:
                if start == MAIN or self.repair_first:
                    self.scan(start)
                written = self.process(name, start, parts, writer)
                self.scan(start)
                if written or boot_needed:
                    self.process(name, start, parts)
                    self.scan(start)
            if mainos:
                self.scan(0)
            if sha256(self.read_boot()).digest() != self.boot_hash:
                raise RuntimeError('Boot changed during rescue')
            if boot_needed and not self.repair_first:
                self._restore_boot()
        except (Exception, KeyboardInterrupt):
            if self.may_have_written:
                print('STOP: restore incomplete or uncertain. Keep USB connected. Do not retry blindly '
                      'or boot normally until the flash state is known.', file=sys.stderr)
            raise
        if not self.may_have_written:
            print('All selected stock images already match. No NAND writes.')
        if keep_spl:
            print('Verified all selected images. The installed SPL is unchanged.', flush=True)
        else:
            print('Verified the factory SPL and all selected images.', flush=True)
        command = {'reboot': self.run.REBOOT_RESCUE, 'poweroff': self.run.POWER_OFF_RESCUE,
                   'maskrom': self.run.MASK_ROM_RESCUE}[after]
        try:
            self.use(self.kit.reader)
            self.step(command, self.flag)
        except (OSError, RuntimeError) as exc:
            raise RuntimeError(f'Images verified. {AFTER[after]} not confirmed: {exc}. '
                               'If the Disc stays in Mask ROM, power it off manually.') from exc
        print(f'{AFTER[after]} requested.')
        if after == 'poweroff':
            print('Unplug USB now. If the Disc stays on, hold Power until the backlight turns off.')


def connect(kit, mainos, after='reboot', *, keep_spl=False):
    import usb.core
    import usb.util
    import run
    try:
        import libusb_package
    except ImportError:
        backend = None  # Use PyUSB system library discovery.
    else:
        backend = libusb_package.get_libusb1_backend()
    devices = list(usb.core.find(find_all=True, idVendor=0xa108, idProduct=0xeaef, backend=backend))
    if len(devices) != 1:
        raise RuntimeError(f'Expected exactly one DISC in mask ROM, found {len(devices)}. '
                           'Power off, hold VOL-, plug in USB, release VOL-.')
    dev = devices[0]
    try:
        usb.util.claim_interface(dev, 0)
        if bytes(dev.ctrl_transfer(0xc0, 0, 0, 0, 5, 1000)) != b'X2000':
            raise RuntimeError('Unexpected mask-ROM CPU identity')
        rom = run.Rom(dev)
        rom.load(run.BASE, kit.ddr)
        rom.control(4, run.ENTRY)
        time.sleep(2)
        Rescue(rom, kit).restore(mainos, after, keep_spl=keep_spl)
    finally:
        usb.util.dispose_resources(dev)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--verify', action='store_true', help='verify the extracted kit offline, without USB')
    mode.add_argument('--restore', action='store_true', help='start restoring Recovery and, by default, the factory SPL')
    parser.add_argument('--keep-spl', action='store_true', help='with --restore, keep the installed SPL if compatible')
    parser.add_argument('--mainos', action='store_true', help='with --restore, also replace MainOS')
    parser.add_argument('--after', choices=AFTER, help='action after verified restore (default: reboot)')
    args = parser.parse_args()
    if args.verify and args.after:
        parser.error('--after requires a restore, not offline verification.')
    after = args.after or 'reboot'
    if args.mainos and not args.restore:
        parser.error('Use --restore --mainos to replace MainOS as well.')
    if args.keep_spl and not args.restore:
        parser.error('Use --restore --keep-spl to preserve the installed SPL.')
    if not args.verify:
        print('Power off. Hold VOL-, connect one Disc by USB, then release VOL-.\n'
              f'Keep USB connected. After verification: {AFTER[after]}. '
              'The boot selector and userdata are preserved.')
        if not args.restore:
            print('1  Restore factory SPL and Recovery (keep MainOS)\n'
                  '2  Restore factory SPL, Recovery and MainOS (replaces your OS, no backup)\n'
                  '3  Restore Recovery only (keep SPL and MainOS)\n'
                  '4  Restore Recovery and MainOS (keep SPL, replaces your OS, no backup)')
            choice = input('Start restore [1/2/3/4, Enter to cancel]: ').strip()
            if choice not in ('1', '2', '3', '4'):
                print('Cancelled. No device accessed.')
                return
            args.mainos = choice in ('2', '4')
            args.keep_spl = choice in ('3', '4')
        if args.keep_spl:
            print('Keeping the installed SPL. Restore will stop if it is incompatible.')
        if args.mainos:
            print('Replacing MainOS with stock firmware. No automatic backup.')
    kit = verify(ROOT)
    print('Verified package checksums and stock inputs.', flush=True)
    if not args.verify:
        connect(kit, args.mainos, after, keep_spl=args.keep_spl)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, SyntaxError, EOFError, ImportError, KeyboardInterrupt) as exc:
        sys.exit(f'Stopped: {exc or "interrupted"}')
