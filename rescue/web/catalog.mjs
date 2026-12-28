// SPDX-License-Identifier: AGPL-3.0-or-later
// The page selects the release set by its digest. The flasher independently
// binds both allowed plans to the exact OTA sizes and hashes at build time.
export async function catalog(moduleURL) {
    const id = new URL('.', moduleURL).pathname.split('/').at(-2);
    if (!/^[a-f0-9]{64}$/.test(id)) throw new Error('Unknown rescue build');
    const response = await fetch(new URL('./catalog.json', moduleURL), {
        mode: 'same-origin', credentials: 'omit', redirect: 'error', signal: AbortSignal.timeout(30000),
    });
    if (response.status !== 200 || !response.body) throw new Error('Firmware catalog unavailable');
    const reader = response.body.getReader();
    const buffer = new Uint8Array(65536);
    let used = 0;
    for (;;) {
        const {value, done} = await reader.read();
        if (done) break;
        if (value.length > buffer.length - used) {
            await reader.cancel();
            throw new Error('Oversized firmware catalog');
        }
        buffer.set(value, used);
        used += value.length;
    }
    const bytes = buffer.subarray(0, used);
    const hash = new Uint8Array(await crypto.subtle.digest('SHA-256', bytes));
    if (Array.from(hash, b => b.toString(16).padStart(2, '0')).join('') !== id) throw new Error('Catalog SHA-256 mismatch');
    const {protocol, versions} = JSON.parse(new TextDecoder().decode(bytes));
    if (protocol !== 5 || !Array.isArray(versions) || !versions.length || versions.length > 2)
        throw new Error('Incompatible firmware catalog');
    const base = new URL('../data/', moduleURL).href;
    for (const {tag, recovery, images} of versions) {
        if (!/^\d+\.\d{2}$/.test(tag) || !Number.isSafeInteger(recovery) || recovery < 1)
            throw new Error('Unrecognized DISC version');
        for (const entry of Object.values(images)) entry.base = base;
    }
    return versions;
}
