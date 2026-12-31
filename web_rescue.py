# SPDX-License-Identifier: AGPL-3.0-or-later
"""Publish isolated WebUSB builds for stock rescue and SDCR installation."""
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import kernel_nand
import ota
import pack_rescue
import web_install
import web_releases
from rescue import rescue
from spl import factory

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
        if sha256(kit.boot).hexdigest() != factory.JUL.stock:
            raise ValueError('Unexpected factory SPL target')
        if latest:
            shutil.copyfile(root / 'sources.txt', dest / 'sources.txt')
        info = ota.verified_inputs()
        images = {'spl': kit.boot, 'recoveryKernel': kit.kernel, 'recovery': kit.rootfs,
                  'mainKernel': kit.main_kernel, 'mainos': kit.main_rootfs}
        version = {'tag': tag, 'recovery': info['recovery_version'], 'ota': info['ota_sha'],
                   'images': {key: publish(data, dest / 'data') for key, data in images.items()}}
        return version, {**version['images'],
                         'nandIds': {'recovery': info['recovery_nand'], 'mainos': info['main_nand']}}


def build_flasher(root, revision):
    src = root / 'flasher'
    src.mkdir()
    subprocess.run(['tar', '-xzf', ota.BUILD / f'x2000-{revision}.tar.gz', '--strip-components=1',
                    '-C', src], check=True)
    if (kernel_nand.profiles(src / 'device/nand_profiles.h') != kernel_nand.profiles() or
            (src / 'device/boot-matrix.h').read_bytes() != Path('spl/boot-matrix.h').read_bytes()):
        raise ValueError('USB and SDCR disagree on NAND or SPL compatibility')
    # Exercise the actual linked RAM programs with the same compiler, factory
    # boot identity and selector as this release. No firmware enters the JS.
    env = dict(os.environ, SPL_SELECTOR=str(factory.SELECTOR.resolve()))
    for name in ('SPL_STOCK', 'SPL_STOCK_DEC', 'SPL_STOCK_MAR'):
        if os.getenv(name):
            env[name] = str(Path(os.environ[name]).resolve())
    subprocess.run(['make', '-s', '-C', 'device', 'test'], cwd=src, env=env, check=True)
    subprocess.run(['npm', 'ci', '--ignore-scripts', '--no-fund', '--no-audit'], cwd=src, check=True)
    subprocess.run(['node', '--test', '--test-name-pattern', 'host patches|corrupted patch|custom SPL write',
                    'test/session.test.mjs'], cwd=src, env=env, check=True)
    return src


def bundle(src, dest, revision, versions, profiles):
    operation = dest.name
    install = operation == 'install'
    (src / 'profiles.json').write_text(json.dumps(profiles))
    subprocess.run(['node', 'build.mjs', '--recovery' if install else '--factory', 'profiles.json'],
                   cwd=src, check=True)
    for name in ('LICENSE', 'noble-LICENSE', 'diskOS-LICENSE', 'discfw-LICENSE'):
        shutil.copyfile(src / 'dist' / name, dest / name)
    with (dest / 'sources.txt').open('a') as sources:
        sources.write(f'WebUSB: https://github.com/linuxct/ingenic-x2000-web-flasher/tree/{revision}\n')
        if install:
            sources.write(f'SDCR: {web_install.REPO}/releases/tag/{versions[0]["tag"]}\n')
    modules = [MODULES / 'app.mjs', MODULES / 'catalog.mjs', src / 'dist/index.mjs']
    if install:
        modules.append(MODULES / 'backup.mjs')
    catalog = json.dumps({'protocol': 6, 'operation': operation, 'flasher': revision, 'versions': versions,
                          'modules': {p.name: ota.digest(p) for p in modules}},
                         sort_keys=True, separators=(',', ':')).encode()
    build_id = sha256(catalog).hexdigest()
    engine = dest / build_id
    engine.mkdir()
    # Do not expose an asset listing even on a simple local HTTP server.
    for folder in (engine, dest / 'data'):
        (folder / 'index.html').write_text(
            '<!doctype html><meta name="robots" content="noindex">'
            '<meta http-equiv="refresh" content="0;url=../"><title>SDCR</title>'
            '<a href="../">Return to SDCR</a>\\n')
    (engine / 'catalog.json').write_bytes(catalog)
    for module in modules:
        shutil.copyfile(module, engine / module.name)
    subprocess.run(['node', 'tests/check_web.mjs', dest, build_id], check=True)
    return build_id


def build(discfw, releases, revision):
    stable = web_releases.firmware_releases(releases)
    ota.METADATA.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ota.BUILD) as tmp:
        install = Path(tmp) / 'install'
        (install / 'data').mkdir(parents=True)
        boot = Path(tmp) / 'release-boot.bin'
        version, profile = web_install.stage(json.loads((ota.BUILD / 'web-sdcr.json').read_bytes()),
                                             (ota.BUILD / 'web-sdcr.sha').read_text().strip(), install, publish, boot)
        if ota.digest(boot) == factory.DEC.stock:
            os.environ['SPL_STOCK_DEC'] = str(boot.resolve())
            if not os.getenv('SPL_STOCK'):
                raise ValueError('This SDCR release predates the July SPL. Supply July via SPL_STOCK.')
            boot = Path(os.environ['SPL_STOCK'])
        # Validate what the installer will actually produce for each revision.
        for path, rev in ((boot, factory.JUL), (Path(os.environ['SPL_STOCK_DEC']), factory.DEC),
                          (Path(os.environ['SPL_STOCK_MAR']), factory.MAR)):
            image = factory.read_stock(path)
            if sha256(image).hexdigest() != rev.stock:
                raise ValueError(f'Wrong factory image for {rev.date}')
            factory.patch(image, factory.SELECTOR.read_bytes())
        os.environ['SPL_STOCK'] = str(boot.resolve())
        dest = Path(tmp) / 'rescue'
        (dest / 'data').mkdir(parents=True)
        # Last OTA staged is also the one bundled with the offline launchers.
        staged = [firmware(r, r is stable[0], discfw, dest) for r in reversed(stable)]
        pack_rescue.package(discfw)
        for path in (pack_rescue.OUTPUT, pack_rescue.OUTPUT.with_suffix('.zip.sha256')):
            shutil.copyfile(path, dest / path.name)
        src = build_flasher(Path(tmp), revision)
        versions, profiles = zip(*reversed(staged))
        rescue_id = bundle(src, dest, revision, versions, profiles)
        install_id = bundle(src, install, revision, [version], [profile])
        # Publish only after every plan on both pages has verified.
        for directory, build_id in ((dest, rescue_id), (install, install_id)):
            output = ota.BUILD / f'{directory.name}-web'
            if output.exists():
                shutil.rmtree(output)
            directory.replace(output)
            (ota.BUILD / f'{directory.name}-web-id').write_text(build_id + '\n')
            print(f'WebUSB {directory.name} build {build_id}')


if __name__ == '__main__':
    build(sys.argv[1], json.loads(Path(sys.argv[2]).read_bytes()), sys.argv[3])
