#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Memory the game needs (src/runtime_memory.c), checked before it starts.

On Windows the guest memory is one SEC_COMMIT section of ORDER1886_DMEM_MB plus the flexible
span, charged in full at start; the game then commits several GiB more while it runs. Where the
page file is small or fixed, the start or a later allocation fails. The check only warns: a page
file that Windows manages may still grow.
"""
import sys

DMEM_RETAIL_MB = 5056  # runtime_memory.c pool_size_bytes default
FLEX_SPAN_MB = 1024    # runtime_memory.c flex_span_bytes default
# Commit beyond the guest memory while playing, an estimate from one PC (RTX 5080, 32 GB):
# private peaks of 13.6-14.1 GB with 6.5 GB of guest memory (releases/costs.json).
OVERHEAD_ESTIMATE_MB = 7500


def pool_mb(dmem_mb, flex_mb=None):
    """The section runtime_memory.c commits for ORDER1886_DMEM_MB and ORDER1886_FLEX_SPAN_MB;
    a value out of range counts as the default, as there."""
    def bounded(value, low, high, default):
        try:
            number = int(value) if value else default
        except ValueError:
            return default
        return number if low <= number <= high else default
    return (bounded(dmem_mb, DMEM_RETAIL_MB, 16384, DMEM_RETAIL_MB)
            + bounded(flex_mb, 512, FLEX_SPAN_MB, FLEX_SPAN_MB))


def _memory_status():
    """GlobalMemoryStatusEx, or None off Windows."""
    if sys.platform != 'win32':
        return None
    import ctypes

    class MemoryStatus(ctypes.Structure):
        _fields_ = [('dwLength', ctypes.c_uint32), ('dwMemoryLoad', ctypes.c_uint32),
                    ('ullTotalPhys', ctypes.c_uint64), ('ullAvailPhys', ctypes.c_uint64),
                    ('ullTotalPageFile', ctypes.c_uint64), ('ullAvailPageFile', ctypes.c_uint64),
                    ('ullTotalVirtual', ctypes.c_uint64), ('ullAvailVirtual', ctypes.c_uint64),
                    ('ullAvailExtendedVirtual', ctypes.c_uint64)]

    status = MemoryStatus(dwLength=ctypes.sizeof(MemoryStatus))
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
        return None
    return status


def physical_memory_mb():
    """RAM Windows can use (a little below the installed size), or None off Windows."""
    status = _memory_status()
    return None if status is None else status.ullTotalPhys >> 20


def available_commit_mb():
    """What this process can still commit (RAM and page file), or None off Windows."""
    status = _memory_status()
    return None if status is None else status.ullAvailPageFile >> 20


def memory_warning(dmem_mb, available_mb, flex_mb=None):
    """A warning when Windows cannot commit what the game is expected to need, else None."""
    pool = pool_mb(dmem_mb, flex_mb)
    needed = pool + OVERHEAD_ESTIMATE_MB
    if available_mb is None or needed <= available_mb:
        return None
    return (f'Memory: Windows can commit {available_mb} MiB more, but the game needs about {needed} MiB: '
            f'{pool} MiB of guest memory at start and an estimated {OVERHEAD_ESTIMATE_MB} MiB more '
            'while playing. It may close at start (error 1450) or during play: close other programs, '
            'or let Windows manage the page file size.')
