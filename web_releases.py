# SPDX-License-Identifier: AGPL-3.0-or-later
"""Resolve WebUSB inputs once; never use download counts as a release change signal."""
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess

SDCR = 'linuxct/snowsky-disc-custom-recovery'
ARCHIVE = 'linuxct/snowsky-disc-firmware-archive'


def firmware_releases(releases):
    stable = [r for r in releases if not r['draft'] and not r['prerelease'] and
              re.fullmatch(r'[0-9]+\.[0-9]{2}', r['tag_name'])]
    if not stable:
        raise ValueError('No stable DISC firmware')
    return sorted(stable, key=lambda r: int(r['tag_name'].replace('.', '')), reverse=True)[:2]


def release_id(sdcr, commit, firmware):
    # Track late uploads and replacements, but not edited notes, counters or API ordering.
    inputs = [commit]
    for release in (sdcr, *firmware):
        assets = sorted((a['name'], a['id'], a['state'], a['size'], a.get('digest'))
                        for a in release['assets'])
        inputs.append((release['tag_name'], release['id'], assets))
    return sha256(json.dumps(inputs, separators=(',', ':')).encode()).hexdigest()


def api(path, *args):
    return json.loads(subprocess.check_output(['gh', 'api', 'repos/' + path, *args]))


def resolve(directory):
    sdcr = api(f'{SDCR}/releases/latest')
    tag = sdcr['tag_name']
    if sdcr['draft'] or sdcr['prerelease'] or not re.fullmatch(r'v[0-9]+\.[0-9]+\.[0-9]+', tag):
        raise ValueError('Expected a stable SDCR release')
    commit = api(f'{SDCR}/commits/refs/tags/{tag}')['sha']
    if not re.fullmatch('[0-9a-f]{40}', commit):
        raise ValueError('Invalid SDCR tag commit')
    pages = api(f'{ARCHIVE}/releases?per_page=100', '--paginate', '--slurp')
    firmware = firmware_releases(r for page in pages for r in page)
    directory.mkdir(exist_ok=True)
    (directory / 'web-sdcr.json').write_text(json.dumps(sdcr))
    (directory / 'web-sdcr.sha').write_text(commit + '\n')
    (directory / 'web-releases.json').write_text(json.dumps(firmware))
    (directory / 'web-release-id.txt').write_text(release_id(sdcr, commit, firmware) + '\n')
    print('SDCR', tag, commit, '· FiiO', ', '.join(r['tag_name'] for r in firmware))


if __name__ == '__main__':
    resolve(Path('.build'))
