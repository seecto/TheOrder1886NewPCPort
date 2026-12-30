"""Offline join controls: timestamps do not identify a shader or application PID."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('gpu_fault_analysis',
    Path(__file__).resolve().parents[1] / 'tools/analyze_gpu_faults.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class FaultAnalysisTests(unittest.TestCase):
    def test_record_burst_crosses_second(self):
        events = [{'time_utc': t, 'record_id': i, 'values': ['MMU Fault']}
                  for i, t in enumerate(['2026-12-13T00:00:00.999Z',
                      '2026-12-13T00:00:01.001Z', '2026-12-13T00:00:05Z'])]
        rows = m.groups(events[::-1])
        self.assertEqual([len(r['records']) for r in rows], [2, 1])

    def test_bounded_run_and_stop_delta(self):
        a = m.timestamp('2026-12-13T00:00:00Z')
        b = m.timestamp('2026-12-13T00:00:10Z')
        event = {'first': b, 'last': b}
        run = {'start': a, 'end': b, 'stop': b, 'run': 'fixture', 'source': 'a',
               'experiments': {}, 'result': {}, 'boot': []}
        joined = m.correlate(event, run)
        self.assertEqual(joined['seconds_from_stop_request'], 0)
        run['end'] = a
        self.assertIsNone(m.correlate(event, run))

    def test_missing_stop_is_unknown(self):
        a = m.timestamp('2026-12-13T00:00:00Z')
        run = {'start': a, 'end': a, 'stop': None, 'run': 'fixture', 'source': None,
               'experiments': {}, 'result': {}, 'boot': []}
        self.assertIsNone(m.correlate({'first': a, 'last': a}, run)['seconds_from_stop_request'])


if __name__ == '__main__':
    unittest.main()
