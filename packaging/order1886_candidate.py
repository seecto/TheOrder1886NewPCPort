#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Assemble a release candidate on the PC that built it. Starts nothing.

    order1886_candidate.py assemble BASE TARGET LAUNCHER   base release + this checkout's builds
    order1886_candidate.py seal     TARGET                 record every file's hash
    order1886_candidate.py verify   TARGET                 compare the folder with its record

BASE is an installed release (read only), TARGET a new folder outside releases/, LAUNCHER the
folder of the built launcher. No saves, settings, shaders or game files are copied.
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import order1886_portable as portable  # noqa: E402

CODE = Path(__file__).resolve().parents[1]
# Folders of a release whose files come from this checkout.
FROM_GIT = ('scripts/', 'gpu/', 'packaging/', 'patches/')
# What the builds of this checkout replace in out/; the other libraries stay the base's.
BUILT = {'out/order1886-runtime.exe': 'out/order1886-runtime.exe',
         'out/runtime-build.json': 'out/runtime-build.json',
         'out/order1886_fsr3.dll': 'out/order1886_fsr3.dll',
         'out/order1886_dlss.dll': 'out/dlss-bridge/Release/order1886_dlss.dll',
         # The caller of the openNR library; the provider looks for it beside itself.
         'out/order1886_nvngx.dll': 'out/dlss-bridge/Release/order1886_nvngx.dll'}
# What the two bridge DLLs are built from, as gpu/dlss_bridge/receipt.cmake records it.
BRIDGE = CODE / 'out/dlss-bridge/Release'
BRIDGE_DLLS = ('order1886_dlss.dll', 'order1886_nvngx.dll')
BRIDGE_SOURCES = (':(glob)gpu/dlss_bridge/*.cpp', ':(glob)gpu/dlss_bridge/*.h', 'gpu/dlss_bridge/CMakeLists.txt',
                  'gpu/dlss_bridge/receipt.cmake', ':(glob)gpu/shim/order1886_*.h')
LAUNCHER_FILES = ('The Order Graphics.exe', 'order_menu.dll', 'order-portable.txt')
# Records of the base's own build or notes, which would be wrong for the new one.
NOT_CARRIED = ('out/latest-full-checks.json', 'NOTES.md')


def sha(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def git(*args):
    return subprocess.run(['git', '-C', str(CODE), *args], capture_output=True, check=True).stdout


def check_bridge(folder, sources):
    """The bridge DLLs in `folder` are the ones built from `sources`, {path: sha256}."""
    receipt = folder / 'bridge-build.json'
    if not receipt.is_file():
        raise ValueError(f'{receipt} is missing: build the DLSS bridge again')
    built = json.loads(receipt.read_text(encoding='utf-8'))
    changed = sorted(name for name in sources.keys() | built['sources'].keys()
                     if sources.get(name) != built['sources'].get(name))
    if changed:
        raise ValueError(f'the DLSS bridge was not built from these sources ({", ".join(changed)}): '
                         'build it again')
    for name in BRIDGE_DLLS:
        if not (folder / name).is_file() or built['dlls'].get(name) != sha(folder / name):
            raise ValueError(f'{folder / name} is not the file {receipt.name} records: build it again')


def read_record(release):
    return json.loads((Path(release) / 'release.json').read_text(encoding='utf-8'))


def write_record(release, record):
    (Path(release) / 'release.json').write_text(json.dumps(record, indent=2) + '\n', encoding='utf-8')


# The community MFG Unlocker writes its log, and a dump after a fault, beside the runtime.
RUN_OUTPUT = re.compile(r'out/RTXMFG-[^/]*\.(log|dmp)')


def files_of(release):
    release = Path(release)
    found = {path.relative_to(release).as_posix(): path for path in sorted(release.rglob('*'))
             if path.is_file()}
    return {name: path for name, path in found.items()
            if name != 'release.json' and not RUN_OUTPUT.fullmatch(name)}


def system_dll(name):
    return name.lower().startswith(('api-ms-', 'ext-ms-')) or (Path(r'C:\Windows\System32') / name).is_file()


def missing_libraries(folder):
    """DLLs that a program or library in `folder` imports and neither it nor Windows has."""
    present = {path.name.lower() for path in folder.iterdir()}
    return sorted({f'{path.name} -> {name}' for path in folder.iterdir() if path.suffix.lower() in ('.exe', '.dll')
                   for name in portable.imported_dlls(path)
                   if name.lower() not in present and not system_dll(name)})


def assemble(base, target, launcher):
    base, target, launcher = Path(base).resolve(), Path(target).resolve(), Path(launcher).resolve()
    if target.exists():
        raise ValueError(f'{target} exists')
    if 'releases' in (part.lower() for part in target.parts):
        raise ValueError('a candidate is never assembled under releases/')
    if git('status', '--porcelain', '--untracked-files=no').strip():
        raise ValueError(f'{CODE} has uncommitted changes')
    commit = git('rev-parse', 'HEAD').decode().strip()
    build = json.loads((CODE / 'out/runtime-build.json').read_text(encoding='utf-8'))
    if build['source_revision'] != commit or build['source_dirty']:
        raise ValueError(f'the runtime was built from {build["source_revision"]}'
                         f'{" with changes" if build["source_dirty"] else ""}, not {commit}: rebuild it')
    if build['runtime_sha256'] != sha(CODE / 'out/order1886-runtime.exe'):
        raise ValueError('out/runtime-build.json does not describe out/order1886-runtime.exe')
    # The tree is clean, so these are the files of `commit`.
    check_bridge(BRIDGE, {name: sha(CODE / name) for name in
                          git('ls-files', '-z', '--', *BRIDGE_SOURCES).decode().split('\0') if name})

    record = read_record(base)
    old, new = base.name, target.name
    for name, expected in record['files'].items():
        if name.startswith('launcher-update/') or name in NOT_CARRIED:
            continue
        source, path = base / name, target / name
        if sha(source) != expected:
            raise ValueError(f'{source} differs from its release record')
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, path)
        if name.startswith(FROM_GIT) or name in ('order1886.py', 'LICENSE'):
            data = git('show', 'HEAD:' + ('LICENSE.GPL-2.0' if name == 'LICENSE' else name))
            # Keep the line endings the base release was written with.
            if b'\r\n' in path.read_bytes() and b'\r\n' not in data:
                data = data.replace(b'\n', b'\r\n')
            if data != path.read_bytes():
                path.write_bytes(data)
                print('from git:', name)
    for name, built in BUILT.items():
        if not (CODE / built).is_file():
            raise ValueError(f'{CODE / built} is not built')
        if sha(CODE / built) != record['files'].get(name):
            print('rebuilt:', name)
        shutil.copy2(CODE / built, target / name)
    missing = missing_libraries(target / 'out')
    if missing:
        raise ValueError(f'libraries the release lacks: {", ".join(missing)}')
    (target / 'launcher-update').mkdir()
    for name in LAUNCHER_FILES:
        shutil.copy2(launcher / name, target / 'launcher-update' / name)

    for script in sorted(target.glob('*.cmd')):
        text = script.read_bytes().decode('utf-8')
        if script.name.startswith('Play-'):
            text = (text.replace(f'release-{old.lower()}-private', f'release-{new.lower()}-private')
                    .replace(f'driver-cache-{old}', f'driver-cache-{new}').replace(old, new))
            script.unlink()
            script = target / script.name.replace(old, new)
        else:  # the rollback: reach releases/ from a candidate folder too
            text = text.replace('%~dp0..\\R', '%~dp0..\\..\\releases\\R')
        script.write_bytes(text.encode('utf-8'))

    project = base.parents[1]
    clang64 = project / 'engineering/tools/msys64/clang64'
    for command in (['scripts', str(target)], ['python', str(target), str(clang64)], ['check', str(target)]):
        status = portable.main(command)
        print(f'order1886_portable.py {command[0]}: exit {status}')
        if status:
            raise ValueError(f'the portable {command[0]} step failed')

    write_record(target, {
        'release': new, 'commit': commit, 'branch': git('branch', '--show-current').decode().strip(),
        'base': old, 'runtime_sha256': sha(target / 'out/order1886-runtime.exe'),
        'date': datetime.now(timezone.utc).isoformat(),
        'state': str(project / 'engineering/runs/states' / f'release-{new.lower()}-private'),
        'driver_cache': str(project / 'engineering/runs' / f'driver-cache-{new}'),
        'feature': 'Multi-hardware support (candidate, never launched)',
        'status': 'candidate, never launched', 'validated': [], 'owner_qualified': False,
        'distribution': 'private-sdk, not for distribution', 'rollback': record['rollback']})


def seal(target):
    record = read_record(target)
    record['files'] = {name: sha(path) for name, path in files_of(target).items()}
    write_record(target, record)
    print(len(record['files']), 'files sealed')


def verify(target):
    record, found = read_record(target)['files'], files_of(target)
    wrong = ([f'missing: {name}' for name in sorted(record.keys() - found.keys())]
             + [f'not recorded: {name}' for name in sorted(found.keys() - record.keys())]
             + [f'differs: {name}' for name in sorted(record.keys() & found.keys())
                if sha(found[name]) != record[name]])
    for line in wrong:
        print(line, file=sys.stderr)
    print(f'{len(record)} files recorded, {len(found)} found, {len(wrong)} wrong')
    return 1 if wrong else 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    for name, arguments in (('assemble', ('base', 'target', 'launcher')), ('seal', ('target',)),
                            ('verify', ('target',))):
        command = commands.add_parser(name)
        for argument in arguments:
            command.add_argument(argument, type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == 'assemble':
            assemble(args.base, args.target, args.launcher)
        elif args.command == 'seal':
            seal(args.target)
        else:
            return verify(args.target)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
