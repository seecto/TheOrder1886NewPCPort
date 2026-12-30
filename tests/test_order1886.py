"""Order-specific safety and lifecycle tests; these do not claim game compatibility."""
from paths import ROOT
import json
import contextlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))
import order1886


class InvalidConsole:
    def __init__(self, trigger=None):
        self.trigger = trigger

    def write(self, text):
        if self.trigger is None or self.trigger in text:
            raise OSError(22, 'Invalid argument: detached console')
        return len(text)

    def flush(self):
        pass


class OrderBackendTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.base = Path(self.temporary.name)
        self.game = self.base / 'The Order game files'
        self.user = self.base / 'isolated state'
        self.user.mkdir()
        for name in order1886.REQUIRED_FILES:
            target = self.game / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(b'fixture-' + name.encode())
        (self.game / '_data').mkdir()
        (self.game / 'archivemap.bin').write_bytes(b'archive')
        self.metadata = {'TITLE_ID': 'CUSA00076', 'TITLE': 'The Order: 1886', 'APP_VER': '01.00'}
        self.sfo = patch.object(order1886.prepare, 'load_sfo', return_value=self.metadata)
        self.sfo.start()
        self.addCleanup(self.sfo.stop)

    def test_rejects_another_title_before_preparation(self):
        self.metadata['TITLE_ID'] = 'CUSA01623'
        with self.assertRaisesRegex(ValueError, r'Expected The Order: 1886 \(CUSA00076, .*CUSA00785\), found CUSA01623'):
            order1886.inspect_game(self.game)

    def test_accepts_every_edition_in_any_folder(self):
        for title_id in order1886.editions.TITLE_IDS:
            with self.subTest(title_id=title_id):
                self.metadata['TITLE_ID'] = title_id
                self.assertEqual(order1886.inspect_game(self.game)['TITLE_ID'], title_id)

    def test_finds_a_game_folder_of_any_name_beside_the_package(self):
        # Without the launcher window nothing picks a folder (#114).
        package = self.base / 'The Order 1886'
        with patch.object(order1886, 'INSTALL_ROOT', package):
            self.assertEqual(order1886.default_game_dir(), self.game)
            self.metadata['TITLE_ID'] = 'CUSA01623'
            self.assertEqual(order1886.default_game_dir(),
                             package / 'ShadPs4Plus-PkgExtractor-1.1-windows' / 'CUSA00076')

    def test_names_empty_or_missing_game_files(self):
        (self.game / 'eboot.bin').write_bytes(b'')
        with self.assertRaisesRegex(ValueError, 'eboot.bin'):
            order1886.inspect_game(self.game)

    def test_requires_archive_and_content_directory(self):
        (self.game / 'archivemap.bin').unlink()
        with self.assertRaisesRegex(ValueError, 'content is incomplete'):
            order1886.inspect_game(self.game)

    def test_preparation_cannot_write_inside_original_dump(self):
        with self.assertRaisesRegex(ValueError, 'outside the game folder'):
            order1886.prepare_game(self.game, self.game / 'prepared')

    def test_cached_image_reused_only_while_source_and_output_match(self):
        out = self.user / 'prepared'
        def link(_game, target):
            (target / 'boot-linked.bin').write_bytes(b'linked image')
        with patch.object(order1886.prepare, 'prepare') as prepare, \
                patch.object(order1886.link_modules, 'link', side_effect=link) as linker:
            order1886.prepare_game(self.game, out)
            order1886.prepare_game(self.game, out)
            self.assertEqual(prepare.call_count, 1)
            (self.game / 'eboot.bin').write_bytes(b'new executable revision')
            order1886.prepare_game(self.game, out)
            self.assertEqual(prepare.call_count, 2)
            (out / 'boot-linked.bin').write_bytes(b'corrupted cached image')
            order1886.prepare_game(self.game, out)
            self.assertEqual(linker.call_count, 3)
            saved = json.loads((out / 'prepared.json').read_text())
            self.assertEqual(saved['image_sha256'], order1886.sha256(out / 'boot-linked.bin'))

    def test_interrupted_preparation_invalidates_previous_manifest(self):
        out = self.user / 'prepared'
        out.mkdir()
        (out / 'prepared.json').write_text('{"inputs": {}}')
        with patch.object(order1886.prepare, 'prepare', side_effect=RuntimeError('interrupted')):
            with self.assertRaisesRegex(RuntimeError, 'interrupted'):
                order1886.prepare_game(self.game, out)
        self.assertFalse((out / 'prepared.json').exists())

    def test_only_explicit_runtime_tuning_is_forwarded(self):
        inherited = {'PATH': 'original-path', 'SystemRoot': os.environ.get('SystemRoot', ''),
                     'ORDER1886_PATCHES': 'obsolete-patches.bin', 'UNRELATED_APP_SETTING': '1',
                     'ORDER1886_UNKNOWN': 'stale', 'ORDER1886_UPSCALER': 'fsr31',
                     'ORDER1886_PREP_WORKERS': '8',
                     'ORDER1886_DIAG_RESOURCE_SHARPS': '1', 'ORDER1886_FATAL_DUMP': '1',
                     'ORDER1886_USER_DIR': 'obsolete-save-directory'}
        before = dict(inherited)
        runtime = self.base / 'runtime binaries' / 'probe.exe'
        env = order1886.runtime_environment(runtime, self.user, inherited=inherited)
        self.assertEqual(inherited, before)
        self.assertNotIn('ORDER1886_PATCHES', env)
        self.assertEqual(env['UNRELATED_APP_SETTING'], '1')
        self.assertNotIn('ORDER1886_UNKNOWN', env)
        self.assertEqual(env['ORDER1886_DIAG_RESOURCE_SHARPS'], '1')
        self.assertEqual(env['ORDER1886_FATAL_DUMP'], '1')
        self.assertEqual(env['ORDER1886_GAME_PROFILE'], 'order1886')
        self.assertEqual(env['ORDER1886_USER_DIR'], str(self.user.resolve()))
        self.assertEqual(env['ORDER1886_GPU_USER_DIR'], str(self.user.resolve() / 'gpu' / order1886.SHADER_CACHE_ABI))
        self.assertEqual(env['ORDER1886_CONFIG'], str(self.user.resolve() / 'runtime.ini'))
        for retired in ('UPSCALER', 'OBJECT_MOTION', 'OBJECT_MOTION_ALL', 'SQUARE_PASS',
                        'JITTER', 'REACTIVE', 'STALE_READBACK'):
            self.assertNotIn('ORDER1886_' + retired, env)
        self.assertEqual(env['ORDER1886_FPS_LIMIT'], '30')
        self.assertEqual(env['ORDER1886_PREP_WORKERS'], '0')
        self.assertEqual(env['PATH'], str(runtime.parent.resolve()) + os.pathsep + 'original-path')

    def test_neural_rendering_reaches_the_runtime_only_when_it_can_run(self):
        runtime, folder = self.base / 'runtime.exe', {'ORDER1886_NR_DIR': 'C:\\nr'}
        environment = order1886.neural_environment
        self.assertNotIn('ORDER1886_NR_DIR', order1886.runtime_environment(runtime, self.user, inherited=folder))
        self.assertEqual(order1886.runtime_environment(
            runtime, self.user, {'neural_rendering': 1, 'temporal': 'dlss'}, inherited=folder)['ORDER1886_NR'], '1')
        for settings in ({}, {'temporal': 'dlss'}, {'live_controls': 1}):
            self.assertEqual(environment(settings, folder), {})
        for settings in ({'neural_rendering': 1}, {'neural_rendering': 1, 'temporal': 'fsr3'}):
            with self.assertRaisesRegex(ValueError, 'requires --temporal dlss'):
                environment(settings, folder)
        with self.assertRaisesRegex(ValueError, 'ORDER1886_NR_DIR'):
            environment({'neural_rendering': 1, 'temporal': 'dlss'}, {})
        env = environment({'temporal': 'dlss', 'live_controls': 1}, folder)
        self.assertEqual((env['ORDER1886_NR'], env['ORDER1886_NR_DIR']), ('0', 'C:\\nr'))
        env = environment({'neural_rendering': 1, 'temporal': 'dlss', 'neural_strength': 60,
                           'neural_style': 'cinematic', 'neural_skin': '40'}, folder)
        self.assertEqual([env['ORDER1886_NR' + name] for name in ('', '_STRENGTH', '_STYLE', '_SKIN', '_DETAIL')],
                         ['1', '60', '2', '40', '100'])
        self.assertNotIn('ORDER1886_NR_SCALE', env)
        self.assertNotIn('ORDER1886_NR_PASSES', env)
        env = environment({'temporal': 'dlss', 'live_controls': 1, 'neural_scale': 50, 'neural_passes': 3}, folder)
        self.assertEqual((env['ORDER1886_NR_SCALE'], env['ORDER1886_NR_PASSES']), ('50', '3'))
        for settings in ({'neural_scale': 60}, {'neural_passes': 4}):
            with self.assertRaisesRegex(ValueError, 'must be one of'):
                environment({'neural_rendering': 1, 'temporal': 'dlss', **settings}, folder)

    def test_frame_generation_is_off_unless_chosen_with_dlss(self):
        environment = order1886.frame_generation_environment
        runtime = self.base / 'runtime.exe'
        self.assertNotIn('ORDER1886_FG', order1886.runtime_environment(
            runtime, self.user, inherited={'ORDER1886_FG': '1'}))
        self.assertEqual(order1886.runtime_environment(
            runtime, self.user, {'frame_generation': 1, 'temporal': 'dlss'})['ORDER1886_FG'], '1')
        for settings in ({}, {'temporal': 'dlss'}, {'live_controls': 1}):
            self.assertEqual(environment(settings), {})
        self.assertEqual(environment({'temporal': 'dlss', 'live_controls': 1}), {'ORDER1886_FG': '0'})
        for settings in ({'frame_generation': 1}, {'frame_generation': 1, 'temporal': 'fsr3'}):
            with self.assertRaisesRegex(ValueError, 'requires --temporal dlss'):
                environment(settings)
        for count in (2, 3):
            self.assertEqual(environment({'frame_generation': count, 'temporal': 'dlss'}),
                             {'ORDER1886_FG': str(count)})
        with self.assertRaisesRegex(ValueError, 'must be 0 to 3'):
            environment({'frame_generation': 4, 'temporal': 'dlss'})

    def test_frame_warp_is_off_unless_chosen_with_dlss_and_its_folder(self):
        environment = order1886.frame_warp_environment
        folder = {'ORDER1886_NR_DIR': 'C:\\models'}
        for settings in ({}, {'temporal': 'dlss'}, {'live_controls': 1}):
            self.assertEqual(environment(settings, folder), {})
        self.assertEqual(environment({'temporal': 'dlss', 'live_controls': 1}, {}), {})
        self.assertEqual(environment({'temporal': 'dlss', 'live_controls': 1}, folder),
                         {**folder, 'ORDER1886_FRAME_WARP': '0', 'ORDER1886_FRAME_WARP_REACH': '1.9'})
        self.assertEqual(environment({'temporal': 'dlss', 'frame_warp': 1, 'frame_warp_reach': '3.0'}, folder),
                         {**folder, 'ORDER1886_FRAME_WARP': '1', 'ORDER1886_FRAME_WARP_REACH': '3.0'})
        with self.assertRaisesRegex(ValueError, 'requires --temporal dlss'):
            environment({'frame_warp': 1}, folder)
        with self.assertRaisesRegex(ValueError, 'requires ORDER1886_NR_DIR'):
            environment({'frame_warp': 1, 'temporal': 'dlss'}, {})
        with self.assertRaisesRegex(ValueError, 'must be one of'):
            environment({'frame_warp_reach': '9'}, folder)

    def test_auto_upscaler_is_dlss_only_where_it_is_installed(self):
        runtime = self.base / 'order1886-runtime.exe'
        runtime.write_bytes(b'')
        self.assertEqual(order1886.resolve_temporal('auto', runtime), 'fsr3')
        for name in ('order1886_dlss.dll', 'nvngx_dlss.dll'):
            (self.base / name).write_bytes(b'')
        self.assertEqual(order1886.resolve_temporal('auto', runtime), 'dlss')
        self.assertEqual(order1886.resolve_temporal('off', runtime), 'off')

    def test_upscaler_extras_are_off_unless_chosen(self):
        runtime = self.base / 'runtime.exe'
        env = order1886.runtime_environment(runtime, self.user, {'temporal': 'dlss'},
                                            inherited={'ORDER1886_SR_MIP_BIAS': '1'})
        self.assertNotIn('ORDER1886_SR_MIP_BIAS', env)
        self.assertEqual(order1886.upscaler_extras_environment({'sr_mip_bias': 1, 'sr_motion_repair': 1}),
                         {'ORDER1886_SR_MIP_BIAS': '1', 'ORDER1886_SR_MOTION_REPAIR': '1'})
        with self.assertRaisesRegex(ValueError, 'must be 0 or 1'):
            order1886.upscaler_extras_environment({'sr_mip_bias': 2})

    def test_occlusion_and_reflections_forward_only_explicit_settings(self):
        inherited = {'ORDER1886_RT': '1', 'ORDER1886_RT_AO': '0',
                     'ORDER1886_AO': '1', 'ORDER1886_REFLECTIONS': '1'}
        cases = (
            ({}, {}),
            ({'ambient_occlusion': 1}, {'ORDER1886_AO': '1'}),
            ({'ambient_occlusion': 1, 'ray_traced_ambient': 0}, {'ORDER1886_AO': '1'}),
            ({'ambient_occlusion': 1, 'ray_traced_ambient': 1}, {'ORDER1886_AO': '1'}),
            ({'ambient_occlusion': 1, 'ray_traced_ambient': 1, 'reflections': 1},
             {'ORDER1886_AO': '1', 'ORDER1886_REFLECTIONS': '1'}),
        )
        for settings, expected in cases:
            with self.subTest(settings=settings):
                env = order1886.runtime_environment(self.base / 'runtime.exe', self.user,
                                                   settings, inherited=inherited)
                for key in ('ORDER1886_AO', 'ORDER1886_REFLECTIONS'):
                    if key in expected:
                        self.assertEqual(env[key], expected[key])
                    else:
                        self.assertNotIn(key, env)
        self.assertEqual(inherited['ORDER1886_RT_AO'], '0')

    def test_ray_traced_ambient_and_switch_reach_the_environment(self):
        keys = ('RT', 'RT_AO', 'RT_SWITCH', 'REBLUR', 'VISUAL_AO_SERIAL')
        # Inherited development switches, each opposed to some case, decide nothing.
        inherited = {'ORDER1886_' + key: '1' for key in keys}
        cases = (  # ambient, switch, then the values of `keys`
            (0, 0, '00000'),
            (1, 0, '11000'),
            (0, 1, '10100'),
            (1, 1, '11100'),
        )
        for ambient, switch, expected in cases:
            with self.subTest(ambient=ambient, switch=switch):
                env = order1886.runtime_environment(
                    self.base / 'runtime.exe', self.user,
                    {'ambient_occlusion': 1, 'ray_traced_ambient': ambient,
                     'ray_tracing_switch': switch}, inherited=inherited)
                self.assertEqual(''.join(env['ORDER1886_' + key] for key in keys), expected)
                self.assertEqual(env['ORDER1886_AO'], '1')

    def test_ray_traced_ambient_requires_ambient_occlusion(self):
        for occlusion in (None, 0, False, '0'):
            with self.subTest(occlusion=occlusion), self.assertRaisesRegex(
                    ValueError, 'requires --ambient-occlusion 1'):
                order1886.runtime_environment(self.base / 'runtime.exe', self.user,
                    {'ray_traced_ambient': 1, 'ambient_occlusion': occlusion})
        for invalid in (None, -1, 2, '0', '1', 1.0):
            with self.subTest(value=invalid), self.assertRaisesRegex(ValueError, 'must be 0 or 1'):
                order1886.validate_ray_traced_ambient(
                    {'ray_traced_ambient': invalid, 'ambient_occlusion': 1})

    def test_ray_tracing_cli_rejects_before_preparation(self):
        cases = [(['--ray-traced-occlusion', '1'], 'unrecognized arguments'),
                 (['--ray-traced-ambient', '1'], 'requires --ambient-occlusion 1'),
                 (['--ray-traced-ambient', '2'], 'invalid choice')]
        for flags, message in cases:
            errors = io.StringIO()
            with self.subTest(flags=flags), contextlib.redirect_stderr(errors), \
                    patch.object(order1886, 'prepare_game') as prepare, \
                    patch.object(order1886, 'run_process') as run:
                with self.assertRaises(SystemExit) as stopped:
                    order1886.main(flags)
                self.assertEqual(stopped.exception.code, 2)
                self.assertIn(message, errors.getvalue())
                prepare.assert_not_called()
                run.assert_not_called()

    def test_ray_tracing_cli_reaches_environment_and_report(self):
        runtime = self.base / 'runtime.exe'
        runtime.write_bytes(b'identified fixture')
        ao = ['--ambient-occlusion', '1']
        for flags, occlusion, ambient, switch in (([], 0, 0, 0),
                (ao, 1, 1, 1),                                        # both on by default
                (ao + ['--ray-traced-ambient', '0'], 1, 0, 1),       # can start off
                (ao + ['--ray-tracing-switch', '0'], 1, 1, 0),
                (ao + ['--ray-traced-ambient', '0', '--ray-tracing-switch', '0'], 1, 0, 0)):
            traced = str(int(ambient or switch))

            def finish(command, env, log, *args):
                Path(log).write_text('CPU-only fixture\n')
                self.assertEqual(env.get('ORDER1886_AO'), '1' if occlusion else None)
                self.assertEqual(env.get('ORDER1886_RT'), traced)
                self.assertEqual(env.get('ORDER1886_RT_AO'), str(ambient))
                self.assertEqual(env.get('ORDER1886_RT_SWITCH'), str(switch))
                for key in ('ORDER1886_RT_SUN', 'ORDER1886_SIGMA', 'ORDER1886_RT_SUN_RADIUS'):
                    self.assertNotIn(key, env)
                return {'exit_code': 0, 'runtime_exit_code': 0, 'timed_out': False,
                        'stop_requested': False, 'forced_stop': False, 'elapsed_seconds': 0}
            with self.subTest(flags=flags), contextlib.redirect_stdout(io.StringIO()), \
                    patch.object(order1886, 'find_runtime', return_value=runtime), \
                    patch.object(order1886, 'prepare_game', return_value={'image_sha256': 'fixture'}), \
                    patch.object(order1886.save_backup, 'backup'), \
                    patch.object(order1886, 'run_process', side_effect=finish):
                self.assertEqual(order1886.main(
                    ['--game-dir', str(self.game), '--state-dir', str(self.user)] + flags), 0)
                report = json.loads((self.user / 'logs/last-run.json').read_text())
                self.assertEqual(report['settings']['ambient_occlusion'], occlusion)
                self.assertNotIn('ray_traced_occlusion', report['settings'])
                self.assertEqual(report['settings']['ray_traced_ambient'], ambient)
                self.assertEqual(report['settings']['ray_tracing_switch'], switch)
                self.assertEqual(report['runtime_environment'].get('ORDER1886_RT'), traced)

    def test_ray_tracing_switch_needs_ambient_occlusion(self):
        with self.assertRaisesRegex(ValueError, 'requires --ambient-occlusion 1'):
            order1886.runtime_environment(self.base / 'runtime.exe', self.user,
                                          {'ray_tracing_switch': 1}, inherited={})

    def test_frame_rate_host_cap_and_config_match_without_changing_vblank(self):
        for rate in (30, 60):
            with self.subTest(rate=rate):
                settings = {'frame_rate': rate}
                env = order1886.runtime_environment(self.base / 'runtime.exe', self.user, settings)
                self.assertEqual(env['ORDER1886_FPS_LIMIT'], str(rate))
                self.assertEqual(env['ORDER1886_VBLANK_HZ'], '60')
                order1886.write_runtime_config(self.user, settings)
                self.assertIn(f'fps_limit={rate}\n', (self.user / 'runtime.ini').read_text())
        with self.assertRaisesRegex(ValueError, '30, 60 or 90'):
            order1886.write_runtime_config(self.user, {'frame_rate': 120})

    def test_launcher_language_codes_use_orbis_system_language_ids(self):
        self.assertEqual(order1886.SYSTEM_LANGUAGES,
                         {'en': 1, 'ru': 8, 'ar': 21, 'es': 3, 'pt': 17, 'fr': 2,
                          'de': 4, 'it': 5, 'pl': 16, 'tr': 19, 'zh': 11, 'ja': 0, 'ko': 9})

    def test_system_language_is_explicit_and_does_not_inherit_stale_tuning(self):
        inherited = {'ORDER1886_LANGUAGE': '8', 'PATH': ''}
        runtime = self.base / 'runtime.exe'
        self.assertEqual(order1886.runtime_environment(runtime, self.user, inherited=inherited)
                         ['ORDER1886_LANGUAGE'], '1')
        for language in range(30):
            with self.subTest(language=language):
                env = order1886.runtime_environment(runtime, self.user,
                                                   {'system_language': language}, inherited)
                self.assertEqual(env['ORDER1886_LANGUAGE'], str(language))
        self.assertEqual(inherited['ORDER1886_LANGUAGE'], '8')
        for language in (-1, 30, True, 8.0, '8', None):
            with self.subTest(language=language), self.assertRaisesRegex(ValueError, 'language'):
                order1886.runtime_environment(runtime, self.user, {'system_language': language})

    def test_system_language_cli_rejects_invalid_ids_before_preparation(self):
        for language in ('-1', '30', '8oops'):
            with self.subTest(language=language), patch.object(order1886, 'prepare_game') as prepare, \
                    self.assertRaises(SystemExit) as stopped:
                order1886.main(['--system-language', language])
            self.assertEqual(stopped.exception.code, 2)
            prepare.assert_not_called()

    def test_system_language_cli_reaches_runtime_and_diagnostics(self):
        runtime = self.base / 'runtime.exe'
        runtime.write_bytes(b'identified fixture')

        def finish(command, env, log, *args):
            Path(log).write_text('CPU-only fixture\n')
            self.assertEqual(env['ORDER1886_LANGUAGE'], str(expected))
            return {'exit_code': 0, 'runtime_exit_code': 0, 'timed_out': False,
                    'stop_requested': False, 'forced_stop': False, 'elapsed_seconds': 0}

        # Brazilian Portuguese (17) exists only in CUSA00785; other editions get Portugal's (7).
        for title_id, choice, expected in (('CUSA00076', None, 1), ('CUSA00076', 8, 8), ('CUSA00076', 0, 0),
                                           ('CUSA00076', 17, 7), ('CUSA00785', 17, 17)):
            self.metadata['TITLE_ID'] = title_id
            with self.subTest(title_id=title_id, choice=choice), \
                    patch.object(order1886, 'find_runtime', return_value=runtime), \
                    patch.object(order1886, 'prepare_game', return_value={'image_sha256': 'fixture'}), \
                    patch.object(order1886.save_backup, 'backup'), \
                    patch.object(order1886, 'run_process', side_effect=finish):
                args = ['--game-dir', str(self.game), '--state-dir', str(self.user)]
                if choice is not None:
                    args += ['--system-language', str(choice)]
                self.assertEqual(order1886.main(args), 0)
                report = json.loads((self.user / 'logs/last-run.json').read_text())
                self.assertEqual(report['settings']['system_language'], expected)
                self.assertEqual(report['runtime_environment']['ORDER1886_LANGUAGE'], str(expected))

    def test_frame_rate_cli_requires_a_verified_matching_60_receipt(self):
        good = {**order1886.timing.recipe(60), 'recipe_sha256': order1886.timing.recipe_sha256(60),
                'applied': True, 'source_verified': True}
        for profile, expected in (({}, 2), ({**good, 'host_fps_limit': 30}, 2), (good, 0)):
            with self.subTest(profile=profile), patch.object(order1886, 'prepare_game',
                    return_value={'image_sha256': 'fixture', 'frame_rate_profile': profile}) as prepare:
                self.assertEqual(order1886.main(['--game-dir', str(self.game), '--state-dir', str(self.user),
                                                 '--prepare-only', '--frame-rate', '60']), expected)
                prepare.assert_called_once_with(self.game.resolve(), self.user.resolve() / 'prepared',
                                                frame_rate=60, aspect_ratio='original', patches=[], disabled_effects=[],
                                                render_width=1920, scene_access=False, shadow_quality='original',
                                                msaa=2)

    def test_frame_rate_60_unknown_hash_does_not_change_existing_cache(self):
        out = self.user / 'prepared'
        out.mkdir()
        (out / 'prepared.json').write_text('{"previous": "preserve"}')
        (out / 'boot-linked.bin').write_bytes(b'previous valid image')
        before = {p.name: p.read_bytes() for p in out.iterdir()}
        with self.assertRaisesRegex(ValueError, 'expected PS4 SELF or ELF'):
            order1886.prepare_game(self.game, out, frame_rate=60)
        self.assertEqual({p.name: p.read_bytes() for p in out.iterdir()}, before)

    def test_fullscreen_cli_requires_matching_verified_aspect_receipt(self):
        good = {**order1886.display.recipe('16:9'), 'recipe_sha256': order1886.display.recipe_sha256('16:9'),
                'applied': True, 'source_verified': True}
        for profile, expected in (({}, 2), ({**good, 'source_verified': False}, 2), (good, 0)):
            with self.subTest(profile=profile), patch.object(order1886, 'prepare_game',
                    return_value={'image_sha256': 'fixture', 'display_profile': profile}) as prepare:
                self.assertEqual(order1886.main(['--game-dir', str(self.game), '--state-dir', str(self.user),
                                                 '--prepare-only', '--aspect-ratio', '16:9']), expected)
                prepare.assert_called_once_with(self.game.resolve(), self.user.resolve() / 'prepared',
                                                frame_rate=30, aspect_ratio='16:9', patches=[], disabled_effects=[],
                                                render_width=1920, scene_access=False, shadow_quality='original',
                                                msaa=2)

    def test_frame_rate_cache_30_60_30_rebuilds_and_preserves_source(self):
        import shutil
        from test_order1886_frame_rate import write_boot_fixture, verified_fixture_source, METADATA, SITE_RVA
        self.metadata.update(METADATA)
        out = self.user / 'prepared'
        original = (self.game / 'eboot.bin').read_bytes()

        def prepare(_game, target):
            write_boot_fixture(target / 'boot.bin')

        def link(_game, target):
            shutil.copyfile(target / 'boot.bin', target / 'boot-linked.bin')

        with verified_fixture_source(self.game / 'eboot.bin'), \
                patch.object(order1886.prepare, 'prepare', side_effect=prepare) as preparer, \
                patch.object(order1886.link_modules, 'link', side_effect=link):
            results = [order1886.prepare_game(self.game, out, frame_rate=30),
                       order1886.prepare_game(self.game, out, frame_rate=60),
                       order1886.prepare_game(self.game, out, frame_rate=60),
                       order1886.prepare_game(self.game, out, frame_rate=30)]
        self.assertEqual(preparer.call_count, 3)
        self.assertEqual([r['frame_rate_profile']['applied'] for r in results], [False, True, True, False])
        self.assertNotEqual(results[0]['inputs'], results[1]['inputs'])
        self.assertEqual(results[0]['inputs'], results[-1]['inputs'])
        self.assertIn('tool/order1886_frame_rate.py', results[0]['inputs'])
        self.assertEqual(results[1]['inputs']['host_fps_limit'], 60)
        self.assertEqual(results[1]['inputs']['runtime_abi'], order1886.RUNTIME_ABI)
        self.assertEqual((self.game / 'eboot.bin').read_bytes(), original)
        self.assertEqual((out / 'boot.bin').read_bytes()[56 + 24 + 128 + 32 + SITE_RVA + 6], 2)

    def test_arguments_preserve_spaces_and_exclude_patches(self):
        runtime = self.base / 'runtime binaries' / 'probe.exe'
        image = self.user / 'prepared' / 'boot-linked.bin'
        command = order1886.build_command(runtime, image, self.game, self.user, True)
        self.assertEqual(command[0:2], [str(runtime.resolve()), str(image.resolve())])
        self.assertEqual(command[command.index('--app0') + 1], str(self.game.resolve()))
        self.assertEqual(command[command.index('--user') + 1], str(self.user.resolve()))
        self.assertIn('--check-imports', command)
        self.assertNotIn('--patches', command)
        self.assertNotIn('--content-profile', command)

    def test_config_uses_native_resolution_and_30fps_baseline(self):
        order1886.write_runtime_config(self.user, {'display_mode': 'borderless', 'vsync': False})
        config = (self.user / 'runtime.ini').read_text()
        for expected in ('display_mode=borderless', 'vsync=0', 'fps_limit=30',
                         'render_resolution=native', 'frames_queued=1'):
            self.assertIn(expected + '\n', config)
        for retired in ('upscaler', 'object_motion', 'jitter', 'reactive', 'enemy_health_bar',
                        'stale_readback', 'live_resolution', 'overlay_upscaler'):
            self.assertNotIn(retired + '=', config)
        with self.assertRaisesRegex(ValueError, 'display mode'):
            order1886.write_runtime_config(self.user, {'display_mode': 'invalid'})

    def test_presentation_filter_config_defaults_linear_override_and_rejection(self):
        for settings, expected in (({}, 'fsr1'), ({'presentation_filter': 'linear'}, 'linear')):
            with self.subTest(settings=settings):
                order1886.write_runtime_config(self.user, settings)
                config = (self.user / 'runtime.ini').read_text()
                self.assertIn(f'presentation_filter={expected}\n', config)
                self.assertIn('render_resolution=native\n', config)
                self.assertIn('fps_limit=30\n', config)
        # FSR 3.1 replaces the temporal resolve and FSR 1 still presents (#10).
        order1886.write_runtime_config(self.user, {'presentation_filter': 'fsr3'})
        config = (self.user / 'runtime.ini').read_text()
        self.assertIn('presentation_filter=fsr1\n', config)
        self.assertIn('upscaler=fsr3\n', config)
        order1886.write_runtime_config(self.user, {'presentation_filter': 'dlss'})
        config = (self.user / 'runtime.ini').read_text()
        self.assertIn('presentation_filter=fsr1\n', config)
        self.assertIn('upscaler=dlss\n', config)
        with self.assertRaisesRegex(ValueError, 'presentation filter'):
            order1886.write_runtime_config(self.user, {'presentation_filter': 'taa'})

    def test_in_game_menu_save_keeps_fsr3(self):
        # The runtime writes FSR 3.1 back as two keys; the launcher must read its own choice.
        (self.user / 'settings.json').write_text('{}')
        ini = self.user / 'runtime.ini'
        ini.write_text('presentation_filter=fsr1\nupscaler=fsr3\n')
        later = (self.user / 'settings.json').stat().st_mtime + 5
        os.utime(ini, (later, later))
        self.assertEqual(order1886.menu_settings_import(self.user, {'presentation_filter': 'fsr1'}),
                         {'presentation_filter': 'fsr3'})
        self.assertEqual(order1886.menu_settings_import(self.user, {'presentation_filter': 'fsr3'}), {})

    def test_presentation_filter_cli_reaches_config_and_diagnostics(self):
        runtime = self.base / 'runtime.exe'
        runtime.write_bytes(b'identified fixture')

        def finish(command, env, log, *args):
            Path(log).write_text('CPU-only fixture\n')
            self.assertNotIn('ORDER1886_PRESENTATION_FILTER', env)
            self.assertEqual(env['ORDER1886_FPS_LIMIT'], '30')
            return {'exit_code': 0, 'runtime_exit_code': 0, 'timed_out': False,
                    'stop_requested': False, 'forced_stop': False, 'elapsed_seconds': 0}

        for choice, expected in ((None, 'fsr1'), ('linear', 'linear')):
            with self.subTest(choice=choice), \
                    patch.object(order1886, 'find_runtime', return_value=runtime), \
                    patch.object(order1886, 'prepare_game', return_value={'image_sha256': 'fixture'}), \
                    patch.object(order1886.save_backup, 'backup'), \
                    patch.object(order1886, 'run_process', side_effect=finish):
                args = ['--game-dir', str(self.game), '--state-dir', str(self.user)]
                if choice is not None:
                    args += ['--presentation-filter', choice]
                self.assertEqual(order1886.main(args), 0)
                self.assertIn(f'presentation_filter={expected}\n', (self.user / 'runtime.ini').read_text())
                report = json.loads((self.user / 'logs/last-run.json').read_text())
                self.assertEqual(report['settings']['presentation_filter'], expected)
                self.assertEqual(report['settings']['fps_limit'], 30)

    def test_missing_explicit_runtime_is_reported(self):
        with self.assertRaisesRegex(ValueError, 'Runtime executable not found'):
            order1886.find_runtime(self.base / 'missing.exe')

    def test_lock_blocks_concurrent_session_and_releases_after_failure(self):
        with self.assertRaisesRegex(ValueError, 'fixture failure'):
            with order1886.session_lock(self.user):
                with self.assertRaisesRegex(RuntimeError, 'already running'):
                    with order1886.session_lock(self.user):
                        self.fail('second session acquired the same lock')
                raise ValueError('fixture failure')
        with order1886.session_lock(self.user):
            pass

    def test_child_exit_and_output_are_preserved(self):
        env = dict(os.environ, ORDER1886_USER_DIR=str(self.user))
        log = self.user / 'child.log'
        result = order1886.run_process([sys.executable, '-c', 'print("fixture output"); raise SystemExit(7)'], env, log, 10)
        self.assertEqual(result['exit_code'], 7)
        self.assertFalse(result['timed_out'])
        self.assertIn('fixture output', log.read_text())

    def test_watchdog_kills_and_reaps_child(self):
        env = dict(os.environ, ORDER1886_USER_DIR=str(self.user))
        # Windows venv Python is a redirector; model the native runtime's direct child.
        host_python = getattr(sys, '_base_executable', sys.executable)
        log = self.user / 'timeout.log'
        ready = self.user / 'watchdog-child-ready'
        processes = []
        popen = subprocess.Popen
        def capture(*args, **kwargs):
            process = popen(*args, **kwargs)
            processes.append(process)
            # Exercise output draining after startup, even on a heavily loaded host.
            deadline = time.monotonic() + 5
            while not ready.exists():
                if process.poll() is not None:
                    self.fail('Watchdog fixture exited before signaling readiness')
                if time.monotonic() >= deadline:
                    process.kill()
                    process.wait(timeout=5)
                    self.fail('Watchdog fixture did not signal readiness')
                time.sleep(0.01)
            return process
        with patch.object(order1886.subprocess, 'Popen', side_effect=capture):
            result = order1886.run_process(
                [host_python, '-c', 'import os,time; from pathlib import Path; '
                 'print("fixture-pid=" + str(os.getpid()), flush=True); '
                 f'Path({str(ready)!r}).touch(); time.sleep(30)'],
                env, log, timeout=0.15)
        released_log = log.rename(self.user / 'released-timeout.log')
        self.assertTrue(result['timed_out'])
        self.assertEqual(result['exit_code'], 124)
        self.assertIsNotNone(processes[0].poll())
        self.assertLess(result['elapsed_seconds'], 10)
        self.assertIn(f'fixture-pid={processes[0].pid}\n', released_log.read_text())
        released_log.unlink()

    def test_default_runtime_stays_inside_selected_installation(self):
        runtime_name = 'order1886-runtime.exe' if os.name == 'nt' else 'order1886-runtime'
        install = self.base / 'portable package'
        source = self.base / 'source'
        reference = self.base / 'foreign runtime' / 'unrelated-build' / 'bin' / runtime_name
        reference.parent.mkdir(parents=True)
        reference.write_bytes(b'reference')
        with patch.object(order1886, 'INSTALL_ROOT', install), patch.object(order1886, 'ROOT', source):
            self.assertIsNone(order1886.find_runtime())
            packaged = install / 'bin' / runtime_name
            packaged.parent.mkdir(parents=True)
            packaged.write_bytes(b'packaged')
            order1886.write_json(packaged.with_name('runtime-build.json'), {
                'runtime_sha256': order1886.sha256(packaged), 'game_profile': 'order1886',
                'runtime_abi': order1886.RUNTIME_ABI})
            self.assertEqual(order1886.find_runtime(), packaged.resolve())

    def test_explicit_runtime_rejects_stale_or_unidentified_build(self):
        runtime = self.base / 'old-runtime.exe'
        runtime.write_bytes(b'old')
        with self.assertRaisesRegex(ValueError, 'not a verified Order runtime'):
            order1886.find_runtime(runtime)
        order1886.write_json(runtime.with_name('runtime-build.json'), {
            'runtime_sha256': order1886.sha256(runtime), 'game_profile': 'order1886'})
        with self.assertRaisesRegex(ValueError, 'not a verified Order runtime'):
            order1886.find_runtime(runtime)

    def test_stop_request_reaps_child_and_records_forced_cleanup(self):
        host_python = getattr(sys, '_base_executable', sys.executable)
        log = self.user / 'stop.log'
        stop = self.user / 'stop-request'
        timer = threading.Timer(0.15, lambda: stop.write_text('stop'))
        timer.start()
        self.addCleanup(timer.join)
        with patch.object(order1886, 'request_runtime_close', return_value=False):
            result = order1886.run_process(
                [host_python, '-c', 'import time; time.sleep(30)'],
                dict(os.environ, ORDER1886_USER_DIR=str(self.user)), log,
                timeout=10, stop_file=stop, stop_grace_seconds=0.05)
        log.rename(self.user / 'released-stop.log').unlink()
        self.assertTrue(result['stop_requested'])
        self.assertTrue(result['forced_stop'])
        self.assertFalse(result['timed_out'])
        self.assertEqual(result['exit_code'], 130)

    def test_runtime_build_metadata_must_match_executable(self):
        runtime = self.base / 'order1886-runtime.exe'
        runtime.write_bytes(b'new build')
        build = runtime.with_name('runtime-build.json')
        order1886.write_json(build, {'runtime_sha256': 'stale', 'source_revision': 'old'})
        self.assertIsNone(order1886.runtime_identity(runtime)['build'])
        order1886.write_json(build, {'runtime_sha256': order1886.sha256(runtime), 'source_revision': 'new'})
        self.assertEqual(order1886.runtime_identity(runtime)['build']['source_revision'], 'new')

    def test_cli_rejects_state_under_game_before_creating_it(self):
        state = self.game / 'forbidden-state'
        self.assertEqual(order1886.main(['--game-dir', str(self.game), '--state-dir', str(state), '--prepare-only']), 2)
        self.assertFalse(state.exists())


    def test_invalid_console_at_final_status_preserves_native_exit_and_diagnostics(self):
        runtime = self.base / 'runtime.exe'
        runtime.write_bytes(b'identified fixture')
        for native_exit in (0, 23):
            with self.subTest(native_exit=native_exit):
                status = 'failed' if native_exit else 'process_exited'
                reason = 'STOP: intentional native failure' if native_exit else None
                command = [sys.executable, '-c', f'print({(reason or "native success")!r}); raise SystemExit({native_exit})']
                with patch.object(order1886, 'find_runtime', return_value=runtime), \
                        patch.object(order1886, 'prepare_game', return_value={'image_sha256': 'fixture'}), \
                        patch.object(order1886, 'build_command', return_value=command), \
                        patch.object(order1886.save_backup, 'backup'), \
                        patch.object(sys, 'stdout', InvalidConsole(f'Runtime {status}; exit')), \
                        patch.object(sys, 'stderr', InvalidConsole()):
                    code = order1886.main(['--game-dir', str(self.game), '--state-dir', str(self.user)])
                self.assertEqual(code, native_exit)
                report = json.loads((self.user / 'logs/last-run.json').read_text())
                self.assertEqual(report['status'], status)
                self.assertEqual(report['exit_code'], native_exit)
                self.assertEqual(report['stop_reason'], reason)
                diagnostic = (self.user / 'logs/backend.log').read_text()
                self.assertIn(f'Runtime {status}; exit {native_exit}.', diagnostic)
                self.assertIn(report['log'], diagnostic)

    def test_invalid_console_before_runtime_wait_cannot_orphan_child(self):
        children = []
        popen = subprocess.Popen

        def capture(*args, **kwargs):
            child = popen(*args, **kwargs)
            children.append(child)
            return child

        try:
            with patch.object(order1886.subprocess, 'Popen', side_effect=capture), \
                    patch.object(sys, 'stdout', InvalidConsole()):
                result = order1886.run_process(
                    [sys.executable, '-c', "print('native failure'); raise SystemExit(23)"],
                    dict(os.environ, ORDER1886_USER_DIR=str(self.user)), self.user / 'console.log', timeout=10)
            self.assertEqual(result['exit_code'], 23)
            self.assertIsNotNone(children[0].returncode)
            self.assertIn('Runtime started (PID', (self.user / 'console.log').read_text())
            self.assertIn('native failure', (self.user / 'console.log').read_text())
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill()
                child.wait()

    def test_invalid_console_error_handler_keeps_validation_error_in_log(self):
        with patch.object(sys, 'stdout', InvalidConsole()), patch.object(sys, 'stderr', InvalidConsole()):
            code = order1886.main(['--game-dir', str(self.base / 'missing-game'),
                                   '--state-dir', str(self.user)])
        self.assertEqual(code, 2)
        self.assertIn('Missing or empty game file:', (self.user / 'logs/backend.log').read_text())

    def test_shader_pack_fills_only_what_a_state_lacks(self):
        with tempfile.TemporaryDirectory() as directory:
            pack, user = Path(directory) / 'pack', Path(directory) / 'user'
            (pack / 'set').mkdir(parents=True)
            (pack / 'set' / 'new.recipe').write_bytes(b'new')
            (pack / 'set' / 'own.recipe').write_bytes(b'pack')
            (user / 'level-recipes' / 'set').mkdir(parents=True)
            (user / 'level-recipes' / 'set' / 'own.recipe').write_bytes(b'own')
            order1886.seed_shader_pack(user, pack)
            self.assertEqual((user / 'level-recipes/set/new.recipe').read_bytes(), b'new')
            self.assertEqual((user / 'level-recipes/set/own.recipe').read_bytes(), b'own')
            (user / 'level-recipes/set/new.recipe').unlink()
            (user / 'shaders-wiped').write_bytes(b'')
            order1886.seed_shader_pack(user, pack)
            self.assertFalse((user / 'level-recipes/set/new.recipe').exists())
            order1886.seed_shader_pack(user, pack, ask=True)
            self.assertTrue((user / 'level-recipes/set/new.recipe').exists())


    def test_preparation_runs_once_and_blocks_the_game_until_finished(self):
        with tempfile.TemporaryDirectory() as directory:
            log, marker = Path(directory) / 'log', Path(directory) / 'marker'
            runs = []

            def runtime(text):
                def run(command, env, path, *rest):
                    runs.append(env['ORDER1886_PREPARE_SHADERS'])
                    Path(path).write_text(text, encoding='utf-8')
                    return {'exit_code': 0}
                return run

            def prepare(text, mode='auto'):
                with patch.object(order1886, 'run_process', runtime(text)), \
                        patch.object(order1886, 'display_driver', lambda: '1'), \
                        patch.object(order1886, 'display_gpu', lambda env=None: 'card'):
                    return order1886.prepare_shaders(mode, [], {}, log, marker, 'build')

            self.assertEqual(prepare('closed early'), 1)
            self.assertFalse(marker.exists())
            self.assertIsNone(prepare('Shader preparation: finished, 83 levels'))
            self.assertIsNone(prepare('', 'auto'))
            self.assertIsNone(prepare('', '0'))
            self.assertEqual(len(runs), 2)

    def test_finished_shader_build_is_not_repeated(self):
        import order1886_build_shaders as builder
        with tempfile.TemporaryDirectory() as directory:
            work, store = Path(directory) / 'rebuild', Path(directory) / 'store'
            identity = {'table': 't', 'runtime': 'r', 'variant': ['1', '1']}
            work.mkdir()
            (store / 'blobs').mkdir(parents=True)
            self.assertFalse(builder.built(work, identity))
            (work / 'done.json').write_text(json.dumps({**identity, 'store': str(store)}), encoding='utf-8')
            self.assertFalse(builder.built(work, identity))  # no level list
            (store / 'level.recipe').write_bytes(b'x')
            self.assertTrue(builder.built(work, identity))
            self.assertFalse(builder.built(work, {**identity, 'runtime': 'newer'}))

    def test_closing_the_build_window_stops_the_build(self):
        import order1886_build_shaders as builder
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            with self.assertRaises(RuntimeError):
                builder.run_renderer(lambda extra, budget: 0, work, 1, None, time.monotonic() + 600)

            def finish(extra, budget):
                (work / 'state.txt').write_text('E done\n', encoding='utf-8')
                return 0

            self.assertTrue(builder.run_renderer(finish, work, 1, None, time.monotonic() + 600))


if __name__ == '__main__':
    unittest.main()
