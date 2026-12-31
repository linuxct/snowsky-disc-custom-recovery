#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""DISC RAM SPL. No kernel handoff, reboot or flash operations on the default path."""
import argparse
import errno
import hashlib
import os
from pathlib import Path
import re
import secrets
import struct
import sys
import time
from typing import NamedTuple

import usb.core
import usb.util

import factory
import stock

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / '.build/spl'
DDR = ROOT.parent / 'diskos/flash/disc_spl_lpddr3.bin'
DDR_SHA = '907f4c924d5d5a733e532cd07efec58f24baa566f104ab058f59686808579fb9'
BASE, ENTRY, SNAPSHOT = 0xb2401000, 0xb2401800, 0xa0a00000
BLOCK = stock.BLOCK
# Use the same ID allowlist as the probes, including in the extracted rescue kit.
_ids = re.findall(r'^NAND\((0x[0-9a-f]{4}),', Path(__file__).with_name('nand_profiles.h').read_text('ascii'), re.M)
CHIPS = frozenset(int(chip, 16) for chip in _ids)
if len(CHIPS) != len(_ids) or CHIPS != factory.COVERAGE.keys() or 0 in CHIPS or 0xffff in CHIPS:
    raise ValueError('Invalid DISC NAND profile table')
BOOT_DATA = 0xa0400000
READ_BOOT, WRITE_CUSTOM_SPL = 0x3044544d, 0x59414c50
REQUEST, DONE, POWER_LATCHED = 0x31514552, 0x314e4f44, 0x31525750
SAMPLE, INSPECT, SET = 0, 1, 0x32544553
READ_ROOT, WRITE_ROOT = 0x52454352, 0x52454357
READ_RESCUE, WRITE_RESCUE = 0x52534352, 0x52534357
SCAN_RESCUE, REBOOT_RESCUE = 0x5253434d, 0x52534342
MASK_ROM_RESCUE, POWER_OFF_RESCUE = 0x52534355, 0x52534350
FINISH_RESCUE = (REBOOT_RESCUE, POWER_OFF_RESCUE, MASK_ROM_RESCUE)
RESCUE_BOOT = 264
STEP_DELAY = {SAMPLE: 0.01, READ_BOOT: 1, WRITE_CUSTOM_SPL: 2, READ_ROOT: 0.12, WRITE_ROOT: 0.1,
              READ_RESCUE: 0.12, SCAN_RESCUE: 0.6, WRITE_RESCUE: 0.25,
              **dict.fromkeys(FINISH_RESCUE, 0.02)}
LOAD, BOOT, AUTO = 0x44414f4c, 0x544f4f42, 0x4f545541
KERNEL, IMAGE_BYTES = 0xa0efffc0, 0x3dd040
KERNEL_SHA = '9561ccb7ad1bd752eb421509847760a5a88d4ccb49c8a75eb6710b1e9aaf9113'
SDCR_KERNEL_SHA = '19e861a5c56a85323c6f9f5c9359dca4a918fc103fcd2f9836bd1e193d802da2'
MESSAGE = struct.Struct('<13I12s')
FLAGS = ('unknown', 'ota:kernel', 'ota:kernel2', 'ota:backup')
MAIN, RECOVERY, BACKUP = 1, 2, 3
UP, DOWN, PLAY = 1 << 13, 1 << 14, 1 << 15
BUTTONS = ((PLAY, '▷'), (UP, 'VOL+'), (DOWN, 'VOL-'))
ERRORS = ('OK', 'invalid request', 'NAND I/O', 'unsupported or unreadable NAND',
          'NAND configuration/ECC disabled', 'uncorrectable ECC', 'bad physical block',
          'unexpected DISC partition table', 'unrecognized flag or extra data in block',
          'flag or chip changed', '▷ button not held alone', 'unlock failed', 'erase failed',
          'program failed', 'readback mismatch', 'protection restore failed',
          'inconsistent bad-block marker', 'insufficient good blocks in mtd3',
          'pending recovery in mtd5', 'no staged kernel for this chip and flag',
          'PLAY changed during boot selection; keep it held or released from the start',
          'mtd1 MainOS kernel SHA-256 mismatch (expected 2.73)',
          'mtd3 recovery kernel SHA-256 mismatch (expected 2.73)',
          'insufficient good blocks in mtd1', 'mtd0 ECC not clean',
          'NAND protection already off; power cycle first', 'mtd0 is no longer stock',
          'on-device Custom SPL hash mismatch', 'NAND ECC not clean',
          'Block changed since backup', 'Block transfer SHA-256 mismatch',
          'boot changed or not eligible for stock restore', 'Stock kernel identity mismatch',
          'watchdog did not start', 'Mask ROM request failed', 'Power off failed')


class Result(NamedTuple):
    pb: int
    pe: int
    held: int
    bouncing: int
    chip: int
    flag: int
    erased: int
    error: int
    selected: bytes


def checked_image(path, digest):
    image = path.read_bytes()
    if hashlib.sha256(image).hexdigest() != digest:
        raise ValueError(f'Unexpected SHA-256: {path}')
    return image


def built_image(variant):
    path = BUILD / (variant + '.bin')
    digest = path.with_suffix('.bin.sha256').read_text().split()[0]
    return checked_image(path, digest)


# X2000 PM 40.7: 20 KiB from BASE. Only the identity-checked FiiO diagnostic
# uses the larger window. Leave room for the March/July BSS through 0xb240514b.
FACTORY_START = 0xb2405150
CHECK_HEADER, DIAGNOSE = FACTORY_START + 0x10, FACTORY_START + 0xa0


def factory_stage(dump, baseline):
    stock = factory.read_stock(dump)
    source = stock if baseline else factory.patch(stock, factory.SELECTOR.read_bytes())
    guard = built_image('factory-usb')
    size = FACTORY_START - BASE + len(guard)
    if not DIAGNOSE - BASE < size <= 20 * 1024:
        raise ValueError('Invalid factory USB stage size')
    if struct.unpack_from('<3I', guard, -12) != (FACTORY_START, CHECK_HEADER, DIAGNOSE):
        raise ValueError('Factory USB hooks do not match this tool; rebuild the diagnostic')
    # Copy through the authenticated header's code extent, not the erased
    # bytes that occupy the BSS on flash.
    end, = struct.unpack_from('<H', stock, 12)
    image = bytearray(size)
    image[:end] = memoryview(source)[:end]
    image[FACTORY_START - BASE:] = guard
    # Guard uImage size and addresses before stock_parse. After select_boot,
    # replace both the Linux and non-Linux dispatches, without touching the
    # selector. jal check_header; ...; j diagnose; move a0,v0 (delay slot).
    struct.pack_into('<I', image, 0x2894, 0x0c000000 | ((CHECK_HEADER >> 2) & 0x03ffffff))
    struct.pack_into('<II', image, 0x2140, 0x08000000 | ((DIAGNOSE >> 2) & 0x03ffffff),
                     0x00402025)
    return bytes(image)


class Rom:
    def __init__(self, dev):
        self.dev = dev

    def control(self, request, value):
        if self.dev.ctrl_transfer(0x40, request, value >> 16, value & 0xffff, None, 5000):
            raise RuntimeError(f'Unexpected USB reply to request {request}')

    def read(self, address, size):
        self.control(1, address)
        self.control(2, size)
        data = bytes(self.dev.read(0x81, size, 5000))
        if len(data) != size:
            raise RuntimeError(f'Short USB read at {address:#x}: {len(data)}/{size}')
        return data

    def load(self, address, data):
        if not data or address < BASE or address + len(data) > 0xb2404000:
            raise ValueError('Outside X2000 SRAM window')
        self._transfer(address, data)

    def _transfer(self, address, data):
        self.control(1, address)
        self.control(2, len(data))
        if self.dev.write(1, data, 5000) != len(data) or self.read(address, len(data)) != data:
            raise RuntimeError(f'USB transfer mismatch at {address:#x}')

    def install_probe(self, variant):
        self.load(ENTRY, built_image(variant))

    def boot_factory(self, dump, baseline):
        # Never pass this path through the DDR bootstrap or the mailbox:
        # FiiO uses the original header (including the board ID) and its own DDR code.
        image = factory_stage(dump, baseline)
        self._transfer(BASE, image)
        print(f'{"Stock SPL" if baseline else "Custom SPL"}: {len(image)} bytes verified in SRAM. '
              'Starting diagnostic only. No NAND erase/program or updater.', flush=True)
        try:
            self.control(4, FACTORY_START)
        except usb.core.USBError as exc:
            if exc.errno not in (errno.ENODEV, errno.ETIMEDOUT):
                raise
            print('USB disconnected or timed out during START1.')
        print('Only MAIN or REC with a changing bar confirms Linux started. '
              'Power off before the next test.')

    def step(self, command, expected=0, chip=0):
        # A torn boot block has no usable layout for INSPECT. Only the first
        # rescue boot batch can discover the ID without requiring that layout.
        if chip not in CHIPS and not (chip == 0 and (
                command in (SAMPLE, INSPECT, READ_BOOT, LOAD, AUTO) or
                (command == READ_RESCUE and expected == RESCUE_BOOT))):
            raise RuntimeError(f'Refusing missing or unsupported NAND ID: {chip:#06x}')
        if command in FINISH_RESCUE and expected not in (MAIN, RECOVERY, BACKUP):
            raise RuntimeError('Invalid boot selector for rescue finish')
        nonce = secrets.randbits(32)
        args = nonce, command, expected, chip
        self.load(BASE, MESSAGE.pack(REQUEST, *args, *([0] * 8), b''))
        try:
            self.control(4, ENTRY)
            # Stock block zero also verifies the entire 2 MiB tail before erase.
            delay = 2 if command == WRITE_RESCUE and expected == RESCUE_BOOT else STEP_DELAY.get(command, 0.25)
            time.sleep(delay)
            reply = MESSAGE.unpack(self.read(BASE, MESSAGE.size))
        except usb.core.USBError as exc:
            # Linux never returns to the ROM. A missing reply alone cannot
            # distinguish a boot from a hang or a pulled cable.
            if command not in (BOOT, AUTO) or exc.errno not in (errno.ENODEV, errno.ETIMEDOUT):
                raise
            return None
        if reply[:5] != (DONE, *args):
            raise RuntimeError(f'Stale or incomplete SPL reply: {reply[:5]}')
        r = Result(*reply[5:])
        if r.error:
            why = ERRORS[r.error] if r.error < len(ERRORS) else f'error {r.error}'
            if r.error == 28:
                if command in (READ_RESCUE, SCAN_RESCUE, WRITE_RESCUE) or command in FINISH_RESCUE:
                    why = 'Uncorrectable NAND ECC'
                why += f' at page {r.bouncing >> 8} C0={r.bouncing & 255:#04x}'
            raise RuntimeError(f'SPL: {why}; NAND={r.chip:04x} erase_attempted={r.erased}')
        if command != SAMPLE:  # GPIO-only samples never access NAND.
            if r.chip not in CHIPS:
                raise RuntimeError(f'SPL returned unsupported NAND ID: {r.chip:#06x}')
            if chip and r.chip != chip:
                raise RuntimeError(f'NAND changed from {chip:04x} to {r.chip:04x}')
        if command == WRITE_CUSTOM_SPL and r.erased != 1:
            raise RuntimeError('Missing mtd0 erase acknowledgement')
        if command in (BOOT, AUTO):
            raise RuntimeError('SPL returned to the ROM instead of booting')
        if r.flag not in (MAIN, RECOVERY, BACKUP) or (
                (command == SAMPLE or command in FINISH_RESCUE) and r.flag != expected):
            raise RuntimeError('Invalid flag reply')
        if command in FINISH_RESCUE and (r.pb or r.pe or (r.held | r.bouncing) & ~(UP | DOWN | PLAY) or
                                         r.held & r.bouncing):
            raise RuntimeError('Invalid final action acknowledgement')
        choice = RECOVERY if r.held & PLAY else r.flag
        if r.selected != FLAGS[choice].encode().ljust(12, b'\0'):
            raise RuntimeError('PLAY/flag decision mismatch')
        if command in (WRITE_ROOT, WRITE_RESCUE) and r.erased != 1:
            raise RuntimeError('Missing erase acknowledgement')
        if r.erased and command not in (SET, WRITE_CUSTOM_SPL, WRITE_ROOT, WRITE_RESCUE):
            raise RuntimeError('Unexpected erase indication')
        if command == POWER_OFF_RESCUE:
            # Commit only this validated PREPARE reply, without rewriting SRAM.
            try:
                self.control(4, ENTRY)
            except usb.core.USBError as exc:
                if exc.errno == errno.ENODEV:
                    return r
                if exc.errno != errno.ETIMEDOUT:
                    raise
            time.sleep(0.5)
            try:
                status = MESSAGE.unpack(self.read(BASE, MESSAGE.size))
            except usb.core.USBError as exc:
                if exc.errno not in (errno.ENODEV, errno.ETIMEDOUT):
                    raise
            else:
                # USB can supply power after the RTC has driven PWRON low.
                if status[0] == POWER_LATCHED and status[1:] == reply[1:]:
                    return r
                if status[:5] == (DONE, *args) and status[-2] in (1, 35):
                    raise RuntimeError(f'SPL: {ERRORS[status[-2]]}; Disc still responds in Mask ROM')
                raise RuntimeError('Disc still responds in Mask ROM after power off')
        return r


def describe(r):
    keys = ' '.join(name for bit, name in BUTTONS if bit & r.held) or 'released'
    selected = r.selected.rstrip(b'\0').decode('ascii')
    print(f'PB={r.pb:08x} PE31={r.pe >> 31} keys={keys:<15} '
          f'unstable={r.bouncing:04x} RAM={selected}', flush=True)


def watch(rom, flag, action=None, chip=0):
    # One result requires eight agreeing GPIO reads. A write or kernel
    # handoff also needs a sustained release and hold across USB polls.
    required = 4 if action else 1
    previous, repeats, released, seen = None, 0, False, set()
    deadline = time.monotonic() + 60
    print('Release all buttons, then ' + (f'hold the ▷ button alone to {action}.' if action else
          'press and release ▷, VOL+ and VOL- individually. Ctrl+C stops.'), flush=True)
    while time.monotonic() < deadline:
        r = rom.step(SAMPLE, flag, chip)
        state = (r.held, r.bouncing, r.pe >> 31)
        if state != previous:
            describe(r)
            repeats = 0
            previous = state
        repeats += 1
        if not r.bouncing and repeats >= required:
            if not r.held:
                released = True
                if not action and seen == {UP, DOWN, PLAY}:
                    print('All three button presses and releases observed. No NAND writes.')
                    return
            elif released and r.held in (UP, DOWN, PLAY):
                if action and r.held == PLAY:
                    return
                seen.add(r.held)
                released = False
        time.sleep(0.07)
    raise RuntimeError('Button test timed out; no write requested')


def record(flag):
    return FLAGS[flag].encode().ljust(256, b' ').ljust(BLOCK, b'\xff')


def set_recovery(rom, before, backup):
    if before.flag == RECOVERY:
        print('Recovery already set; no erase or write.')
        return
    original = rom.read(SNAPSHOT, BLOCK)
    if original != record(before.flag):
        raise RuntimeError('Refusing to erase unexpected mtd5 contents')
    with backup.open('xb') as f:
        f.write(original)
        f.flush()
        os.fsync(f.fileno())
    if backup.read_bytes() != original:
        raise RuntimeError('mtd5 backup mismatch')
    print(f'Original first mtd5 block: {backup} SHA-256={hashlib.sha256(original).hexdigest()}')
    print('This erases one mtd5 block. Recovery persists across resets and may run the stock updater\n'
          'or a pending install. No menu or automatic undo. Remove the SD, use stable USB power,\n'
          'and continue only with a known working recovery and a way to restore the saved block.')
    if input('Type SET RECOVERY to arm: ') != 'SET RECOVERY':
        print('Cancelled. No write requested.')
        return
    watch(rom, before.flag, 'write mtd5', before.chip)
    print('Keep ▷ held and USB connected until verification finishes.', flush=True)
    rom.install_probe('set-recovery')
    try:
        result = rom.step(SET, before.flag, before.chip)
        if result.chip != before.chip or result.flag != RECOVERY:
            raise RuntimeError('Wrong chip or flag after SET')
        rom.install_probe('probe')
        after = rom.step(INSPECT, chip=before.chip)
        if (after.chip != before.chip or after.flag != RECOVERY or
                rom.read(SNAPSHOT, BLOCK) != record(RECOVERY)):
            raise RuntimeError('Independent mtd5 readback failed')
    except (Exception, KeyboardInterrupt):
        print('mtd5 result uncertain. Keep USB connected; do not retry the write blindly.', file=sys.stderr)
        raise
    print(f'Verified mtd5: ota:kernel2 (erase_attempted={result.erased}). Next boot: recovery.')


def read_mtd0(rom, chip=0, *, preserve=False):
    rom.install_probe('check-spl')
    result = rom.step(READ_BOOT, chip=chip)
    data = b''.join(rom.read(BOOT_DATA + start, BLOCK)
                    for start in range(0, factory.MTD0_SIZE, BLOCK))
    digest = hashlib.sha256(data).hexdigest()
    print(f'Physical mtd0: {len(data)} bytes, 16 clean blocks, NAND={result.chip:04x} '
          f'mtd5={FLAGS[result.flag]}\nSHA-256={digest}', flush=True)
    try:
        version = factory.profile(digest)
    except ValueError as exc:
        # Only the rootfs-only developer installer may retain a derivative.
        if (not preserve or len(data) != factory.MTD0_SIZE or data.count(b'\xff', BLOCK) != len(data) - BLOCK
                or not factory.derivative(memoryview(data)[:BLOCK], result.chip)):
            raise RuntimeError('Unknown mtd0 image; no automatic write or recovery') from exc
        print('Modified factory SPL; preserving all boot blocks.', flush=True)
        return result, data, digest
    factory.check_crcs(data)
    require_boot_support(data, result.chip)
    print(f'FiiO SPL build: {version.date}', flush=True)
    return result, data, digest


def require_boot_support(image, chip):
    # Being able to program a chip doesn't mean this SPL can boot it.
    rev = factory.profile(hashlib.sha256(image).hexdigest())
    if chip not in CHIPS or not factory.supports(rev, chip) or chip not in factory.boot_chips(image):
        raise RuntimeError(f'DISC factory SPL has no NAND entry for {chip:04x}')


def install_custom_spl(rom, rescue):
    before, original, digest = read_mtd0(rom)
    version = factory.profile(digest)
    if digest == version.custom:
        print('Verified Custom SPL already installed. No write requested.')
        return
    print('Verified stock FiiO SPL.')
    if rescue is None:
        return
    if before.flag == RECOVERY:
        raise RuntimeError('Pending recovery; no mtd0 change')
    stock.verify_bundle(rescue, original)
    candidate = factory.patch(original, factory.SELECTOR.read_bytes())
    print('Verified rescue bundle and candidate. This replaces physical NAND block 0.\n'
          'Keep USB power stable. Interruption can require mask-ROM restoration.')
    if input('Type INSTALL CUSTOM SPL to arm: ') != 'INSTALL CUSTOM SPL':
        print('Cancelled. No write requested.')
        return
    watch(rom, before.flag, 'install the Custom SPL', before.chip)
    print('Keep ▷ held and USB connected through verification.', flush=True)
    rom.install_probe('install-custom-spl')
    rom.load(BASE + MESSAGE.size, bytes.fromhex(version.stock_block))
    try:
        result = rom.step(WRITE_CUSTOM_SPL, before.flag, before.chip)
        if (result.chip, result.flag) != (before.chip, before.flag):
            raise RuntimeError('Chip or flag changed during install')
        print('Block 0 verified on device. Reloading read-only probe.', flush=True)
        after, actual, _ = read_mtd0(rom, before.chip)
        if (after.chip, after.flag) != (before.chip, before.flag) or actual != candidate:
            raise RuntimeError('Independent physical mtd0, NAND or flag verification failed')
    except (OSError, RuntimeError, ValueError, KeyboardInterrupt):
        print('STOP: mtd0 installation not confirmed. Keep USB connected; do not retry '
              'or boot normally until the flash state is known.', file=sys.stderr)
        raise
    print('Verified Custom SPL: all 2 MiB match; mtd5 flag unchanged. Release ▷ and power off.')


def boot_recovery(rom):
    print('RAM test only. Reading mtd3; no NAND writes or recovery updater.', flush=True)
    rom.install_probe('boot-recovery')
    before = rom.step(LOAD)
    print(f'NAND={before.chip:04x} mtd5={FLAGS[before.flag]}')
    digest = hashlib.sha256()
    for pos in range(0, IMAGE_BYTES, BLOCK):
        digest.update(rom.read(KERNEL + pos, min(BLOCK, IMAGE_BYTES - pos)))
    print(f'mtd3 in RAM: {IMAGE_BYTES} bytes SHA-256={digest.hexdigest()}')
    if digest.hexdigest() not in (KERNEL_SHA, SDCR_KERNEL_SHA):
        raise RuntimeError('Not the expected DISC 2.73 recovery kernel. No jump requested.')
    watch(rom, before.flag, 'boot recovery from RAM', before.chip)
    print('Keep PLAY held for one more second. Look for RAM with a changing bar.', flush=True)
    rom.step(BOOT, before.flag, before.chip)
    print('No ROM reply. Only the RAM screen with a changing bar confirms Linux started.')


def run(rom, args):
    if args.boot_factory or args.factory_baseline:
        rom.boot_factory(args.boot_factory or args.factory_baseline, bool(args.factory_baseline))
        return
    if args.buttons_only:
        rom.install_probe('probe')
        print('SRAM only: starting with ota:kernel in RAM. NAND not accessed.')
        watch(rom, MAIN)
        return
    if args.boot_auto:
        print('RAM test: hold PLAY now for REC, or leave it released for MAIN.\n'
              'A pending recovery flag always selects REC. No updater or NAND writes.', flush=True)
    rom.load(BASE, checked_image(DDR, DDR_SHA))
    rom.control(4, ENTRY)
    time.sleep(2)  # diskOS board clock + LPDDR3 setup returns to the mask ROM
    if args.trace_ui or args.test_ui:
        boot_ui(rom, args.test_ui)
        return
    if args.check_spl or args.install_custom_spl:
        install_custom_spl(rom, args.install_custom_spl)
        return
    if args.boot_auto:
        rom.install_probe('boot-auto')
        print('SPL selecting and verifying the kernel on the DISC. Keep the keys steady.', flush=True)
        rom.step(AUTO)
        print('No ROM reply. Confirm MAIN or REC with a changing bar on the DISC.')
        return
    if args.boot_recovery:
        boot_recovery(rom)
        return
    rom.install_probe('probe')
    before = rom.step(INSPECT)
    print(f'NAND={before.chip:04x} mtd5={FLAGS[before.flag]}')
    if args.set_recovery:
        set_recovery(rom, before, args.set_recovery)
    else:
        watch(rom, before.flag, chip=before.chip)


def boot_ui(rom, test):
    name = 'test' if test else 'trace'
    archive = (BUILD / (name + '.tar')).read_bytes()
    probe = built_image(name + '-ui')
    if (not 0 < len(archive) <= 3 << 20 or len(archive) % 1024 or
            hashlib.sha256(archive).hexdigest().encode() not in probe or
            f'skip=65536 count={len(archive) // 1024};'.encode() not in probe):
        raise ValueError('RAM archive and kernel command do not match')
    for pos in range(0, len(archive), BLOCK):
        rom._transfer(0xa4000000 + pos, archive[pos:pos + BLOCK])
    rom.load(ENTRY, probe)
    if test:
        print('RAM test on the DISC Recovery kernel. Scripted menu actions, no NAND writes. '
              'Pass: ends on Recovery locked / Userdata not mounted. Yellow: RAM load failed. '
              'Red: test failed.', flush=True)
    else:
        print('Booting the installed Recovery UI with userdata offline. No NAND writes. '
              'Green: SD log saved and unmounted. Yellow: RAM load failed. Red: SD log failed.', flush=True)
    rom.step(AUTO)
    print('Waiting for visual confirmation on the player; a USB disconnect is not proof of boot.')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--buttons-only', action='store_true', help='no DDR bootstrap or NAND access')
    mode.add_argument('--test-ui', action='store_true',
                      help='boot the candidate UI and MIPS menu suite in RAM; remove SD first')
    mode.add_argument('--trace-ui', action='store_true',
                      help='diagnose installed custom Recovery with userdata offline; save a new SD log')
    mode.add_argument('--boot-factory', type=Path, metavar='STOCK_DUMP',
                      help='FiiO SPL in RAM, PLAY selects REC; remove SD, set keys before launch')
    mode.add_argument('--factory-baseline', type=Path, metavar='STOCK_DUMP',
                      help='same RAM diagnostic with the original FiiO selector; remove SD first')
    mode.add_argument('--boot-auto', action='store_true',
                      help='one-shot 2.73 RAM test: hold PLAY for REC, release for MAIN; remove SD first')
    mode.add_argument('--boot-recovery', action='store_true',
                      help='hold PLAY for Recovery 2.73 in RAM, read-only with no updater; remove SD first')
    mode.add_argument('--check-spl', action='store_true',
                      help='read and verify physical mtd0 on a supported DISC; no writes')
    mode.add_argument('--install-custom-spl', type=Path, metavar='RESCUE_DIR',
                      help='install the verified Custom SPL on a supported stock DISC after confirmation')
    mode.add_argument('--set-recovery', type=Path, metavar='NEW_BACKUP_FILE',
                      help='arm a persistent mtd5 change after backup, confirmation and a ▷ hold')
    args = parser.parse_args()
    devices = list(usb.core.find(find_all=True, idVendor=0xa108, idProduct=0xeaef))
    if len(devices) != 1:
        raise RuntimeError(f'Expected one DISC in mask ROM, found {len(devices)}. '
                           'Power off, hold VOL-, plug in USB, then release VOL-.')
    dev = devices[0]
    usb.util.claim_interface(dev, 0)
    try:
        if bytes(dev.ctrl_transfer(0xc0, 0, 0, 0, 5, 1000)) != b'X2000':
            raise RuntimeError('Unexpected mask-ROM CPU identity')
        run(Rom(dev), args)
    finally:
        usb.util.dispose_resources(dev)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, EOFError) as err:
        sys.exit(f'Stopped: {err}')
    except KeyboardInterrupt:
        sys.exit('Stopped by user.')
