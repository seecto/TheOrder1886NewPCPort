#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record a runtime identity; build.sh alone reports its completed build/checks."""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]


def command(*args):
    return subprocess.check_output(args, cwd=ROOT, text=True, encoding='utf-8').rstrip('\r\n')


def native_path(value):
    # Native Windows Python does not interpret MSYS paths such as /b/... or /usr/bin.
    if sys.platform == 'win32' and value.startswith('/'):
        value = command('cygpath', '-w', value)
    return str(Path(value).resolve())


def executable_identity(name):
    if sys.platform == 'win32' and name.startswith('/'):
        name = native_path(name)
    resolved = shutil.which(name)
    if not resolved:
        raise RuntimeError(f'Cannot resolve build tool: {name}')
    resolved = native_path(resolved)
    return {'path': resolved, 'version': command(resolved, '--version').splitlines()[0]}


def main():
    arguments = sys.argv[1:]
    script_args = []
    if '--' in arguments:
        split = arguments.index('--')
        arguments, script_args = arguments[:split], arguments[split + 1:]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime')
    parser.add_argument('--completed-build', action='store_true',
                        help='build.sh reports success after all requested build/check commands')
    parser.add_argument('--build-shell', help='actual build.sh interpreter ($BASH)')
    args = parser.parse_args(arguments)
    if args.completed_build != bool(args.build_shell) or (script_args and not args.completed_build):
        parser.error('completed builds require --build-shell; script arguments follow --')
    runtime = Path(args.runtime).resolve()
    with runtime.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    # MSYS Git and Git for Windows can read different system EOL policies for the
    # same checkout. Let the build select its trusted checkout Git explicitly;
    # preserve normal PATH discovery when unset, without overriding any policy.
    source_git = executable_identity(os.environ.get('ORDER1886_IDENTITY_GIT', 'git'))
    def git_command(*git_args):
        return command(source_git['path'], *git_args)

    paths = git_command('ls-files', '--cached', '--others', '--exclude-standard',
                        '--', 'src', 'gpu', 'build.sh', 'msys2-env.sh').splitlines()
    sources = hashlib.sha256()
    for name in sorted(set(paths)):
        path = ROOT / name
        if path.is_file():
            sources.update(name.encode('utf-8') + b'\0')
            sources.update(hashlib.sha256(path.read_bytes()).digest())
    compiler_name = 'clang' if sys.platform == 'win32' else os.environ.get('CC', 'cc')
    compiler = executable_identity(compiler_name)
    build_tools = {'compiler': compiler}
    build_command = None
    msys2_root = None
    if args.completed_build:
        shell = executable_identity(args.build_shell)
        build_tools.update({name: executable_identity(name) for name in ('cmake', 'ninja')})
        build_tools['shell'] = shell
        build_command = [shell['path'], 'build.sh', *script_args]
    if sys.platform == 'win32':
        root = os.environ.get('MSYS2_ROOT')
        if root:
            msys2_root = native_path(root)
        elif args.completed_build:
            msys2_root = str(Path(build_tools['shell']['path']).parents[2])
    source_status = git_command('status', '--porcelain', '--untracked-files=normal')
    try:
        status_config = git_command('config', '--show-origin', '--get-regexp',
                                   r'^core\.(autocrlf|eol|filemode|safecrlf)$').splitlines()
    except subprocess.CalledProcessError as error:
        if error.returncode != 1:  # No explicit settings is a valid Git default.
            raise
        status_config = []
    source_git['status_config_origins'] = status_config
    receipt = {
        'game_profile': 'order1886',
        'runtime_abi': 'order1886-native-1',
        'prepared_format': 'PS4BOOT5',
        'renderer_profile': 'native-ps4',
        'shader_cache_abi': 'native-ps4-v1',
        'readback_policies': ['relaxed','precise','selective'],
        'performance_capture': True,
        'input_remapping': True,
        'htile_control': True,
        'effect_toggles': True,
        # Files a running game re-reads: ORDER1886_RT_TUNING and ORDER1886_LIVE_SETTINGS.
        'live_controls': True,
        'motion_blur_scaling': args.completed_build,
        'experimental_sr_dof': args.completed_build,
        'live_reflection_strength': True,
        'diagnostic_capabilities': {
            'stage_trace': {'schema': 'order-stage-v2'},
            'present_mode_controls': ['fifo', 'fifo_relaxed', 'mailbox', 'immediate', 'fifo_latest_ready'],
            'swap_images_control': {'minimum': 1, 'maximum': 8, 'surface_bounds': True},
            'present_thread_control': True,
            'frame_stats_control': True,
        },
        'runtime_sha256': digest,
        'source_revision': git_command('rev-parse', 'HEAD'),
        'source_dirty': bool(source_status),
        'source_status': source_status.splitlines(),
        'source_git': source_git,
        'source_files_sha256': sources.hexdigest(),
        'submodules': git_command('submodule', 'status', '--recursive').splitlines(),
        'compiler': compiler['version'],
        'compiler_path': compiler['path'],
        'build_tools': build_tools,
        'msys2_root': msys2_root,
        'receipt_kind': 'completed_build' if args.completed_build else 'manual_identity',
        'build_script_completed': args.completed_build,
        'native_checks': 'passed' if args.completed_build and script_args[:1] == ['--test'] else 'not_run',
        'build_command': build_command,
        'identity_command': [sys.executable, *sys.argv],
        'built_utc': dt.datetime.now(dt.timezone.utc).isoformat(),
    }
    output = runtime.with_name('runtime-build.json')
    output.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    print(f'Build identity: {output} | SHA256 {digest}')


if __name__ == '__main__':
    main()
