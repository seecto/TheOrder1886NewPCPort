"""Startup scene comes from the native recipe, independently of display size."""
from pathlib import Path
import unittest
import order1886

ROOT = Path(__file__).resolve().parents[1]


class StartupSceneTests(unittest.TestCase):
    def test_recipe_extent_not_window_extent(self):
        for width, aspect, expected in ((1920, 'original', '1920x800'),
                                         (3840, 'original', '3840x1600'),
                                         (1920, '16:9', '1920x1080'),
                                         (3840, '16:9', '3840x2160')):
            with self.subTest(width=width, aspect=aspect):
                settings = {'render_width': width, 'aspect_ratio': aspect,
                            'output_resolution': '1920x1080',
                            'keyboard_bindings': {}, 'controller_bindings': {}}
                env = order1886.runtime_environment(ROOT/'out/runtime.exe', ROOT/'out/test-state',
                                                     settings, {'ORDER1886_STARTUP_SCENE': '1x1'})
                self.assertEqual(env['ORDER1886_STARTUP_SCENE'], expected)


if __name__ == '__main__':
    unittest.main()
