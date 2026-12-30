# SPDX-License-Identifier: GPL-2.0-or-later
"""Safety contract: opt-in only, exact revision, transactional instruction guards."""
import hashlib
from pathlib import Path
import struct
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import order1886_scene as scene


class SceneTests(unittest.TestCase):
    def test_default_is_empty(self):
        self.assertEqual(scene.arguments(None, None), [])

    def test_checkpoint_requires_level(self):
        with self.assertRaises(ValueError): scene.arguments(None, 'may_040_checkpoint_010')
        with self.assertRaises(ValueError): scene.arguments('may_040_atrium', 'bwy_010_checkpoint_010')

    def test_only_known_interface(self):
        self.assertEqual(scene.arguments('may_040_atrium', None), ['-startlevel', 'may_040_atrium', '-syncinterval', '2'])
        with self.assertRaises(ValueError): scene.arguments('-frontend', None)
        with self.assertRaises(ValueError): scene.arguments('may_040_checkpoint_010', None)

    def test_timing_argument_matches_recipe(self):
        self.assertEqual(scene.arguments("may_040_atrium", None, 60)[-1], "1")
        self.assertEqual(scene.arguments("may_040_atrium", None, 0)[-1], "0")

    def test_wrong_revision_rejected(self):
        with self.assertRaises(ValueError): scene.verify_source('missing', {'TITLE_ID': 'CUSA00035', 'APP_VER': '01.02'})

    def test_all_guards_precede_writes(self):
        size = 0x298300
        data = bytearray(struct.pack('<8s6Q', b'PS4BOOT2', size, 0, 0, 0, 0, 0) + bytes(size))
        for rva, expected, _ in scene.EDITS: data[56+rva:56+rva+len(expected)] = expected
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'boot.bin'
            bad = bytearray(data); bad[56+scene.EDITS[1][0]] ^= 1
            p.write_bytes(bad)
            with self.assertRaises(ValueError): scene.apply_prepared(p, scene.SOURCE_SHA256)
            self.assertEqual(p.read_bytes(), bad)
            p.write_bytes(data); scene.apply_prepared(p, scene.SOURCE_SHA256)
            result = p.read_bytes()
            for rva, _, replacement in scene.EDITS:
                self.assertEqual(result[56+rva:56+rva+len(replacement)], replacement)
            with self.assertRaises(ValueError): scene.apply_prepared(p, scene.SOURCE_SHA256)

    def test_unknown_symbol_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'elf'; p.write_bytes(b'may_040_atrium\0')
            scene.verify_identifiers(p, 'may_040_atrium', None)
            with self.assertRaises(ValueError): scene.verify_identifiers(p, 'wch_080_ambush', None)

if __name__ == '__main__': unittest.main()
