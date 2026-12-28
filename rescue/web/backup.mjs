// SPDX-License-Identifier: AGPL-3.0-or-later
// Factory recognition belongs to the flasher. Never take a path, partition
// dump or checksum record from the page; use only the pinned image views.
const targets = {
    recovery: ['Recovery', 'mtd', 25 << 20],
    recoveryKernel: ['RecoveryKernel', 'bin', 8 << 20],
    spl: ['SPL', 'bin', 2 << 20],
};
const folder = 'sdcr-stock-v1';
const archiveName = /^DISC-stock-(\d{10})-([0-9a-f]{64})\.zip$/;
const maxArchive = 128 << 20;
const encoder = new TextEncoder(), decoder = new TextDecoder();

async function digest(bytes) {
    const hash = new Uint8Array(await crypto.subtle.digest('SHA-256', bytes));
    return Array.from(hash, b => b.toString(16).padStart(2, '0')).join('');
}

const table = Uint32Array.from({length: 256}, (_, n) => {
    for (let bit = 0; bit < 8; ++bit) n = (n >>> 1) ^ ((n & 1) ? 0xedb88320 : 0);
    return n;
});

function crc32(bytes) {
    let crc = -1;
    for (let i = 0; i < bytes.length; ++i) crc = table[(crc ^ bytes[i]) & 255] ^ (crc >>> 8);
    return ~crc >>> 0;
}

// ZIP STORE, ASCII paths, no extra fields, descriptors, comments or ZIP64.
function zip(entries) {
    let central = 0, indexSize = 0;
    for (const {path, bytes} of entries) {
        central += 30 + path.length + bytes.length;
        indexSize += 46 + path.length;
    }
    const end = central + indexSize;
    if (end + 22 > maxArchive || entries.length >= 65535) throw new Error('Stock archive too large');
    const out = new Uint8Array(end + 22), view = new DataView(out.buffer);
    let pos = 0, index = central;
    for (const {path, bytes, date, crc} of entries) {
        view.setUint32(pos, 0x04034b50, true);
        view.setUint16(pos + 4, 20, true);
        view.setUint32(pos + 10, date, true);
        view.setUint32(pos + 14, crc ?? crc32(bytes), true);
        view.setUint32(pos + 18, bytes.length, true);
        view.setUint32(pos + 22, bytes.length, true);
        view.setUint16(pos + 26, path.length, true);
        encoder.encodeInto(path, out.subarray(pos + 30));
        out.set(bytes, pos + 30 + path.length);

        view.setUint32(index, 0x02014b50, true);
        view.setUint16(index + 4, 20, true);
        out.set(out.subarray(pos + 4, pos + 30), index + 6);
        view.setUint32(index + 42, pos, true);
        out.set(out.subarray(pos + 30, pos + 30 + path.length), index + 46);
        index += 46 + path.length;
        pos += 30 + path.length + bytes.length;
    }
    view.setUint32(end, 0x06054b50, true);
    view.setUint16(end + 8, entries.length, true);
    view.setUint16(end + 10, entries.length, true);
    view.setUint32(end + 12, indexSize, true);
    view.setUint32(end + 16, central, true);
    return out;
}

// Only our own whole-archive SHA-256 verified snapshots, not imported ZIPs.
// Keep old timestamps, CRCs and data views when adding another original.
function previousEntries(data) {
    const view = new DataView(data.buffer), entries = [];
    for (let pos = 0; view.getUint32(pos, true) === 0x04034b50;) {
        const start = pos + 30 + view.getUint16(pos + 26, true);
        const end = start + view.getUint32(pos + 18, true);
        entries.push({path: decoder.decode(data.subarray(pos + 30, start)), bytes: data.subarray(start, end),
            date: view.getUint32(pos + 10, true), crc: view.getUint32(pos + 14, true)});
        pos = end;
    }
    return entries;
}

async function verified(file, sha256) {
    if (!file.size || file.size > maxArchive) return null;
    const data = new Uint8Array(await file.arrayBuffer());
    return await digest(data) === sha256 ? data : null;
}

// Creation can leave an empty file, and a crash or bad readback must not
// publish a new 'latest' pointer. The filename commits to every ZIP byte.
async function snapshots(directory, saving = false) {
    const names = [];
    for await (const name of directory.keys()) if (archiveName.test(name)) names.push(name);
    names.sort().reverse();
    const next = Math.max(Math.floor(Date.now() / 1000), names.length ? Number(archiveName.exec(names[0])[1]) + 1 : 0);
    for (const name of names) {
        try {
            const handle = await directory.getFileHandle(name);
            const file = await handle.getFile();
            const data = await verified(file, archiveName.exec(name)[2]);
            if (data) return {next, file, data};
        } catch (error) {
            // Offer an older download on read failure. Don't publish a new
            // snapshot missing originals we couldn't read this time.
            if (saving || !['NotFoundError', 'NotReadableError'].includes(error.name)) throw error;
        }
    }
    return {next, file: null};
}

async function storage() {
    const root = await navigator.storage.getDirectory();
    return root.getDirectoryHandle(folder, {create: true});
}

export async function latestBackup() {
    return (await snapshots(await storage())).file;
}

export async function saveBackup(parts) {
    const images = Object.entries(parts).map(([key, {bytes, sha256}]) => {
        if (!Object.hasOwn(targets, key) || !(bytes instanceof Uint8Array) || !bytes.length ||
            bytes.length > targets[key][2] || typeof sha256 !== 'string' || !/^[0-9a-f]{64}$/.test(sha256))
            throw new Error('Invalid stock image');
        return {key, bytes, sha256};
    });
    if (!images.length) throw new Error('No stock images');
    // Serialize across tabs. Reserve a fresh UTC second even for a reset clock
    // or a failed attempt. Never reopen an earlier archive for writing.
    return navigator.locks.request(folder, async () => {
        const directory = await storage();
        const {next, file, data} = await snapshots(directory, true);
        const entries = data ? previousEntries(data) : [];
        const before = entries.length;
        const utc = new Date(next * 1000), stamp = utc.toISOString().slice(0, 19).replaceAll(':', '-') + 'Z';
        const date = ((utc.getUTCFullYear() - 1980) << 25) | ((utc.getUTCMonth() + 1) << 21) |
            (utc.getUTCDate() << 16) | (utc.getUTCHours() << 11) | (utc.getUTCMinutes() << 5) | (utc.getUTCSeconds() >> 1);
        for (const {key, bytes, sha256} of images) {
            const [dir, ext] = targets[key], prefix = `backup/${dir}/`;
            if (entries.some(item => item.path.startsWith(prefix) && item.path.endsWith('.sha256.txt') &&
                decoder.decode(item.bytes.subarray(0, 64)) === sha256)) continue;
            const name = `${stamp}.${ext}`, path = prefix + name;
            entries.push({path, bytes, date},
                {path: `${path}.sha256.txt`, bytes: encoder.encode(`${sha256}  ${name}\n`), date});
        }
        // ZIP and snapshot the same views in WebCrypto before yielding back
        // to the flasher, which may reuse its read buffers.
        const out = entries.length === before ? null : zip(entries);
        const hashes = await Promise.all(images.map(({bytes}) => digest(bytes)));
        if (hashes.some((hash, i) => hash !== images[i].sha256))
            throw new Error('Stock image SHA-256 mismatch');
        if (!out) return file;
        const sha256 = await digest(out);
        const name = `DISC-stock-${String(next).padStart(10, '0')}-${sha256}.zip`;
        const handle = await directory.getFileHandle(name, {create: true});
        const stream = await handle.createWritable();
        await stream.write(out);
        await stream.close();
        const saved = await handle.getFile();
        if (!await verified(saved, sha256)) throw new Error('Stock archive readback failed');
        return saved;
    });
}
