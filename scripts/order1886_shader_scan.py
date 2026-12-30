"""Unpack game files with the game's own decoder and list the PS4 shaders inside.

    order1886_shader_scan.py EBOOT OUT.jsonl FILE_LIST JOBS
One JSON line per file (hashes found); already listed files are skipped, so it can resume.
"""
import json, os, struct, sys, time
from concurrent.futures import ProcessPoolExecutor, as_completed

oodle = None


def shaders(data):
    found, i = set(), data.find(b'OrbShdr')
    while i >= 0:
        if i + 24 <= len(data):
            found.add('%016x' % struct.unpack_from('<Q', data, i + 16)[0])
        i = data.find(b'OrbShdr', i + 7)
    return found


def work(path, eboot):
    global oodle
    import order1886_ui_extract as ui
    start = time.time()
    with open(path, 'rb') as f:
        blob = f.read()
    result = {'file': path, 'size': len(blob), 'raw': len(blob), 'kind': 'stored', 'hashes': []}
    found = shaders(blob)
    try:
        if blob[:8] == b'COMPRESS':
            oodle = oodle or ui.Oodle(eboot)
            blob = oodle.decompress(blob)
            result.update(raw=len(blob), kind='compressed')
            found |= shaders(blob)
    except (ValueError, MemoryError) as error:
        result['error'] = str(error)[:120]
    result['hashes'] = sorted(found)
    result['seconds'] = round(time.time() - start, 1)
    return result


def main():
    eboot, out, listing, jobs = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
    done = set()
    if os.path.exists(out):
        with open(out) as f:
            done = {json.loads(line)['file'] for line in f}
    files = [p for p in open(listing).read().splitlines() if p and p not in done]
    with ProcessPoolExecutor(jobs) as pool, open(out, 'a') as sink:
        for n, future in enumerate(as_completed([pool.submit(work, p, eboot) for p in files]), 1):
            sink.write(json.dumps(future.result()) + '\n')
            sink.flush()
            if n % 200 == 0:
                print(n, len(files), flush=True)


if __name__ == '__main__':
    main()
