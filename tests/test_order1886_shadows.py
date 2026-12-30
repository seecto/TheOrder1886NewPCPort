"""Shadow-map size preparation guards; no original game file or GPU is modified."""
import contextlib
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from paths import ROOT, guest_self

sys.path.insert(0, str(ROOT / 'scripts'))
import order1886_frame_rate as timing
import order1886_resolution as resolution
import order1886_shadows as shadows
from test_order1886_resolution import IMAGE_SIZE, METADATA

ALL_SITES = list(dict([*resolution.sites(), *shadows.sites()]).items())


def fixture(path):
    start = timing.HEADER.size + 24 + 128 + 32
    with path.open('wb') as stream:
        stream.write(timing.HEADER.pack(b'PS4BOOT2', IMAGE_SIZE, 0xa0, 1, 1, 1, 1))
        stream.seek(start + IMAGE_SIZE - 1)
        stream.write(b'\0')
        for rva, expected in ALL_SITES:
            stream.seek(start + rva)
            stream.write(expected)
    return start


class ShadowPreparationTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name)
        self.source = self.base / 'original eboot.bin'
        self.source.write_bytes(b'original fixture')
        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        guest = guest_self(ALL_SITES)
        stack.enter_context(patch.object(timing.prepare, 'parse_self', side_effect=lambda data: guest))

    def test_memory_follows_the_map_sizes(self):
        self.assertEqual(shadows.growth('original'), 0)
        # 48 bytes a sun texel and 144 a local one, four times as many of each, plus slack.
        self.assertEqual(shadows.growth('high'), (3 * 48 + 3 * 36 + 16) << 20)
        self.assertEqual(shadows.dmem_mb('original'), 5056)
        self.assertEqual(shadows.dmem_mb('high', 3840), resolution.dmem_mb(3840) + 268)
        with self.assertRaisesRegex(ValueError, 'do not fit'):
            shadows.recipe('high', 4880)
        with self.assertRaises(ValueError):
            shadows.validate_quality('max')

    def test_original_never_touches_missing_derived_image(self):
        profile = shadows.validate_source(self.source, 'original', {})
        self.assertFalse(shadows.apply_prepared(self.base / 'absent.bin', profile)['applied'])

    def test_sizes_and_heap_change_after_the_render_size_recipe(self):
        for width in (1920, 3840):
            with self.subTest(width=width):
                boot = self.base / 'derived.bin'
                start = fixture(boot)
                resolution.apply_prepared(boot, resolution.validate_source(self.source, width, METADATA))
                before = boot.read_bytes()
                profile = shadows.validate_source(self.source, 'high', METADATA, width)
                self.assertTrue(shadows.apply_prepared(boot, profile)['applied'])
                after = boot.read_bytes()
                allowed = set()
                for rvas, size in ((shadows.SUN_RVAS, 2048), (shadows.LOCAL_RVAS, 1024)):
                    for rva in rvas:
                        self.assertEqual(after[start + rva:start + rva + 10], shadows.pair(size))
                        allowed |= set(range(start + rva, start + rva + 10))
                heap = shadows.heap_before(width, 'original', 2) + shadows.growth('high')
                for rva, _, at in resolution.HEAP_SITES:
                    self.assertEqual(after[start + rva + at:start + rva + at + 4], struct.pack('<I', heap))
                    allowed |= set(range(start + rva + at, start + rva + at + 4))
                self.assertLessEqual({i for i, (a, b) in enumerate(zip(before, after)) if a != b}, allowed)
                self.assertEqual(len(before), len(after))

    def test_high_shadow_partition_budget(self):
        boot = self.base / 'derived.bin'
        start = fixture(boot)
        resolution.apply_prepared(boot, resolution.validate_source(self.source, 2560, METADATA))
        before = boot.read_bytes()
        profile = shadows.validate_source(self.source, 'high', METADATA, 2560)
        reserve = 96 << 20
        self.assertEqual(profile['extra_stack_c'], reserve)
        self.assertEqual(shadows.recipe('high', '2560', 'original', '2'), shadows.recipe('high', 2560))
        self.assertEqual(shadows.growth('high') - reserve, (156 + 16) << 20)
        self.assertEqual(resolution.stack(2560)['c'] + reserve, 226 << 20)
        self.assertEqual(profile['dmem_mb'], resolution.dmem_mb(2560) + 268)
        for settings in (('original', 2560, 'original', 2), ('high', 3840, 'original', 2),
                         ('high', 2560, '16:9', 2), ('high', 2560, 'original', 4)):
            self.assertNotIn('extra_stack_c', shadows.recipe(*settings))
        sizes = resolution.stack(2560)
        damaged = bytearray(before)
        damaged[start + resolution.STACK_SITES[2][0]] ^= 1
        boot.write_bytes(damaged)
        with self.assertRaisesRegex(ValueError, 'signature'):
            shadows.apply_prepared(boot, profile)
        self.assertEqual(boot.read_bytes(), damaged)
        boot.write_bytes(before)
        shadows.apply_prepared(boot, profile)
        after = boot.read_bytes()
        for rva, _, at, key in resolution.STACK_SITES:
            growth = reserve if key in ('c', 'total') else 0
            self.assertEqual(struct.unpack_from('<I', after, start + rva + at)[0], sizes[key] + growth)
        for rva, _, at in resolution.HEAP_SITES:
            self.assertEqual(struct.unpack_from('<I', after, start + rva + at)[0], int(profile['heap_size'], 16))
        for rva, expected in resolution.STORES + resolution.SCENE:
            pos = start + rva
            self.assertEqual(after[pos:pos + len(expected)], before[pos:pos + len(expected)])

    def test_wrong_order_and_reapplication_are_refused(self):
        boot = self.base / 'derived.bin'
        fixture(boot)
        profile = shadows.validate_source(self.source, 'high', METADATA, 3840)
        before = boot.read_bytes()
        with self.assertRaisesRegex(ValueError, 'signature'):  # render size not applied yet
            shadows.apply_prepared(boot, profile)
        self.assertEqual(boot.read_bytes(), before)
        resolution.apply_prepared(boot, resolution.validate_source(self.source, 3840, METADATA))
        shadows.apply_prepared(boot, profile)
        with self.assertRaisesRegex(ValueError, 'signature'):
            shadows.apply_prepared(boot, profile)


if __name__ == '__main__':
    unittest.main()
