"""Cut the PS4 shader programs a shader table names out of the game files, in one pass.

Used by order1886_build_shaders.py. The files the table points at are read first; only when a
program is not there is the rest of the game searched. Nothing in the game folder is changed.

codes.bin record: u64 fingerprint, u32 size, bytes (program followed by its OrbShdr header).
"""
import struct
import time
from concurrent.futures import FIRST_COMPLETED, ProcessPoolExecutor, wait
from pathlib import Path

END = struct.pack('<I', 0xBF810000)  # s_endpgm
oodle = None


def packaged(data, p):
    """Level packages: programs start on 256-byte boundaries and end with s_endpgm."""
    length = struct.unpack_from('<I', data, p + 8)[0] >> 8
    s, spare = (p - length - 8) & ~255, None
    while length >= 4 and s >= 0 and p - s < length + 0x10000:
        if data[s + length - 4:s + length] == END:
            if s < 4 or data[s - 4:s] == b'\0\0\0\0':
                return s
            spare = s if spare is None else spare
        s -= 256
    return spare


def carve(data, wanted, found):
    p = data.find(b'OrbShdr')
    while p >= 0:
        if p + 28 <= len(data):
            h = struct.unpack_from('<Q', data, p + 16)[0]
            if h in wanted and h not in found:
                # The shader file header before the program holds its size (program + OrbShdr),
                # the offset of the program from that header, and 0xffffffff as the high address.
                j = data.rfind(b'\xff\xff\xff\xff', max(0, p - 0x80000), p)
                while j >= 12:
                    q = j - 12
                    size = struct.unpack_from('<I', data, q)[0] & 0x7fffff
                    start = q + struct.unpack_from('<I', data, q + 8)[0]
                    if q < start < p and start + size == p + 28:
                        found[h] = bytes(data[start:p + 28])
                        break
                    j = data.rfind(b'\xff\xff\xff\xff', max(0, p - 0x80000), j + 3)
                if h not in found:
                    start = packaged(data, p)
                    if start is not None:
                        found[h] = bytes(data[start:p + 28])
        p = data.find(b'OrbShdr', p + 7)


def programs_in(path, wanted, eboot):
    """The wanted programs of one game file, unpacked with the game's own decoder if needed."""
    global oodle
    import order1886_ui_extract as ui
    found = {}
    with open(path, 'rb') as f:
        blob = f.read()
    carve(blob, wanted, found)
    if blob[:8] == b'COMPRESS':
        oodle = oodle or ui.Oodle(eboot)
        try:
            carve(oodle.decompress(blob), wanted, found)
        except (ValueError, MemoryError):
            pass  # not every file with this header holds a stream the decoder accepts
    return found


def saved(codes):
    """Fingerprints already in codes.bin; a record cut off by a stop is removed."""
    have, at = set(), 0
    if not codes.exists():
        return have
    with open(codes, 'r+b') as f:
        total = f.seek(0, 2)
        while at + 12 <= total:
            f.seek(at)
            h, size = struct.unpack('<QI', f.read(12))
            if at + 12 + size > total:
                break
            have.add(h)
            at += 12 + size
        f.truncate(at)
    return have


def collect(game, wanted, hints, codes, done_list, jobs, deadline, report=lambda text: print(text, flush=True)):
    """Append the missing wanted programs to codes. Returns (still missing, finished)."""
    game, codes, done_list = Path(game), Path(codes), Path(done_list)
    eboot = str(game / 'eboot.bin')
    missing = set(wanted) - saved(codes)
    done = set(done_list.read_text(encoding='utf-8').splitlines()) if done_list.exists() else set()

    def everything():
        files = [p for p in (game / '_data').rglob('*') if p.is_file()]
        return [p.relative_to(game).as_posix() for p in sorted(files, key=lambda p: p.stat().st_size)]

    for listing in (lambda: hints, everything):
        if not missing:
            break
        todo = [name for name in listing() if name not in done and (game / name).is_file()]
        shown = 0.0
        todo.reverse()
        with ProcessPoolExecutor(jobs) as pool, open(codes, 'ab') as sink, \
                open(done_list, 'a', encoding='utf-8') as log:
            running = {}
            while running or (todo and missing):
                while todo and missing and len(running) < jobs and time.monotonic() < deadline:
                    name = todo.pop()
                    running[pool.submit(programs_in, str(game / name), frozenset(missing), eboot)] = name
                if not running:
                    break
                for future in wait(running, return_when=FIRST_COMPLETED)[0]:
                    name = running.pop(future)
                    for h, code in future.result().items():
                        if h in missing:
                            sink.write(struct.pack('<QI', h, len(code)) + code)
                            missing.discard(h)
                    sink.flush()
                    log.write(name + '\n')
                    log.flush()
                    done.add(name)
                    if time.monotonic() - shown > 5:
                        shown = time.monotonic()
                        report(f'shader {len(wanted) - len(missing)} of {len(wanted)} read')
        if todo and missing:
            return missing, False
    return missing, True
