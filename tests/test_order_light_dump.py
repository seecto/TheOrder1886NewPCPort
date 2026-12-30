"""Private synthetic fixtures only; no game, launcher, GPU or original save access."""
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('order_light_dump', ROOT / 'tools/order_light_dump.py')
dump = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dump)


class SnapshotTests(unittest.TestCase):
    def fixture(self, uint32=False):
        parent = ROOT / 'out' / 'light-dump-unit'
        parent.mkdir(parents=True, exist_ok=True)
        folder = Path(tempfile.mkdtemp(prefix='synthetic-', dir=parent))
        manifest = dict(version=1, complete=True, width=32, height=16, tile_width=2, tile_height=1,
                        list_row_pitch=3, logical_width=1920, logical_height=1080,
                        push_width=1920, push_height=1080, depth_sample=0, depth_samples=4,
                        tile_pixel_bytes=16 if uint32 else 4, tile_swizzle=[0, 0, 0, 0],
                        pitch_word=73, channel_word=104, object_channel_mask=1, frame=17, gpu_tick=29,
                        ps='876a20d7', tile_writer_cs='111', index_writer_cs='111', files=[])
        constants = bytearray(105 * 4)
        struct.pack_into('<I', constants, 73 * 4, 3)
        struct.pack_into('<I', constants, 104 * 4, 1)
        indices = bytearray(3 * 128)
        indices[:4] = bytes((0, 3, 1, 2))  # point0, skipped-middle3, spots1/2
        indices[128] = 3  # spot3 has a different channel mask
        lights = bytearray(4 * 48)
        for i, channels, strength in ((0, 1, 0), (1, 1, 1), (2, 1, 0), (3, 2, 1)):
            struct.pack_into('<I', lights, i * 48 + 12, channels << 16)
            struct.pack_into('<e', lights, i * 48 + 38, strength)
        data = {'indices.bin': b'PAD!' + indices, 'lights.bin': b'PADDING!' + lights,
                'matrices.bin': b'PAD!' + bytes(4096), 'fs-bound-constants.bin': constants,
                'fs-cpu-constants.bin': constants, 'vs-constants.bin': bytes(64),
                'depth-sample0.f32': bytes(32 * 16 * 4),
                'tile-metadata.bin': struct.pack('<8I' if uint32 else '<8B', 1, 1, 2, 0, 0, 0, 1, 0)}
        for name, value in data.items():
            self.put(folder, manifest, name, value,
                     {'indices.bin': 4, 'lights.bin': 8, 'matrices.bin': 4}.get(name, 0))
        self.save(folder, manifest)
        return folder, manifest

    def put(self, folder, manifest, name, data, adjust=None):
        (folder / name).write_bytes(data)
        item = next((f for f in manifest['files'] if f['name'] == name), None)
        if item is None:
            item = dict(name=name, byte_adjust=0)
            manifest['files'].append(item)
        item.update(bytes=len(data), crc32=f'{zlib.crc32(data):08x}')
        if adjust is not None:
            item['byte_adjust'] = adjust

    def save(self, folder, manifest):
        (folder / 'manifest.json').write_text(json.dumps(manifest), encoding='utf-8')

    def test_buckets_channels_padding_and_physical_pixel_histogram(self):
        folder, _ = self.fixture()
        result = dump.inspect(folder)
        self.assertEqual(result['candidate_entries_per_pixel'], {0: 256, 1: 256})
        self.assertEqual(result['candidate_unique_lights_per_pixel'], {0: 256, 1: 256})
        self.assertEqual(result['tiles'][0]['unknown_middle_entries'], 1)
        self.assertEqual(result['native_shadow_enabled_light_ids'], [1])
        self.assertEqual(result['unmapped_pixels'], 0)
        self.assertTrue(all(len(value) == 64 for value in result['sha256'].values()))

    def test_uint32_view_swizzle(self):
        folder, manifest = self.fixture(uint32=True)
        manifest['tile_swizzle'] = [5, 4, 3, 6]
        self.put(folder, manifest, 'tile-metadata.bin', struct.pack('<8I', 2, 1, 1, 0, 1, 0, 0, 0))
        self.save(folder, manifest)
        self.assertEqual(dump.inspect(folder)['candidate_entries_per_pixel'], {0: 256, 1: 256})

    def test_incomplete_and_corrupted_payload_refused(self):
        folder, manifest = self.fixture()
        manifest['complete'] = False
        self.save(folder, manifest)
        with self.assertRaisesRegex(ValueError, 'completed'):
            dump.inspect(folder)
        manifest['complete'] = True
        self.save(folder, manifest)
        (folder / 'indices.bin').write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, 'incomplete'):
            dump.inspect(folder)

    def test_bound_constants_must_match_recorded_draw(self):
        folder, manifest = self.fixture()
        changed = bytearray((folder / 'fs-cpu-constants.bin').read_bytes())
        changed[0] ^= 1
        self.put(folder, manifest, 'fs-cpu-constants.bin', changed)
        self.save(folder, manifest)
        with self.assertRaisesRegex(ValueError, 'disagree'):
            dump.inspect(folder)

    def test_bad_slot_and_shadow_array_bounds_refused(self):
        folder, manifest = self.fixture()
        self.put(folder, manifest, 'tile-metadata.bin', bytes((129, 0, 0, 0, 0, 0, 1, 0)))
        self.save(folder, manifest)
        with self.assertRaisesRegex(ValueError, '128-byte'):
            dump.inspect(folder)
        folder, manifest = self.fixture()
        self.put(folder, manifest, 'matrices.bin', b'PAD!' + bytes(64))
        self.save(folder, manifest)
        with self.assertRaisesRegex(ValueError, 'matrix/near'):
            dump.inspect(folder)

    def test_partial_mapping_is_reported(self):
        folder, manifest = self.fixture()
        manifest['width'] = 64
        self.put(folder, manifest, 'depth-sample0.f32', bytes(64 * 16 * 4))
        self.save(folder, manifest)
        result = dump.inspect(folder)
        self.assertEqual(result['unmapped_pixels'], 512)
        self.assertEqual(sum(result['candidate_entries_per_pixel'].values()), 512)

    def test_unaddressed_tile_padding_is_not_decoded(self):
        folder, manifest = self.fixture()
        manifest['push_width'] = 3840
        self.put(folder, manifest, 'tile-metadata.bin', bytes((1, 1, 2, 0, 255, 255, 255, 0)))
        self.save(folder, manifest)
        result = dump.inspect(folder)
        self.assertEqual(result['candidate_entries_per_pixel'], {1: 512})
        self.assertEqual(len(result['tiles']), 1)

    def test_duplicate_entries_are_not_silently_deduplicated(self):
        folder, manifest = self.fixture()
        values = bytearray((folder / 'indices.bin').read_bytes())
        values[4 + 3] = 1
        self.put(folder, manifest, 'indices.bin', values)
        self.save(folder, manifest)
        result = dump.inspect(folder)
        self.assertEqual(result['candidate_entries_per_pixel'], {0: 256, 2: 256})
        self.assertEqual(result['candidate_unique_lights_per_pixel'], {0: 256, 1: 256})
        self.assertEqual(result['duplicate_enabled_list_entries'], 1)


if __name__ == '__main__':
    unittest.main()
