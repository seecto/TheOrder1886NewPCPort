"""Multi-hardware options: absent, the launcher sends what it sent before; present, only what
they name."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import order1886
import order1886_build_shaders as builder

NEW = ('ORDER1886_FG_PROVIDER', 'ORDER1886_DLSS_DIR', 'ORDER1886_WARP_DIR', 'ORDER1886_GPU_UUID')
POLICY = ('ORDER1886_FLEX_SPAN_MB', 'ORDER1886_STAGING_KEEP_MB', 'ORDER1886_WARMUP_THREADS',
          'ORDER1886_REBUILD_THREADS')


class HardwareOptionTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name)
        self.runtime, self.user = self.base / 'runtime.exe', self.base / 'state'

    def environment(self, settings, inherited=None):
        return order1886.runtime_environment(self.runtime, self.user, settings, dict(inherited or {}))

    def test_without_the_options_nothing_new_reaches_the_runtime(self):
        # Unset parses as nothing, so a launcher sees no option it did not send; it means DLSS.
        self.assertIsNone(order1886.argument_parser().parse_args([]).fg_provider)
        for on in (0, 2):
            settings = {'temporal': 'dlss', 'frame_generation': on, 'live_controls': 1}
            self.assertEqual(order1886.frame_generation_environment({**settings, 'fg_provider': None}),
                             order1886.frame_generation_environment({**settings, 'fg_provider': 'dlss'}))
        for settings in ({}, {'temporal': 'dlss'}, {'temporal': 'dlss', 'frame_generation': 2},
                         {'temporal': 'fsr3'}, {'temporal': 'dlss', 'live_controls': 0}):
            environment = self.environment(settings)
            for name in NEW:
                self.assertNotIn(name, environment)
            # The default provider named explicitly is the same run.
            self.assertEqual(environment, self.environment({**settings, 'fg_provider': 'dlss'}))
        generation = order1886.frame_generation_environment
        self.assertEqual(generation({'temporal': 'dlss', 'frame_generation': 1}), {'ORDER1886_FG': '1'})
        self.assertEqual(generation({'temporal': 'fsr3'}), {})
        with self.assertRaisesRegex(ValueError, 'requires --temporal dlss'):
            generation({'temporal': 'fsr3', 'frame_generation': 1})

    def test_fsr_frame_generation_is_2x_with_a_temporal_upscaler(self):
        generation = order1886.frame_generation_environment
        for temporal in ('dlss', 'fsr3'):
            settings = {'temporal': temporal, 'fg_provider': 'fsr', 'frame_generation': 1}
            self.assertEqual(generation(settings), {'ORDER1886_FG': '1', 'ORDER1886_FG_PROVIDER': 'fsr'})
        self.assertEqual(generation({'temporal': 'fsr3', 'fg_provider': 'fsr', 'live_controls': 1}),
                         {'ORDER1886_FG': '0', 'ORDER1886_FG_PROVIDER': 'fsr'})
        self.assertEqual(generation({'temporal': 'dlss', 'fg_provider': 'fsr'}), {})
        for count in (2, 3):
            with self.assertRaisesRegex(ValueError, '2x only'):
                generation({'temporal': 'dlss', 'fg_provider': 'fsr', 'frame_generation': count})
        for temporal in ('off', None):
            with self.assertRaisesRegex(ValueError, 'requires --temporal dlss or fsr3'):
                generation({'temporal': temporal, 'fg_provider': 'fsr', 'frame_generation': 1})
        with self.assertRaisesRegex(ValueError, 'must be dlss or fsr'):
            generation({'fg_provider': 'xess'})
        self.assertIn('fg-provider=fsr', order1886.LAUNCHER_CHOICES)
        arguments = order1886.argument_parser().parse_args(['--fg-provider', 'fsr'])
        self.assertEqual(arguments.fg_provider, 'fsr')

    def test_folder_overrides_pass_through_only_when_set(self):
        folders = {'ORDER1886_DLSS_DIR': 'C:\\dlss', 'ORDER1886_GPU_UUID': '0123456789abcdef' * 2}
        environment = self.environment({'temporal': 'dlss'}, folders)
        self.assertEqual({name: environment[name] for name in folders}, folders)
        empty = self.environment({'temporal': 'dlss'}, {name: '' for name in folders})
        for name in NEW:
            self.assertNotIn(name, empty)
        # An inherited provider choice is not a launcher option: only --fg-provider selects it.
        self.assertNotIn('ORDER1886_FG_PROVIDER',
                         self.environment({'temporal': 'dlss'}, {'ORDER1886_FG_PROVIDER': 'fsr'}))

    def test_warp_folder_serves_frame_warp(self):
        warp = order1886.frame_warp_environment
        settings = {'temporal': 'dlss', 'frame_warp': 1}
        source = {'ORDER1886_WARP_DIR': 'C:\\warp'}
        self.assertEqual(warp(settings, source), {**source, 'ORDER1886_FRAME_WARP': '1',
                                                  'ORDER1886_FRAME_WARP_REACH': '1.9'})
        both = {**source, 'ORDER1886_NR_DIR': 'C:\\nr'}
        self.assertEqual(warp(settings, both), {**both, 'ORDER1886_FRAME_WARP': '1',
                                                'ORDER1886_FRAME_WARP_REACH': '1.9'})
        self.assertNotIn('ORDER1886_WARP_DIR', self.environment({'temporal': 'dlss'}, source))

    def test_auto_upscaler_looks_in_the_dlss_folder(self):
        runtime, folder = self.base / 'order1886-runtime.exe', self.base / 'nvidia'
        folder.mkdir()
        for file in (runtime, self.base / 'order1886_dlss.dll', folder / 'nvngx_dlss.dll'):
            file.write_bytes(b'')
        previous = os.environ.pop('ORDER1886_DLSS_DIR', None)
        self.addCleanup(lambda: previous is None or os.environ.update(ORDER1886_DLSS_DIR=previous))
        self.assertEqual(order1886.resolve_temporal('auto', runtime), 'fsr3')
        os.environ['ORDER1886_DLSS_DIR'] = str(folder)
        try:
            self.assertEqual(order1886.resolve_temporal('auto', runtime), 'dlss')
        finally:
            del os.environ['ORDER1886_DLSS_DIR']

    def test_the_reference_pc_gets_no_hardware_policy(self):
        # RTX 5080 PC: 31652 MiB visible, 24 threads; a 24 GiB PC and 12 threads are unchanged too.
        for physical, threads in ((31652, 24), (24300, 12), (None, 24)):
            self.assertEqual(order1886.hardware_policy_environment(physical, threads), {})
        with mock.patch.object(order1886.guest_memory, 'physical_memory_mb', return_value=31652), \
                mock.patch.object(order1886, 'available_threads', return_value=24):
            environment = self.environment({'temporal': 'dlss'})
        for name in POLICY:
            self.assertNotIn(name, environment)

    def test_hardware_policy_gates(self):
        policy = order1886.hardware_policy_environment
        self.assertEqual(policy(31652, 8), {'ORDER1886_WARMUP_THREADS': '6', 'ORDER1886_REBUILD_THREADS': '3'})
        self.assertEqual(policy(31652, 6), {'ORDER1886_WARMUP_THREADS': '4', 'ORDER1886_REBUILD_THREADS': '2'})
        self.assertEqual(policy(31652, 4), {'ORDER1886_WARMUP_THREADS': '2', 'ORDER1886_REBUILD_THREADS': '1'})
        self.assertEqual(policy(31652, 1), {'ORDER1886_WARMUP_THREADS': '1', 'ORDER1886_REBUILD_THREADS': '1'})
        self.assertEqual(policy(20000, 24), {'ORDER1886_FLEX_SPAN_MB': '640',
                                             'ORDER1886_WARMUP_THREADS': '4', 'ORDER1886_REBUILD_THREADS': '4'})
        self.assertEqual(policy(16303, 8)['ORDER1886_STAGING_KEEP_MB'], '256')
        self.assertNotIn('ORDER1886_STAGING_KEEP_MB', policy(20000, 8))
        with mock.patch.object(order1886.guest_memory, 'physical_memory_mb', return_value=16303), \
                mock.patch.object(order1886, 'available_threads', return_value=8):
            # An inherited value is not a launcher option: the policy decides.
            environment = self.environment({'temporal': 'dlss'}, {'ORDER1886_FLEX_SPAN_MB': '1024'})
        self.assertEqual(environment['ORDER1886_FLEX_SPAN_MB'], '640')
        self.assertEqual(environment['ORDER1886_WARMUP_THREADS'], '4')
        self.assertEqual(environment['ORDER1886_REBUILD_THREADS'], '3')

    def test_the_runtime_stop_line_is_found_in_its_log(self):
        log = self.user / 'run.log'
        self.assertIsNone(order1886.stop_reason(log))
        self.user.mkdir(parents=True, exist_ok=True)
        log.write_text('CPU: missing F16C\nSTOP: first\nSTOP: this CPU lacks F16C\nassert\n', encoding='utf-8')
        self.assertEqual(order1886.stop_reason(log), 'STOP: this CPU lacks F16C')

    def prepare(self, text, mode='auto', gpu='card', driver='1'):
        """One launch: what prepare_shaders returns, and whether the runtime ran."""
        self.base.mkdir(exist_ok=True)
        log, ran = self.base / 'shaders.log', []

        def run(command, env, path, *rest):
            ran.append(True)
            Path(path).write_text(text, encoding='utf-8')
            return {'exit_code': 0}

        with mock.patch.object(order1886, 'run_process', run), \
                mock.patch.object(order1886, 'display_driver', lambda: driver), \
                mock.patch.object(order1886, 'display_gpu', lambda env=None: gpu):
            code = order1886.prepare_shaders(mode, [], {}, log, self.base / 'prepared.json', 'build')
        return code, bool(ran)

    def stamp(self):
        return json.loads((self.base / 'prepared.json').read_text(encoding='utf-8'))

    def test_a_stamp_without_the_card_is_accepted_and_completed(self):
        old = {'runtime_sha256': 'build', 'driver': '1'}
        (self.base / 'prepared.json').write_text(json.dumps(old), encoding='utf-8')
        self.assertEqual(self.prepare(''), (None, False))  # the reference PC does not prepare again
        self.assertEqual(self.stamp(), {**old, 'gpu': 'card'})
        self.assertEqual(self.prepare(''), (None, False))
        # From then on another card with the same driver prepares.
        self.assertEqual(self.prepare('Shader preparation: finished', gpu='other'), (None, True))
        self.assertEqual(self.stamp()['gpu'], 'other')
        # An old stamp of another driver is not accepted.
        (self.base / 'prepared.json').write_text(json.dumps(old), encoding='utf-8')
        self.assertEqual(self.prepare('Shader preparation: finished', driver='2'), (None, True))

    def test_failed_preparation_is_not_stamped(self):
        failed = 'Shader preparation: failed, the pipeline store is closed'
        self.assertEqual(self.prepare(failed), (None, True))  # the game still starts
        self.assertFalse((self.base / 'prepared.json').exists())
        self.assertEqual(self.prepare(failed, mode='1'), (1, True))  # asked for: reported
        self.assertFalse((self.base / 'prepared.json').exists())

    def test_a_preparation_that_refused_a_level_is_not_stamped(self):
        partial = 'Shader preparation: finished, 83 levels, 2 refused'
        self.assertEqual(self.prepare(partial, mode='1'), (1, True))  # asked for: the game does not start
        self.assertFalse((self.base / 'prepared.json').exists())
        self.assertEqual(self.prepare('Shader preparation: finished, 83 levels, 0 refused', mode='1'),
                         (None, True))
        self.assertTrue((self.base / 'prepared.json').exists())

    def lists(self, store, entries=('g_0x0123456789abcdef.key',)):
        folder = self.base / 'level-recipes' / 'abi' / store / 'compat'
        folder.mkdir(parents=True, exist_ok=True)
        text = '\n'.join([builder.INDEX_HEADER, *entries]) + '\n'
        (folder / 'level.recipe').write_text(text, encoding='ascii', newline='\n')

    def test_only_the_lists_of_the_store_in_use_count(self):
        self.base.mkdir(exist_ok=True)
        self.assertFalse(order1886.recorded_lists(self.base))
        self.lists('CUSA00076', entries=())
        self.assertFalse(order1886.recorded_lists(self.base))  # a header is no list
        self.lists('CUSA00076')
        self.assertTrue(order1886.recorded_lists(self.base))  # the same card: as before
        note = self.base / 'pipeline-store.txt'
        note.write_text('CUSA00076-p0123456789abcdef', encoding='utf-8')
        self.assertFalse(order1886.recorded_lists(self.base))  # the other card's lists
        self.lists('CUSA00076-p0123456789abcdef')
        self.assertTrue(order1886.recorded_lists(self.base))
        note.unlink()
        (self.base / 'level-recipes/abi/CUSA00076/compat/level.recipe').unlink()
        self.assertFalse(order1886.recorded_lists(self.base))  # back: the sibling does not count

    def test_a_new_store_is_built_when_preparation_was_asked_for(self):
        self.base.mkdir(exist_ok=True)
        log, marker = self.base / 'shaders.log', self.base / 'prepared.json'
        empty = 'Shader preparation: failed, no level list in the shader store has an entry\n'
        finished = 'Shader preparation: finished, 83 levels, 0 refused\n'

        def prepare(texts, mode='1', stopped=None, can_build=True):
            events = []

            def run(command, env, path, *rest):
                events.append('run')
                Path(path).write_text(texts.pop(0), encoding='utf-8')
                return {'exit_code': 0}

            def build():
                events.append('build')
                return stopped

            marker.unlink(missing_ok=True)
            with mock.patch.object(order1886, 'run_process', run), \
                    mock.patch.object(order1886, 'display_driver', lambda: '2'), \
                    mock.patch.object(order1886, 'display_gpu', lambda env=None: 'card'), \
                    mock.patch.object(order1886, 'emit_status') as said:
                code = order1886.prepare_shaders(mode, [], {}, log, marker, 'build',
                                                 build=build if can_build else None)
            return code, events, ' '.join(str(call.args[0]) for call in said.call_args_list)

        self.assertEqual(prepare([empty, finished])[:2], (None, ['run', 'build', 'run']))
        self.assertTrue(marker.exists())
        said = prepare([empty, finished])[2]
        self.assertEqual(said.count('Shader preparation: preparing'), 2)  # the launcher's step
        self.assertNotIn('failed', said)
        self.assertEqual(prepare([empty], stopped=3)[:2], (3, ['run', 'build']))
        self.assertFalse(marker.exists())
        # One build only; a release that cannot build says what to do.
        for texts, can_build, events in (([empty, empty], True, ['run', 'build', 'run']),
                                         ([empty], False, ['run'])):
            code, ran, said = prepare(texts, can_build=can_build)
            self.assertEqual((code, ran), (1, events))
            self.assertIn('Choose Prepare shaders again', said)
            self.assertFalse(marker.exists())
        # An ordinary start does not build: the game starts and records its lists.
        self.assertEqual(prepare([empty], mode='auto')[:2], (None, ['run']))
        self.assertFalse(marker.exists())
        # A closed store is not a new one.
        closed = 'Shader preparation: failed, the pipeline store is closed\n'
        self.assertEqual(prepare([closed])[:2], (1, ['run']))
        # The same card and profile: one run, no build.
        self.assertEqual(prepare([finished])[:2], (None, ['run']))

    def test_the_renderer_and_the_launcher_agree_on_an_empty_store(self):
        source = (order1886.ROOT / 'gpu/shadps4/video_core/renderer_vulkan/vk_presenter.cpp') \
            .read_text(encoding='utf-8')
        self.assertIn(order1886.NO_LEVEL_LISTS, source)
        self.assertIn('listed += database.LevelRecipeSize() != 0;', source)
        self.assertIn('if (listed) {\n            std::printf("Shader preparation: finished', source)

    def test_the_card_is_named_with_the_chosen_adapter(self):
        with mock.patch.object(order1886.subprocess, 'check_output', return_value='Card A\nCard B\n'):
            self.assertEqual(order1886.display_gpu(), 'Card A; Card B')
            self.assertEqual(order1886.display_gpu({'ORDER1886_GPU_UUID': 'ab'}), 'Card A; Card B ab')
        with mock.patch.object(order1886.subprocess, 'check_output', side_effect=OSError), \
                mock.patch.object(order1886, 'registry_gpus', return_value='Radeon 32.0'):
            self.assertEqual(order1886.display_gpu(), 'Radeon 32.0')

    def test_a_build_follows_the_card_and_its_store(self):
        work = self.base / 'rebuild'
        work.mkdir(parents=True)
        def store(name):
            folder = self.base / 'level-recipes' / 'abi' / name / 'compat'
            (folder / 'blobs').mkdir(parents=True, exist_ok=True)
            (folder / 'level.recipe').write_bytes(b'x')
            return folder
        identity = {'table': 't', 'runtime': 'r', 'variant': ['1', '1']}
        usual = store('CUSA00076')
        done = work / 'done.json'
        done.write_text(json.dumps({**identity, 'store': str(usual)}), encoding='utf-8')
        # A record from before the card was part of it: accepted, then completed.
        self.assertTrue(builder.built(work, {**identity, 'gpu': 'card'}))
        self.assertEqual(json.loads(done.read_text(encoding='utf-8'))['gpu'], 'card')
        self.assertTrue(builder.built(work, {**identity, 'gpu': 'card'}))
        self.assertTrue(builder.built(work, identity))
        self.assertFalse(builder.built(work, {**identity, 'gpu': 'other'}))
        # The renderer moved to a sibling store: the finished build is not this card's.
        note = self.base / 'pipeline-store.txt'
        note.write_text('CUSA00076-p0123456789abcdef', encoding='utf-8')
        self.assertFalse(builder.built(work, {**identity, 'gpu': 'card'}))
        sibling = store('CUSA00076-p0123456789abcdef')
        done.write_text(json.dumps({**identity, 'gpu': 'card', 'store': str(sibling)}), encoding='utf-8')
        self.assertTrue(builder.built(work, {**identity, 'gpu': 'card'}))
        # Back on the first card the note is gone, and the sibling's build does not count.
        note.unlink()
        self.assertFalse(builder.built(work, {**identity, 'gpu': 'card'}))

    def test_dlss_reconstructs_to_1080p_from_a_smaller_render_width(self):
        settings = {'temporal': 'dlss', 'render_width': 1280, 'output_resolution': '1920x1080',
                    'dlss_output': '1920x1080'}
        self.assertEqual(order1886.dlss_output_size(settings), '1920x800')
        self.assertEqual(order1886.dlss_output_size({**settings, 'aspect_ratio': '16:9'}), '1920x1080')
        self.assertIn('dlss-output=1920x1080', order1886.LAUNCHER_CHOICES)
        # The game's own width already is 1080p: that is DLAA, not an output size.
        with self.assertRaisesRegex(ValueError, 'wider than'):
            order1886.dlss_output_size({**settings, 'render_width': 1920})
        for output in ('3840x2160', '2560x1440'):  # as before
            self.assertEqual(order1886.dlss_output_size({**settings, 'render_width': 1920,
                                                         'output_resolution': output, 'dlss_output': output}),
                             {'3840x2160': '3840x1600', '2560x1440': '2560x1067'}[output])


if __name__ == '__main__':
    unittest.main()
