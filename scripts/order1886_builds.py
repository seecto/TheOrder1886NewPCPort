# SPDX-License-Identifier: GPL-2.0-or-later
"""The builds the launcher can start: this tree's runtime and the local releases.

A release is started with its own Play-*.cmd and nothing under releases/ is ever written here.
"""
import json
import os
from pathlib import Path
import re

DEVELOPMENT = 'development'
RUNTIME_NAME = 'order1886-runtime.exe' if os.name == 'nt' else 'order1886-runtime'


def find_workspace(installation):
    """The folder holding releases/ and engineering/ above (or at) this installation."""
    installation = Path(installation).resolve()
    for folder in (installation, *installation.parents):
        if (folder / 'releases').is_dir() and (folder / 'engineering').is_dir():
            return folder
    return None


def read_json(path):
    try:
        value = json.loads(Path(path).read_text(encoding='utf-8-sig'))
    except (OSError, ValueError):
        return {}
    return value if isinstance(value, dict) else {}


def version_key(name):
    return [int(part) for part in re.findall(r'\d+', name)]


def releases(workspace):
    """Newest first: every R*.* folder with a release.json, launchable or not."""
    if workspace is None:
        return []
    found = []
    for folder in (Path(workspace) / 'releases').glob('R*'):
        if not (folder / 'release.json').is_file():
            continue
        receipt = read_json(folder / 'release.json')
        scripts = sorted((path.name for path in folder.glob('Play-*.cmd')), key=lambda n: (len(n), n))
        runtime = folder / 'out' / RUNTIME_NAME
        build = read_json(folder / 'out' / 'runtime-build.json')
        reason = ('' if scripts and runtime.is_file() else
                  'This release folder has no Play script.' if not scripts else
                  'This release folder has no runtime.')
        state = receipt.get('state')
        found.append({'id': folder.name, 'label': folder.name, 'detail': str(receipt.get('feature', '')),
                      'folder': str(folder), 'scripts': scripts, 'reason': reason,
                      'live': bool(build.get('live_controls')),
                      'live_reflections': bool(build.get('live_reflection_strength')),
                      'state': state if isinstance(state, str) else ''})
    return sorted(found, key=lambda item: version_key(item['id']), reverse=True)


def builds(installation, workspace):
    """The development runtime first, then the releases; empty outside an engineering workspace."""
    if workspace is None:
        return []
    out = Path(installation) / 'out'
    receipt = read_json(out / 'runtime-build.json')
    present = (out / RUNTIME_NAME).is_file()
    development = {'id': DEVELOPMENT, 'label': 'Development build',
                   'detail': 'This source tree, revision ' + str(receipt.get('source_revision', 'unknown'))[:10],
                   'folder': str(out), 'scripts': [], 'live': bool(receipt.get('live_controls')),
                   'live_reflections': bool(receipt.get('live_reflection_strength')),
                   'reason': '' if present else 'No runtime in out/. Build it first.', 'state': ''}
    return [development, *releases(workspace)]


def runtime_processes(root_pid):
    """Runtime processes started below one launcher child, so that only those are closed."""
    if os.name != 'nt':
        return []
    import ctypes
    from ctypes import wintypes

    class Entry(ctypes.Structure):
        _fields_ = [('size', wintypes.DWORD), ('usage', wintypes.DWORD), ('pid', wintypes.DWORD),
                    ('heap', ctypes.c_size_t), ('module', wintypes.DWORD), ('threads', wintypes.DWORD),
                    ('parent', wintypes.DWORD), ('priority', wintypes.LONG), ('flags', wintypes.DWORD),
                    ('name', wintypes.WCHAR * 260)]

    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel.Process32FirstW.argtypes = kernel.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(Entry)]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    snapshot = kernel.CreateToolhelp32Snapshot(0x00000002, 0)
    if snapshot in (None, wintypes.HANDLE(-1).value):
        return []
    processes = {}
    entry = Entry()
    entry.size = ctypes.sizeof(entry)
    try:
        more = kernel.Process32FirstW(snapshot, ctypes.byref(entry))
        while more:
            processes[entry.pid] = (entry.parent, entry.name)
            more = kernel.Process32NextW(snapshot, ctypes.byref(entry))
    finally:
        kernel.CloseHandle(snapshot)
    family, grew = {root_pid}, True
    while grew:
        grew = False
        for pid, (parent, _) in processes.items():
            if parent in family and pid not in family:
                family.add(pid)
                grew = True
    return [pid for pid in family if processes.get(pid, (0, ''))[1].lower() == RUNTIME_NAME]


FRAME_STATS = re.compile(r'Frame stats: ([0-9.]+) FPS, worst frame ([0-9.]+) ms')


def frame_rate(logs, since=0.0):
    """The newest rate the running game printed (every 5 s, only with performance recording)."""
    try:
        newest = max((path for path in Path(logs).glob('*-boot.log') if path.stat().st_mtime >= since),
                     key=lambda path: path.stat().st_mtime, default=None)
        if newest is None:
            return None
        with newest.open('rb') as stream:
            stream.seek(max(0, newest.stat().st_size - 256 * 1024))
            found = FRAME_STATS.findall(stream.read().decode('utf-8', 'replace'))
    except OSError:
        return None
    return {'fps': float(found[-1][0]), 'worst_ms': float(found[-1][1])} if found else None
