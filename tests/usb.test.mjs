// SPDX-License-Identifier: GPL-3.0-or-later
import test from 'node:test';
import assert from 'node:assert/strict';
import {setImmediate} from 'node:timers/promises';
import {WebRom, BASE, ENTRY, READBACK, READ_RESCUE, REBOOT_RESCUE, SCAN_RESCUE, WRITE_RESCUE} from '../rescue/web/usb.mjs';

const CHIP = 0xc8d2, PLAY = 0x8000, BLOCK = 131072;
const ok = bytesWritten => ({status: 'ok', bytesWritten});
function incoming(bytes) {
    // WebUSB returns DataViews, not necessarily occupying the entire buffer.
    const buffer = new Uint8Array(bytes.length + 3);
    buffer.set(bytes, 1);
    return {status: 'ok', data: new DataView(buffer.buffer, 1, bytes.length)};
}

function fixture(t) {
    t.mock.timers.enable({apis: ['setTimeout']});
    const tick = async ms => {
        await setImmediate();
        t.mock.timers.tick(ms);
        await setImmediate();
    };
    const usb = new EventTarget();
    const endpoints = ['in', 'out'].map(direction => ({direction, type: 'bulk', endpointNumber: 1}));
    const memory = new Map();
    let address, length;
    const device = {
        vendorId: 0xa108, productId: 0xeaef, starts: 0,
        async open() { this.opened = true; },
        async close() { this.opened = false; },
        async selectConfiguration(value) {
            assert.equal(value, 1);
            this.configuration = {interfaces: [{interfaceNumber: 0, alternate: {endpoints}}]};
        },
        async claimInterface(n) { this.claim = n; },
        async controlTransferIn(setup, n) {
            assert.equal(this.claim, 0);
            assert.equal(n, 5);
            assert.deepEqual(setup, {request: 0, recipient: 'device', requestType: 'vendor', value: 0, index: 0});
            return incoming(new TextEncoder().encode('X2000'));
        },
        async controlTransferOut({request, value, index, requestType, recipient}) {
            assert.equal(requestType, 'vendor');
            assert.equal(recipient, 'device');
            const n = value * 65536 + index;
            if (request === 1) address = n;
            else if (request === 2) length = n;
            else {
                assert.equal(request, 4);
                assert.equal(n, ENTRY);
                ++this.starts;
                this.probe?.(new DataView(memory.get(BASE).buffer));
            }
            return ok(0);
        },
        async transferOut(endpoint, bytes) {
            assert.equal(endpoint, 1);
            assert.equal(length, bytes.length);
            assert.ok(length <= 16384);
            memory.set(address, bytes.slice());
            return ok(length);
        },
        async transferIn(endpoint, n) {
            assert.equal(endpoint, 1);
            assert.equal(n, length);
            const bytes = memory.get(address);
            assert.equal(bytes.length, n);
            return incoming(bytes);
        },
    };
    usb.requestDevice = async options => { usb.options = options; return device; };
    usb.getDevices = async () => [device, {vendorId: 0xa108, productId: 1}];
    navigator.usb = usb;
    t.after(() => { delete navigator.usb; });
    return {usb, device, memory, endpoints, tick};
}

function respond(view, held = 0, bouncing = 0, pe = 0) {
    assert.equal(view.getUint32(0, true), 0x31514552);
    const command = view.getUint32(8, true);
    const flag = command ? 1 : view.getUint32(12, true);
    view.setUint32(0, 0x314e4f44, true);
    const fields = [command ? 0 : 0xe000 ^ held, pe, held, bouncing, command ? CHIP : 0,
        flag, Number(command === WRITE_RESCUE), 0];
    fields.forEach((value, i) => view.setUint32(20 + 4 * i, value, true));
    const selected = ['', 'ota:kernel', 'ota:kernel2', 'ota:backup'][held & PLAY ? 2 : flag];
    new Uint8Array(view.buffer, 52).set(new TextEncoder().encode(selected));
}

test('chooser is synchronous with click; multiple authorized DISCs are never opened', async t => {
    const {usb, device} = fixture(t);
    usb.getDevices = async () => [device, {...device}];
    const pending = WebRom.open();
    assert.deepEqual(usb.options, {filters: [{vendorId: 0xa108, productId: 0xeaef}]});
    await assert.rejects(pending, /exactly one/);
    assert.ok(!device.opened);
    device.productId++;
    await assert.rejects(WebRom.open(), /DISC/);
});

test('unsupported endpoints and wrong CPU release the device', async t => {
    const {device, endpoints} = fixture(t);
    endpoints[0].type = 'interrupt';
    await assert.rejects(WebRom.open(), /endpoints/);
    assert.equal(device.opened, false);
    endpoints[0].type = 'bulk';
    device.controlTransferIn = async () => incoming(new TextEncoder().encode('X1000'));
    await assert.rejects(WebRom.open(), /CPU/);
    assert.equal(device.opened, false);
});

test('bootstrap waits after verified START1; SRAM and incoming block cannot cross windows', async t => {
    const {device, memory, tick} = fixture(t);
    const rom = await WebRom.open();
    const ddr = new Uint8Array(8056).fill(42);
    let done = false;
    const pending = rom.bootstrap(ddr).then(() => { done = true; });
    await tick(1999);
    assert.equal(device.starts, 1);
    assert.deepEqual(memory.get(BASE), ddr);
    assert.equal(done, false);
    await tick(1);
    await pending;
    await assert.rejects(rom.load(ENTRY, new Uint8Array(0x2801)), /SRAM/);
    await assert.rejects(rom.load(BASE - 1, ddr), /SRAM/);
    await assert.rejects(rom.sendBlock(ddr), /128/);
    await assert.rejects(rom.read(READBACK + BLOCK * 8 - 1, 2), /window/);
    const block = Uint8Array.from({length: BLOCK}, (_, i) => i >>> 14);
    await rom.sendBlock(block);
    for (let i = 0; i < BLOCK; i += 16384) memory.set(READBACK + i, memory.get(0xa0600000 + i));
    assert.deepEqual(await rom.read(READBACK, BLOCK), block);
    await rom.close();
});

for (const [label, fault, message] of [
    ['short OUT', d => { d.transferOut = async () => ok(63); }, /short USB write/],
    ['short IN', d => { d.transferIn = async () => incoming(new Uint8Array(63)); }, /short USB read/],
    ['control stall', d => { d.controlTransferOut = async () => ({status: 'stall', bytesWritten: 0}); }, /USB write/],
    ['mismatched readback', d => { d.transferIn = async () => incoming(new Uint8Array(64)); }, /mismatch/],
]) test(`${label} prevents START1 and invalidates the session`, async t => {
    const {device} = fixture(t);
    const rom = await WebRom.open();
    fault(device);
    await assert.rejects(rom.step(WRITE_RESCUE, 0, CHIP), message);
    await assert.rejects(rom.step(WRITE_RESCUE, 0, CHIP), message);
    assert.equal(device.starts, 0);
    assert.equal(device.opened, false);
});

test('only the first aligned boot read may use wildcard ID', async t => {
    const {device, tick} = fixture(t);
    for (const args of [[READ_RESCUE, 0, 0], [WRITE_RESCUE, 264, 0], [0, 1, 0],
        [READ_RESCUE, 273, CHIP], [WRITE_RESCUE, 265, CHIP], [WRITE_RESCUE, 1368, CHIP],
        [SCAN_RESCUE, 264, CHIP], [SCAN_RESCUE, 0, 0], [SCAN_RESCUE, 288, CHIP],
        [REBOOT_RESCUE, 1, 0], [REBOOT_RESCUE, 0, CHIP], [REBOOT_RESCUE, 4, CHIP],
        [READ_RESCUE, (2 << 16) | 264, CHIP], [READ_RESCUE, 255 << 16, CHIP],
        [WRITE_RESCUE, 2, 0xffff], [READ_RESCUE, 8, 65536], [1, 0, CHIP]]) {
        const rom = await WebRom.open();
        await assert.rejects(rom.step(...args), /NAND ID|request/);
    }
    assert.equal(device.starts, 0);
    const rom = await WebRom.open();
    device.probe = view => {
        assert.equal(view.getUint32(8, true), 0x52534352);
        assert.equal(view.getUint32(12, true), 264);
        assert.equal(view.getUint32(16, true), 0);
        respond(view);
    };
    const result = rom.step(READ_RESCUE, 264, 0);
    await tick(120);
    assert.deepEqual(await result, {pb: 0, pe: 0, held: 0, bouncing: 0, chip: CHIP, flag: 1, erased: 0});
    await rom.close();
});

for (const [label, offset, value, reason] of [
    ['stale nonce', 4, null, /Stale/], ['wrong index', 12, 41, /Stale/],
    ['bad ECC mask', 20, 2, /ECC/], ['unknown keys', 28, 1, /button/],
    ['changed chip', 36, CHIP + 1, /NAND ID/], ['invalid flag', 40, 4, /flag/],
    ['missing erase', 44, 0, /erase/], ['invalid padding', 63, 1, /decision/],
    ['failed program', 48, 13, /program failed.*erase_attempted=1/],
]) test(`uncertain write stops on ${label} without retry`, async t => {
    const {device, tick} = fixture(t);
    const rom = await WebRom.open();
    device.probe = view => {
        respond(view);
        if (offset === 63) view.setUint8(offset, value);
        else view.setUint32(offset, value ?? ~view.getUint32(offset, true), true);
    };
    const rejected = assert.rejects(rom.step(WRITE_RESCUE, 280, CHIP), reason);
    await tick(250);
    await rejected;
    assert.equal(device.starts, 1);
    assert.equal(device.opened, false);
});

test('reboot must acknowledge the preserved boot selector without an erase', async t => {
    const {device, tick} = fixture(t);
    const rom = await WebRom.open();
    device.probe = view => {
        assert.equal(view.getUint32(8, true), 0x52534342);
        assert.equal(view.getUint32(16, true), CHIP);
        respond(view);
    };
    const pending = rom.step(REBOOT_RESCUE, 1, CHIP);
    await tick(20);
    assert.equal((await pending).erased, 0);
    const stale = assert.rejects(rom.step(REBOOT_RESCUE, 2, CHIP), /reboot acknowledgement/);
    await tick(20);
    await stale;
    assert.equal(device.opened, false);
});

test('a sparse read cannot report a correction outside its packed payload', async t => {
    const {device, tick} = fixture(t);
    const rom = await WebRom.open();
    device.probe = view => respond(view);
    const scan = rom.step(SCAN_RESCUE, 280, CHIP);
    await tick(600);
    assert.equal((await scan).erased, 0);
    device.probe = view => {
        respond(view, 0, 0, 1);
        view.setUint32(20, 2, true);
    };
    const failed = assert.rejects(rom.step(READ_RESCUE, (0xfe << 16) | 280, CHIP), /ECC/);
    await tick(120);
    await failed;
    assert.equal(device.opened, false);
});

test('disconnect aborts a pending boot write immediately; late replies cannot reopen it', async t => {
    const {device, usb, tick} = fixture(t);
    const rom = await WebRom.open();
    device.probe = view => respond(view, PLAY);
    const pending = rom.step(WRITE_RESCUE, 264, CHIP);
    await tick(250);
    assert.equal(device.starts, 1);
    usb.dispatchEvent(Object.assign(new Event('disconnect'), {device}));
    await assert.rejects(pending, /disconnected/);
    await tick(2000);
    await assert.rejects(rom.step(WRITE_RESCUE, 264, CHIP), /disconnected/);
    assert.equal(device.starts, 1);
});

test('timed out CPU transfer closes the claim', async t => {
    const {device, tick} = fixture(t);
    device.controlTransferIn = () => new Promise(() => {});
    const rejected = assert.rejects(WebRom.open(), /timed out/);
    await tick(1000);
    await rejected;
    assert.equal(device.opened, false);
});

test('verified SPL write completes without a button sample or second authorization', async t => {
    const {device, tick} = fixture(t);
    const rom = await WebRom.open();
    device.probe = view => respond(view);
    const pending = rom.step(WRITE_RESCUE, 264, CHIP);
    await tick(2000);
    const result = await pending;
    assert.equal(result.held, 0);
    assert.equal(result.erased, 1);
    assert.equal(device.starts, 1);
    await rom.close();
});
