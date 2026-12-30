"""Launcher/profile controls only. All native execution and game preparation mocked."""
import contextlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import order1886


class PlayerEnhancementTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        parent=Path(__file__).resolve().parents[1]/'out/player-enhancements-tests'
        parent.mkdir(exist_ok=True)
        cls.root=Path(tempfile.mkdtemp(prefix='player-enhancements-',dir=parent))

    def setUp(self):
        self.base=self.root/self._testMethodName
        self.base.mkdir()
        self.state=self.base/'player state'
        self.state.mkdir()

    def test_bare_backend_keeps_features_off_and_removes_inherited_flags(self):
        inherited={'ORDER1886_LEVEL_RECIPES':'1','ORDER1886_REFLECTION_COVERAGE':'1',
                   'ORDER1886_RECIPE_BACKGROUND_WARMUP':'1','ORDER1886_HDR_ROUND_TRIP_FIX':'1'}
        for settings in ({}, {'level_recipes':0,'reflection_coverage':0}):
            env=order1886.runtime_environment(self.base/'runtime.exe',self.state,settings,inherited)
            self.assertNotIn('ORDER1886_LEVEL_RECIPES',env)
            self.assertNotIn('ORDER1886_RECIPE_BACKGROUND_WARMUP',env)
            self.assertNotIn('ORDER1886_HDR_ROUND_TRIP_FIX',env)
            self.assertNotIn('ORDER1886_REFLECTION_COVERAGE',env)
        self.assertEqual(inherited['ORDER1886_LEVEL_RECIPES'],'1')
        args=order1886.argument_parser().parse_args([])
        self.assertEqual((args.level_recipes,args.reflection_coverage),(0,0))

    def test_independent_controls_and_stable_state_across_runtime_builds(self):
        for a,b in ((0,0),(1,0),(0,1),(1,1)):
            for build in ('build-A','build-B'):
                env=order1886.runtime_environment(self.base/build/'runtime.exe',self.state,
                    {'level_recipes':a,'reflection_coverage':b,'reflections':1})
                self.assertEqual(env.get('ORDER1886_LEVEL_RECIPES'),'1' if a else None)
                self.assertEqual(env.get('ORDER1886_RECIPE_BACKGROUND_WARMUP'),'1' if a else None)
                self.assertEqual(env.get('ORDER1886_HDR_ROUND_TRIP_FIX'),'1' if a else None)
                self.assertEqual(env.get('ORDER1886_REFLECTION_COVERAGE'),'1' if b else None)
                self.assertEqual(env['ORDER1886_USER_DIR'],str(self.state.resolve()))
                self.assertEqual(env['ORDER1886_GPU_USER_DIR'],str(self.state.resolve()/'gpu'/order1886.SHADER_CACHE_ABI))

    def test_mailbox_pacing_is_opt_in_and_preserves_vsync(self):
        inherited = {'ORDER1886_PRESENT_MODE': 'immediate', 'ORDER1886_MAILBOX_PACING': '1'}
        runtime = self.base/'runtime.exe'
        parser = order1886.argument_parser()
        self.assertEqual(parser.parse_args([]).mailbox_pacing, 0)
        for wanted in (0, 1):
            for vsync in (0, 1):
                args = parser.parse_args(['--mailbox-pacing', str(wanted), '--vsync', str(vsync)])
                settings = {'mailbox_pacing': args.mailbox_pacing, 'vsync': args.vsync}
                env = order1886.runtime_environment(runtime, self.state, settings, inherited)
                self.assertEqual(env.get('ORDER1886_PRESENT_MODE'), 'mailbox' if wanted else None)
                self.assertNotIn('ORDER1886_MAILBOX_PACING', env)
                self.assertEqual(args.vsync, vsync)
        for invalid in (-1, 2, '1', 1.0, None):
            with self.assertRaises(ValueError):
                order1886.validate_player_enhancements({'mailbox_pacing': invalid})

    def test_candidate_staging_uses_requested_width_and_explicit_options(self):
        inherited = {'ORDER1886_MENU_READ_AHEAD': '1', 'ORDER1886_KEEP_MENU_CACHES': '1',
                     'ORDER1886_DEVICE_STAGING_PREWARM': '3840'}
        for width in (1920, 2560, 3840):
            for opt in ('0', '1'):
                args = order1886.argument_parser().parse_args([
                    '--render-width', str(width), '--menu-read-ahead', opt,
                    '--keep-menu-caches', opt, '--successor-drain', opt, '--device-staging-prewarm', opt])
                args.keyboard_bindings = json.loads(args.keyboard_bindings)
                args.controller_bindings = json.loads(args.controller_bindings)
                env = order1886.runtime_environment(self.base/'runtime.exe', self.state,
                                                    vars(args), inherited)
                expected = '1' if opt == '1' else None
                self.assertEqual(env.get('ORDER1886_MENU_READ_AHEAD'), expected)
                self.assertEqual(env.get('ORDER1886_KEEP_MENU_CACHES'), expected)
                self.assertEqual(env.get('ORDER1886_SUCCESSOR_DRAIN'), expected)
                preset = str(width) if expected and width != 1920 else None
                self.assertEqual(env.get('ORDER1886_DEVICE_STAGING_PREWARM'), preset)

    def test_menu_preload_never_changes_game_entry(self):
        def environment(settings):
            inherited={'ORDER1886_LEVEL_RECIPE_LEVEL':'foreign','ORDER1886_PAD_SNAPSHOT':'1'}
            return order1886.runtime_environment(self.base/'runtime.exe',self.state,settings,inherited)

        base={'level_recipes':1}
        current=environment(base)
        self.assertNotIn('ORDER1886_LEVEL_RECIPE_LEVEL',current)
        self.assertNotIn('ORDER1886_PAD_SNAPSHOT',current)
        with self.assertRaisesRegex(ValueError,'requires --level-recipes'):
            environment({'menu_preload':1})
        menu=environment({**base,'menu_preload':1,'pad_snapshot':1})
        self.assertEqual(menu['ORDER1886_LEVEL_RECIPE_LEVEL'],'mnu_010_begin')
        self.assertEqual(menu['ORDER1886_PAD_SNAPSHOT'],'1')
        self.assertNotIn('ORDER1886_DEV_SCENE_ACCESS',menu)
        explicit=environment({**base,'menu_preload':1,'level':'may_020_plaza'})
        self.assertEqual(explicit['ORDER1886_LEVEL_RECIPE_LEVEL'],'may_020_plaza')
        self.assertEqual(explicit['ORDER1886_DEV_SCENE_ACCESS'],'1')
        self.assertNotIn('ORDER1886_PAD_SNAPSHOT',explicit)
        self.assertEqual(menu['ORDER1886_CONTINUE_HINT'],'1')
        self.assertNotIn('ORDER1886_CONTINUE_HINT',explicit)
        self.assertNotIn('ORDER1886_CONTINUE_HINT',current)

    def test_profile_defaults_can_be_overridden_at_end_of_command(self):
        args=order1886.argument_parser().parse_args(['--reflections','1','--level-recipes','1',
            '--reflection-coverage','1','--level-recipes','0','--reflection-coverage','0'])
        self.assertEqual((args.level_recipes,args.reflection_coverage),(0,0))

    def test_invalid_settings_and_dependency_rejected_before_preparation(self):
        for key in ('level_recipes','reflection_coverage','pad_snapshot','menu_preload'):
            for value in (None,2,-1,'1',1.0):
                with self.subTest(key=key,value=value),self.assertRaisesRegex(ValueError,'must be 0 or 1'):
                    order1886.runtime_environment(self.base/'runtime.exe',self.state,
                        {key:value,'reflections':1})
        for flags in (['--level-recipes','2'],['--reflection-coverage','-1'],
                      ['--reflection-coverage','1']):
            with self.subTest(flags=flags),contextlib.redirect_stderr(io.StringIO()), \
                    patch.object(order1886,'prepare_game') as prepare, \
                    patch.object(order1886,'run_process') as run:
                with self.assertRaises(SystemExit) as error:
                    order1886.main(flags)
                self.assertEqual(error.exception.code,2)
                prepare.assert_not_called();run.assert_not_called()

    def test_flags_reach_environment_and_session_report_without_running_native_code(self):
        game=self.base/'fixture game'
        game.mkdir()
        for name in order1886.REQUIRED_FILES:
            path=game/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(b'fixture')
        (game/'_data').mkdir()
        (game/'archivemap.bin').write_bytes(b'fixture')
        runtime=self.base/'runtime.exe';runtime.write_bytes(b'fixture never execute')
        metadata={'TITLE_ID':'CUSA00076','TITLE':'The Order: 1886','APP_VER':'01.00'}
        def finish(command,env,log,*args):
            self.assertEqual(env['ORDER1886_LEVEL_RECIPES'],'1')
            self.assertEqual(env['ORDER1886_PAD_SNAPSHOT'],'1')
            self.assertEqual(env['ORDER1886_PRESENT_MODE'],'mailbox')
            self.assertEqual(env['ORDER1886_LEVEL_RECIPE_LEVEL'],'mnu_010_begin')
            self.assertNotIn('ORDER1886_DEV_SCENE_ACCESS',env)
            self.assertEqual(env['ORDER1886_RECIPE_BACKGROUND_WARMUP'],'1')
            self.assertEqual(env['ORDER1886_REFLECTION_COVERAGE'],'1')
            Path(log).write_text('CPU-only mocked native run\n')
            return {'exit_code':0,'runtime_exit_code':0,'timed_out':False,
                    'stop_requested':False,'forced_stop':False,'elapsed_seconds':0}
        with contextlib.redirect_stdout(io.StringIO()), \
                patch.object(order1886.prepare,'load_sfo',return_value=metadata), \
                patch.object(order1886,'find_runtime',return_value=runtime), \
                patch.object(order1886,'prepare_game',return_value={'image_sha256':'fixture'}), \
                patch.object(order1886.save_backup,'backup'), \
                patch.object(order1886,'run_process',side_effect=finish):
            self.assertEqual(order1886.main(['--game-dir',str(game),'--state-dir',str(self.state),
                '--reflections','1','--level-recipes','1','--reflection-coverage','1',
                '--menu-preload','1','--pad-snapshot','1','--mailbox-pacing','1']),0)
        report=json.loads((self.state/'logs/last-run.json').read_text())
        self.assertEqual(report['settings']['level_recipes'],1)
        self.assertEqual(report['settings']['pad_snapshot'],1)
        self.assertEqual(report['settings']['mailbox_pacing'],1)
        self.assertEqual(report['settings']['menu_preload'],1)
        self.assertEqual(report['settings']['reflection_coverage'],1)
        self.assertEqual(report['runtime_environment']['ORDER1886_USER_DIR'],str(self.state.resolve()))


if __name__=='__main__': unittest.main()
