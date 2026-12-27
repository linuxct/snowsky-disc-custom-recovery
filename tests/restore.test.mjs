// SPDX-License-Identifier: AGPL-3.0-or-later
import assert from 'node:assert/strict';
import {test} from 'node:test';
import {createHash} from 'node:crypto';
import {Rescue, classify} from '../rescue/web/restore.mjs';
import {prepare} from '../rescue/web/kit.mjs';
import {BASE, ENTRY, READBACK, READ_RESCUE, WRITE_RESCUE} from '../rescue/web/usb.mjs';

const BLOCK = 131072, BOOT = 264, MAIN = 280;
const erased = new Uint8Array(BLOCK).fill(255);
const digest = value => new Uint8Array(createHash('sha256').update(value).digest());
const hex = value => createHash('sha256').update(value).digest('hex');
const image = value => new Uint8Array(BLOCK).fill(value);

// Model the wire contract independently of the browser's block mapping. Check the
// exact approval offsets and one-way transition to the scoped writer for every erase.
class Device {
    chip = 0xc892;
    flag = 1;
    writes = [];
    reads = [];
    holds = [];
    blocks = new Map();
    batch = new Uint8Array(8 * BLOCK);
    async bootstrap(ddr) { assert.equal(ddr, this.kit.ddr); }
    async load(at, payload) {
        if (at === ENTRY) this.probe = payload;
        else {
            assert.equal(at, BASE + 64);
            assert.equal(payload.length, 144);
            this.approval = payload;
        }
    }
    async sendBlock(data) { this.incoming = data; }
    async waitForPlay(flag, chip) {
        assert.equal(chip, this.chip);
        assert.equal(flag, this.flag);
        assert.equal(this.probe, this.kit.reader);
        this.holds.push(this.writes.length);
    }
    async step(command, index, chip) {
        assert.equal(chip, this.reads.length ? 0xc892 : 0);
        if (command === READ_RESCUE) {
            assert.equal(this.probe, this.kit.reader);
            assert.equal(index % 8, 0);
            assert.ok(index >= 0 && index < 1368);
            this.reads.push(index);
            this.onRead?.(index);
            for (let i = 0; i < 8; ++i) this.batch.set(this.blocks.get(index+i) ?? erased, i * BLOCK);
        } else {
            assert.equal(command, WRITE_RESCUE);
            assert.ok(this.holds.length > 0);
            assert.ok(index <= BOOT || (index >= MAIN && index < 1368));
            assert.equal(this.probe, index >= MAIN ? this.kit.main_writer : this.kit.writer);
            const v = new DataView(this.approval.buffer);
            assert.equal(v.getUint32(0, true), index);
            assert.equal(v.getInt32(4, true), ~index);
            assert.equal(v.getUint32(8, true), this.flag);
            assert.deepEqual(this.approval.slice(12, 44), digest(this.blocks.get(index) ?? erased));
            assert.deepEqual(this.approval.slice(44, 76), digest(this.incoming));
            assert.deepEqual(this.approval.slice(76, 108), digest(this.blocks.get(BOOT) ?? erased));
            const slot = v.getUint32(140, true);
            if (slot) assert.deepEqual(this.approval.slice(108, 140), digest(this.blocks.get(slot === 1 ? MAIN : 0)));
            this.writes.push(index);
            this.blocks.set(index, this.incoming.slice());
            if (this.disconnect) throw new Error('device lost after erase');
            this.batch.set(this.incoming);
        }
        return {flag: this.flag, chip: this.chip, pb: index === this.corrected ? 1 : 0};
    }
    async read(at, n) {
        assert.equal(at, READBACK);
        return this.batch.slice(0, n);
    }
}

function setup(mainos = false) {
    const device = new Device();
    const boot = new Uint8Array(16 * BLOCK).fill(255);
    boot.fill(1, 0, 0x6000);
    const custom = boot.slice();
    custom[9] = 0x20;
    custom[15] = 0x24;
    custom[0x2940] ^= 1;
    const kit = device.kit = {chips: [device.chip], ddr: [0], reader: [1], writer: [2],
        mainos, boot, patched: hex(custom), kernel: image(3), rootfs: image(4), main_kernel: image(5)};
    if (mainos) Object.assign(kit, {main_writer: [6], main_rootfs: image(7)});
    device.blocks.set(BOOT, custom.slice(0, BLOCK));
    const rescue = new Rescue(device, kit, () => {});
    return {rescue, device, kit};
}

for (const mainos of [false, true]) test(`explicit scope, approvals, independent verification, SPL last: MainOS=${mainos}`, async () => {
    const {device, rescue, kit} = setup(mainos);
    device.flag = 2;
    device.blocks.set(263, image(9));
    device.blocks.set(1367, image(10));
    await assert.rejects(rescue.restore('RESTORE DISC'), /not authorized/);
    const report = await rescue.inspect();
    assert.match(report.summary, /pending/);
    assert.equal(device.reads.includes(1360), mainos);
    assert.deepEqual(device.writes, []);
    await assert.rejects(rescue.restore(mainos ? 'RESTORE DISC' : 'RESTORE DISC AND MAINOS'), /not authorized/);
    assert.deepEqual(device.holds, []);
    await rescue.restore(mainos ? 'RESTORE DISC AND MAINOS' : 'RESTORE DISC');
    assert.deepEqual(device.writes, mainos ? [263, 64, 0, 1367, 344, 280, BOOT] : [263, 64, 0, BOOT]);
    assert.deepEqual(device.holds, mainos ? [0, 3, 6] : [0, 3]);
    assert.deepEqual(device.blocks.get(BOOT), kit.boot.slice(0, BLOCK));
    assert.deepEqual(device.blocks.get(1367), mainos ? erased : image(10));
    assert.equal(device.reads.filter(i => i === 1360).length, mainos ? 2 : 0);
    assert.equal(device.reads.filter(i => i === 256).length, 2);
    await assert.rejects(rescue.restore(report.phrase), /not authorized/);
});

test('already stock needs no authorization or erase', async () => {
    const {device, rescue, kit} = setup();
    device.blocks.set(BOOT, kit.boot.slice(0, BLOCK));
    device.blocks.set(0, kit.kernel);
    device.blocks.set(64, kit.rootfs);
    assert.equal((await rescue.inspect()).phrase, null);
    await assert.rejects(rescue.restore('RESTORE DISC'), /not authorized/);
    assert.deepEqual(device.writes, []);
});

for (const [why, fault, message] of [
    ['E5B2', d => { d.chip = 0xe5b2; }, /E5B2/],
    ['unknown NAND', d => { d.chip = 0x1234; }, /not supported/],
    ['alternate layout', d => { d.blocks.get(BOOT)[0x5800] ^= 1; }, /Unknown SPL/],
    ['nonempty boot tail', d => d.blocks.set(279, image(0)), /after the SPL/],
    ['torn without anchor', d => d.blocks.delete(BOOT), /without a matching/],
    ['flag changed', d => { d.onRead = i => { if (i === 0) d.flag = 3; }; }, /selection changed/],
    ['bad final MainOS block', d => { d.onRead = i => { if (i === 1360) throw new Error('bad block'); }; }, /bad block/],
    ['identity ECC', d => { d.corrected = BOOT; }, /identity/],
    ['unstable data', d => {
        d.corrected = 0;
        d.onRead = i => { if (!i && d.reads.filter(x => !x).length > 1) d.blocks.set(0, image(8)); };
    }, /Unstable/],
]) test(`${why} fails before any write`, async () => {
    const {device, rescue} = setup(true);
    fault(device);
    await assert.rejects(rescue.inspect(), message);
    await assert.rejects(rescue.restore('RESTORE DISC AND MAINOS'), /not authorized/);
    assert.deepEqual(device.writes, []);
    assert.deepEqual(device.holds, []);
});

test('only a complete kernel anchors a known interruption, including Recovery if MainOS was lost', async () => {
    const {device, rescue, kit} = setup(true);
    device.blocks.get(BOOT).fill(255, 0x2000);
    device.blocks.set(0, kit.kernel);
    const report = await rescue.inspect();
    await rescue.restore(report.phrase);
    assert.deepEqual(device.writes, [64, 344, 280, BOOT]);
    const broken = kit.boot.slice(0, BLOCK);
    broken[300] ^= 1;
    broken.fill(255, 0x800);
    await assert.rejects(classify(broken, kit), /Unknown SPL/);
});

test('independent MainOS mismatch stops before SPL even if individual writes passed', async () => {
    const {device, rescue} = setup(true);
    const report = await rescue.inspect();
    device.onRead = i => { if (i === 1360) device.blocks.set(1367, image(1)); };
    await assert.rejects(rescue.restore(report.phrase), /independent readback/);
    assert.deepEqual(device.writes, [64, 0, 344, MAIN]);
});

test('no automatic or manual replay on lost erase acknowledgement', async () => {
    const {device, rescue} = setup();
    const report = await rescue.inspect();
    device.disconnect = true;
    await assert.rejects(rescue.restore(report.phrase), /device lost/);
    await assert.rejects(rescue.restore(report.phrase), /not authorized/);
    assert.deepEqual(device.writes, [64]);
});

test('corrupt or oversized firmware is rejected at download', async t => {
    const item = {size: 4, chunks: [hex(new Uint8Array(4))]};
    const files = Object.fromEntries(['ddr', 'reader', 'writer', 'boot', 'kernel', 'rootfs', 'main_kernel'].map(k => [k, item]));
    const get = t.mock.method(globalThis, 'fetch', async () => new Response(new Uint8Array([0, 1, 2, 3])));
    await assert.rejects(prepare({files}, false, () => {}), /SHA-256/);
    get.mock.mockImplementation(async () => new Response(new Uint8Array(5)));
    await assert.rejects(prepare({files}, false, () => {}), /Oversized/);
});
