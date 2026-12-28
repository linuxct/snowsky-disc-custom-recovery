// SPDX-License-Identifier: AGPL-3.0-or-later
// Check exactly the modules and chunks about to be published, without USB.
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {join, resolve} from 'node:path';
import {pathToFileURL} from 'node:url';

const dir = resolve(process.argv[2]), id = process.argv[3];
const module = name => import(pathToFileURL(join(dir, id, name)));
const {createFlasher, createStockRescue} = await module('index.mjs');
const {catalog} = await module('catalog.mjs');
globalThis.location = new URL('https://localhost/repo/rescue/');
globalThis.fetch = async url => {
    const {origin, pathname} = new URL(url);
    assert.equal(origin, location.origin);
    assert.ok(pathname === `/repo/rescue/${id}/catalog.json` || /^\/repo\/rescue\/data\/[a-f0-9]{64}\.bin$/.test(pathname));
    return new Response(await readFile(join(dir, pathname.slice('/repo/rescue/'.length))));
};
const versions = await catalog(new URL(`${id}/app.mjs`, location));
for (const {images, tag} of versions) {
    assert.throws(() => createFlasher({images}), /only/);
    const repair = createStockRescue({images, includeMainOS: false});
    const full = createStockRescue({images, includeMainOS: true});
    assert.deepEqual(repair.targets, ['recovery', 'recoveryKernel', 'spl']);
    assert.deepEqual(full.targets, ['recovery', 'recoveryKernel', 'mainos', 'mainKernel', 'spl']);
    assert.equal(full.downloadBytes - repair.downloadBytes, images.mainos.size);
    await repair.verifyFiles();
    await full.verifyFiles();
    const altered = structuredClone(images);
    altered.mainKernel.sha256 = 'f'.repeat(64);
    for (const includeMainOS of [false, true]) assert.throws(() => createStockRescue({images: altered, includeMainOS}), /mixed/);
    console.log(`Verified both stock rescue scopes for FiiO ${tag}`);
}
