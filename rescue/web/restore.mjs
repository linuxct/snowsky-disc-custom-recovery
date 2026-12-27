// SPDX-License-Identifier: AGPL-3.0-or-later
import {BASE, ENTRY, READBACK, READ_RESCUE, REBOOT_RESCUE, SCAN_RESCUE, WRITE_RESCUE} from './usb.mjs';
import {hash, hexHash} from './kit.mjs';

// Probe indices, not raw NAND addresses. Boot blocks 1..15 are read-only.
const BLOCK = 128 << 10, BATCH = 8, BOOT = 264, MAIN = 280, KERNEL = 64, MAIN_BLOCKS = 1088;
const BOOT_POSITIONS = Array.from({length: MAIN - BOOT}, (_, i) => BOOT + i);
const BLANK = new Uint8Array(BLOCK).fill(255);
const FLAGS = ['', 'MainOS', 'Recovery', 'Backup'];

function equal(a, b) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
    return true;
}

// Only a prefix of one of the two reviewed page streams may have been
// interrupted. Never mistake an unknown bootloader for an erased one.
export async function classify(first, kit) {
    if (equal(first, kit.boot.subarray(0, BLOCK))) return 'factory';
    let used = first.length;
    while (used && first[used - 1] === 255) --used;
    const end = Math.ceil(used / 2048) * 2048;
    const prefix = first.subarray(0, end);
    if (end <= 0x5800 && equal(prefix, kit.boot.subarray(0, end))) return 'interrupted';
    const completed = kit.boot.slice();
    completed.set(prefix);
    if (await hexHash(completed) === kit.patched) return end > 0x5800 ? 'custom' : 'interrupted';
    if (end <= 0x2940) {
        const header = kit.boot.slice(0, end);
        header[9] = 0x20;
        header[15] = 0x24;
        if (equal(prefix, header)) return 'interrupted';
    }
    throw new Error('Unknown SPL or partition table. Do not substitute another device’s image.');
}

// FiiO restarts its good-block stream at each partition boundary.
function goodBlocks(start, markers, offset, size) {
    const end = offset === 0 ? KERNEL : markers.length * BATCH;
    const positions = [];
    for (let i = offset; i < end && positions.length * BLOCK < size; ++i) {
        if (!(markers[i >>> 3] & (1 << (i & 7)))) positions.push(start + i);
    }
    return positions;
}

function target(pair, index) {
    const n = index - pair.start;
    if (n < 0 || n >= pair.count) throw new Error('Outside the selected partition');
    const data = n < KERNEL ? pair.kernel : pair.root;
    const offset = (n < KERNEL ? n : n - KERNEL) * BLOCK;
    if (offset >= data.length) return BLANK;
    const bytes = data.subarray(offset, offset + BLOCK);
    if (bytes.length === BLOCK) return bytes;
    const tail = BLANK.slice();
    tail.set(bytes);
    return tail;
}

export class Rescue {
    #rom;
    #kit;
    #progress;
    #chip = 0;
    #flag = 0;
    #bootHash;
    #bootNeeded;
    #slot = 0;
    #prefix;
    #pairs;
    #maps = new Map();
    #started = false;
    #mayHaveWritten = false;
    #verified = false;
    #loaded;

    get verified() {
        return this.#verified;
    }

    get mayHaveWritten() {
        return this.#mayHaveWritten;
    }

    constructor(rom, kit, progress) {
        this.#rom = rom;
        this.#kit = kit;
        this.#progress = progress;
        this.#pairs = [{name: 'Recovery', start: 0, count: BOOT, slot: 2,
            kernel: kit.kernel, root: kit.rootfs, writer: kit.writer}];
        if (kit.mainos) this.#pairs.push({name: 'MainOS', start: MAIN, count: MAIN_BLOCKS, slot: 1,
            kernel: kit.main_kernel, root: kit.main_rootfs, writer: kit.main_writer});
    }

    async #use(probe) {
        if (probe === this.#loaded) return;
        await this.#rom.load(ENTRY, probe);
        this.#loaded = probe;
    }

    async #step(command, index) {
        const result = await this.#rom.step(command, index, this.#chip);
        if (!this.#chip) {
            if (command !== READ_RESCUE || index !== BOOT) throw new Error('Missing boot identity');
            if (result.chip === 0xe5b2) throw new Error('E5B2 is not supported by this factory SPL. No writes allowed.');
            if (!this.#kit.chips.includes(result.chip)) throw new Error('NAND not supported by the factory SPL');
            this.#chip = result.chip;
            this.#flag = result.flag;
        }
        if (result.chip !== this.#chip || result.flag !== this.#flag || !FLAGS[result.flag])
            throw new Error('NAND or boot selection changed');
        return result;
    }

    async #scan(start) {
        await this.#use(this.#kit.reader);
        await this.#step(SCAN_RESCUE, start);
        const count = start === MAIN ? MAIN_BLOCKS : BOOT;
        const bytes = await this.#rom.read(READBACK, Math.ceil(count / 32) * 4);
        const markers = bytes.subarray(0, count / BATCH);
        const previous = this.#maps.get(start);
        if (!previous) this.#maps.set(start, markers);
        else if (!equal(previous, markers)) throw new Error('NAND block map changed');
        return markers;
    }

    async *#blocks(positions, descending = false) {
        // The probe always packs in ascending order. Keep just this USB batch
        // on the host: a write reuses the device's entire readback window.
        const step = descending ? -1 : 1;
        let first = descending ? positions.length - 1 : 0;
        while (first >= 0 && first < positions.length) {
            const base = positions[first] & ~(BATCH - 1);
            let end = first, omit = 0xff;
            while (end >= 0 && end < positions.length && (positions[end] & ~(BATCH - 1)) === base) {
                omit &= ~(1 << (positions[end] - base));
                end += step;
            }
            const request = base | (omit << 16);
            await this.#use(this.#kit.reader);
            const status = await this.#step(READ_RESCUE, request);
            if (base >= BOOT && base < MAIN && status.pb) throw new Error('ECC correction in device identity data');
            const bytes = await this.#rom.read(READBACK, BLOCK * Math.abs(end - first));
            if (status.pb) {
                await this.#step(READ_RESCUE, request);
                if (!equal(bytes, await this.#rom.read(READBACK, bytes.length)))
                    throw new Error(`Unstable corrected NAND data at index ${base}`);
            }
            const low = descending ? end + 1 : first;
            for (let i = first; i !== end; i += step) {
                const offset = (i - low) * BLOCK;
                yield [i, bytes.subarray(offset, offset + BLOCK)];
            }
            first = end;
        }
    }

    async #boot() {
        let first;
        for await (const [i, block] of this.#blocks(BOOT_POSITIONS)) {
            if (i === 0) first = block;
            else if (!equal(block, BLANK)) throw new Error('Unexpected data after the SPL');
        }
        return first;
    }

    async #matchKernel(start, kernel) {
        const positions = goodBlocks(start, await this.#scan(start), 0, kernel.length);
        if (positions.length * BLOCK < kernel.length) return false;
        for await (const [i, block] of this.#blocks(positions)) {
            const offset = i * BLOCK;
            const bytes = kernel.subarray(offset, offset + BLOCK);
            if (!equal(bytes, block.subarray(0, bytes.length))) return false;
        }
        this.#prefix = await hash(kernel.subarray(0, BLOCK));
        this.#slot = start === MAIN ? 1 : 2;
        return true;
    }

    async #process(pair, verify) {
        const text = `${verify ? 'Verifying' : 'Restoring'} ${pair.name}`;
        let done = 0;
        this.#progress(text, 0, pair.total);
        // Write the filesystem before the kernel and each header last.
        // Verification independently reads both images in boot order.
        for (let n = 0; n < pair.parts.length; ++n) {
            const part = pair.parts[verify ? n : pair.parts.length - 1 - n];
            for await (const [i, block] of this.#blocks(part.positions, !verify)) {
                const logical = pair.start + part.offset + i;
                const data = target(pair, logical);
                if (!equal(block, data)) {
                    if (verify) throw new Error(`${pair.name} independent readback failed at block ${part.offset + i}`);
                    if (logical === pair.start && pair.slot === this.#slot) throw new Error('Kernel identity changed');
                    await this.#use(pair.writer);
                    await this.#write(part.positions[i], data, await hash(block));
                    ++part.written;
                }
                if (++done % BATCH === 0 || done === pair.total) this.#progress(text, done, pair.total);
            }
        }
    }

    async #preflight() {
        const kit = this.#kit;
        this.#progress('Identifying the Disc. No NAND writes.');
        await this.#rom.bootstrap(kit.ddr);
        const first = await this.#boot();
        this.#bootHash = await hash(first);
        const state = await classify(first, kit);
        this.#bootNeeded = state !== 'factory';
        if (state === 'interrupted' && !await this.#matchKernel(MAIN, kit.main_kernel) &&
            !await this.#matchKernel(0, kit.kernel))
            throw new Error('Interrupted SPL without a matching stock kernel. Cannot establish the Disc layout.');
        const summary = [`NAND ${this.#chip.toString(16).padStart(4, '0')} · initial SPL: ${state} · next boot: ${FLAGS[this.#flag]}`];
        this.#progress('Checking bad blocks and available space.');
        for (const pair of this.#pairs) {
            const markers = await this.#scan(pair.start);
            pair.parts = [];
            pair.total = 0;
            for (const [label, offset, data] of [['kernel', 0, pair.kernel], ['filesystem', KERNEL, pair.root]]) {
                const positions = goodBlocks(pair.start, markers, offset, data.length);
                if (positions.length * BLOCK < data.length)
                    throw new Error(`Not enough good NAND blocks for ${pair.name} ${label}`);
                pair.parts.push({offset, positions, written: 0});
                pair.total += positions.length;
            }
            let bad = 0;
            for (let byte of markers) for (; byte; byte &= byte - 1) ++bad;
            summary.push(`${pair.name}: ${bad} bad blocks skipped.`);
        }
        for (const start of this.#maps.keys()) await this.#scan(start);
        if (this.#flag === 2) summary.push('Warning: Recovery is pending. The stock updater may run on reboot.');
        return summary;
    }

    async #write(index, data, before) {
        // struct approval, little endian, immediately after the 64-byte mailbox.
        const bytes = new Uint8Array(144);
        const view = new DataView(bytes.buffer);
        view.setUint32(0, index, true);
        view.setUint32(4, ~index, true);
        view.setUint32(8, this.#flag, true);
        bytes.set(before, 12);
        bytes.set(await hash(data), 44);
        bytes.set(this.#bootHash, 76);
        if (this.#slot) bytes.set(this.#prefix, 108);
        view.setUint32(140, this.#slot, true);
        await this.#rom.sendBlock(data);
        await this.#rom.load(BASE + 64, bytes);
        this.#mayHaveWritten = true;
        await this.#step(WRITE_RESCUE, index);
        if (!equal(await this.#rom.read(READBACK, BLOCK), data))
            throw new Error(`USB verification failed at rescue index ${index}`);
    }

    async restore(report) {
        if (this.#started) throw new Error('Rescue session already used');
        this.#started = true;
        const summary = await this.#preflight();
        report(summary.join('\n'));
        for (const pair of this.#pairs) {
            if (pair.start === MAIN) await this.#scan(pair.start);
            await this.#process(pair, false);
            await this.#scan(pair.start);
            const [kernel, root] = pair.parts;
            if (kernel.written || root.written || this.#bootNeeded) {
                await this.#process(pair, true);
                await this.#scan(pair.start);
            }
            summary.push(`${pair.name}: ${kernel.written} kernel and ${root.written} filesystem blocks written.`);
        }
        this.#progress('Verifying the SPL. Keep USB connected.');
        if (!equal(await hash(await this.#boot()), this.#bootHash)) throw new Error('SPL changed during rescue');
        if (this.#bootNeeded) {
            this.#progress('Writing the factory SPL. Keep USB connected.');
            await this.#use(this.#kit.writer);
            const stock = this.#kit.boot.subarray(0, BLOCK);
            await this.#write(BOOT, stock, this.#bootHash);
            if (!equal(await this.#boot(), stock)) throw new Error('Independent SPL readback failed');
        }
        this.#verified = true;
        report(summary.join('\n'));
        this.#progress('Images verified. Requesting reboot…');
        await this.#step(REBOOT_RESCUE, this.#flag);
        return this.#mayHaveWritten;
    }
}
