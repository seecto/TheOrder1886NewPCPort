#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a release folder fit for another PC.

    order1886_portable.py check   RELEASE            refuse device-specific files
    order1886_portable.py scripts RELEASE            make its Play-*.cmd start elsewhere
    order1886_portable.py python  RELEASE CLANG64    give it its own interpreter and its licences

Run scripts and python on a new release before its files are sealed, never on an installed one.
A release ships the shader table, never what a GPU and driver made from it.
"""
import argparse
from pathlib import Path
import shutil
import struct
import sys

# Folders that hold what one PC's GPU and driver made, and the files recording it.
DEVICE_FOLDERS = ('glcache', 'dxcache', 'd3dscache', 'pipelines', 'level-recipes', 'rebuild')
DEVICE_FILES = ('shaders-prepared.json', 'pipeline-store.txt')

# The release's own interpreter, used when the engineering one does not run (a venv copied to
# another PC still has its python.exe but not the Python it points to).
PYTHON_FALLBACK = '"%PYTHON%" -c "" >nul 2>&1 || set "PYTHON=%REPO%\\python\\bin\\python.exe"'
# MSYS2's Python writes '/' in paths when MSYSTEM is set, and a PC-wide PYTHONHOME points it at
# another Python's library.
PYTHON_ENVIRONMENT = ('set "MSYSTEM="', 'set "PYTHONHOME="')
# Parts of the standard library the game's scripts never use. site-packages is left empty: the
# release carries the packages it needs in pylib.
UNUSED_LIBRARY = ('test', 'idlelib', 'tkinter', 'turtledemo', 'ensurepip', 'config-*', 'site-packages',
                  '_test*', '_tkinter*', '_ctypes_test*')


def device_specific(release):
    """The paths in `release`, relative to it, that must not be shipped."""
    release = Path(release)
    found = []
    for path in release.rglob('*'):
        name = path.name.lower()
        if (name in DEVICE_FILES if path.is_file()
                else name in DEVICE_FOLDERS or name.startswith('driver-cache')):
            found.append(path.relative_to(release).as_posix())
    return sorted(found)


def portable_play_script(text):
    """A release's Play script for a PC that never ran it. Every value the script has today is
    still tried first, so on the PC it was made on it does what it did.

    - no session.lock is required (the game makes it; a new PC has none);
    - the release's interpreter stands in when the engineering one does not run;
    - a caller's ORDER1886_NR_DIR wins over the script's folder;
    - the temporary and driver cache folders are made when missing."""
    if PYTHON_FALLBACK in text:
        return text
    lines, seen = [], set()
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith('if not exist ') and '\\session.lock"' in stripped:
            continue
        if stripped.startswith('if not exist "%PYTHON%"'):
            lines.extend((*PYTHON_ENVIRONMENT, PYTHON_FALLBACK))
            seen.add('python')
        if stripped.startswith('set "ORDER1886_NR_DIR='):
            line = 'if not defined ORDER1886_NR_DIR ' + stripped
        lines.append(line)
        for name in ('TEMP', '__GL_SHADER_DISK_CACHE_PATH'):
            if stripped.startswith(f'set "{name}='):
                lines.append(f'if not exist "%{name}%" mkdir "%{name}%"')
    if 'python' not in seen:
        raise ValueError('not a release Play script: it does not check "%PYTHON%"')
    return '\r\n'.join(lines) + '\r\n'


def imported_dlls(path):
    """The names in a PE file's import table."""
    data = Path(path).read_bytes()
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    sections, optional = struct.unpack_from('<H', data, pe + 6)[0], struct.unpack_from('<H', data, pe + 20)[0]
    header = pe + 24
    directories = header + (112 if struct.unpack_from('<H', data, header)[0] == 0x20b else 96)
    table = struct.unpack_from('<I', data, directories + 8)[0]  # the second directory: imports

    def offset(rva):
        for index in range(sections):
            size, start, raw_size, raw = struct.unpack_from('<4I', data, header + optional + 40 * index + 8)
            if start <= rva < start + max(size, raw_size):
                return raw + rva - start
        raise ValueError(f'{path}: address {rva:#x} is in no section')

    names = []
    entry = offset(table) if table else None
    while entry is not None:
        name = struct.unpack_from('<I', data, entry + 12)[0]
        if not name:
            break
        start = offset(name)
        names.append(data[start:data.index(b'\0', start)].decode('ascii'))
        entry += 20
    return names


def copy_python(clang64, destination):
    """Copy MSYS2 CLANG64's CPython, which runs from any folder, into `destination`: the
    interpreter, its standard library and the DLLs they import. Returns the DLL names."""
    clang64, destination = Path(clang64), Path(destination)
    libraries = sorted(clang64.glob('lib/python3.*'))
    if len(libraries) != 1 or not (clang64 / 'bin/python.exe').is_file():
        raise ValueError(f'{clang64} holds no single MSYS2 CLANG64 Python')
    if destination.exists():
        raise ValueError(f'{destination} exists')
    library = destination / 'lib' / libraries[0].name
    shutil.copytree(libraries[0], library, ignore=shutil.ignore_patterns(*UNUSED_LIBRARY))
    (library / 'site-packages').mkdir()
    (destination / 'bin').mkdir()
    shutil.copy2(clang64 / 'bin/python.exe', destination / 'bin/python.exe')
    available = {path.name.lower(): path for path in (clang64 / 'bin').glob('*.dll')}
    queue = [destination / 'bin/python.exe', *library.rglob('*.pyd')]
    copied = set()
    while queue:
        for name in imported_dlls(queue.pop()):
            source = available.get(name.lower())  # anything else is Windows' own
            if source and source.name not in copied:
                copied.add(source.name)
                shutil.copy2(source, destination / 'bin' / source.name)
                queue.append(source)
    return sorted(copied)


def copy_licences(clang64, files, destination):
    """Copy the licence texts of the MSYS2 packages that own `files` (paths under `clang64`)
    into `destination`, a folder per package. Returns the folder names."""
    clang64, destination = Path(clang64), Path(destination)
    wanted = {f'{clang64.name}/{name}'.lower() for name in files}
    prefix = f'{clang64.name}/share/licenses/'
    found, packages = set(), set()
    for listing in sorted(clang64.parent.glob('var/lib/pacman/local/*/files')):
        lines = listing.read_text(encoding='utf-8').splitlines()
        owned = wanted & {line.lower() for line in lines}
        if not owned:
            continue
        found |= owned
        texts = [line for line in lines if line.startswith(prefix) and not line.endswith('/')]
        if not texts:
            raise ValueError(f'{listing.parent.name} has no licence text')
        for line in texts:
            target = destination / line[len(prefix):]
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(clang64.parent / line, target)
            packages.add(line[len(prefix):].split('/')[0])
    if wanted - found:
        raise ValueError(f'no MSYS2 package owns {", ".join(sorted(wanted - found))}')
    return sorted(packages)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('check', 'scripts', 'python'):
        command = commands.add_parser(name)
        command.add_argument('release', type=Path)
        if name == 'python':
            command.add_argument('clang64', type=Path)
    args = parser.parse_args(argv)
    if not args.release.is_dir():
        parser.error(f'{args.release} is not a folder')
    try:
        if args.command == 'scripts':
            scripts = sorted(args.release.glob('Play-*.cmd'))
            if not scripts:
                raise ValueError(f'{args.release} has no Play-*.cmd')
            for script in scripts:
                data = portable_play_script(script.read_bytes().decode('utf-8')).encode('utf-8')
                script.write_bytes(data)
                print(f'Portable: {script.name}')
        elif args.command == 'python':
            dlls = copy_python(args.clang64, args.release / 'python')
            print(f'Interpreter in {args.release / "python"} with {len(dlls)} DLLs: {", ".join(dlls)}')
            copied = ['bin/python.exe', *(f'bin/{name}' for name in dlls)]
            licences = copy_licences(args.clang64, copied, args.release / 'notices/msys2')
            print(f'Licences in notices/msys2: {", ".join(licences)}')
    except (OSError, ValueError) as error:
        print(error, file=sys.stderr)
        return 2
    if args.command != 'check':
        return 0
    found = device_specific(args.release)
    for path in found:
        print(f'Device-specific, not to be shipped: {path}', file=sys.stderr)
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
