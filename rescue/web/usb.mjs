// SPDX-License-Identifier: GPL-3.0-or-later
// DISC X2000 mask ROM. The caller authenticates the kit and enforces the NAND allowlist.
export const BASE = 0xb2401000, ENTRY = 0xb2401800, READBACK = 0xa0400000;
export const READ_RESCUE = 0x52534352, WRITE_RESCUE = 0x52534357;
const INCOMING = 0xa0600000, BLOCK = 128 << 10, BOOT = 264, MAIN = 280, END = 1368;
const SRAM_END = 0xb2404000, CHUNK = 16 << 10;
const SAMPLE = 0, REQUEST = 0x31514552, DONE = 0x314e4f44, MESSAGE = 64;
const PLAY = 1 << 15, KEYS = 7 << 13;
const FLAGS = ['', 'ota:kernel', 'ota:kernel2', 'ota:backup'];
const DISC = {vendorId: 0xa108, productId: 0xeaef};
const isDisc = d => d.vendorId === DISC.vendorId && d.productId === DISC.productId;
const isChip = n => Number.isInteger(n) && n > 0 && n < 0xffff;
const inWindow = (address, size, start, end) => Number.isInteger(address) && address >= start &&
    Number.isInteger(size) && size > 0 && address + size <= end;
const setup = (request, n) => ({requestType: 'vendor', recipient: 'device', request,
    value: n >>> 16, index: n & 0xffff});
const ERRORS = [
    'OK', 'invalid request', 'NAND I/O', 'unsupported or unreadable NAND',
    'NAND configuration/ECC disabled', 'uncorrectable ECC', 'bad physical block',
    'unexpected DISC partition table', 'unrecognized flag or extra data in block',
    'flag or chip changed', 'PLAY not held alone', 'unlock failed', 'erase failed',
    'program failed', 'readback mismatch', 'protection restore failed',
    'inconsistent bad-block marker', 'insufficient good Recovery blocks',
    'pending Recovery', 'no staged kernel for this chip and flag',
    'PLAY changed during boot selection', 'MainOS kernel SHA-256 mismatch',
    'Recovery kernel SHA-256 mismatch', 'insufficient good MainOS blocks',
    'SPL ECC not clean', 'NAND protection already off; power cycle first',
    'SPL is no longer stock', 'on-device Custom SPL hash mismatch', 'NAND ECC not clean',
    'Block changed since inspection', 'Block transfer SHA-256 mismatch',
    'boot changed or not eligible for stock restore', 'Stock kernel identity mismatch',
];

function input({status, data}, size) {
    if (status !== 'ok' || data?.byteLength !== size) throw new Error('Failed or short USB read');
    return new Uint8Array(data.buffer, data.byteOffset, size);
}

function output({status, bytesWritten}, size) {
    if (status !== 'ok' || bytesWritten !== size) throw new Error('Failed or short USB write');
}

function checkRequest(command, index, chip) {
    if (!isChip(chip) && !(chip === 0 && command === READ_RESCUE && index === BOOT))
        throw new Error('Invalid or missing NAND ID');
    if (Number.isInteger(index) && index >= 0 && index < END) {
        if (command === SAMPLE && FLAGS[index]) return;
        if (command === READ_RESCUE && index % 8 === 0) return;
        if (command === WRITE_RESCUE && (index <= BOOT || index >= MAIN)) return;
    }
    throw new Error('Invalid rescue request');
}

function reply(bytes, args) {
    const view = new DataView(bytes.buffer, bytes.byteOffset, MESSAGE);
    const word = i => view.getUint32(i * 4, true);
    if (word(0) !== DONE || args.some((n, i) => word(i + 1) !== n))
        throw new Error('Stale or incomplete SPL reply');
    const [, command, index, expected] = args;
    const pb = word(5), pe = word(6), held = word(7), bouncing = word(8);
    const chip = word(9), flag = word(10), erased = word(11), error = word(12);
    const detail = `NAND=${chip.toString(16).padStart(4, '0')} erase_attempted=${erased}`;
    const fail = why => { throw new Error(`SPL: ${why}; ${detail}`); };
    if (error) {
        let reason = ERRORS[error] ?? `error ${error}`;
        if (error === 28) reason += ` at page ${bouncing >>> 8} C0=0x${(bouncing & 255).toString(16).padStart(2, '0')}`;
        fail(reason);
    }
    if (erased !== Number(command === WRITE_RESCUE)) fail('Invalid erase acknowledgement');
    if (!FLAGS[flag] || (command === SAMPLE && flag !== index)) fail('Invalid flag reply');
    if (((held | bouncing) & ~KEYS) || (held & bouncing)) fail('Invalid button state');
    if (command === SAMPLE) {
        // SAMPLE never touches NAND. Stable keys must agree with the final active-low GPIO read.
        if (chip || held !== (~pb & KEYS & ~bouncing)) fail('Invalid GPIO sample');
    } else {
        if (!isChip(chip) || (expected && chip !== expected)) fail('Unexpected NAND ID');
        // For rescue I/O pb is an ECC block mask, pe a corrected page count. A writer
        // may accumulate two reads, including a clean second read (pb=0, pe>0).
        if (command === READ_RESCUE) {
            let count = 0;
            for (let bits = pb; bits; bits &= bits - 1) ++count;
            if (pb > 255 || pe < count || pe > count * 64) fail('Invalid read ECC status');
        } else {
            if (pb > 1 || pe < 2 * pb || pe > (pb + 1) * 64) fail('Invalid write ECC status');
            if (index === BOOT && (held !== PLAY || bouncing || pb || pe)) fail('Unsafe boot write reply');
        }
    }
    const selected = FLAGS[held & PLAY ? 2 : flag];
    for (let i = 0; i < 12; ++i)
        if (bytes[52 + i] !== (selected.charCodeAt(i) || 0)) fail('PLAY/flag decision mismatch');
    return {pb, pe, held, bouncing, chip, flag, erased};
}

export class WebRom {
    #device;
    #stop = new AbortController();
    #busy = false;
    #closed;
    #disconnect = event => {
        if (event.device === this.#device) this.close(new Error('DISC disconnected'));
    };

    constructor(device) {
        this.#device = device;
        navigator.usb.addEventListener('disconnect', this.#disconnect);
    }

    get signal() {
        return this.#stop.signal;
    }

    static async open() {
        const usb = navigator.usb;
        if (!usb) throw new Error('WebUSB unavailable. Use Chrome in a secure context.');
        const device = await usb.requestDevice({filters: [DISC]});
        if (!isDisc(device) || device.opened) throw new Error('Expected an unopened DISC in mask ROM');
        const rom = new WebRom(device);
        await rom.#run(async () => {
            const devices = (await rom.#wait(() => usb.getDevices())).filter(isDisc);
            if (devices.length !== 1 || devices[0] !== device) throw new Error('Expected exactly one authorized DISC');
            // close() cannot interrupt a pending WebUSB state change. If it
            // completes after our timeout, release the device then as well.
            const configure = action => rom.#wait(async () => {
                try {
                    await action();
                } finally {
                    if (rom.#stop.signal.aborted && device.opened) await device.close();
                }
            });
            await configure(() => device.open());
            if (!device.configuration) await configure(() => device.selectConfiguration(1));
            const iface = device.configuration.interfaces.find(i => i.interfaceNumber === 0);
            const endpoints = iface?.alternate.endpoints;
            if (endpoints?.length !== 2 || !['in', 'out'].every(direction => endpoints.some(e =>
                e.direction === direction && e.type === 'bulk' && e.endpointNumber === 1)))
                throw new Error('Unsupported DISC USB endpoints');
            await configure(() => device.claimInterface(0));
            const cpu = input(await rom.#wait(() => device.controlTransferIn(setup(0, 0), 5), 1000), 5);
            if (String.fromCharCode(...cpu) !== 'X2000') throw new Error('Unexpected mask-ROM CPU identity');
        });
        return rom;
    }

    async close(reason = new Error('DISC session closed')) {
        if (!this.#closed) {
            navigator.usb.removeEventListener('disconnect', this.#disconnect);
            this.#stop.abort(reason);
            // WebUSB close releases claims and cancels outstanding transfers.
            this.#closed = this.#device.close().catch(() => {});
        }
        await this.#closed;
    }

    async #run(action) {
        this.#stop.signal.throwIfAborted();
        if (this.#busy) throw new Error('DISC transaction already in progress');
        this.#busy = true;
        try {
            return await action();
        } catch (error) {
            await this.close(error);
            throw error;
        } finally {
            this.#busy = false;
        }
    }

    // WebUSB has no per-transfer timeout. A failure invalidates the entire session;
    // never allow a late completion to resume an interrupted command.
    #wait(action, ms = 5000, message = 'USB timed out') {
        const signal = this.#stop.signal;
        signal.throwIfAborted();
        return new Promise((resolve, reject) => {
            const abort = () => finish(reject, signal.reason);
            const timer = setTimeout(() => action ? finish(reject, new Error(message)) : finish(resolve), ms);
            function finish(done, value) {
                clearTimeout(timer);
                signal.removeEventListener('abort', abort);
                done(value);
            }
            signal.addEventListener('abort', abort);
            if (action) action().then(value => finish(resolve, value), error => finish(reject, error));
        });
    }

    async #control(request, value) {
        output(await this.#wait(() => this.#device.controlTransferOut(setup(request, value))), 0);
    }

    async #window(address, size) {
        await this.#control(1, address);
        await this.#control(2, size);
    }

    // Keep individual bulk requests within the Android 16 KiB USB limit. Set the
    // ROM window for each chunk so even a short final packet ends that transaction.
    async #read(address, size) {
        const result = size > CHUNK ? new Uint8Array(size) : null;
        for (let offset = 0; offset < size; offset += CHUNK) {
            const n = Math.min(CHUNK, size - offset);
            await this.#window(address + offset, n);
            const data = input(await this.#wait(() => this.#device.transferIn(1, n)), n);
            if (!result) return data;
            result.set(data, offset);
        }
        return result;
    }

    async #transfer(address, bytes) {
        for (let offset = 0; offset < bytes.length; offset += CHUNK) {
            const chunk = bytes.subarray(offset, offset + CHUNK);
            const at = address + offset;
            await this.#window(at, chunk.length);
            output(await this.#wait(() => this.#device.transferOut(1, chunk)), chunk.length);
        }
        const check = await this.#read(address, bytes.length);
        for (let i = 0; i < check.length; ++i)
            if (check[i] !== bytes[i]) throw new Error(`USB transfer mismatch at 0x${(address + i).toString(16)}`);
    }

    async read(address, size) {
        if (!inWindow(address, size, BASE, SRAM_END) && !inWindow(address, size, READBACK, READBACK + 8 * BLOCK))
            throw new Error('Outside rescue read window');
        return this.#run(() => this.#read(address, size));
    }

    async load(address, bytes) {
        if (!(bytes instanceof Uint8Array) || !inWindow(address, bytes.length, BASE, SRAM_END))
            throw new Error('Outside X2000 SRAM window');
        return this.#run(() => this.#transfer(address, bytes));
    }

    async bootstrap(ddr) {
        if (!(ddr instanceof Uint8Array) || ddr.length <= ENTRY - BASE || ddr.length > SRAM_END - BASE)
            throw new Error('Invalid DDR bootstrap');
        return this.#run(async () => {
            await this.#transfer(BASE, ddr);
            await this.#control(4, ENTRY);
            await this.#wait(null, 2000);
        });
    }

    async sendBlock(bytes) {
        if (!(bytes instanceof Uint8Array) || bytes.length !== BLOCK) throw new Error('Expected one 128 KiB block');
        return this.#run(() => this.#transfer(INCOMING, bytes));
    }

    async #step(command, index, chip) {
        checkRequest(command, index, chip);
        const nonce = crypto.getRandomValues(new Uint32Array(1))[0];
        const args = [nonce, command, index, chip];
        const bytes = new Uint8Array(MESSAGE);
        const view = new DataView(bytes.buffer);
        [REQUEST, ...args].forEach((value, i) => view.setUint32(i * 4, value, true));
        await this.#transfer(BASE, bytes);
        await this.#control(4, ENTRY);
        const delay = command === SAMPLE ? 10 : command === READ_RESCUE ? 120 : index === BOOT ? 2000 : 250;
        await this.#wait(null, delay);
        return reply(await this.#read(BASE, MESSAGE), args);
    }

    async step(command, index, chip) {
        return this.#run(() => this.#step(command, index, chip));
    }

    async waitForPlay(flag, chip) {
        return this.#run(() => this.#wait(async () => {
            let released = false, previous, repeats = 0;
            for (;;) {
                const {held, bouncing, pe} = await this.#step(SAMPLE, flag, chip);
                const state = held | (pe >>> 31);
                repeats = bouncing ? 0 : previous === state ? repeats + 1 : 1;
                previous = state;
                if (repeats >= 4) {
                    if (!held) released = true;
                    else if (released && held === PLAY) return;
                    else released = false;
                }
                await this.#wait(null, 70);
            }
        }, 60000, 'Button test timed out; no write requested'));
    }
}
