"""Run the unmodified 5.5.1 C++ updater against a candidate release archive.

The candidate is presented as a future stable release, including when CI builds
an unstable artifact. Bytes inside the archive are unchanged. Run sequentially
on disposable runners: the old client uses fixed /tmp paths on Unix.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from check_release_package import check_version, stop
from test_update_e2e import executable

RESTART_TIMEOUT = 60  # seconds; the 5.5.1 script replaces ngPost in about 2 s


def windows_powershell_module_path():
    """The system PSModulePath, as ngPost started from Explorer inherits it, or None.

    The 5.5.1 script runs Expand-Archive in Windows PowerShell 5.1. Started from
    pwsh 7 (CI steps are), 5.1 inherits pwsh's PSModulePath and loads pwsh's own
    Microsoft.PowerShell.Archive: 1.2.7, shipped with pwsh 7.6.11, calls an
    ExtractToDirectory overload .NET Framework lacks, and nothing is extracted.
    """
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r'SYSTEM\CurrentControlSet\Control\Session Manager\Environment') as key:
            value, _ = winreg.QueryValueEx(key, 'PSModulePath')
    except OSError:
        return None  # Windows PowerShell then uses its own default
    return os.path.expandvars(value)


def running(binary):
    if os.name == 'nt':
        command = ['powershell', '-NoProfile', '-Command',
                   'Get-CimInstance Win32_Process | Where-Object { '
                   '$_.ExecutablePath -eq $env:NGPOST_TEST_BINARY } | Select-Object -ExpandProperty ProcessId']
        output = subprocess.check_output(command, env=dict(os.environ, NGPOST_TEST_BINARY=str(binary)))
        return [int(pid) for pid in output.split()]
    output = subprocess.check_output(['ps', '-axo', 'pid=,args='], text=True)
    return [int(line.strip().split(None, 1)[0]) for line in output.splitlines()
            if len(line.strip().split(None, 1)) == 2
            and (line.strip().split(None, 1)[1] == str(binary)
                 or line.strip().split(None, 1)[1].startswith(str(binary) + ' '))]


def processes_under(root):
    """(pid, command line) of every process whose executable or arguments name root."""
    if os.name == 'nt':
        command = ['powershell', '-NoProfile', '-Command',
                   'Get-CimInstance Win32_Process | Where-Object { '
                   '([string]$_.ExecutablePath + [string]$_.CommandLine).IndexOf('
                   '$env:NGPOST_TEST_ROOT, [StringComparison]::OrdinalIgnoreCase) -ge 0 } | '
                   'ForEach-Object { [string]$_.ProcessId + [char]32 + [string]$_.CommandLine }']
        output = subprocess.check_output(command, text=True, errors='replace',
                                         env=dict(os.environ, NGPOST_TEST_ROOT=str(root)))
        markers = ('',)  # PowerShell already filtered
    else:
        output = subprocess.check_output(['ps', '-axo', 'pid=,args='], text=True, errors='replace')
        markers = (str(root), '/tmp/ngPost-update')  # the old client's fixed paths
    found = []
    for line in output.splitlines():
        pid, _, args = line.strip().partition(' ')
        if pid.isdigit() and int(pid) != os.getpid() and any(m in args for m in markers):
            found.append((int(pid), args.strip()))
    return found


def snapshot(root, elapsed):
    """One line: what the old script runs now, and how far its extraction got."""
    extracted = root / 'ngPost-update' if os.name == 'nt' else Path('/tmp/ngPost-update')
    try:
        files = sum(1 for path in extracted.rglob('*') if path.is_file()) if extracted.exists() else '-'
    except OSError:
        files = '?'
    names = sorted({Path(args.split('"')[1] if args.startswith('"') else args.split()[0]).name
                    for _, args in processes_under(root) if args})
    return f'{elapsed:5.1f} s: extracted {files}, running {", ".join(names) or "nothing"}'


def describe(root, install, binary, old_hash, timeline):
    """What the old updater left behind: its files, its script and its processes."""
    lines = ['timeline:'] + timeline + [f'{root}:']
    try:
        for entry in sorted(root.iterdir()):
            if entry.is_dir():
                count = sum(1 for path in entry.rglob('*') if path.is_file())
                lines.append(f'  {entry.name}/ ({count} files)')
            else:
                lines.append(f'  {entry.name} ({entry.stat().st_size} bytes)')
        if binary.exists():
            same = hashlib.sha256(binary.read_bytes()).hexdigest() == old_hash
            lines.append(f'{binary}: ' + ('still the 5.5.1 client' if same else 'replaced'))
    except OSError as error:
        lines.append(f'listing interrupted: {error}')
    lines.append('installation marker: '
                 + ('present' if (install / '.ngpost-installation').exists() else 'missing'))
    script = root / 'ngPost-update.bat' if os.name == 'nt' else Path('/tmp/ngPost-update.sh')
    if script.exists():
        lines += [f'{script}:', script.read_text(errors='replace')]
    lines += [f'process {pid}: {args}' for pid, args in processes_under(root)]
    lines += ['5.5.1 client output:', (root / 'legacy.log').read_text(errors='replace')]
    return '\n'.join(lines)


def check(archive, client):
    if os.name != 'nt':
        for fixed in ('/tmp/ngPost-update', '/tmp/ngPost-update.sh'):
            if Path(fixed).exists():
                raise RuntimeError(f'legacy test refuses to overwrite existing {fixed}')
    with tempfile.TemporaryDirectory(prefix='ngpost-legacy-') as temporary:
        root = Path(temporary).resolve()
        install = root / ('ngPost.app' if sys.platform == 'darwin' else 'installed')
        binary = executable(install)
        binary.parent.mkdir(parents=True)
        shutil.copy2(client, binary)
        old_hash = hashlib.sha256(binary.read_bytes()).hexdigest()
        suffix = 'macos.zip' if sys.platform == 'darwin' else 'windows-x86_64.zip' if os.name == 'nt' else 'linux-x86_64.tar.gz'
        name = 'ngPost-v99.0-' + suffix
        url = 'https://github.com/Hydro74000/ngPost/releases/download/v99.0/' + name
        release = root / 'release.json'
        release.write_text(json.dumps({'tag_name': 'v99.0', 'assets': [
            {'name': name, 'size': archive.stat().st_size, 'browser_download_url': url}]}))
        scenario = root / 'scenario.json'
        scenario.write_text(json.dumps({url: str(archive),
            'https://api.github.com/repos/Hydro74000/ngPost/releases/latest': str(release)}))
        profile = root / 'profile'
        profile.mkdir()
        env = dict(os.environ, NGPOST_UPDATE_SCENARIO=str(scenario), QT_QPA_PLATFORM='offscreen',
                   HOME=str(profile), XDG_CONFIG_HOME=str(profile), LOCALAPPDATA=str(profile), APPDATA=str(profile),
                   TMPDIR=str(root), TEMP=str(root), TMP=str(root))
        if os.name == 'nt':
            for key in [key for key in env if key.upper() == 'PSMODULEPATH']:
                del env[key]  # os.environ spells it PSMODULEPATH
            module_path = windows_powershell_module_path()
            if module_path:
                env['PSModulePath'] = module_path
        try:
            with (root / 'legacy.log').open('wb') as log:
                result = subprocess.run([str(binary)], env=env, stdout=log, stderr=log, timeout=40)
            assert result.returncode == 0, (root / 'legacy.log').read_text()
            started = time.monotonic()
            replaced_after = None
            timeline = []
            while time.monotonic() - started < RESTART_TIMEOUT:
                if time.monotonic() - started >= 10 * len(timeline):
                    timeline.append(snapshot(root, time.monotonic() - started))
                if (install / '.ngpost-installation').exists() and binary.exists():
                    try:
                        if hashlib.sha256(binary.read_bytes()).hexdigest() != old_hash:
                            if replaced_after is None:
                                replaced_after = time.monotonic() - started
                            if running(binary):
                                break
                    except PermissionError:
                        pass  # Windows copy may still hold the file.
                time.sleep(0.5)
            else:
                state = (f'replaced after {replaced_after:.0f} s but not running'
                         if replaced_after is not None else 'never replaced')
                raise AssertionError('legacy updater failed to install and restart the candidate: '
                                     f'{binary.name} {state} within {RESTART_TIMEOUT} s\n'
                                     + describe(root, install, binary, old_hash, timeline))
            print(check_version(binary, env))
            assert (install / '.ngpost-installation').is_file()
            print(f'PASS: 5.5.1 notification, download, legacy install and restart -> {archive.name}'
                  f' (replaced after {replaced_after:.1f} s)')
        finally:
            # Whatever the old script still runs (extraction, copy, a client it
            # restarted) holds files in the temporary directory.
            for _ in range(3):
                leftovers = {pid for pid, _ in processes_under(root)} | set(running(binary))
                if not leftovers:
                    break
                for pid in leftovers:
                    stop(pid)
                time.sleep(1)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path, required=True)
    parser.add_argument('--client', type=Path, required=True)
    args = parser.parse_args()
    check(args.archive.resolve(), args.client.resolve())
