#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check downloaded runtimes against what the port expects, by reading the files only.

    order1886_verify_runtimes.py <runtimes folder> [--no-signatures]

The folder is the launcher's `runtimes` (component/version/files). Nothing in it is loaded or run:
hashes, PE export and import tables, and byte strings are read, and Authenticode is asked of
Windows. The expected hashes and export names are taken from the bridge's own sources.
"""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import sys

BRIDGE = Path(__file__).resolve().parents[1] / 'gpu' / 'dlss_bridge'
SIGNED_NR = 'nvidia/neural-rendering/310.9.16'
OPENNR = 'community/opennr/310.9.16'
INT8 = 'community/dlss-int8/0.4.3-bugfix2'
UNLOCKER = 'community/mfg-unlocker/1.7.3'


def source(name):
    return (BRIDGE / name).read_text(encoding='utf-8')


def expected():
    """relative path -> SHA-256 the port pins, and whether NVIDIA's signature is expected."""
    runtimes = source('nr_runtimes.h')
    build = source('build.ps1')
    pins = {
        f'{SIGNED_NR}/nvngx_dlssnr.dll': (re.search(r'\{"310\.9\.16\.0", "([0-9a-f]{64})"', runtimes)[1], True),
        f'{OPENNR}/nvngx_dlssnr.dll': (re.search(r'CommunityHash\[\] =\s*"([0-9a-f]{64})"', runtimes)[1], False),
        'nvidia/dlss/310.9.16/nvngx_dlss.dll': (re.search(r"\$runtimeHash = '([0-9a-f]{64})'", build)[1], True),
        'nvidia/dlss/310.9.16/nvngx_dlssg.dll': (re.search(r"\$generationHash = '([0-9a-f]{64})'", build)[1], True),
        'nvidia/frame-warp/310.7/nvngx_latewarp.dll':
            (re.search(r'LatewarpRuntimeHash\[\] = "([0-9a-f]{64})"', source('order1886_dlss.cpp'))[1], True),
    }
    for name, value in int8_members().items():
        pins[f'{INT8}/{name}'] = (value, False)
    pins[f'{UNLOCKER}/MFGUnlocker.dll'] = (re.search(r'UnlockerHash\[\] = "([0-9a-f]{64})"',
                                                    source('mfg.cpp'))[1], False)
    return pins


def int8_members():
    found = re.findall(r'\{L"([^"]+)", "([0-9a-f]{64})"\}', source('int8.cpp'))
    return {name.replace('\\\\', '/'): value for name, value in found}


def helper_exports():
    """The names order1886_nvngx.dll resolves in the openNR file."""
    return re.findall(r'Resolve\(\w+, "(NVSDK_NGX_\w+)"\)', source('order1886_nvngx.cpp'))


class Pe:
    """Just enough of a PE32+ file: machine, export names and imported DLL names."""

    def __init__(self, data):
        self.data = data
        nt = struct.unpack_from('<I', data, 0x3c)[0]
        if data[:2] != b'MZ' or data[nt:nt + 4] != b'PE\0\0':
            raise ValueError('not a PE file')
        self.machine, count = struct.unpack_from('<HH', data, nt + 4)
        optional_size = struct.unpack_from('<H', data, nt + 20)[0]
        optional = nt + 24
        if struct.unpack_from('<H', data, optional)[0] != 0x20b:
            raise ValueError('not a PE32+ file')
        self.directories = [struct.unpack_from('<II', data, optional + 112 + 8 * n) for n in range(2)]
        self.sections = [struct.unpack_from('<IIII', data, optional + optional_size + 40 * n + 8)
                         for n in range(count)]

    def offset(self, rva):
        for virtual_size, address, raw_size, raw in self.sections:
            if address <= rva < address + max(virtual_size, raw_size):
                return raw + rva - address
        raise ValueError(f'address {rva:#x} is outside the sections')

    def text(self, rva):
        start = self.offset(rva)
        return self.data[start:self.data.index(b'\0', start)].decode('latin1')

    def exports(self):
        rva = self.directories[0][0]
        if not rva:
            return set()
        start = self.offset(rva)
        count = struct.unpack_from('<I', self.data, start + 24)[0]
        table = self.offset(struct.unpack_from('<I', self.data, start + 32)[0])
        return {self.text(struct.unpack_from('<I', self.data, table + 4 * n)[0]) for n in range(count)}

    def imports(self):
        rva = self.directories[1][0]
        if not rva:
            return set()
        start, found = self.offset(rva), set()
        while name := struct.unpack_from('<I', self.data, start + 12)[0]:
            found.add(self.text(name))
            start += 20
        return found


def signature(path):
    """(status, signer) of Windows' Authenticode check; it reads the file, it does not load it."""
    script = ('$s = Get-AuthenticodeSignature -LiteralPath $env:ORDER_VERIFY_FILE; '
              "'{0}|{1}' -f $s.Status, $s.SignerCertificate.Subject")
    import os
    out = subprocess.run(['powershell', '-NoProfile', '-NonInteractive', '-Command', script],
                         capture_output=True, text=True, timeout=180,
                         env={**os.environ, 'ORDER_VERIFY_FILE': str(path), 'PSModulePath': ''})
    status, _, signer = out.stdout.strip().partition('|')
    return status, signer


def windows_library(name):
    return name.lower().startswith('api-ms-') or (Path(r'C:\Windows\System32') / name).is_file()


def verify(root, signatures=True):
    """(problems, notes) for the files under `root`."""
    root = Path(root)
    problems, notes = [], []
    contents = {}
    for relative, (digest, signed) in expected().items():
        path = root / relative
        if not path.is_file():
            problems.append(f'missing: {relative}')
            continue
        data = contents[relative] = path.read_bytes()
        found = hashlib.sha256(data).hexdigest()
        if found != digest:
            problems.append(f'hash differs from the port\'s pin: {relative} is {found}')
        if relative.lower().endswith('.dll'):
            try:
                if Pe(data).machine != 0x8664:
                    problems.append(f'not x64: {relative}')
            except (ValueError, struct.error) as error:
                problems.append(f'{relative}: {error}')
                continue
            if signatures:
                status, signer = signature(path)
                nvidia = status == 'Valid' and 'O=NVIDIA Corporation' in signer
                if signed and not nvidia:
                    problems.append(f'NVIDIA signature expected: {relative} is {status} {signer}')
                elif not signed:
                    notes.append(f'signature of {relative}: {status}' + (f', {signer}' if signer else ''))

    library = contents.get(f'{OPENNR}/nvngx_dlssnr.dll')
    if library:
        pe = Pe(library)
        names = helper_exports()
        if len(names) != 5:
            problems.append(f'the helper resolves {len(names)} names, expected 5')
        problems += [f'openNR lacks the export {name}' for name in names if name not in pe.exports()]
        # The helper loads it with System32 as the only place for its imports.
        problems += [f'openNR imports {name}, which System32 lacks' for name in sorted(pe.imports())
                     if not windows_library(name)]
        # The check the helper's file name answers.
        if 'nvngx.dll'.encode('utf-16-le') not in library:
            problems.append('openNR no longer holds the caller name "nvngx.dll"')

    proxy = contents.get(f'{INT8}/dlssg_sm86.dll')
    if proxy:
        pe = Pe(proxy)
        # Loaded with its own folder and System32 for imports.
        problems += [f'dlssg_sm86.dll imports {name}, which is not found' for name in sorted(pe.imports())
                     if not windows_library(name) and not (root / INT8 / name).is_file()]
        if 'dlssg_sm86.ini'.encode('utf-16-le') not in proxy:
            problems.append('dlssg_sm86.dll does not name dlssg_sm86.ini')
        for word in ('General', 'Enabled', 'SuperResolution', 'Mode', 'Logging', 'Level', 'Directory',
                     'M-INT8', 'L-INT8', 'M-FP16', 'L-FP16'):
            if word.encode() not in proxy:
                problems.append(f'dlssg_sm86.dll does not know "{word}"')
    return problems, notes


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('runtimes', type=Path)
    parser.add_argument('--no-signatures', action='store_true')
    args = parser.parse_args(argv)
    problems, notes = verify(args.runtimes, not args.no_signatures)
    for line in notes:
        print(line)
    for line in problems:
        print('PROBLEM:', line, file=sys.stderr)
    print(f'{len(expected())} pinned files, {len(problems)} problems (files read, none loaded)')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
