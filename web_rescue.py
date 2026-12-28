# SPDX-License-Identifier: AGPL-3.0-or-later
"""Publish the two newest stable DISC OTAs and the current offline kit for Pages."""
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import ota
import pack_rescue
from rescue import rescue
from spl import factory

OUTPUT = ota.BUILD / 'rescue-web'
CHUNK = 8 << 20
MODULES = Path('rescue/web')


def publish(data, directory):
    hashes = []
    for pos in range(0, len(data), CHUNK):
        chunk = memoryview(data)[pos:pos+CHUNK]
        key = sha256(chunk).hexdigest()
        dest = directory / (key + '.bin')
        if not dest.exists():
            dest.write_bytes(chunk)
        hashes.append(key)
    return {'size': len(data), 'sha256': sha256(data).hexdigest(), 'chunks': hashes}


def firmware(release, latest, discfw, dest):
    tag, _, _ = ota.select_asset(release)
    cache = ota.BUILD / ('ota.zip' if latest else f'ota-{tag}.zip')
    ota.prepare(release, cache)
    with tempfile.TemporaryDirectory(dir=ota.BUILD) as tmp:
        root = Path(tmp)
        pack_rescue.stage(root, discfw)
        kit = rescue.verify(root)
        profiles = {int(row[5:11], 16) for row in (root / 'spl/nand_profiles.h').read_text().splitlines()
                    if row.startswith('NAND(')}
        chips = profiles & factory.boot_chips(kit.boot)
        if len(chips) != 20 or profiles - chips != {0xe5b2}:
            raise ValueError('Unreviewed factory NAND profiles')
        if latest:
            for name in ('sources.txt', 'LICENSE', 'diskOS-LICENSE', 'discfw-LICENSE'):
                shutil.copyfile(root / name, dest / name)
        info = ota.verified_inputs()
        images = {'spl': kit.boot, 'recoveryKernel': kit.kernel, 'recovery': kit.rootfs,
                  'mainKernel': kit.main_kernel, 'mainos': kit.main_rootfs}
        return {'tag': tag, 'recovery': info['recovery_version'], 'ota': info['ota_sha'],
                'images': {key: publish(data, dest / 'data') for key, data in images.items()}}


def build_flasher(root, revision, versions, dest):
    src = root / 'flasher'
    src.mkdir()
    subprocess.run(['tar', '-xzf', ota.BUILD / f'x2000-{revision}.tar.gz', '--strip-components=1',
                    '-C', src], check=True)
    (src / 'profiles.json').write_text(json.dumps([v['images'] for v in versions]))
    # Exercise the actual linked RAM programs with the same compiler, factory
    # boot identity and selector as this release. No firmware enters the JS.
    env = dict(os.environ, SPL_SELECTOR=str(factory.SELECTOR.resolve()))
    if os.getenv('SPL_STOCK'):
        env['SPL_STOCK'] = str(Path(os.environ['SPL_STOCK']).resolve())
    subprocess.run(['make', '-s', '-C', 'device', 'test'], cwd=src, env=env, check=True)
    subprocess.run(['npm', 'ci', '--ignore-scripts', '--no-fund', '--no-audit'], cwd=src, check=True)
    subprocess.run(['node', 'build.mjs', '--factory', 'profiles.json'], cwd=src, check=True)
    shutil.copyfile(src / 'dist/noble-LICENSE', dest / 'noble-LICENSE')
    with (dest / 'sources.txt').open('a') as sources:
        sources.write(f'WebUSB: https://github.com/linuxct/ingenic-x2000-web-flasher/tree/{revision}\\n')
    return src / 'dist/index.mjs'


def build(discfw, releases, revision):
    stable = sorted((r for r in releases if not r['draft'] and not r['prerelease'] and
                     re.fullmatch(r'\d+\.\d{2}', r['tag_name'])),
                    key=lambda r: int(r['tag_name'].replace('.', '')), reverse=True)[:2]
    if not stable:
        raise ValueError('No stable DISC firmware')
    ota.METADATA.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ota.BUILD) as tmp:
        dest = Path(tmp) / 'rescue'
        (dest / 'data').mkdir(parents=True)
        # Last OTA staged is also the one bundled with the offline launchers.
        versions = [firmware(r, r is stable[0], discfw, dest) for r in reversed(stable)]
        pack_rescue.package(discfw)
        for path in (pack_rescue.OUTPUT, pack_rescue.OUTPUT.with_suffix('.zip.sha256')):
            shutil.copyfile(path, dest / path.name)
        flasher = build_flasher(Path(tmp), revision, versions, dest)
        modules = [MODULES / 'app.mjs', MODULES / 'catalog.mjs', flasher]
        catalog = json.dumps({'protocol': 5, 'flasher': revision, 'versions': versions[::-1],
                              'modules': {p.name: ota.digest(p) for p in modules}},
                             sort_keys=True, separators=(',', ':')).encode()
        build_id = sha256(catalog).hexdigest()
        engine = dest / build_id
        engine.mkdir()
        (engine / 'catalog.json').write_bytes(catalog)
        for module in modules:
            shutil.copyfile(module, engine / module.name)
        subprocess.run(['node', 'tests/check_web.mjs', dest, build_id], check=True)
        if OUTPUT.exists():
            shutil.rmtree(OUTPUT)
        dest.replace(OUTPUT)
        (ota.BUILD / 'rescue-web-id').write_text(build_id + '\n')
        print(f'WebUSB build {build_id} for {", ".join(r["tag_name"] for r in stable)}')


if __name__ == '__main__':
    build(sys.argv[1], json.loads(Path(sys.argv[2]).read_bytes()), sys.argv[3])
