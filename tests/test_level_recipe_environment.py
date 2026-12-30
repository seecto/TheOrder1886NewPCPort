import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('recipe_scene',
    Path(__file__).resolve().parents[1] / 'scripts/order1886_scene.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class RecipeEnvironmentTests(unittest.TestCase):
    def test_only_valid_explicit_scene_gets_a_label(self):
        self.assertEqual(m.recipe_environment(None), {})
        level = 'wch_070_rooftops'
        self.assertEqual(m.recipe_environment(level, 'wch_070_checkpoint_010', 60),
                         {'ORDER1886_LEVEL_RECIPE_LEVEL': level})

    def test_unknown_or_traversal_scene_is_refused(self):
        for level in ['../profile', 'wch_999_unknown', 'wch_070/rooftops']:
            with self.assertRaises(ValueError):
                m.recipe_environment(level)
        with self.assertRaises(ValueError):
            m.recipe_environment('wch_070_rooftops', 'may_020_checkpoint_010')


if __name__ == '__main__':
    unittest.main()
