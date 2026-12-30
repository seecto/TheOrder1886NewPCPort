"""Build the shader store from the player's own game files and a small table.

    order1886_build_shaders.py build  --table T --game-dir G --shader-dir S -- ORDER1886_ARGS
    order1886_build_shaders.py export --table T --game-dir G --store DIR --scan SCAN.jsonl
                                      --work W --shader-dir S -- ORDER1886_ARGS

build   cuts the programs the table names out of the game, has the renderer translate them into
        S/level-recipes and writes the level lists. `order1886.py --prepare-shaders 1` runs it
        by itself (through build()) before preparing, when the release carries a table.
export  makes the table from a recorded store (DIR holds blobs/ and the level lists); SCAN is
        the output of order1886_shader_scan.py over the game.

ORDER1886_ARGS are the options the game is normally started with (runtime, state, graphics).
The table holds no game code and no compiled shaders. Both commands resume where they stopped;
--seconds limits one run.
"""
import argparse
import hashlib
import json
import lzma
import os
import re
import struct
import subprocess
import sys
import threading
import time
from collections import Counter
from pathlib import Path

import order1886_shader_carve as carving

ROOT = Path(__file__).resolve().parents[1]
MAGIC = b'ORDSHTB1'
RECORDS_MAGIC = b'ORDSHRC1'
ENVELOPE = 24  # recorded blobs: magic, size, checksum
RECORD = struct.Struct('<QQQIBBBBI')  # old hash, program, copy shader, ordinal, stages, format, flags
INDEX_HEADER = 'ORDER1886_LEVEL_RECIPE_1'


def records(data):
    """(old hash, program, copy shader program) of every complete record."""
    at = len(RECORDS_MAGIC) + 8
    while at + RECORD.size <= len(data):
        old, program, copy, *_, spec = RECORD.unpack_from(data, at)
        at += RECORD.size + spec
        if at + 4 > len(data):
            return
        at += 4 + 4 * struct.unpack_from('<I', data, at)[0]
        if at > len(data):
            return
        yield old, program, copy


def wanted_programs(data):
    return {h for _, program, copy in records(data) for h in (program, copy) if h}


def state_lines(work):
    path = work / 'state.txt'
    if not path.exists():
        return []
    text = path.read_text(encoding='utf-8', errors='replace')
    return [line for line in text[:text.rfind('\n') + 1].split('\n') if line]


def renderer_slice(args):
    """One renderer run in shader-build mode through order1886.py, for the command line."""
    command = [sys.executable, str(ROOT / 'order1886.py'), *args.rest,
               '--game-dir', str(args.game_dir), '--shader-dir', str(args.shader_dir),
               '--level-recipes', '1', '--prepare-shaders', '0']

    def run(extra, budget):
        env = {**os.environ, **extra}
        if 'ORDER1886_REBUILD_EXPORT' not in extra:
            env.pop('ORDER1886_REBUILD_EXPORT', None)
        process = subprocess.run([*command, '--timeout', str(budget + 60)], env=env, cwd=ROOT,
                                 stdout=subprocess.DEVNULL)
        return process.returncode
    return run


def progress(work, total, stop):
    """Print how far the renderer is while it runs."""
    while not stop.wait(2):
        kinds = Counter(line[0] for line in state_lines(work))
        done = kinds['S'] + kinds['R'] + kinds['X']
        print(f'Shader build: step 2 of 2, shader {done} of {total}', flush=True)


def run_renderer(run, work, total, export, deadline):
    """Run renderer slices until the work list is finished; False when the time is up."""
    while True:
        lines = state_lines(work)
        if 'E done' in lines:
            return True
        left = deadline - time.monotonic()
        if left < 30:
            return False
        budget = int(min(left - 20, 3600))
        extra = {'ORDER1886_REBUILD_DIR': str(work), 'ORDER1886_REBUILD_SECONDS': str(budget),
                 'PYTHONDONTWRITEBYTECODE': '1'}
        if export:
            extra['ORDER1886_REBUILD_EXPORT'] = str(export)
        before = sum(line[0] != 'D' for line in lines)
        started, stop = time.monotonic(), threading.Event()
        watcher = threading.Thread(target=progress, args=(work, total, stop), daemon=True)
        watcher.start()
        try:
            code = run(extra, budget)
        finally:
            stop.set()
            watcher.join()
        lines = state_lines(work)
        if 'E done' in lines:
            return True
        # A normal exit long before the time limit: the loading window was closed.
        if code == 0 and time.monotonic() - started < budget - 5:
            raise RuntimeError('Shader building was stopped; ask for preparation again to continue.')
        if sum(line[0] != 'D' for line in lines) == before:
            raise RuntimeError(f'The renderer made no progress (exit {code}); '
                               'see the newest log in the state folder.')


def digest(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def read_table(path):
    data = Path(path).read_bytes()
    if data[:len(MAGIC)] != MAGIC:
        raise RuntimeError(f'{path} is not a shader table')
    payload = lzma.decompress(data[len(MAGIC):])
    size = struct.unpack_from('<I', payload)[0]
    header = json.loads(payload[4:4 + size])
    at = 4 + size
    made = payload[at:at + header['records']]
    keys = payload[at + header['records']:at + header['records'] + header['keys']]
    return header, made, keys


def write_lists(directory, header, state):
    names, renamed = header['key_names'], {}
    for line in state:
        if line[0] == 'K':
            _, old, new = line.split(' ')
            renamed[old] = new
    counts = Counter()
    for filename, indices in header['lists'].items():
        if Path(filename).name != filename or Path(filename).suffix not in ('.recipe', '.background'):
            raise RuntimeError(f'bad list name in the shader table: {filename!r}')
        path = directory / filename
        existing = []
        if path.exists():
            text = path.read_text(encoding='ascii')
            existing = text[:text.rfind('\n') + 1].splitlines()[1:]
        built = [renamed[names[i]] for i in indices if names[i] in renamed]
        lines = list(dict.fromkeys(existing + built))
        counts['entries'] += len(built)
        counts['left out'] += len(indices) - len(built)
        counts['lists'] += 1
        partial = path.with_name(filename + '.part')
        partial.write_text('\n'.join([INDEX_HEADER, *lines]) + '\n', encoding='ascii', newline='\n')
        partial.replace(path)
    return counts


def variant(rest):
    """The options that change which store the renderer writes and what it translates."""
    values = dict(zip(rest, rest[1:]))
    return [values.get('--reflections', '0'), values.get('--reflection-coverage', '0')]


def same_identity(old, new):
    """A record made before the card was part of the identity counts as this card's."""
    if 'gpu' not in old or 'gpu' not in new:
        old, new = ({k: v for k, v in one.items() if k != 'gpu'} for one in (old, new))
    return old == new


def current_store(shader_dir, store):
    """True when `store` lies in the folder the renderer used last: its usual one, or the sibling
    another card or driver got, which it names in pipeline-store.txt (order_pipeline_store.h)."""
    name = Path(store).parent.name
    try:
        used = (Path(shader_dir) / 'pipeline-store.txt').read_text(encoding='utf-8').strip()
    except OSError:
        used = ''
    return name == used if used else not re.search(r'-p[0-9a-f]{16}$', name)


def built(work, identity):
    """True when this folder already holds a finished build of this table and renderer, for the
    store this card uses."""
    try:
        done = json.loads((work / 'done.json').read_text(encoding='utf-8'))
        store = (work.parent / done.pop('store')).resolve()
        store.relative_to(work.parent.resolve())
    except (OSError, ValueError, KeyError):
        return False
    if not (same_identity(done, identity) and current_store(work.parent, store)
            and (store / 'blobs').is_dir() and any(store.glob('*.recipe'))):
        return False
    if 'gpu' in identity and 'gpu' not in done:  # so that a later change of card is seen
        record = {**done, 'gpu': identity['gpu'], 'store': store.relative_to(work.parent.resolve()).as_posix()}
        (work / 'done.json').write_text(json.dumps(record), encoding='utf-8')
    return True


def build(args, run, identity):
    started = time.monotonic()
    deadline = started + (args.seconds or 10 * 24 * 3600)
    work = args.shader_dir / 'rebuild'
    if built(work, identity):
        print('Shader build: already done', flush=True)
        return 0
    header, made, keys = read_table(args.table)
    work.mkdir(parents=True, exist_ok=True)
    marker = work / 'identity.json'
    try:
        previous = json.loads(marker.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        previous = {}
    if not same_identity(previous, identity):
        # Translations of another renderer, table or card are not reused; cut programs stay valid.
        for name in ('state.txt',) + (('scanned.txt',) if previous.get('table') != identity['table'] else ()):
            (work / name).unlink(missing_ok=True)
    marker.write_text(json.dumps(identity), encoding='utf-8')
    (work / 'done.json').unlink(missing_ok=True)
    (work / 'records.bin').write_bytes(made)
    (work / 'keys.bin').write_bytes(keys)

    print('Shader build: step 1 of 2, reading the game files', flush=True)
    wanted = wanted_programs(made)
    missing, finished = carving.collect(
        args.game_dir, wanted, header['files'], work / 'codes.bin', work / 'scanned.txt', args.jobs,
        deadline, lambda text: print(f'Shader build: step 1 of 2, {text}', flush=True))
    print(f'Programs: {len(wanted) - len(missing)} of {len(wanted)} '
          f'({time.monotonic() - started:.0f} s)', flush=True)
    if not finished:
        print('Stopped for the time limit; run again to continue.', flush=True)
        return 3

    print('Shader build: step 2 of 2, translating them for this graphics card', flush=True)
    stored = [line.split(' ', 2)[2] for line in state_lines(work) if line.startswith('D store ')]
    if stored and not (Path(stored[-1]).resolve().is_relative_to(args.shader_dir.resolve())
                           and (Path(stored[-1]) / 'blobs').is_dir() and current_store(args.shader_dir, stored[-1])):
        (work / 'state.txt').unlink()  # the store was removed, or is another card's: translate again
    total = sum(1 for _ in records(made))
    if not run_renderer(run, work, total, None, deadline):
        print('Stopped for the time limit; run again to continue.', flush=True)
        return 3
    state = state_lines(work)
    directory = Path(next(line.split(' ', 2)[2] for line in reversed(state) if line.startswith('D store ')))
    directory = directory.resolve()
    directory.relative_to(args.shader_dir.resolve())
    lists = write_lists(directory, header, state)
    notes = Counter()
    for line in state:
        parts = line.split(' ')
        if parts[0] == 'S':
            notes['built'] += 1
            notes[parts[3]] += 1
        elif parts[0] == 'X':
            notes['refused: ' + ' '.join(parts[2:])] += 1
        elif parts[0] == 'K':
            notes['keys'] += 1
        elif parts[0] == 'Y':
            notes['keys left out: ' + parts[2]] += 1
    print(f'Shaders built: {notes.pop("built", 0)} of {total}')
    for name, count in sorted(notes.items()):
        print(f'  {name}: {count}')
    print(f'Level lists: {lists["lists"]}, entries {lists["entries"]}, left out {lists["left out"]}')
    print(f'Store: {directory}')
    done = {**identity, 'store': directory.relative_to(args.shader_dir.resolve()).as_posix()}
    (work / 'done.json').write_text(json.dumps(done), encoding='utf-8')
    print(f'Shader build: finished in {time.monotonic() - started:.0f} s', flush=True)
    return 0


def export(args):
    started = time.monotonic()
    deadline = started + (args.seconds or 10 * 24 * 3600)
    work = args.work
    work.mkdir(parents=True, exist_ok=True)
    scans = []
    with open(args.scan, encoding='utf-8') as f:
        for line in f:
            entry = json.loads(line)
            if entry['hashes']:
                scans.append((entry['file'], {int(h, 16) for h in entry['hashes']}, entry['raw']))
    every = set().union(*(found for _, found, _ in scans))
    relative = {path: Path(path).resolve().relative_to(args.game_dir).as_posix() for path, _, _ in scans}
    # A codes.bin put there without a list of searched files is taken as it is.
    if (work / 'scanned.txt').exists() or not (work / 'codes.bin').exists():
        _, finished = carving.collect(args.game_dir, every, list(relative.values()), work / 'codes.bin',
                                      work / 'scanned.txt', args.jobs, deadline)
        if not finished:
            print('Stopped for the time limit; run again to continue.')
            return 3
    total = sum(1 for _ in (args.store / 'blobs').glob('*.meta'))
    if not run_renderer(renderer_slice(args), work, total, args.store / 'blobs', deadline):
        print('Stopped for the time limit; run again to continue.')
        return 3

    made = (work / 'records.bin').read_bytes()
    wanted = wanted_programs(made)
    # The fewest files that together hold every program the table names.
    left, files = set(wanted), []
    for path, found, _ in sorted(scans, key=lambda s: -len(s[1] & wanted) / (s[2] + 1)):
        if left & found:
            files.append(relative[path])
            left -= found

    names, index, lists, keys = [], {}, {}, bytearray()
    for path in sorted([*args.store.glob('*.recipe'), *args.store.glob('*.background')]):
        text = path.read_text(encoding='ascii')
        entries = []
        for name in text[:text.rfind('\n') + 1].splitlines()[1:]:
            if name not in index:
                blob = args.store / 'blobs' / name
                if len(name) != 24 or not blob.is_file():
                    continue
                payload = blob.read_bytes()[ENVELOPE:]
                index[name] = len(names)
                names.append(name)
                keys += name.encode('ascii') + struct.pack('<I', len(payload)) + payload
            entries.append(index[name])
        lists[path.name] = entries
    header = json.dumps({'source': args.store.name, 'feature': args.store.parent.name, 'files': files,
                         'records': len(made), 'keys': len(keys), 'key_names': names,
                         'lists': lists}, separators=(',', ':')).encode()
    payload = struct.pack('<I', len(header)) + header + made + keys
    table = MAGIC + lzma.compress(payload, preset=9)
    args.table.parent.mkdir(parents=True, exist_ok=True)
    args.table.write_bytes(table)
    verdicts = Counter(' '.join(line.split(' ')[2:]) for line in state_lines(work) if line[0] == 'R')
    for name, count in verdicts.most_common():
        print(f'  {name}: {count}')
    print(f'Records {sum(1 for _ in records(made))}, programs {len(wanted)} in {len(files)} game files, '
          f'pipeline keys {len(names)}, lists {len(lists)}')
    print(f'Table {args.table}: {len(table)} bytes ({len(payload)} unpacked), '
          f'{time.monotonic() - started:.0f} s (this run)')
    return 0


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    split = argv.index('--') if '--' in argv else len(argv)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=['build', 'export'])
    parser.add_argument('--table', type=Path, required=True)
    parser.add_argument('--game-dir', type=Path, required=True)
    parser.add_argument('--shader-dir', type=Path, required=True)
    parser.add_argument('--store', type=Path, help='export: the recorded sbNN-smNN-pkNN folder')
    parser.add_argument('--scan', type=Path, help='export: output of order1886_shader_scan.py')
    parser.add_argument('--work', type=Path, help='export: work folder')
    parser.add_argument('--jobs', type=int, default=max(1, min(8, (os.cpu_count() or 2) // 2)))
    parser.add_argument('--seconds', type=int, default=0, help='stop after this long (0: run to the end)')
    args = parser.parse_args(argv[:split])
    args.rest = argv[split + 1:]
    args.game_dir = args.game_dir.resolve()
    args.shader_dir = args.shader_dir.resolve()
    args.shader_dir.mkdir(parents=True, exist_ok=True)
    if args.shader_dir.is_relative_to(args.game_dir):
        parser.error('the shader folder must be outside the game folder')
    if args.command == 'export':
        if not (args.store and args.scan and args.work):
            parser.error('export needs --store, --scan and --work')
        args.store, args.work = args.store.resolve(), args.work.resolve()
        if args.work.is_relative_to(args.store):
            parser.error('the work folder must be outside the recorded store')
        return export(args)
    runtime = args.rest[args.rest.index('--runtime') + 1] if '--runtime' in args.rest else None
    identity = {'table': digest(args.table), 'runtime': digest(runtime) if runtime else None,
                'variant': variant(args.rest)}
    return build(args, renderer_slice(args), identity)


if __name__ == '__main__':
    try:
        sys.exit(main())
    except RuntimeError as error:
        sys.exit(str(error))
