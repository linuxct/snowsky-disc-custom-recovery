// SPDX-License-Identifier: AGPL-3.0-or-later
// Content-addressed chunks bound memory during download and WebCrypto verification.
const CHUNK = 8 << 20;
const STOCK = '55653576e5fc4dbd680203f4250ecd77d249d37ed775377453ea2f164f263a27';
const DDR = '907f4c924d5d5a733e532cd07efec58f24baa566f104ab058f59686808579fb9';
const SHA = /^[a-f0-9]{64}$/;
const limits = {ddr: 0x3000, reader: 0x2800, writer: 0x2800, boot: 2 << 20,
    kernel: CHUNK, rootfs: 24 << 20, main_kernel: CHUNK, main_writer: 0x2800, main_rootfs: 120 << 20};

export async function hash(bytes) {
    return new Uint8Array(await crypto.subtle.digest('SHA-256', bytes));
}

export async function hexHash(bytes) {
    return Array.from(await hash(bytes), b => b.toString(16).padStart(2, '0')).join('');
}

async function download(relative, expected, limit, session) {
    const timeout = AbortSignal.timeout(120000);
    const reply = await fetch(new URL(relative, import.meta.url), {
        mode: 'same-origin', redirect: 'error', credentials: 'omit',
        signal: session ? AbortSignal.any([session, timeout]) : timeout,
    });
    if (!reply.ok) throw new Error(`Firmware download failed (HTTP ${reply.status}). Reload this page.`);
    const reader = reply.body.getReader();
    const buffer = new Uint8Array(limit);
    let used = 0;
    for (;;) {
        const {value, done} = await reader.read();
        if (done) break;
        if (value.length > limit - used) {
            await reader.cancel();
            throw new Error('Oversized firmware download');
        }
        buffer.set(value, used);
        used += value.length;
    }
    const bytes = buffer.subarray(0, used);
    if (await hexHash(bytes) !== expected) throw new Error('Download SHA-256 mismatch.');
    return bytes;
}

export async function catalog() {
    const id = new URL('.', import.meta.url).pathname.split('/').at(-2);
    if (!SHA.test(id)) throw new Error('Unknown rescue build');
    const bytes = await download('./catalog.json', id, 65536);
    const {protocol, versions} = JSON.parse(new TextDecoder().decode(bytes));
    if (protocol !== 2 || !versions?.length) throw new Error('Incompatible firmware catalog');
    for (const v of versions) {
        if (!/^\d+\.\d{2}$/.test(v.tag) || !Number.isInteger(v.recovery) || !SHA.test(v.patched) ||
            v.chips.length !== 20 || v.chips.includes(0xe5b2) || v.files.ddr.chunks[0] !== DDR ||
            v.files.boot.size !== limits.boot || v.files.boot.chunks[0] !== STOCK)
            throw new Error('Unrecognized DISC profile');
        for (const [name, max] of Object.entries(limits)) {
            const {size, chunks} = v.files[name];
            if (!Number.isInteger(size) || size <= 0 || size > max || chunks.length !== Math.ceil(size / CHUNK) ||
                !chunks.every(h => SHA.test(h))) throw new Error(`Invalid ${name} metadata`);
        }
    }
    return versions;
}

function entries(version, mainos) {
    // The MainOS kernel may be needed as read-only identity evidence after an interrupted SPL write.
    return Object.keys(limits).filter(key => mainos || (key !== 'main_writer' && key !== 'main_rootfs'))
        .map(key => [key, version.files[key]]);
}

export function downloadSize(version, mainos) {
    return entries(version, mainos).reduce((sum, [, part]) => sum + part.size, 0);
}

export async function prepare(version, mainos, progress, signal) {
    const kit = {chips: version.chips, patched: version.patched, tag: version.tag, mainos};
    const total = downloadSize(version, mainos);
    let done = 0;
    for (const [name, {chunks, size}] of entries(version, mainos)) {
        const image = chunks.length > 1 ? new Uint8Array(size) : null;
        for (const [i, key] of chunks.entries()) {
            const length = Math.min(CHUNK, size - i * CHUNK);
            const part = await download(`../data/${key}.bin`, key, length, signal);
            if (part.length !== length) throw new Error(`Truncated ${name}`);
            if (image) image.set(part, i * CHUNK);
            else kit[name] = part;
            done += length;
            progress('Verifying firmware', done, total);
        }
        if (image) kit[name] = image;
    }
    return Object.freeze(kit);
}
