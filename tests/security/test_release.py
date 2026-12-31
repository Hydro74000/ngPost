import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).resolve().parents[2] / '.github/scripts/release-checksums.py'


class ReleaseChecksumTests(unittest.TestCase):
    def test_hashes_cover_every_artifact_without_keys_and_are_repeatable(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            artifacts = root / 'artifacts'
            artifacts.mkdir()
            names = ['ngPost-v5.6-linux.tar.gz', 'ngPost-v5.6-windows.zip',
                     'ngPost-v5.6-setup.exe', 'ngPost-v5.6-macos.zip',
                     'ngPost-v5.6.AppImage', 'ngPost-v5.6.AppImage.zsync', 'ngPost.spdx.json']
            for name in names:
                (artifacts / name).write_bytes(name.encode())
            env = {k: v for k, v in os.environ.items() if not any(x in k for x in ('SIGNING', 'APPLE_'))}
            env['RELEASE_TAG'] = 'v5.6'
            command = ['python3', str(SCRIPT)]
            subprocess.run(command, cwd=root, env=env, check=True, capture_output=True)
            manifest = json.loads((artifacts / 'manifest.json').read_text())
            self.assertEqual(manifest['tag'], 'v5.6')
            self.assertEqual([a['name'] for a in manifest['assets']], sorted(names))
            expected_lines = []
            for asset in manifest['assets']:
                data = (artifacts / asset['name']).read_bytes()
                digest = hashlib.sha256(data).hexdigest()
                self.assertEqual(asset['sha256'], digest)
                self.assertEqual(asset['size'], len(data))
                expected_lines.append(digest + '  ' + asset['name'] + '\n')
            sums = (artifacts / 'SHA256SUMS').read_text()
            self.assertEqual(sums, ''.join(expected_lines))
            subprocess.run(command, cwd=root, env=env, check=True, capture_output=True)
            self.assertEqual(json.loads((artifacts / 'manifest.json').read_text()), manifest)
            self.assertEqual((artifacts / 'SHA256SUMS').read_text(), sums)
            self.assertFalse(list(artifacts.glob('*.sig')))

    def test_invalid_assets_and_empty_release_are_rejected(self):
        for name in (None, 'bad\nname.zip', 'manifest.json.sig'):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                (root / 'artifacts').mkdir()
                if name:
                    (root / 'artifacts' / name).write_bytes(b'bad')
                result = subprocess.run(['python3', str(SCRIPT)], cwd=root,
                                        env=dict(os.environ, RELEASE_TAG='v5.6'), capture_output=True)
                self.assertNotEqual(result.returncode, 0)

    def test_output_symlinks_are_rejected_without_overwriting_target(self):
        for name in ('manifest.json', 'SHA256SUMS'):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                artifacts = root / 'artifacts'
                artifacts.mkdir()
                target = root / 'keep.txt'
                target.write_bytes(b'keep')
                (artifacts / 'app.zip').write_bytes(b'archive')
                (artifacts / name).symlink_to(target)
                result = subprocess.run(['python3', str(SCRIPT)], cwd=root,
                                        env=dict(os.environ, RELEASE_TAG='v5.6'), capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(target.read_bytes(), b'keep')


DELTA = Path(__file__).resolve().parents[2] / '.github/scripts/release-notes-delta.py'

# release_notes.txt as the release workflow reads it: the version in
# preparation first, bilingual, then the older versions.
NOTES = '''####################################################
###       Release: ngPost v9.1                   ###
###       date:    2026/09/24                    ###
####################################################

Intro paragraph.

====================================================
1. FUNCTIONAL CHANGES
====================================================

--- Improvements ---

- Parent feature:
  * old detail
    continued{sub}
- Other feature:
  * other detail{item}

====================================================
Notes de version (Français) :

--- Améliorations ---

- Fonction parente :
  * ancien détail{fr}

####################################################
###       Release: ngPost v9.0                   ###
###       date:    2026/09/01                    ###
####################################################

- Older release entry
'''
ADDITIONS = {'sub': '\n  * new detail\n    on two lines',
             'item': '\n- New feature:\n  * its detail',
             'fr': '\n  * nouveau détail'}
UNCHANGED = {'sub': '', 'item': '', 'fr': ''}


class ReleaseNotesDeltaTests(unittest.TestCase):
    def delta(self, before, after, previous='v9.1-unstable.1'):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            notes = root / 'release_notes.txt'

            def git(*args):
                subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t', *args],
                               cwd=root, check=True, capture_output=True)
            git('init', '-q')
            notes.write_text(before, encoding='utf-8')
            git('add', 'release_notes.txt')
            git('commit', '-q', '-m', 'previous')
            git('tag', 'v9.1-unstable.1')
            notes.write_text(after, encoding='utf-8')
            result = subprocess.run(['python3', str(DELTA), '--previous', previous], cwd=root,
                                    capture_output=True, text=True, encoding='utf-8', check=True)
            return result.stdout

    def test_only_the_increment_under_its_titles_and_parent_item(self):
        out = self.delta(NOTES.format(**UNCHANGED), NOTES.format(**ADDITIONS))
        for expected in ('1. FUNCTIONAL CHANGES', '--- Improvements ---', '- Parent feature:',
                         '  * new detail\n    on two lines', '- New feature:\n  * its detail',
                         'Notes de version (Français) :', '--- Améliorations ---',
                         '- Fonction parente :\n  * nouveau détail'):
            self.assertIn(expected, out)
        for absent in ('old detail', 'other detail', '- Other feature:', 'ancien détail',
                       'Intro paragraph', 'Older release entry', 'Release:', 'date:'):
            self.assertNotIn(absent, out)

    def test_a_reworded_entry_is_shown_whole(self):
        before = NOTES.format(**UNCHANGED)
        out = self.delta(before, before.replace('    continued', '    reworded'))
        self.assertIn('- Parent feature:\n  * old detail\n    reworded', out)
        self.assertNotIn('other detail', out)

    def test_no_new_entry_prints_nothing(self):
        notes = NOTES.format(**ADDITIONS)
        self.assertEqual(self.delta(notes, notes), '')

    def test_unreadable_previous_notes_give_the_whole_section(self):
        notes = NOTES.format(**ADDITIONS)
        out = self.delta(notes, notes, previous='v0-missing')
        for expected in ('Intro paragraph.', 'old detail', 'new detail', 'ancien détail'):
            self.assertIn(expected, out)
        self.assertNotIn('Older release entry', out)

    def test_first_build_of_a_new_version_gives_its_whole_section(self):
        older = NOTES.format(**UNCHANGED).split('####################################################\n'
                                               '###       Release: ngPost v9.0')[1]
        before = '####################################################\n###       Release: ngPost v9.0' + older
        out = self.delta(before, NOTES.format(**ADDITIONS))
        for expected in ('old detail', 'new detail', 'other detail', 'ancien détail'):
            self.assertIn(expected, out)
        self.assertNotIn('Older release entry', out)


ZSYNC = Path(__file__).resolve().parents[2] / '.github/scripts/add-other-channel-zsync.py'
spec = importlib.util.spec_from_file_location('add_other_channel_zsync', ZSYNC)
zsync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(zsync)


class OtherChannelZsyncTests(unittest.TestCase):
    """What keeps the AppImages of a channel updatable when the other one publishes."""

    def test_the_last_build_of_a_channel_is_the_first_listed_one(self):
        releases = [{'tagName': t, 'isPrerelease': p, 'isDraft': d} for t, p, d in (
            ('v5.8-unstable.20261231.301.aaaaaaa', True, True),
            ('v6.0-preview_20261231.300.bbbbbbb', True, False),
            ('v5.8-unstable.20261230.299.ccccccc', True, False),
            ('v5.8-unstable.20261229.298.ddddddd', True, False),
            ('v5.7', False, False))]
        self.assertEqual(zsync.last_build(releases, 'unstable'), releases[2]['tagName'])
        self.assertEqual(zsync.last_build(releases, 'preview'), releases[1]['tagName'])
        self.assertIsNone(zsync.last_build(releases[4:], 'preview'))
        self.assertIsNone(zsync.last_build([dict(releases[1], tagName='v5.8-preview.1/../x')], 'preview'))

    def test_the_copy_names_its_appimage_by_its_full_address(self):
        tag = 'v6.0-preview_20261231.300.bbbbbbb'
        appimage = f'ngPost-{tag}-x86_64.AppImage'
        # The checksums may hold anything, a line that looks like a header included.
        checksums = b'\x00\xff\n\nURL: x\n\x01'
        header = f'zsync: 0.6.2\nFilename: {appimage}\nLength: 9\nURL: {appimage}\nSHA-1: ab'
        out = zsync.with_full_address(header.encode() + b'\n\n' + checksums, tag, appimage)
        self.assertTrue(out.endswith(b'\nSHA-1: ab\n\n' + checksums))
        self.assertIn(f'\nURL: https://github.com/Hydro74000/ngPost/releases/download/{tag}/{appimage}\n'
                      .encode(), out)
        for broken in (b'', b'not found', header.replace('URL: ', 'Url: ').encode() + b'\n\n',
                       header.replace(appimage, 'other.AppImage').encode() + b'\n\n'):
            with self.assertRaises(SystemExit):
                zsync.with_full_address(broken, tag, appimage)

    def test_the_other_channel_comes_with_its_appimage_or_not_at_all(self):
        tag, image = 'v5.8-unstable.20261230.222.2bff0fd', b'the image'
        name = f'ngPost-{tag}-x86_64.AppImage'
        header = (f'zsync: 0.6.2\nFilename: {name}\nLength: {len(image)}\nURL: {name}\n'
                  f'SHA-1: {hashlib.sha1(image).hexdigest()}').encode() + b'\n\n\x00\xff'
        listed = json.dumps([{'tagName': tag, 'isPrerelease': True, 'isDraft': False}]).encode()
        for published, added in ((image, {name, name + '.zsync'}), (b'another!!', set())):
            def gh(*arguments, published=published):
                if arguments[1] == 'list':
                    return listed
                return header if arguments[-3].endswith('.zsync') else published

            with tempfile.TemporaryDirectory() as folder, mock.patch.object(zsync, 'gh', gh), \
                    mock.patch('sys.argv', ['x', 'preview', folder]), \
                    contextlib.redirect_stdout(io.StringIO()):
                if added:
                    self.assertEqual(zsync.main(), 0)
                else:
                    with self.assertRaises(SystemExit):
                        zsync.main()
                self.assertEqual({path.name for path in Path(folder).iterdir()}, added)


class ReleaseIdentityTests(unittest.TestCase):
    """The tag a push publishes under: what the in-app update check reads."""

    def identity(self, ref, **inputs):
        workflow = (Path(__file__).resolve().parents[2] / '.github/workflows/release.yml').read_text(encoding='utf-8')
        script = workflow.split('id: metadata', 1)[1].split('run: |\n', 1)[1].split('\n  build-linux:', 1)[0]
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'src').mkdir()
            (root / 'src/ngPost_core.pri').write_text('VERSION = 9.9\n')
            stub = root / 'git'
            stub.write_text('#!/bin/sh\n[ "$1" = rev-parse ] && echo abcdef0\nexit 0\n')
            stub.chmod(0o755)
            env = dict(os.environ, PATH=f'{root}{os.pathsep}{os.environ["PATH"]}', UPDATES_ONLY='false',
                       PUBLISH_REQUESTED='false', RELEASE_INPUT='', PRERELEASE_INPUT='false',
                       GITHUB_REF=ref, GITHUB_EVENT_NAME='push', GITHUB_RUN_NUMBER='300',
                       GITHUB_OUTPUT=str(root / 'output'))
            env.update(inputs)
            subprocess.run(['bash', '-c', script], cwd=root, env=env, check=True, capture_output=True)
            return dict(line.split('=', 1) for line in (root / 'output').read_text().splitlines())

    def test_each_branch_publishes_its_own_channel(self):
        for branch, channel, mark in (('devel', 'unstable', '.'), ('devel-preview', 'preview', '_')):
            out = self.identity('refs/heads/' + branch)
            self.assertRegex(out['release_tag'], rf'^v9\.9-{channel}[{mark}][0-9]{{8}}\.300\.abcdef0$')
            self.assertEqual(out['channel'], channel)
            self.assertEqual(out['prerelease'], 'true')
            self.assertEqual(out['appimage_update_glob'], f'ngPost-v*-{channel}{mark}*-x86_64.AppImage.zsync')
        out = self.identity('refs/heads/master')
        self.assertEqual((out['release_tag'], out['channel'], out['prerelease']), ('v9.9', 'stable', 'false'))

    def test_a_preview_asked_by_hand_stays_out_of_older_unstable_builds(self):
        def asked(tag):
            return self.identity('refs/heads/devel-preview', RELEASE_INPUT=tag, PRERELEASE_INPUT='true')

        for tag in ('v9.9-preview_1', 'v9.9-rc.1'):
            self.assertEqual(asked(tag)['release_tag'], tag)
        for tag in ('v9.9-preview.1', 'v9.9-preview', 'v9.9'):
            with self.assertRaises(subprocess.CalledProcessError):
                asked(tag)
