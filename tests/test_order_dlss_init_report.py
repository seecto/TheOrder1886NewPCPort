"""Clock-domain joins must not turn absent initialization timings into causation."""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('dlss_report',ROOT/'tools/order_dlss_init_report.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class TimingTests(unittest.TestCase):
    def rows(self):
        return [dict(event='host_present',timestamp_ns='0',loading='1',render_serial='0'),
                dict(event='guest_flip',timestamp_ns='2000000000',loading='0',render_serial='1'),
                dict(event='guest_flip',timestamp_ns='4000000000',loading='0',render_serial='2')]

    def test_absent_instrumentation_is_not_attributed(self):
        result = module.report('Upscaler: DLSS replaces the resolve',self.rows())
        self.assertFalse(result['attribution_available'])
        self.assertEqual(result['largest_gaps'][0]['gap_ms'],2000)
        self.assertEqual(result['largest_gaps'][0]['initialization_overlap'],[])

    def test_linked_clocks_overlap_only_the_recorded_phase(self):
        boot = ('Upscaler clock: steady_ns=2000000000 qpc_ns=1000000000\n'
                'DLSS init: phase=feature_create start_qpc_ns=1500000000 end_qpc_ns=2500000000 ms=1000 result=1\n')
        result = module.report(boot,self.rows())
        self.assertTrue(result['attribution_available'])
        self.assertEqual(result['largest_gaps'][0]['initialization_overlap'],
                         [dict(phase='feature_create',api_wall_overlap_ms=1000)])

    def test_reused_frame_and_explicit_loading_are_not_playback_gaps(self):
        rows=self.rows()
        rows.insert(2,dict(event='guest_flip',timestamp_ns='3000000000',loading='0',render_serial='1'))
        self.assertEqual(module.report('',rows)['largest_gaps'][0]['gap_ms'],2000)
        rows[2]['loading']='1'
        self.assertEqual(module.report('',rows)['largest_gaps'],[])


if __name__ == '__main__':
    unittest.main()
