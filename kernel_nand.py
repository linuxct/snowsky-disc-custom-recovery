# SPDX-License-Identifier: GPL-3.0-or-later
"""Identify the DISC SFC devices actually registered by one verified FiiO kernel."""
from pathlib import Path
import re
import struct
import zlib

from unicorn import Uc, UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN, UC_MODE_MIPS32
from unicorn.mips_const import UC_MIPS_REG_A1, UC_MIPS_REG_A2, UC_MIPS_REG_PC, UC_MIPS_REG_RA, UC_MIPS_REG_V0

LOAD = 0x80f00000
DEST = 0x80010000


def unpack(image):
    if not 192 <= len(image) <= 8 << 20:
        raise ValueError('Invalid DISC uImage size')
    magic, hcrc, _, size, load, entry, crc, kind = struct.unpack_from('>8I', image)
    if (magic, size, load, entry, kind) != (0x27051956, len(image) - 64, LOAD, LOAD, 0x05050200):
        raise ValueError('Expected an uncompressed DISC MIPS/Linux uImage')
    if (zlib.crc32(image[:4] + bytes(4) + image[8:64]) != hcrc or
            zlib.crc32(memoryview(image)[64:]) != crc):
        raise ValueError('DISC uImage CRC mismatch')

    # The stub loads a0 (gzip pointer), a1 (bounded input bytes) and a2
    # (Linux load address) with lui/addiu, lui/ori and lui respectively.
    a, b, c, d, e = struct.unpack_from('<5I', image, 64 + 0x34)
    if (a >> 16, b >> 16, c >> 16, d >> 16, e) != (0x3c04, 0x2484, 0x3c05, 0x34a5, 0x3c068001):
        raise ValueError('Unknown DISC kernel decompressor')
    start = 64 + ((a & 0xffff) << 16) + ((b & 0xffff) ^ 0x8000) - 0x8000 - LOAD
    end = start + ((c & 0xffff) << 16) + (d & 0xffff)
    if not 192 <= start < end <= len(image) or any(image[end:]):
        raise ValueError('Unexpected gzip extent or nonempty uImage trailer')
    decoder = zlib.decompressobj(31)
    body = decoder.decompress(memoryview(image)[start:end], LOAD - DEST)
    if not decoder.eof or any(decoder.unused_data) or len(body) >= LOAD - DEST:
        raise ValueError('Unsafe or ambiguous Linux payload')
    return start, end, body


def registrations(body):
    # FiiO initcalls store vendor, device list, count and the two callbacks
    # in a manufacturer record. One compiler variant reloads it into a0.
    for match in re.finditer(rb'..[\x03\x04]\x24\x00\x00[\x43\x44]\xa0', body, re.S):
        start = match.start()
        if start % 4:
            continue
        words = struct.unpack_from('<14I', body, start)
        slot = 4 if words[1] == 0xa0430000 else 5
        base = 0xac430000 if slot == 4 else 0xac820000
        if (words[slot], words[slot+5], words[slot+8]) != (base+4, base+12, base+16):
            continue

        def pointer(i):
            # lui + addiu, signed low half
            return ((words[i-2] & 65535) << 16) + ((words[i-1] & 65535) ^ 32768) - 32768

        vendor, count = words[0] & 255, words[slot+1] & 255
        devices = pointer(slot) - DEST
        callback = pointer(slot+8)
        if not (0 <= devices <= len(body) - 12 * count and DEST <= callback < DEST + len(body)):
            raise ValueError('Invalid SFC registration pointers')
        for i in range(count):
            device, _, params = struct.unpack_from('<III', body, devices + 12*i)
            if not DEST <= params <= DEST + len(body) - 32:
                raise ValueError('Invalid SFC descriptor')
            page, block, spare, size, plane, ecc = struct.unpack_from('<4I14xBB', body, params - DEST)
            if size == 256 << 20:
                yield vendor << 8 | device, (page, block, spare, ecc, plane), callback


def profiles(path=Path(__file__).with_name('spl') / 'nand_profiles.h'):
    devices = {}
    for row in path.read_text('ascii').splitlines():
        if row.startswith('NAND('):
            chip, *profile = (int(field, 0) for field in row[5:row.index(')')].split(','))
            if chip in devices:
                raise ValueError(f'Duplicate NAND profile {chip:04x}')
            devices[chip] = profile
    return devices


def reviewed_ids(image):
    """Reject unreviewed chips or driver changes. Older kernels may cover a subset."""
    body = unpack(image)[2]
    cpu = Uc(UC_ARCH_MIPS, UC_MODE_LITTLE_ENDIAN | UC_MODE_MIPS32)
    cpu.mem_map(0, 16 << 20)
    cpu.mem_write(DEST & 0x1fffffff, body)
    stop = 0x80000000
    known = profiles()
    seen = set()
    for chip, geometry, callback in registrations(body):
        if chip not in known or chip in seen:
            raise ValueError(f'Unreviewed or duplicate DISC NAND {chip:04x}; check the kernel and USB driver')
        seen.add(chip)
        spare, ecc, bits, failures, _, plane = known[chip]
        if geometry != (2048, 131072, spare, ecc, plane):
            raise ValueError(f'Unreviewed DISC NAND geometry for {chip:04x}: {geometry}')
        # Execute the manufacturer's deal_ecc_status routine for every C0
        # high nibble, including reserved and ignored bits.
        for status in range(16):
            cpu.reg_write(UC_MIPS_REG_RA, stop)
            cpu.reg_write(UC_MIPS_REG_A1, chip & 255)
            cpu.reg_write(UC_MIPS_REG_A2, status << 4)
            cpu.emu_start(callback, stop, count=120)
            failed = cpu.reg_read(UC_MIPS_REG_V0) >= 1 << 31
            if (cpu.reg_read(UC_MIPS_REG_PC) != stop or
                    failed != bool(failures & (1 << (status % (1 << bits))))):
                raise ValueError(f'Unreviewed DISC ECC for {chip:04x}, C0={status << 4:#04x}')
    if not seen:
        raise ValueError('No verified DISC NAND registrations in kernel')
    return sorted(seen)


def id_list(ids):
    return ','.join(f'{chip:04x}' for chip in ids)
