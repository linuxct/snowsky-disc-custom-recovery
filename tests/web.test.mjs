// SPDX-License-Identifier: AGPL-3.0-or-later
import {test} from 'node:test';
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {catalog} from '../rescue/web/catalog.mjs';

const digest = data => createHash('sha256').update(data).digest('hex');
const row = {tag: '2.73', recovery: 18, images: {mainos: {base: 'https://other.invalid/'}}};
const root = 'https://user.example/repository/rescue/';
const url = data => `${root}${digest(data)}/app.mjs`;
const stock = versions => JSON.stringify({protocol: 6, operation: 'rescue', versions});

test('loads the catalog pinned by Pages and derives the firmware location from the module', async t => {
    const data = stock([row]);
    const get = t.mock.method(globalThis, 'fetch', async (path, opts) => {
        assert.equal(path.href, `${root}${digest(data)}/catalog.json`);
        assert.equal(opts.redirect, 'error');
        assert.equal(opts.mode, 'same-origin');
        return new Response(data);
    });
    const [version] = await catalog(url(data), 'rescue');
    await assert.rejects(catalog(url(data), 'install'), /Incompatible/);
    assert.equal(version.images.mainos.base, root + 'data/');
    get.mock.mockImplementation(async () => new Response(data.replace('2.73', '2.57')));
    await assert.rejects(catalog(url(data), 'rescue'), /SHA-256/);
});

for (const [label, body, error] of [
    ['oversized', 'x'.repeat(65537), /Oversized/],
    ['outdated', JSON.stringify({protocol: 4, versions: [row]}), /Incompatible/],
    ['invalid version', stock([{...row, tag: 'latest'}]), /Unrecognized/],
    ['empty', stock([]), /Incompatible/],
]) test(`rejects ${label} catalog even if the build path matches`, async t => {
    t.mock.method(globalThis, 'fetch', async () => new Response(body));
    await assert.rejects(catalog(url(body), 'rescue'), error);
});
