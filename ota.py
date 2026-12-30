# SPDX-License-Identifier: GPL-3.0-or-later
"""Resolve one stable DISC release and validate its Recovery and boot inputs."""
import argparse
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import zipfile

from archive_ota import MAX_FILE_BYTES, decrypt_component, image_manifest
from check_snowsky_ota import parse_ota_config
from fiio_extract_rootfs import OTA_KEY, openssl_aes_decrypt, safe_extract_zip
from kernel_nand import id_list, reviewed_ids
from spl import factory

REPO = 'linuxct/snowsky-disc-firmware-archive'
LATEST = f'https://api.github.com/repos/{REPO}/releases/latest'
CURL = ['curl', '-fsSL', '--proto', '=https', '--max-time', '300']
BUILD = Path('.build')
STOCK = BUILD / 'stock-recovery.squashfs'
STOCK_KERNEL = BUILD / 'stock-recovery-kernel.bin'
MAIN_KERNEL = BUILD / 'stock-main-kernel.bin'
MAIN_ROOT = BUILD / 'stock-main.squashfs'
OTA_SPL = BUILD / 'stock-boot.bin'
METADATA = BUILD / 'recovery/ota.json'


def digest(path):
    with path.open('rb') as f:
        return file_digest(f, 'sha256').hexdigest()


def verified_inputs(stock=STOCK):
    source = json.loads(METADATA.read_text())
    for path, key in ((stock, 'stock_sha'), (STOCK_KERNEL, 'kernel_sha')):
        if digest(path) != source[key]:
            raise ValueError(f'{path.name} no longer matches the verified OTA')
    return source


def select_asset(release):
    tag = release['tag_name']
    if release['draft'] or release['prerelease'] or not re.fullmatch(r'[0-9]+\.[0-9]{2}', tag):
        raise ValueError('Expected a stable DISC firmware release')
    version = int(tag.replace('.', ''))
    candidates = [a for a in release['assets']
                  if re.fullmatch(r'SNOWSKY_DISC_update_[0-9]{8}_v[0-9]+\.zip', a['name'])]
    if len(candidates) != 1 or not candidates[0]['name'].endswith(f'_v{version}.zip'):
        raise ValueError(f'Expected exactly one encrypted OTA matching {tag}')
    asset = candidates[0]
    url = f"https://github.com/{REPO}/releases/download/{tag}/{asset['name']}"
    if asset['browser_download_url'] != url or asset['state'] != 'uploaded':
        raise ValueError('Unexpected OTA asset origin or state')
    if not re.fullmatch('sha256:[0-9a-f]{64}', asset.get('digest') or ''):
        raise ValueError('Missing GitHub SHA-256 for the encrypted OTA')
    return tag, url, asset['digest'][7:]


def verify_spl(path):
    # The selector calls absolute addresses shared by the two reviewed builds.
    # Only an exact full partition can establish both pre- and post-patch IDs.
    stock = factory.read_stock(path)
    factory.patch(stock, factory.SELECTOR.read_bytes())


def component_images(folder, version):
    manifest = openssl_aes_decrypt((folder / 'ota_update.in.enc').read_bytes(), OTA_KEY)
    return {i['img_type']: i for i in image_manifest(manifest.decode(), version)}


def extract(archive, work, tag):
    with zipfile.ZipFile(archive) as z:
        names = z.namelist()
        if len(set(names)) != len(names) or any(i.file_size > MAX_FILE_BYTES for i in z.infolist()):
            raise ValueError('Duplicate or oversized OTA member')
    source = work / 'source'
    source.mkdir()
    safe_extract_zip(archive, source)
    config = parse_ota_config((source / 'ota_config.in').read_text())
    version = int(tag.replace('.', ''))
    recovery = int(config['recovery_version'])
    if config['current_version'] != str(version) or recovery <= 0:
        raise ValueError('OTA configuration disagrees with release')
    components = {'main_os': version, 'recovery': recovery}
    expected = {source / k / f'ota_v{v}/ota_update.in.enc' for k, v in components.items()}
    if set(source.rglob('ota_update.in.enc')) != expected:
        raise ValueError('Missing, ambiguous or unsupported OTA components')

    main_dir = source / 'main_os' / f'ota_v{version}'
    rec_dir = source / 'recovery' / f'ota_v{recovery}'
    main = component_images(main_dir, version)
    rec = component_images(rec_dir, recovery)
    if int(rec['rootfs']['img_size']) > 24 << 20:
        raise ValueError('Stock Recovery exceeds safe size')
    if int(main['rootfs']['img_size']) > 120 << 20:
        raise ValueError('Stock MainOS exceeds safe size')
    if any(not 64 < int(component['kernel']['img_size']) <= 8 << 20 for component in (main, rec)):
        raise ValueError('Invalid kernel size')

    # The archive's pinned extractor verifies each decrypted chunk, the
    # assembled size and digest, and the SquashFS superblock.
    extra = [(component, kind, image) for component, images in (('main_os', main), ('recovery', rec))
             for kind, image in images.items() if kind not in ('kernel', 'rootfs')]
    if len(extra) > 1 or (extra and extra[0][1] not in ('uboot', 'u-boot', 'spl')):
        raise ValueError('Ambiguous or unsupported OTA boot images')
    rootfs = decrypt_component(rec_dir, work / 'recovery', recovery)
    (work / 'recovery' / rec['kernel']['img_name']).replace(work / STOCK_KERNEL.name)
    main_rootfs = decrypt_component(main_dir, work / 'main_os', version)
    (work / 'main_os' / main['kernel']['img_name']).replace(work / MAIN_KERNEL.name)
    main_rootfs.replace(work / MAIN_ROOT.name)
    spl_source = 'verified-factory-profile'
    if extra:
        component, kind, image = extra[0]
        boot = work / component / image['img_name']
        verify_spl(boot)
        # A previous OTA can supply a legitimate old SPL, but it can never
        # replace the newer rescue payload.
        if digest(boot) == factory.JUL.stock:
            boot.replace(work / OTA_SPL.name)
            spl_source = f'ota/{component}/{kind}'
    return rootfs, dict(recovery_version=recovery, stock_sha=rec['rootfs']['img_sha256'].lower(),
                        kernel_sha=rec['kernel']['img_sha256'].lower(), spl_source=spl_source,
                        main_kernel_sha=main['kernel']['img_sha256'].lower(),
                        main_root_sha=main['rootfs']['img_sha256'].lower(),
                        main_kernel_size=int(main['kernel']['img_size']))


def prepare(release, archive=BUILD / 'ota.zip'):
    tag, url, sha = select_asset(release)
    print(f'Using DISC OTA {tag}: {url}', flush=True)
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        work = Path(tmp)
        if not archive.exists() or digest(archive) != sha:
            download = work / 'download.zip'
            subprocess.run([*CURL, '--max-filesize', str(512 << 20), url, '-o', download], check=True)
            if digest(download) != sha:
                raise ValueError('Encrypted OTA SHA-256 mismatch')
            download.replace(archive)
        stock, info = extract(archive, work, tag)
        # Derive capabilities independently for each kernel, never from the
        # OTA version, the installed OS or the available SPL payload.
        info.update(tag=tag, url=url, ota_sha=sha,
                    recovery_nand=reviewed_ids((work / STOCK_KERNEL.name).read_bytes()),
                    main_nand=reviewed_ids((work / MAIN_KERNEL.name).read_bytes()))
        inputs = [(stock, STOCK, info['stock_sha']), (work / STOCK_KERNEL.name, STOCK_KERNEL, info['kernel_sha']),
                  (work / MAIN_KERNEL.name, MAIN_KERNEL, info['main_kernel_sha']),
                  (work / MAIN_ROOT.name, MAIN_ROOT, info['main_root_sha'])]
        if info['spl_source'].startswith('ota/'):
            inputs.append((work / OTA_SPL.name, OTA_SPL, factory.JUL.stock))
        for src, dst, expected in inputs:
            if not dst.exists() or digest(dst) != expected:
                src.replace(dst)
        data = json.dumps(info, sort_keys=True, indent=2) + '\n'
        if not METADATA.exists() or METADATA.read_text() != data:
            metadata = work / 'ota.json'
            metadata.write_text(data)
            metadata.replace(METADATA)
        print(f"Recovery v{info['recovery_version']} SHA-256={info['stock_sha']} SPL={info['spl_source']}")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--header', type=Path, help='emit identities for an already verified OTA')
    stock = parser.parse_args().header
    if stock:
        info = verified_inputs(stock)
        print(f'#define RECOVERY_STOCK_SHA "{info["stock_sha"]}"')
        print(f'#define RECOVERY_STOCK_BYTES {stock.stat().st_size}u')
        for component in ('main', 'recovery'):
            print(f'#define {component.upper()}_NAND_IDS "{id_list(info[component + "_nand"])}"')
    else:
        # CI resolves this separately so the build never needs a token.
        metadata = os.environ.get('OTA_RELEASE_JSON')
        prepare(json.loads(Path(metadata).read_bytes() if metadata else subprocess.check_output([*CURL, LATEST])))
