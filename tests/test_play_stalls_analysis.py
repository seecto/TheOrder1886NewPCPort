import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('play_stalls',
    Path(__file__).resolve().parents[1] / 'tools/analyze_play_stalls.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class PlayStallsTests(unittest.TestCase):
    def test_parallel_work_is_separate_not_summed_into_wall_time(self):
        events = [{'start_steady_ns': '1000000', 'end_steady_ns': '5000000'},
                  {'start_steady_ns': '2000000', 'end_steady_ns': '6000000'},
                  {'start_steady_ns': '7000000', 'end_steady_ns': '9000000'}]
        joined = m.join_events(2000000, 6000000, events)
        self.assertEqual([e['overlap_ms'] for e in joined], [3, 4])
        self.assertEqual([e['fully_contained'] for e in joined], [False, True])

    def test_native_log_without_timestamps_stays_unjoined(self):
        text = ('Stall: 200.0 ms frame; waits: readback 0.0 ms, GPU ticks 0.0 ms, '
                'recorder 0.0 ms, host copies 0.0 ms; 2 compiles 190.0 ms; GC 0.0 ms\n')
        with tempfile.TemporaryDirectory() as folder:
            p = Path(folder) / 'log'
            p.write_text(text)
            row, = m.log_stalls(p)
            self.assertEqual(row['dominant_observed_work'], 'compilation')
            self.assertNotIn('compile_events', row)
            self.assertEqual(row['csv_frame_match'], 'not established')

    def test_duplicate_and_loading_flips_and_final12s(self):
        text = ('event,timestamp_ns,render_serial,buffer_address,loading\n'
                'guest_flip,0,1,0,0\n'
                'guest_flip,1000000000,1,0,0\n'
                'host_present,2000000000,0,0,0\n'
                'guest_flip,3000000000,2,0,1\n'
                'guest_flip,4000000000,3,0,0\n'
                'guest_flip,20000000000,4,0,0\n')
        with tempfile.TemporaryDirectory() as folder:
            p = Path(folder) / 'frames.csv'
            p.write_text(text)
            a, b = m.frame_gaps(p)
            self.assertEqual([a['frame_ms'], b['frame_ms']], [4000, 16000])
            self.assertFalse(a['settled_by_tour_convention'])
            self.assertTrue(b['settled_by_tour_convention'])


if __name__ == '__main__':
    unittest.main()
