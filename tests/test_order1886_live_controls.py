"""Live controls and the build list: what reaches a running game, and what a release is given."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import order1886
from launcher import order1886_common as common
from launcher import order1886_worker as worker
from scripts import order1886_builds as builds
from scripts import order1886_live as live

ROOT = Path(__file__).resolve().parents[1]


def workspace(folder):
    """A workspace with a source tree whose runtime declares live controls, and two releases."""
    top = Path(folder).resolve()
    tree = top / 'versions/tree'
    (tree / 'out').mkdir(parents=True)
    (top / 'engineering').mkdir()
    (tree / 'out' / builds.RUNTIME_NAME).write_bytes(b'runtime')
    (tree / 'out/runtime-build.json').write_text(json.dumps({'live_controls': True}))
    for name, scripts in (('R00', ()), ('R02.3', ('Play-R02.3.cmd', 'Play-R02.3-AO.cmd'))):
        release = top / 'releases' / name
        (release / 'out').mkdir(parents=True)
        (release / 'release.json').write_text(json.dumps({'feature': name, 'state': str(top / 'state')}))
        (release / 'out' / builds.RUNTIME_NAME).write_bytes(b'runtime')
        for script in scripts:
            (release / script).write_text('@echo off\n')
    return top, tree


class BuildListTests(unittest.TestCase):
    def test_development_first_then_releases_with_reasons(self):
        with tempfile.TemporaryDirectory() as folder:
            top, tree = workspace(folder)
            found = builds.builds(tree, builds.find_workspace(tree))
            self.assertEqual([b['id'] for b in found], ['development', 'R02.3', 'R00'])
            self.assertEqual(found[1]['scripts'], ['Play-R02.3.cmd', 'Play-R02.3-AO.cmd'])
            self.assertFalse(found[1]['live'])
            self.assertIn('no Play script', found[2]['reason'])

    def test_a_plain_installation_has_no_build_list(self):
        self.assertEqual(builds.builds(ROOT, None), [])

    def test_the_newest_printed_frame_rate_is_read(self):
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / '1-boot.log'
            log.write_text('Frame stats: 31.0 FPS, worst frame 80.0 ms (vblank 60 Hz)\n'
                           'Frame stats: 59.5 FPS, worst frame 21.0 ms (vblank 60 Hz)\n')
            self.assertEqual(builds.frame_rate(folder), {'fps': 59.5, 'worst_ms': 21.0})
            log.write_text('no statistics\n')
            self.assertIsNone(builds.frame_rate(folder))


class LiveFileTests(unittest.TestCase):
    def test_every_live_number_is_in_the_runtime_range_names(self):
        source = (ROOT / 'gpu/shadps4/video_core/renderer_vulkan/vk_order_ao.cpp').read_text(encoding='utf-8')
        for name, *_ in live.AO_SETTINGS:
            self.assertIn(f'take("{name}"', source)

    def test_every_written_name_is_one_the_runtime_polls(self):
        source = (ROOT / 'gpu/shim/ps4_settings.cpp').read_text(encoding='utf-8')
        allowed = source.split('live_keys[] = {')[1].split('};')[0]
        for line in live.settings_text({}, 60).splitlines():
            self.assertIn(f'"{line.split()[0]}"', allowed)

    def test_reflex_is_written_only_when_chosen(self):
        self.assertNotIn('reflex', live.settings_text({}, 60))
        self.assertIn('reflex 2\n', live.settings_text({'reflex': 'boost'}, 60))
        source = (ROOT / 'gpu/shim/ps4_settings.cpp').read_text(encoding='utf-8')
        self.assertIn('"reflex"', source.split('live_keys[] = {')[1].split('};')[0])

    def test_sharpener_is_written_only_when_chosen(self):
        self.assertNotIn('sharpener', live.settings_text({}, 60))
        self.assertIn('sharpener nis\n', live.settings_text({'sharpener': 'nis'}, 60))
        source = (ROOT / 'gpu/shim/ps4_settings.cpp').read_text(encoding='utf-8')
        self.assertIn('"sharpener"', source.split('live_keys[] = {')[1].split('};')[0])

    def test_neural_rendering_is_written_only_when_chosen(self):
        self.assertNotIn('nr', live.settings_text({}, 60))
        text = live.settings_text({'neural_rendering': 1, 'neural_strength': 60, 'neural_style': 'cinematic',
                                   'neural_skin': 'auto', 'neural_preset': 'B', 'neural_detail': 80,
                                   'neural_local_tone': 20, 'neural_auto_mask': 0}, 60)
        source = (ROOT / 'gpu/shim/ps4_settings.cpp').read_text(encoding='utf-8')
        allowed = source.split('live_keys[] = {')[1].split('};')[0]
        for line in ('nr 1', 'nr_strength 60', 'nr_style 2', 'nr_skin -1', 'nr_preset 2', 'nr_detail 80',
                     'nr_local_tone 20', 'nr_auto_mask 0'):
            self.assertIn(line + '\n', text)
            self.assertIn(f'"{line.split()[0]}"', allowed)

    def test_frame_generation_is_written_only_when_chosen(self):
        self.assertNotIn('fg ', live.settings_text({}, 60))
        self.assertIn('fg 1\n', live.settings_text({'frame_generation': 1}, 60))
        self.assertIn('fg 0\n', live.settings_text({'frame_generation': 0}, 60))
        self.assertIn('fg 3\n', live.settings_text({'frame_generation': 3}, 60))
        self.assertNotIn('fw', live.settings_text({}, 60))
        self.assertNotIn('fg_hudless', live.settings_text({}, 60))
        for name, line in (('frame_warp', 'fw 1'), ('frame_warp_reach', 'fw_reach 1'), ('fg_hudless', 'fg_hudless 1')):
            self.assertIn(line + '\n', live.settings_text({name: 1}, 60))
        self.assertIn('reflex 1\n', live.settings_text({'reflex': 'auto'}, 60))
        text = live.settings_text({'neural_scale': 50, 'neural_passes': 2}, 60)
        for line in ('nr_scale 50', 'nr_passes 2'):
            self.assertIn(line + '\n', text)
            self.assertIn(f'"{line.split()[0]}"',
                          (ROOT / 'gpu/shim/ps4_settings.cpp').read_text(encoding='utf-8'))
        source = (ROOT / 'gpu/shim/ps4_settings.cpp').read_text(encoding='utf-8')
        self.assertIn('"fg"', source.split('live_keys[] = {')[1].split('};')[0])

    def test_the_cap_only_throttles_the_running_engine_rate(self):
        self.assertIn('fps_limit 60\n', live.settings_text({'fps_cap': 120}, 60))
        self.assertIn('fps_limit 40\n', live.settings_text({'fps_cap': 40}, 60))
        self.assertIn('fps_limit 90\n', live.settings_text({'fps_cap': 90}, 0))

    def test_a_release_start_leaves_its_occlusion_state_alone(self):
        self.assertNotIn('ambient', live.tuning_text({}, ambient=False))
        self.assertTrue(live.tuning_text({'ray_traced_ambient': False}).startswith('ambient 0\n'))

    def test_the_backend_names_the_files_only_for_a_declaring_runtime(self):
        with mock.patch.object(order1886, 'runtime_identity', return_value={'build': {'live_controls': True}}):
            env = order1886.live_control_environment('runtime', 'state', 1)
        self.assertEqual(Path(env['ORDER1886_RT_TUNING']).name, live.TUNING_FILE)
        self.assertEqual(Path(env['ORDER1886_LIVE_SETTINGS']).name, live.SETTINGS_FILE)
        with mock.patch.object(order1886, 'runtime_identity', return_value={'build': {}}):
            with self.assertRaises(ValueError):
                order1886.live_control_environment('runtime', 'state', 1)
            self.assertEqual(order1886.live_control_environment('runtime', 'state', 0), {})

    def test_the_tested_profile_reaches_the_command_line(self):
        command = common.enhancement_arguments(worker.DEVELOPMENT_DEFAULTS)
        for pair in (('--temporal', 'dlss'), ('--shadow-quality', 'high'), ('--ray-tracing-switch', '1'),
                     ('--level-recipes', '1'), ('--reflection-coverage', '1')):
            self.assertEqual(command[command.index(pair[0]) + 1], pair[1])
        self.assertEqual(common.enhancement_arguments(common.ENHANCEMENT_DEFAULTS), [])


class RunningSessionTests(unittest.TestCase):
    def test_a_change_while_running_is_saved_applied_or_reported_as_waiting(self):
        with tempfile.TemporaryDirectory() as folder:
            top, tree = workspace(folder)
            state = top / 'state'
            state.mkdir()
            session = worker.Worker(state, tree)
            self.addCleanup(setattr, common, 'ROOT', ROOT)
            self.addCleanup(setattr, order1886, 'INSTALL_ROOT', ROOT)
            values = session.settings()
            session.busy = True
            session.running = {'build': session.selected_build(values), 'values': dict(values),
                               'live': True, 'state': state}
            session.dispatch('settings.set', {'values': {'ao_power': 2.5}})
            result = session.dispatch('settings.set', {'values': {'anisotropy': 4}})
            self.assertIn('power 2.5\n', (state / live.TUNING_FILE).read_text())
            self.assertEqual(result['restart_needed'], ['Anisotropic filtering'])
            applies = {item['key']: item.get('applies') for item in result['fields']}
            self.assertEqual((applies['ao_power'], applies['anisotropy'], applies['vsync']),
                             ('now', 'restart', 'restart'))  # Mailbox pacing replaces VSync

    def test_a_release_without_live_support_locks_the_graphics_page(self):
        with tempfile.TemporaryDirectory() as folder:
            top, tree = workspace(folder)
            session = worker.Worker(top / 'state', tree)
            self.addCleanup(setattr, common, 'ROOT', ROOT)
            self.addCleanup(setattr, order1886, 'INSTALL_ROOT', ROOT)
            result = session.dispatch('settings.set', {'values': {'build': 'R02.3'}})
            graphics = [item for item in result['fields'] if item['page'] == 'graphics']
            self.assertTrue(all(item['applies'] == 'restart' and item['locked'] for item in graphics))
            self.assertEqual(result['settings']['release_script'], 'Play-R02.3.cmd')

    def test_default_profile_keeps_my_values_and_gives_them_back(self):
        with tempfile.TemporaryDirectory() as folder:
            session = worker.Worker(Path(folder) / 'state', ROOT)
            session.dispatch('settings.set', {'values': {'ao_rays': 16}})
            shown = session.dispatch('settings.profile', {'name': 'default'})
            self.assertEqual(shown['settings']['ao_rays'], shown['defaults']['ao_rays'])
            self.assertEqual(shown['my_settings']['ao_rays'], 16)
            self.assertEqual(session.dispatch('settings.profile', {'name': 'mine'})['settings']['ao_rays'], 16)

    def test_a_live_release_takes_every_live_setting(self):
        with tempfile.TemporaryDirectory() as folder:
            top, tree = workspace(folder)
            out = top / 'releases' / 'R02.3' / 'out'
            (out / 'runtime-build.json').write_text(json.dumps({'live_controls': True}))
            state = top / 'state'
            state.mkdir()
            session = worker.Worker(state, tree)
            self.addCleanup(setattr, common, 'ROOT', ROOT)
            self.addCleanup(setattr, order1886, 'INSTALL_ROOT', ROOT)
            result = session.dispatch('settings.set', {'values': {'build': 'R02.3'}})
            applies = {item['key']: item['applies'] for item in result['fields']}
            self.assertEqual((applies['sharpness'], applies['ao_power'], applies['anisotropy']),
                             ('now', 'now', 'restart'))
            session.launch = lambda *args: {}
            session.start_release(session.settings(), session.selected_build(session.settings()))
            self.assertNotIn('ambient', (state / live.TUNING_FILE).read_text())
            session.busy = True
            session.dispatch('settings.set', {'values': {'sharpness': 40}})
            self.assertIn('rcas_strength 40\n', (state / live.SETTINGS_FILE).read_text())


if __name__ == '__main__':
    unittest.main()
