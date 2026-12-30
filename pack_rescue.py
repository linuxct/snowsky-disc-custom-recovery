# SPDX-License-Identifier: AGPL-3.0-or-later
"""Package the verified DISC SPL and matching Recovery and MainOS pairs."""
from hashlib import sha256
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile

from ota import BUILD, CURL, MAIN_KERNEL, MAIN_ROOT, OTA_SPL, STOCK, STOCK_KERNEL, digest, verified_inputs
from kernel_nand import id_list
from spl import factory

DISKOS = 'e0bc4785e9011e4197d12e813d0fcd87c6f4d8b3'
DDR = 'disc_spl_lpddr3.bin'
OUTPUT = BUILD / 'dist/sdcr-rescue.zip'


def dependency(dest, uri, expected):
    cached = BUILD / 'spl' / dest.name
    if not cached.exists() or digest(cached) != expected:
        subprocess.run([*CURL, '--max-filesize', '65536', f'https://raw.githubusercontent.com/{uri}',
                        '-o', dest], check=True)
        if digest(dest) != expected:
            raise ValueError(f'Unexpected upstream dependency: {dest.name}')
        shutil.copyfile(dest, cached)
    else:
        shutil.copyfile(cached, dest)


def stage(root, discfw):
    source = verified_inputs()
    # Never use a NAND dump directory as a ZIP source. The only possible
    # non-OTA input is one exact 2 MiB boot image with verified SPI CRCs.
    if source['spl_source'].startswith('ota/'):
        path = OTA_SPL
    elif os.getenv('SPL_STOCK'):
        path = Path(os.environ['SPL_STOCK'])
    else:
        raise ValueError('OTA has no SPL: supply the verified factory image via SPL_STOCK')
    stock = factory.read_stock(path)
    if factory.profile(sha256(stock).hexdigest()) != factory.JUL:
        raise ValueError('Rescue requires the July 2026 stock SPL, not a downgrade')
    (root / 'stock-boot.bin').write_bytes(stock)
    shutil.copyfile(STOCK, root / 'stock-recovery.squashfs')
    shutil.copyfile(STOCK_KERNEL, root / STOCK_KERNEL.name)
    for path, key in ((MAIN_KERNEL, 'main_kernel_sha'), (MAIN_ROOT, 'main_root_sha')):
        if digest(path) != source[key]:
            raise ValueError(f'{path.name} no longer matches the verified OTA')
        shutil.copyfile(path, root / path.name)
    (root / 'stock_hashes.py').write_text(
        f'KERNEL_SHA = {source["kernel_sha"]!r}\nROOTFS_SHA = {source["stock_sha"]!r}\n'
        f'MAIN_KERNEL_SHA = {source["main_kernel_sha"]!r}\nMAIN_KERNEL_SIZE = {source["main_kernel_size"]}\n'
        f'MAIN_ROOT_SHA = {source["main_root_sha"]!r}\n'
        f'RECOVERY_NAND_IDS = {id_list(source["recovery_nand"])!r}\n'
        f'MAIN_NAND_IDS = {id_list(source["main_nand"])!r}\n')

    for name in ('rescue.py', 'rescue.cmd', 'rescue.sh'):
        shutil.copyfile(Path('rescue') / name, root / name)
    (root / 'assets').mkdir()
    for name in ('README.md', 'LICENSE', 'assets/logo.svg', 'assets/icon.svg'):
        shutil.copyfile(name, root / name)
    (root / 'spl').mkdir()
    for name in ('run.py', 'stock.py', 'factory.py', 'interrupted.py', 'nand_profiles.h', 'boot-matrix.h'):
        shutil.copyfile(Path('spl') / name, root / 'spl' / name)
    (root / BUILD / 'spl').mkdir(parents=True)
    for name in ('rescue-read.bin', 'rescue-write.bin', 'rescue-main.bin'):
        image = BUILD / 'spl' / name
        if digest(image) != image.with_suffix('.bin.sha256').read_text().split()[0]:
            raise ValueError(f'Unexpected rescue probe: {name}')
        shutil.copyfile(image, root / image)
        (root / image.with_suffix('.bin.sha256')).write_text(f'{digest(image)}  {image}\n')

    dependency(root / DDR, f'b0hemia/diskos/{DISKOS}/flash/{DDR}',
               '907f4c924d5d5a733e532cd07efec58f24baa566f104ab058f59686808579fb9')
    dependency(root / 'diskOS-LICENSE', f'b0hemia/diskos/{DISKOS}/LICENSE',
               'fd3cc13d72fc81a51cfc06d191ac26e3de8f3d33587ba142c89e71bd38596e06')
    dependency(root / 'discfw-LICENSE', f'olegantonyan/discfw/{discfw}/LICENSE',
               '3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986')
    (root / 'sources.txt').write_text(
        f'SDCR: https://github.com/linuxct/snowsky-disc-custom-recovery/tree/{os.getenv("GITHUB_SHA", "main")}\n'
        f'FiiO {source["tag"]}, Recovery v{source["recovery_version"]}: {source["url"]}\n'
        f'OTA SHA-256: {source["ota_sha"]}\nFiiO boot: {source["spl_source"]} ({factory.JUL.date})\n'
        f'Factory SPL SHA-256: {factory.JUL.stock}\n'
        f'diskOS USB DDR stage (RAM only): https://github.com/b0hemia/diskos/tree/{DISKOS}/spl-src\n'
        f'discfw NAND and SHA-256: https://github.com/olegantonyan/discfw/tree/{discfw}/flasher-app/writer\n')
    files = sorted(p.relative_to(root) for p in root.rglob('*') if p.is_file())
    (root / 'SHA256SUMS').write_text(''.join(f'{digest(root / p)}  {p}\n' for p in files))
    return files + [Path('SHA256SUMS')]


def package(discfw):
    OUTPUT.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        root = Path(tmp) / 'kit'
        root.mkdir()
        files = stage(root, discfw)
        archive = Path(tmp) / OUTPUT.name
        with zipfile.ZipFile(archive, 'w') as bundle:
            for path in files:
                item = zipfile.ZipInfo(path.as_posix())
                item.external_attr = (0o100755 if path.suffix == '.sh' else 0o100644) << 16
                item.compress_type = zipfile.ZIP_DEFLATED
                with (root / path).open('rb') as src, bundle.open(item, 'w') as dst:
                    shutil.copyfileobj(src, dst)
        extracted = Path(tmp) / 'rescue test'
        with zipfile.ZipFile(archive) as bundle:
            bundle.extractall(extracted)
        subprocess.run(['sh', 'rescue.sh', '--verify'], cwd=extracted, check=True)
        archive.replace(OUTPUT)
        OUTPUT.with_suffix('.zip.sha256').write_text(f'{digest(OUTPUT)}  {OUTPUT.name}\n')
    print(f'Verified {OUTPUT}')


if __name__ == '__main__':
    import sys
    package(sys.argv[1])
