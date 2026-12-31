#!/usr/bin/env python3
"""Add the AppImage of the other pre-release channel's last build to a release.

An AppImage updated from outside ngPost (AppImageUpdate, Gear Lever...) follows
"latest-pre": the last pre-release, whichever channel it is from, then the
.zsync its own channel names. With only its own, a preview would leave the
unstable AppImages without any update, and the reverse. AppImageUpdate reads the
.zsync, which names its AppImage by its full address; Gear Lever wants the
AppImage itself in the release where it found the .zsync: both go, or none.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

REPOSITORY = 'Hydro74000/ngPost'
OTHER = {'unstable': 'preview', 'preview': 'unstable'}


def last_build(releases, channel):
    """The first release of channel in GitHub's order, newest first."""
    tag = re.compile(r'v[0-9]+(?:\.[0-9]+)+-' + re.escape(channel) + r'[._][A-Za-z0-9._-]+')
    return next((r['tagName'] for r in releases
                 if r.get('isPrerelease') and not r.get('isDraft') and tag.fullmatch(r['tagName'])),
                None)


def with_full_address(zsync, tag, appimage):
    """zsync, a header of text lines then binary checksums, with an absolute URL."""
    header, separator, checksums = zsync.partition(b'\n\n')
    lines = header.split(b'\n')
    urls = [i for i, line in enumerate(lines) if line.startswith(b'URL: ')]
    if not separator or not lines[0].startswith(b'zsync: ') or len(urls) != 1:
        raise SystemExit('Unexpected .zsync header')
    if f'Filename: {appimage}'.encode() not in lines:
        raise SystemExit('The .zsync is not the one of ' + appimage)
    address = f'https://github.com/{REPOSITORY}/releases/download/{tag}/{appimage}'
    lines[urls[0]] = b'URL: ' + address.encode()
    return b'\n'.join(lines) + separator + checksums


def is_the_one_of(appimage, zsync):
    """Whether the bytes of appimage are those the .zsync was made from."""
    header = zsync.partition(b'\n\n')[0].split(b'\n')
    digest = hashlib.sha1(appimage, usedforsecurity=False).hexdigest()  # the one zsync has
    return f'Length: {len(appimage)}'.encode() in header and f'SHA-1: {digest}'.encode() in header


def gh(*arguments):
    return subprocess.run(['gh', *arguments, '--repo', REPOSITORY], check=True,
                          capture_output=True).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('channel', choices=sorted(OTHER))
    parser.add_argument('artifacts', type=Path)
    args = parser.parse_args()
    other = OTHER[args.channel]
    tag = last_build(json.loads(gh('release', 'list', '--limit', '100', '--json',
                                   'tagName,isDraft,isPrerelease')), other)
    if not tag:
        print(f'No {other} release yet: nothing to add.')
        return 0
    appimage = f'ngPost-{tag}-x86_64.AppImage'
    zsync = gh('release', 'download', tag, '--pattern', appimage + '.zsync', '--output', '-')
    addressed = with_full_address(zsync, tag, appimage)
    image = gh('release', 'download', tag, '--pattern', appimage, '--output', '-')
    if not is_the_one_of(image, zsync):
        raise SystemExit('The .zsync is not the one of the published ' + appimage)
    (args.artifacts / appimage).write_bytes(image)
    (args.artifacts / (appimage + '.zsync')).write_bytes(addressed)
    print('Added', appimage, 'and its .zsync')
    return 0


if __name__ == '__main__':
    sys.exit(main())
