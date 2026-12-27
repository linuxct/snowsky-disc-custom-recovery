// SPDX-License-Identifier: AGPL-3.0-or-later
import {BASE, ENTRY, READBACK, READ_RESCUE, WRITE_RESCUE} from './usb.mjs';
import {hash, hexHash} from './kit.mjs';

// Probe indices, not raw NAND addresses. Boot blocks 1..15 are read-only.
const BLOCK = 128 << 10, BATCH = 8, BOOT = 264, MAIN = 280, KERNEL = 64;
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
    #phase = 'new';
    #phrase;

    constructor(rom, kit, progress) {
        this.#rom = rom;
        this.#kit = kit;
        this.#progress = progress;
        this.#pairs = [{name: 'Recovery', start: 0, count: BOOT, slot: 2,
            kernel: kit.kernel, root: kit.rootfs, writer: kit.writer}];
        if (kit.mainos) this.#pairs.push({name: 'MainOS', start: MAIN, count: 1088, slot: 1,
            kernel: kit.main_kernel, root: kit.main_rootfs, writer: kit.main_writer});
        this.#phrase = kit.mainos ? 'RESTORE DISC AND MAINOS' : 'RESTORE DISC';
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

    async *#blocks(start, count, identity = false) {
        for (let base = start; base < start + count; base += BATCH) {
            const status = await this.#step(READ_RESCUE, base);
            if (identity && status.pb) throw new Error('ECC correction in device identity data');
            const bytes = await this.#rom.read(READBACK, BLOCK * BATCH);
            if (status.pb) {
                await this.#step(READ_RESCUE, base);
                if (!equal(bytes, await this.#rom.read(READBACK, BLOCK * BATCH)))
                    throw new Error(`Unstable corrected NAND data at index ${base}`);
            }
            for (let i = 0; i < BATCH && base + i < start + count; ++i)
                yield [base + i, bytes.subarray(i * BLOCK, (i + 1) * BLOCK)];
        }
    }

    async #boot() {
        let first;
        for await (const [i, block] of this.#blocks(BOOT, MAIN - BOOT, true)) {
            if (i === BOOT) first = block;
            else if (!equal(block, BLANK)) throw new Error('Unexpected data after the SPL');
        }
        return first;
    }

    async #matchKernel(start, kernel) {
        for await (const [i, block] of this.#blocks(start, Math.ceil(kernel.length / BLOCK), true)) {
            const offset = (i - start) * BLOCK;
            const bytes = kernel.subarray(offset, offset + BLOCK);
            if (!equal(bytes, block.subarray(0, bytes.length))) return false;
        }
        this.#prefix = await hash(kernel.subarray(0, BLOCK));
        this.#slot = start === MAIN ? 1 : 2;
        return true;
    }

    async #compare(pair, verify) {
        const changes = new Map();
        const text = `${verify ? 'Verifying' : 'Inspecting'} ${pair.name}`;
        this.#progress(text, 0, pair.count);
        for await (const [i, block] of this.#blocks(pair.start, pair.count)) {
            if (!equal(block, target(pair, i))) {
                if (verify) throw new Error(`${pair.name} independent readback failed at block ${i - pair.start}`);
                if (i === pair.start && pair.slot === this.#slot) throw new Error('Kernel identity changed');
                changes.set(i, await hash(block));
            }
            if ((i + 1) % BATCH === 0) this.#progress(text, i + 1 - pair.start, pair.count);
        }
        return changes;
    }

    async inspect() {
        if (this.#phase !== 'new') throw new Error('Start a new inspection');
        this.#phase = 'inspecting';
        const kit = this.#kit;
        this.#progress('Identifying the Disc. No NAND writes.');
        await this.#rom.bootstrap(kit.ddr);
        await this.#rom.load(ENTRY, kit.reader);
        const first = await this.#boot();
        this.#bootHash = await hash(first);
        const state = await classify(first, kit);
        this.#bootNeeded = state !== 'factory';
        if (state === 'interrupted' && !await this.#matchKernel(MAIN, kit.main_kernel) &&
            !await this.#matchKernel(0, kit.kernel))
            throw new Error('Interrupted SPL without a matching stock kernel. Cannot establish the Disc layout.');
        const summary = [`NAND ${this.#chip.toString(16).padStart(4, '0')} · ${state} SPL · next boot: ${FLAGS[this.#flag]}`];
        let changed = this.#bootNeeded;
        for (const pair of this.#pairs) {
            pair.changes = await this.#compare(pair, false);
            const kernels = [...pair.changes.keys()].filter(i => i < pair.start + KERNEL).length;
            summary.push(`${pair.name}: ${kernels} kernel and ${pair.changes.size - kernels} filesystem blocks to replace.`);
            if (pair.changes.size) changed = true;
        }
        summary.push(this.#bootNeeded ? 'The factory SPL will be written last.' : 'The factory SPL already matches.');
        if (this.#flag === 2) summary.push('Warning: Recovery is pending. The stock updater may run on restart.');
        this.#phase = changed ? 'ready' : 'done';
        return {summary: summary.join('\n'), phrase: changed ? this.#phrase : null};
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
        await this.#step(WRITE_RESCUE, index);
        if (!equal(await this.#rom.read(READBACK, BLOCK), data))
            throw new Error(`USB verification failed at rescue index ${index}`);
    }

    async #arm(name, writer) {
        this.#progress(`Release all buttons, then hold PLAY alone to restore ${name}.`);
        await this.#rom.waitForPlay(this.#flag, this.#chip);
        await this.#rom.load(ENTRY, writer);
    }

    async restore(phrase) {
        if (this.#phase !== 'ready' || phrase !== this.#phrase) throw new Error('Restore not authorized');
        // Consume authorization once, including on an exception or disconnect.
        this.#phase = 'armed';
        for (const pair of this.#pairs) {
            const changes = pair.changes;
            if (changes.size) {
                await this.#arm(pair.name, pair.writer);
                const message = `Restoring ${pair.name}. Release PLAY. Keep USB connected.`;
                this.#progress(message, 0, changes.size);
                let done = 0;
                // Descending: filesystem superblock last, kernel header last of all.
                for (const i of [...changes.keys()].reverse()) {
                    await this.#write(i, target(pair, i), changes.get(i));
                    this.#progress(message, ++done, changes.size);
                }
                await this.#rom.load(ENTRY, this.#kit.reader);
            }
            await this.#compare(pair, true);
        }
        this.#progress('Checking the SPL again. Keep USB connected.');
        if (!equal(await hash(await this.#boot()), this.#bootHash)) throw new Error('SPL changed during rescue');
        if (this.#bootNeeded) {
            await this.#arm('the factory SPL', this.#kit.writer);
            this.#progress('Writing the SPL. Keep PLAY held and USB connected.');
            const stock = this.#kit.boot.subarray(0, BLOCK);
            await this.#write(BOOT, stock, this.#bootHash);
            await this.#rom.load(ENTRY, this.#kit.reader);
            if (!equal(await this.#boot(), stock)) throw new Error('Independent SPL readback failed');
        }
        this.#phase = 'done';
    }
}
