// SPDX-License-Identifier: AGPL-3.0-or-later
// Check exactly the modules and chunks about to be published, without USB.
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {basename, join, resolve} from 'node:path';
import {pathToFileURL} from 'node:url';

const dir = resolve(process.argv[2]), id = process.argv[3];
const module = name => import(pathToFileURL(join(dir, id, name)));
const {createFlasher, createStockRescue, createRecoveryInstall} = await module('index.mjs');
const {catalog} = await module('catalog.mjs');
const operation = basename(dir);
globalThis.location = new URL(`https://localhost/repo/${operation}/`);
globalThis.fetch = async url => {
    const {origin, pathname} = new URL(url);
    assert.equal(origin, location.origin);
    assert.ok(pathname.startsWith(location.pathname));
    const file = pathname.slice(location.pathname.length);
    assert.ok(file === `${id}/catalog.json` || /^data\/[a-f0-9]{64}\.bin$/.test(file));
    return new Response(await readFile(join(dir, file)));
};
const url = new URL(`${id}/app.mjs`, location);
const versions = await catalog(url, operation);
await assert.rejects(catalog(url, operation === 'install' ? 'rescue' : 'install'), /Incompatible/);
for (const {images, tag} of versions) {
    assert.throws(() => createFlasher({images}), /only/);
    if (operation === 'install') {
        assert.throws(() => createStockRescue({images, includeMainOS: true}), /no stock/);
        for (const includeSPL of [false, true]) {
            const job = createRecoveryInstall({images, includeSPL});
            const targets = ['recovery', 'recoveryKernel'];
            if (includeSPL) targets.push('spl');
            assert.deepEqual(job.targets, targets);
            assert.equal(job.downloadBytes, images.recovery.size + images.recoveryKernel.size);
            await job.verifyFiles();
            await assert.rejects(job.flash(), /backup destination/);
            for (const key of ['recovery', 'recoveryKernel']) {
                const altered = structuredClone(images);
                altered[key].sha256 = 'f'.repeat(64);
                assert.throws(() => createRecoveryInstall({images: altered, includeSPL}), /mixed/);
            }
            assert.throws(() => createRecoveryInstall({images: {...images, mainos: images.recovery}, includeSPL}), /Unexpected/);
        }
        console.log(`Verified both installation scopes for SDCR ${tag}`);
        continue;
    }
    assert.throws(() => createRecoveryInstall({images, includeSPL: true}), /no Recovery/);
    const repair = createStockRescue({images, includeMainOS: false});
    const full = createStockRescue({images, includeMainOS: true});
    assert.deepEqual(repair.targets, ['recovery', 'recoveryKernel', 'spl']);
    assert.deepEqual(full.targets, ['recovery', 'recoveryKernel', 'mainos', 'mainKernel', 'spl']);
    assert.equal(full.downloadBytes - repair.downloadBytes, images.mainos.size);
    await repair.verifyFiles();
    await full.verifyFiles();
    const altered = structuredClone(images);
    altered.mainKernel.sha256 = 'f'.repeat(64);
    for (const includeMainOS of [false, true]) {
        const stock = includeMainOS ? full : repair;
        const keep = createStockRescue({images, includeMainOS, includeSPL: false});
        assert.deepEqual(keep.targets, stock.targets.filter(key => key !== 'spl'));
        // No block-zero repair means no extra MainOS kernel identity download.
        assert.equal(keep.downloadBytes, images.recovery.size + images.recoveryKernel.size +
            (includeMainOS ? images.mainos.size + images.mainKernel.size : 0));
        await keep.verifyFiles();
        for (const includeSPL of [false, true]) {
            assert.throws(() => createStockRescue({images: altered, includeMainOS, includeSPL}), /mixed/);
            for (const afterFlash of ['reboot', 'poweroff', 'maskrom']) {
                const job = createStockRescue({images, includeMainOS, includeSPL, afterFlash});
                assert.deepEqual(job.targets, includeSPL ? stock.targets : keep.targets);
            }
        }
    }
    console.log(`Verified all four stock rescue scopes for FiiO ${tag}`);
}
