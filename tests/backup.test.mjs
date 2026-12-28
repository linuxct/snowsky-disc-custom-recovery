// SPDX-License-Identifier: AGPL-3.0-or-later
import {test} from 'node:test';
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {execFileSync} from 'node:child_process';
import {latestBackup, saveBackup} from '../rescue/web/backup.mjs';

const image = bytes => ({bytes, sha256: createHash('sha256').update(bytes).digest('hex')});
// Only the recognized view should ever leave the flasher's larger buffer.
const recovery = image(Uint8Array.of(99, 0, 127, 255, 88).subarray(1, 4));
const recoveryKernel = image(Uint8Array.of(2, 1, 3)), spl = image(Uint8Array.of(9, 8));
const first = '2026-12-22T09-54-00Z', second = '2026-12-22T09-54-01Z';

// Node lacks OPFS. Model only the storage boundary: creation reserves an
// empty file and writes become visible on close, not on write().
function storage(t) {
    const files = new Map();
    const directory = {
        keys: () => files.keys(),
        commit: (name, data) => files.set(name, new File([data], name)),
        getFileHandle(name, {create} = {}) {
            if (create) {
                assert(!files.has(name), 'attempted to replace an earlier backup');
                files.set(name, new File([], name));
            }
            return {
                getFile: () => files.get(name),
                createWritable() {
                    let pending;
                    return {write(data) { pending = data; }, close() { directory.commit(name, pending); }};
                },
            };
        },
    };
    let queue = Promise.resolve();
    const navigator = {
        storage: {getDirectory: () => ({getDirectoryHandle: () => directory})},
        locks: {request(name, save) {
            const result = queue.then(save);
            queue = result.catch(() => {});
            return result;
        }},
    };
    t.mock.getter(globalThis, 'navigator', () => navigator);
    t.mock.method(Date, 'now', () => Date.parse('2026-12-22T09:54:00Z'));
    return {files, directory};
}

// Use an independent ZIP reader; reading every entry also verifies its CRC.
async function extract(file) {
    assert(file instanceof File);
    assert.match(file.name, /\.zip$/);
    return JSON.parse(execFileSync('python3', ['-c', `
import io, json, sys, zipfile
with zipfile.ZipFile(io.BytesIO(sys.stdin.buffer.read())) as archive:
    print(json.dumps([[item.filename, archive.read(item).hex()] for item in archive.infolist()]))
`], {input: new Uint8Array(await file.arrayBuffer())}));
}

function pair(folder, name, {bytes, sha256}) {
    const path = `backup/${folder}/${name}`;
    return [[path, Buffer.from(bytes).toString('hex')],
        [path + '.sha256.txt', Buffer.from(`${sha256}  ${name}\n`).toString('hex')]];
}

test('exports only the image views and applet checksum records, still downloadable after reload', async t => {
    storage(t);
    assert.equal(await latestBackup(), null);
    const saved = await saveBackup({recovery, recoveryKernel, spl});
    const reloaded = await import('../rescue/web/backup.mjs?reload');
    const latest = await reloaded.latestBackup();
    assert.equal(latest.name, saved.name);
    assert.deepEqual(await extract(latest), [
        ...pair('Recovery', `${first}.mtd`, recovery),
        ...pair('RecoveryKernel', `${first}.bin`, recoveryKernel),
        ...pair('SPL', `${first}.bin`, spl),
    ]);
});

test('partial installs retain distinct originals, even in simultaneous tabs with the same clock', async t => {
    storage(t);
    const other = image(Uint8Array.of(1, 2, 3));
    const [original, combined] = await Promise.all([
        saveBackup({recovery, recoveryKernel}), saveBackup({recovery: other, recoveryKernel, spl}),
    ]);
    assert.notEqual(combined.name, original.name);
    const old = [...pair('Recovery', `${first}.mtd`, recovery), ...pair('RecoveryKernel', `${first}.bin`, recoveryKernel)];
    assert.deepEqual(await extract(original), old);
    assert.deepEqual(await extract(combined), [
        ...old, ...pair('Recovery', `${second}.mtd`, other), ...pair('SPL', `${second}.bin`, spl),
    ]);
    assert.equal((await saveBackup({recovery})).name, combined.name);
    assert.equal((await latestBackup()).name, combined.name);
});

test('corrupt readback or a failed close blocks installation, never hiding a verified backup', async t => {
    const {directory, files} = storage(t);
    const saved = await saveBackup({recovery});
    const write = t.mock.method(directory, 'commit', (name, data) => {
        const bad = data.slice();
        bad[40] ^= 1;
        files.set(name, new File([bad], name));
    });
    await assert.rejects(saveBackup({spl}), /readback/);
    assert.equal((await latestBackup()).name, saved.name);
    write.mock.mockImplementation(() => { throw new DOMException('Storage full', 'QuotaExceededError'); });
    await assert.rejects(saveBackup({recoveryKernel}), {name: 'QuotaExceededError'});
    assert.equal((await latestBackup()).name, saved.name);
    write.mock.restore();
    const retry = await saveBackup({spl});
    assert.deepEqual(await extract(retry), [
        ...pair('Recovery', `${first}.mtd`, recovery), ...pair('SPL', '2026-12-22T09-54-03Z.bin', spl),
    ]);
    files.set(retry.name, new File(['truncated'], retry.name));
    assert.equal((await latestBackup()).name, saved.name);
});

test('a transient read failure allows an older download but cannot drop images from the next save', async t => {
    const {directory} = storage(t);
    const first = await saveBackup({recovery});
    const second = await saveBackup({spl});
    const open = directory.getFileHandle;
    const fault = t.mock.method(directory, 'getFileHandle', (name, options) => {
        if (name === second.name) throw new DOMException('Unavailable', 'NotReadableError');
        return open(name, options);
    });
    assert.equal((await latestBackup()).name, first.name);
    await assert.rejects(saveBackup({recoveryKernel}), {name: 'NotReadableError'});
    fault.mock.restore();
    assert.equal((await latestBackup()).name, second.name);
});

test('rejects unknown, empty, oversized and mismatched inputs before persisting anything', async t => {
    const {files} = storage(t);
    for (const parts of [{}, {recovery, userdata: spl}, {constructor: spl}, {spl: image(new Uint8Array())},
        {spl: {...spl, bytes: new Uint8Array((2 << 20) + 1)}}, {recovery: {...recovery, sha256: spl.sha256}},
        {recoveryKernel: {...recoveryKernel, sha256: recoveryKernel.sha256.toUpperCase()}}]) {
        await assert.rejects(saveBackup(parts), /stock image/i);
    }
    assert.equal(files.size, 0);
});
