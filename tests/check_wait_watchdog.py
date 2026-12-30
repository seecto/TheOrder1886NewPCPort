"""CPU-only Vulkan wait policy checks. Never induce a device fault on hardware."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main(binary):
    binary = Path(binary).resolve(strict=True)
    with tempfile.TemporaryDirectory(dir=binary.parent) as folder:
        for mode, expected in [('retry', 0), ('pending', 0), ('fatal', 23), ('blocked', 23)]:
            dump = Path(folder) / (mode + '.dmp')
            proc = subprocess.run([binary, mode], cwd=folder, timeout=9, capture_output=True,
                                  env=dict(os.environ, ORDER1886_FATAL_DUMP=str(dump)))
            log = proc.stderr
            if proc.returncode != expected:
                raise RuntimeError((mode, proc.returncode, log[:512]))
            if mode == 'pending' and not (
                    log.count(b'pending >2s') == 1 and b'target=456 observed=455' in log and
                    b'call returned' in log and log.index(b'pending >2s') < log.index(b'call returned')):
                raise RuntimeError(('missing in-flight wait evidence', log[:512]))
            if expected and b'DEVICE_LOST' not in log:
                raise RuntimeError(('missing fatal wait', mode, log[:512]))
            if mode == 'fatal' and dump.read_bytes()[:4] != b'MDMP':
                raise RuntimeError('missing native fatal evidence')
            print('Vulkan wait test', mode, proc.returncode)


if __name__ == '__main__':
    main(sys.argv[1])
