"""Bounded Continue/transition recipe compilation and CPU checks; no Vulkan device."""
import argparse
import datetime as dt
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import time

REPO = Path(__file__).resolve().parents[1]
ROOT = Path(os.environ.get('ORDER1886_ENGINEERING', 'engineering'))
GIT = r'C:\Program Files\Git\cmd\git.exe'
spec = importlib.util.spec_from_file_location('fault_component_benchmark', ROOT / 'benchmark-launch.py')
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)


def source():
    head = subprocess.check_output([GIT, 'rev-parse', 'HEAD'], cwd=REPO, text=True).strip()
    if subprocess.check_output([GIT, 'status', '--porcelain'], cwd=REPO, text=True).strip():
        raise RuntimeError('Commit fault implementation before CPU checks')
    return head


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--jobs', type=int, choices=(1, 2), default=2)
    parser.add_argument('--metadata', action='store_true', help='Include deterministic native metadata codec checks')
    parser.add_argument('--inspect-meta', type=Path, action='append', default=[], help='Read-only CPU metadata inspection')
    args = parser.parse_args()
    if args.inspect_meta and not args.metadata:
        parser.error('--inspect-meta requires --metadata')
    bench.validate_worktree(REPO)
    head = source()
    initial = bench.memory()
    if initial['free_phys_mib'] < 4096 or initial['free_commit_mib'] < 5120:
        raise RuntimeError('Initial headroom guard')
    environment = {k: v for k, v in os.environ.items() if not k.startswith('ORDER1886_')}
    environment = bench.measured_layer_environment(environment, capture_overrides=False)
    clang = ROOT / 'tools/msys64/clang64/bin'
    environment.update(MSYS2_ROOT=str(ROOT / 'tools/msys64'), MSYSTEM='CLANG64',
                       ORDER1886_IDENTITY_GIT=GIT)
    environment['PATH'] = str(clang) + os.pathsep + environment.get('PATH', '')
    stamp = dt.datetime.now(dt.timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    output = REPO / 'out' / (('shader-meta-cpu-checks-' if args.metadata else 'continue-recipes-cpu-checks-') + stamp)
    output.mkdir(exist_ok=False)
    (output / 'launch.json').write_text(json.dumps({
        'source_commit': head, 'initial': initial, 'scope': 'compile-and-cpu-checks-only',
        'title_launched': False, 'vulkan_device_created': False}, indent=2) + '\n')
    steps = []
    started = time.monotonic()

    def run(label, command, seconds, dump=False):
        step = {'name': label, 'command': command, 'time_cap_seconds': seconds}
        step_start = time.monotonic()
        env = environment.copy()
        with (output / (label + '.stdout.log')).open('w') as stdout, \
                (output / (label + '.stderr.log')).open('w') as stderr, \
                (output / (label + '.guard.jsonl')).open('w') as guard:
            process = subprocess.Popen(command, cwd=REPO, env=env, stdout=stdout, stderr=stderr)
            step['owned_pid'] = process.pid
            (output / (label + '.process.json')).write_text(json.dumps({
                'owned_pid': process.pid, 'command': command, 'source_commit': head}, indent=2) + '\n')
            reason = 'process_exit'
            while process.poll() is None:
                row = {'seconds': time.monotonic() - step_start, **bench.memory()}
                try:
                    sensor = subprocess.run(
                        ['nvidia-smi', '--query-gpu=temperature.gpu', '--format=csv,noheader,nounits'],
                        capture_output=True, text=True, timeout=5, check=True)
                    row['gpu_c'] = float(sensor.stdout.strip())
                except Exception as error:
                    row['gpu_sensor_error'] = str(error)
                    reason = 'gpu_sensor_unavailable'
                if row['free_phys_mib'] < 3072 or row['free_commit_mib'] < 4096:
                    reason = 'memory_guard'
                if row.get('gpu_c', 0) >= 88:
                    reason = 'gpu_temperature_guard'
                if row['seconds'] >= seconds:
                    reason = 'time_cap'
                row['reason'] = reason
                guard.write(json.dumps(row) + '\n')
                guard.flush()
                if reason != 'process_exit':
                    # Only this Popen-owned process and its compiler/test children.
                    subprocess.run(['taskkill', '/PID', str(process.pid), '/T', '/F'],
                                   capture_output=True, timeout=15)
                    break
                time.sleep(.25)
            process.wait(timeout=15)
        step.update(exit_code=process.returncode, reason=reason,
                    seconds=time.monotonic() - step_start)
        steps.append(step)
        return process.returncode == 0 and reason == 'process_exit'

    commands = [
        ('compile', [str(clang / 'ninja.exe'), '-C', 'out/gpu', '-j', str(args.jobs),
                     'order1886-runtime', 'order-level-identity-test', 'order-level-recipes-test',
                     'order-level-recipes-seed', 'order-level-recipes-seed-test',
                     *(['order-shader-meta-test', 'order-cache-logic-test'] if args.metadata else [])], 600, False),
        ('identity', [str(REPO / 'out/gpu/order-level-identity-test.exe')], 10, False),
        ('identity-elf', [str(REPO / 'out/gpu/order-level-identity-test.exe'), '--elf',
                         str(ROOT / 'runs/states/upstream-1080p30/prepared/eboot.elf')], 10, False),
        ('recipe-store', [str(REPO / 'out/gpu/order-level-recipes-test.exe')], 10, False),
        ('seed-graph', [str(REPO / 'out/gpu/order-level-recipes-seed-test.exe')], 10, False),
        ('seed-wrapper', [__import__('sys').executable, '-m', 'unittest', 'discover',
                          '-s', 'tests', '-p', 'test_level_recipe_seed.py'], 15, False),
    ]
    if args.metadata:
        for index, path in enumerate(args.inspect_meta):
            commands.append(('metadata-inspect-' + str(index),
                [str(REPO / 'out/gpu/order-shader-meta-test.exe'), '--inspect', str(path)], 15, False))
        commands.extend([
            ('metadata-codec', [str(REPO / 'out/gpu/order-shader-meta-test.exe')], 15, False),
            ('cache-logic', [str(REPO / 'out/gpu/order-cache-logic-test.exe')], 15, False),
        ])
        if len(args.inspect_meta)>=2:
            commands.append(('recorded-equivalence', [str(REPO / 'out/gpu/order-shader-meta-test.exe'),
                '--compare',str(args.inspect_meta[0]),str(args.inspect_meta[1])],15,False))

    passed = True
    for label, command, seconds, dump in commands:
        if not run(label, command, seconds, dump):
            passed = False
            break
    unchanged = source() == head
    result = {'schema': 'order-continue-recipes-cpu-components-v1', 'source_commit': head,
              'source_unchanged': unchanged, 'passed': passed and unchanged,
              'full_checks_passed': False, 'gpu_execution_proven': False,
              'title_launched': False, 'seconds': time.monotonic() - started,
              'limits': {'jobs': args.jobs, 'physical_mib': 3072, 'commit_mib': 4096,
                         'gpu_c': 88, 'artifact_cap': None},
              'cpu_temperature_requirement': 'Removed by operator', 'steps': steps}
    if passed:
        result['runtime_path'] = str(REPO / 'out/gpu/order1886-runtime.exe')
        result['runtime_sha256'] = hashlib.sha256(
            (REPO / 'out/gpu/order1886-runtime.exe').read_bytes()).hexdigest()
        tool = REPO / 'out/gpu/order-level-recipes-seed.exe'
        result['seed_tool_sha256'] = hashlib.sha256(tool.read_bytes()).hexdigest()
        tool.with_suffix('.build.json').write_text(json.dumps({
            'source_commit': head, 'sha256': result['seed_tool_sha256'],
            'cpu_checks_passed': True, 'gpu_execution_proven': False}, indent=2) + '\n')
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print(output, flush=True)
    print(json.dumps(result, indent=2), flush=True)
    raise SystemExit(0 if result['passed'] else 1)


if __name__ == '__main__':
    main()
