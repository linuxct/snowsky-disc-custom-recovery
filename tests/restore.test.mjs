// SPDX-License-Identifier: AGPL-3.0-or-later
import assert from 'node:assert/strict';
import {test} from 'node:test';
import {createHash} from 'node:crypto';
import {Rescue, classify} from '../rescue/web/restore.mjs';
import {prepare} from '../rescue/web/kit.mjs';
import {BASE, ENTRY, READBACK, READ_RESCUE, REBOOT_RESCUE, SCAN_RESCUE, WRITE_RESCUE} from '../rescue/web/usb.mjs';

const BLOCK = 131072, BOOT = 264, MAIN = 280;
const erased = new Uint8Array(BLOCK).fill(255);
const digest = value => new Uint8Array(createHash('sha256').update(value).digest());
const hex = value => createHash('sha256').update(value).digest('hex');
const image = value => new Uint8Array(BLOCK).fill(value);

// Model the wire contract independently of the browser's block mapping. Check the
// exact approval offsets and selection of the scoped writer for every erase.
class Device {
    chip = 0xc892;
    flag = 1;
    writes = [];
    reboots = 0;
    reads = [];
    scans = [];
    bad = new Set();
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
    async step(command, index, chip) {
        assert.equal(chip, this.reads.length ? 0xc892 : 0);
        let pb = 0;
        assert.equal(this.reboots, 0, 'unexpected command after reboot');
        if (command === REBOOT_RESCUE) {
            assert.equal(this.probe, this.kit.reader);
            assert.equal(index, this.flag);
            assert.deepEqual(this.blocks.get(BOOT), this.kit.boot.subarray(0, BLOCK));
            ++this.reboots;
            this.onReboot?.();
        } else if (command === SCAN_RESCUE) {
            assert.equal(this.probe, this.kit.reader);
            assert.ok(index === 0 || index === MAIN);
            this.scans.push(index);
            this.onScan?.(index);
            const end = index === 0 ? BOOT : 1368;
            this.batch.fill(0, 0, (end - index) / 8);
            for (const i of this.bad)
                if (i >= index && i < end) this.batch[(i - index) >> 3] |= 1 << (i % 8);
        } else if (command === READ_RESCUE) {
            assert.equal(this.probe, this.kit.reader);
            const base = index & 0xffff, omit = index >>> 16;
            assert.equal(base % 8, 0);
            assert.ok(base < 1368 && omit < 255);
            if (base >= BOOT && base < MAIN) assert.equal(omit, 0);
            let n = 0;
            for (let bit = 0; bit < 8; ++bit) {
                if (omit & (1 << bit)) continue;
                const i = base + bit;
                this.reads.push(i);
                this.onRead?.(i);
                assert.ok(!this.bad.has(i), `read of marked block ${i}`);
                if (this.corrected === i) pb |= 1 << n;
                this.batch.set(this.blocks.get(i) ?? erased, n++ * BLOCK);
            }
        } else {
            assert.equal(command, WRITE_RESCUE);
            assert.ok(!this.bad.has(index), `erase of marked block ${index}`);
            assert.ok(this.scans.filter(i => i === (this.kit.mainos ? MAIN : 0)).length >= 2);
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
            if (slot) {
                let first = slot === 1 ? MAIN : 0;
                while (this.bad.has(first)) ++first;
                assert.notEqual(index, first);
                assert.deepEqual(this.approval.slice(108, 140), digest(this.blocks.get(first)));
            }
            this.writes.push(index);
            this.blocks.set(index, this.incoming.slice());
            if (this.disconnect) throw new Error('device lost after erase');
            this.batch.set(this.incoming);
        }
        return {flag: this.flag, chip: this.chip, pb};
    }
    async read(at, n) {
        assert.equal(at, READBACK);
        return this.batch.slice(0, n);
    }
}

function setup(mainos = false, rootfs = image(4)) {
    const device = new Device();
    const boot = new Uint8Array(16 * BLOCK).fill(255);
    boot.fill(1, 0, 0x6000);
    const custom = boot.slice();
    custom[9] = 0x20;
    custom[15] = 0x24;
    custom[0x2940] ^= 1;
    const kit = device.kit = {chips: [device.chip], ddr: [0], reader: [1], writer: [2],
        mainos, boot, patched: hex(custom), kernel: image(3), rootfs, main_kernel: image(5)};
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
    device.onReboot = () => {
        assert.equal(device.reads.at(-1), MAIN - 1);
        assert.equal(device.reads.filter(i => i === BOOT).length, 3);
    };
    const changed = await rescue.restore(summary => assert.match(summary, /pending/));
    assert.equal(changed, true);
    assert.equal(device.reboots, 1);
    assert.deepEqual(device.writes, mainos ? [64, 0, 344, 280, BOOT] : [64, 0, BOOT]);
    assert.deepEqual(device.blocks.get(BOOT), kit.boot.slice(0, BLOCK));
    assert.deepEqual(device.blocks.get(263), image(9));  // unrelated partition padding
    assert.deepEqual(device.blocks.get(1367), image(10));
    assert.equal(device.reads.filter(i => i === 344).length, mainos ? 2 : 0);
    assert.equal(device.reads.filter(i => i === 64).length, 2);
    await assert.rejects(rescue.restore(), /already used/);
});

test('flushes each sparse batch before reading the next, without rewriting matches', async () => {
    const data = new Uint8Array(10 * BLOCK);
    for (let i = 0; i < 10; ++i) data.fill(i, i * BLOCK, (i + 1) * BLOCK);
    const {device, rescue} = setup(true, data);
    device.bad.add(65);
    device.blocks.set(73, image(8));
    device.blocks.set(68, image(3));
    device.onRead = i => {
        if (i === 64 && !device.writes.includes(64)) assert.deepEqual(device.writes, [74, 72]);
        if (i === 344) assert.ok(device.writes.includes(0));
    };
    await rescue.restore(() => {});
    assert.deepEqual(device.writes, [74, 72, 71, 70, 69, 67, 66, 64, 0, 344, MAIN, BOOT]);
    for (let i = 0; i < 10; ++i) assert.deepEqual(device.blocks.get(i ? 65 + i : 64), image(i));
    assert.equal(device.reboots, 1);
});

test('gaps compact each partition independently, including a partial last block across a batch', async () => {
    const tail = Uint8Array.of(9, 8, 7);
    const rootfs = new Uint8Array(BLOCK + tail.length).fill(4);
    rootfs.set(tail, BLOCK);
    const {device, rescue, kit} = setup(true, rootfs);
    device.bad = new Set([0, 1, 63, 64, 66, 67, 68, 69, 70, 71, 72, MAIN, 344, 1367]);
    device.corrected = 73;
    device.blocks.set(65, image(4));
    let summary;
    await rescue.restore(s => { summary = s; });
    assert.match(summary, /MainOS: 3 bad blocks skipped/);
    assert.deepEqual(device.writes, [73, 2, 345, 281, BOOT]);
    assert.deepEqual(device.blocks.get(2), kit.kernel);
    assert.deepEqual(device.blocks.get(281), kit.main_kernel);
    assert.deepEqual(device.blocks.get(345), kit.main_rootfs);
    const padded = erased.slice();
    padded.set(tail);
    assert.deepEqual(device.blocks.get(73), padded);
    assert.equal(device.reads.filter(i => i === 73).length, 4);
    assert.ok(!device.reads.includes(74));
});

test('both images can end at the last usable block; the SPL never moves', async () => {
    const {device, rescue} = setup(true);
    for (let i = 0; i < 1368; ++i)
        if ((i < BOOT || i >= MAIN) && ![63, 263, 343, 1367].includes(i)) device.bad.add(i);
    await rescue.restore(() => {});
    assert.deepEqual(device.writes, [263, 63, 1367, 343, BOOT]);
});

test('a changing bad-block map after writing prevents SPL replacement', async () => {
    const {device, rescue} = setup();
    device.onScan = () => { if (device.writes.length) device.bad.add(7); };
    await assert.rejects(rescue.restore(() => {}), /map changed/);
    assert.deepEqual(device.writes, [64, 0]);
    assert.equal(device.reboots, 0);
});

test('already stock needs no authorization or erase', async () => {
    const {device, rescue, kit} = setup();
    device.blocks.set(BOOT, kit.boot.slice(0, BLOCK));
    device.blocks.set(0, kit.kernel);
    device.blocks.set(64, kit.rootfs);
    assert.equal(await rescue.restore(() => {}), false);
    assert.equal(device.reboots, 1);
    assert.equal(rescue.mayHaveWritten, false);
    assert.deepEqual(device.writes, []);
});

test('a late MainOS read error stops the stream without touching SPL or rebooting', async () => {
    const {device, rescue} = setup(true);
    device.onRead = i => { if (i === 344) throw new Error('uncorrectable'); };
    await assert.rejects(rescue.restore(() => {}), /uncorrectable/);
    assert.deepEqual(device.writes, [64, 0]);
    assert.equal(device.reboots, 0);
    assert.equal(rescue.mayHaveWritten, true);
    assert.equal(rescue.verified, false);
});

test('lost reboot acknowledgement is not an uncertain flash and cannot be replayed', async () => {
    const {device, rescue} = setup();
    device.onReboot = () => { throw new Error('device lost during reboot'); };
    await assert.rejects(rescue.restore(() => {}), /during reboot/);
    assert.equal(rescue.verified, true);
    await assert.rejects(rescue.restore(), /already used/);
    assert.equal(device.reboots, 1);
});

for (const [why, fault, message] of [
    ['E5B2', d => { d.chip = 0xe5b2; }, /E5B2/],
    ['unknown NAND', d => { d.chip = 0x1234; }, /not supported/],
    ['alternate layout', d => { d.blocks.get(BOOT)[0x5800] ^= 1; }, /Unknown SPL/],
    ['nonempty boot tail', d => d.blocks.set(279, image(0)), /after the SPL/],
    ['torn without anchor', d => d.blocks.delete(BOOT), /without a matching/],
    ['flag changed', d => { d.onRead = i => { if (i === 64) d.flag = 3; }; }, /selection changed/],
    ['no room in MainOS', d => { for (let i = 344; i < 1368; ++i) d.bad.add(i); }, /Not enough good.*MainOS filesystem/],
    ['no room in kernel', d => { for (let i = 0; i < 64; ++i) d.bad.add(i); }, /Not enough good.*Recovery kernel/],
    ['marker changed', d => { d.onScan = i => { if (!i && d.scans.length > 1) d.bad.add(7); }; }, /map changed/],
    ['identity ECC', d => { d.corrected = BOOT; }, /identity/],
    ['unstable data', d => {
        d.corrected = 64;
        d.onRead = i => { if (i === 64 && d.reads.filter(x => x === i).length > 1) d.blocks.set(i, image(8)); };
    }, /Unstable/],
]) test(`${why} fails before any write`, async () => {
    const {device, rescue} = setup(true);
    fault(device);
    await assert.rejects(rescue.restore(() => {}), message);
    await assert.rejects(rescue.restore(), /already used/);
    assert.deepEqual(device.writes, []);
    assert.equal(rescue.mayHaveWritten, false);
    assert.equal(device.reboots, 0);
});

test('only a complete kernel anchors a known interruption, including Recovery if MainOS was lost', async () => {
    const {device, rescue, kit} = setup(true);
    device.blocks.get(BOOT).fill(255, 0x2000);
    device.bad.add(0);
    device.blocks.set(1, kit.kernel);
    await rescue.restore(summary => assert.match(summary, /interrupted/));
    assert.deepEqual(device.writes, [64, 344, 280, BOOT]);
    const broken = kit.boot.slice(0, BLOCK);
    broken[300] ^= 1;
    broken.fill(255, 0x800);
    await assert.rejects(classify(broken, kit), /Unknown SPL/);
});

test('independent MainOS mismatch stops before SPL even if individual writes passed', async () => {
    const {device, rescue} = setup(true);
    device.onRead = i => { if (i === 344 && device.writes.includes(i)) device.blocks.set(i, image(1)); };
    await assert.rejects(rescue.restore(() => {}), /independent readback/);
    assert.deepEqual(device.writes, [64, 0, 344, MAIN]);
    assert.equal(device.reboots, 0);
});

test('no automatic or manual replay on lost erase acknowledgement', async () => {
    const {device, rescue} = setup();
    device.disconnect = true;
    await assert.rejects(rescue.restore(() => {}), /device lost/);
    assert.equal(rescue.mayHaveWritten, true);
    await assert.rejects(rescue.restore(), /already used/);
    assert.deepEqual(device.writes, [64]);
    assert.equal(device.reboots, 0);
});

test('corrupt or oversized firmware is rejected at download', async t => {
    const item = {size: 4, chunks: [hex(new Uint8Array(4))]};
    const files = Object.fromEntries(['ddr', 'reader', 'writer', 'boot', 'kernel', 'rootfs', 'main_kernel'].map(k => [k, item]));
    const get = t.mock.method(globalThis, 'fetch', async () => new Response(new Uint8Array([0, 1, 2, 3])));
    await assert.rejects(prepare({files}, false, () => {}), /SHA-256/);
    get.mock.mockImplementation(async () => new Response(new Uint8Array(5)));
    await assert.rejects(prepare({files}, false, () => {}), /Oversized/);
});
