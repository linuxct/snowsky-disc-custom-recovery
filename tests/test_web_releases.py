# SPDX-License-Identifier: AGPL-3.0-or-later
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import web_releases as web


def release(tag):
    return dict(tag_name=tag, draft=False, prerelease=False, id=1, assets=[
        dict(name='a', state='uploaded', id=2, size=1, digest='sha256:' + 'a' * 64),
        dict(name='b', state='uploaded', id=3, size=2, digest='sha256:' + 'b' * 64)])


class WebReleases(unittest.TestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.sdcr = release('v0.1.0')
        self.commit = '1' * 40
        self.archive = [[release('2.73'), release('2.57')], [release('2.75')]]

    def resolve(self):
        replies = [self.sdcr, {'sha': self.commit}, self.archive]
        with patch.object(web, 'api', side_effect=replies):
            web.resolve(self.directory)
        return (self.directory / 'web-release-id.txt').read_text()

    def test_numeric_latest_two_across_pages_excluding_unpublished_and_previews(self):
        self.archive[0].extend([dict(release('4.00'), prerelease=True),
                                dict(release('3.00'), draft=True), release('10.00')])
        self.resolve()
        selected = json.loads((self.directory / 'web-releases.json').read_text())
        self.assertEqual([r['tag_name'] for r in selected], ['10.00', '2.75'])

    def test_traffic_metadata_and_order_do_not_create_a_build_loop(self):
        initial = self.resolve()
        self.sdcr['assets'].reverse()
        self.sdcr['assets'][0]['download_count'] = 1
        self.archive.reverse()
        self.archive[0][0]['body'] = 'updated notes'
        self.assertEqual(self.resolve(), initial)

    def test_both_release_sources_late_uploads_and_corrected_assets_trigger_rebuilds(self):
        previous = self.resolve()
        self.commit = '2' * 40
        moved = self.resolve()
        self.assertNotEqual(previous, moved)
        self.sdcr = release('v0.2.0')
        current = self.resolve()
        self.assertNotEqual(current, moved)
        new = release('2.80')
        assets, new['assets'] = new['assets'], []
        self.archive[0].append(new)
        replaced = [dict(assets[0], digest='sha256:' + 'c' * 64), assets[1]]
        for variant in ([], [dict(assets[0], state='new', digest=None)], assets, replaced):
            new['assets'] = variant
            previous, current = current, self.resolve()
            self.assertNotEqual(previous, current)

    def test_invalid_inputs_cannot_advance_deployment_marker(self):
        initial = self.resolve()
        self.archive = [[]]
        with self.assertRaises(ValueError):
            self.resolve()
        self.sdcr = dict(self.sdcr, draft=True)
        with self.assertRaises(ValueError):
            self.resolve()
        self.assertEqual((self.directory / 'web-release-id.txt').read_text(), initial)


if __name__ == '__main__':
    unittest.main()
