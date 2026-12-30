"""The memory check before the game starts (scripts/guest_memory.py)."""
import unittest

import paths  # noqa: F401  (puts scripts/ on sys.path)
import guest_memory

# The reference PC's largest configuration at start-up and its typical free commit.
REFERENCE_DMEM = '6086'
REFERENCE_AVAILABLE = 24000


class GuestMemoryTest(unittest.TestCase):
    def test_pool_matches_runtime_memory(self):
        self.assertEqual(guest_memory.pool_mb(None), 5056 + 1024)
        self.assertEqual(guest_memory.pool_mb('11200'), 11200 + 1024)
        # runtime_memory.c ignores values out of range and keeps the default.
        self.assertEqual(guest_memory.pool_mb('4000'), 5056 + 1024)
        self.assertEqual(guest_memory.pool_mb('20000'), 5056 + 1024)
        self.assertEqual(guest_memory.pool_mb('abc'), 5056 + 1024)
        self.assertEqual(guest_memory.pool_mb('5524', '640'), 5524 + 640)
        for flex in ('256', '4096', 'x', '', None):
            self.assertEqual(guest_memory.pool_mb(None, flex), 5056 + 1024)

    def test_the_reference_pc_is_not_warned(self):
        self.assertIsNone(guest_memory.memory_warning(REFERENCE_DMEM, REFERENCE_AVAILABLE))

    def test_short_commit_is_warned_with_the_numbers(self):
        needed = 5524 + 1024 + guest_memory.OVERHEAD_ESTIMATE_MB
        self.assertIsNone(guest_memory.memory_warning('5524', needed))
        warning = guest_memory.memory_warning('5524', needed - 1)
        for text in (f'{needed - 1} MiB', f'{needed} MiB', '6548 MiB', 'estimated', 'page file'):
            self.assertIn(text, warning)

    def test_unknown_memory_is_silent(self):
        self.assertIsNone(guest_memory.memory_warning('11200', None))


if __name__ == '__main__':
    unittest.main()
