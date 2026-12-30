import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('reflection_audit',
    Path(__file__).resolve().parents[1] / 'tools/audit_reflection_spirv.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class RecordedLodTests(unittest.TestCase):
    def test_recovered_rounded_curve_and_wrong_offset(self):
        values = {'_c': '_p + 10.0', '_p': '10.0 * (-_r)'}
        for offset, wanted in [(9, True), (8, False)]:
            values['_l'] = f'{offset}.0 - _c'
            self.assertEqual(m.material_lod(m.expression('max(0.0, _l)', values)), wanted)

    def test_fixed_lod_and_ambiguous_definition_stay_unknown(self):
        self.assertFalse(m.material_lod(m.expression('max(0.0, 2.0)', {})))
        values = m.definitions('float _1 = 9.0 - _2; float _1 = 0.0;')
        self.assertIsNone(values['_1'])
        self.assertFalse(m.material_lod(m.expression('max(0.0, _1)', values)))

    def test_nested_call_arguments_and_no_evaluation(self):
        self.assertEqual(m.arguments('sampler2DArray(a,b), vec3(c,d,e), max(0.0, x)'),
                         ['sampler2DArray(a,b)', 'vec3(c,d,e)', 'max(0.0, x)'])
        self.assertFalse(m.material_lod(m.expression("__import__('os').system('x')", {})))


if __name__ == '__main__':
    unittest.main()
