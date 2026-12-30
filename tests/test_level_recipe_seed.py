"""Wrapper provenance/path checks and real OS-lock interoperability; no game/GPU."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import order1886
ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('seed_wrapper',ROOT/'tools/seed_level_recipes.py')
seed=importlib.util.module_from_spec(spec);spec.loader.exec_module(seed)


class SeedWrapperTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory=Path(tempfile.mkdtemp(prefix='seed-wrapper-',dir=ROOT/'out'))

    def setUp(self):
        self.root=self.directory/self._testMethodName
        self.engineering=self.root/'engineering'
        self.source=self.engineering/'runs/tour-state'
        self.player=self.engineering/'runs/player-state'
        self.source.mkdir(parents=True);self.player.mkdir(parents=True)
        self.repo=self.root/'repo';(self.repo/'out/gpu').mkdir(parents=True)
        self.binary=self.repo/'out/gpu'/('order-level-recipes-seed.exe' if os.name=='nt' else 'order-level-recipes-seed')
        self.binary.write_bytes(b'fixture; never execute')
        self.identity={'source_commit':'a'*40,'sha256':hashlib.sha256(self.binary.read_bytes()).hexdigest(),'cpu_checks_passed':True}
        self.binary.with_suffix('.build.json').write_text(json.dumps(self.identity))
        self.root_patch=patch.object(seed,'ENGINEERING',self.engineering);self.root_patch.start();self.addCleanup(self.root_patch.stop)
        self.repo_patch=patch.object(seed,'REPO',self.repo);self.repo_patch.start();self.addCleanup(self.repo_patch.stop)

    def flags(self):
        return ['--source-state',str(self.source),'--player-state',str(self.player),
                '--feature','CUSA00076-reflections-2-coverage2-variant1','--compatibility','sb18-sm12-pk10']

    def test_wrapper_defaults_to_dry_run_and_explicit_apply(self):
        for apply in (False,True):
            with self.subTest(apply=apply),patch.object(seed.subprocess,'check_output',side_effect=['a'*40,'']), \
                    patch.object(seed,'run_owned',return_value=0) as run:
                self.assertEqual(seed.main(self.flags()+(['--apply'] if apply else [])),0)
                command,env,seconds=run.call_args.args
                self.assertEqual('--apply' in command,apply)
                self.assertEqual(seconds,600)
                self.assertEqual(command[0],str(self.binary))
                self.assertFalse(any(k.upper().startswith('ORDER1886_') for k in env))

    def test_visit_merge_uses_explicit_states_and_level(self):
        other=self.engineering/'runs/second'
        other.mkdir()
        level=['--merge-level','eih_050_front']
        extra=['--visit-state',str(other)]
        with patch.object(seed.subprocess,'check_output',side_effect=['a'*40,'']), \
                patch.object(seed,'run_owned',return_value=0) as run:
            with self.assertRaises(ValueError):seed.main(self.flags()+extra)
            with self.assertRaises(ValueError):seed.main(self.flags()+level+extra+extra)
            with self.assertRaises(ValueError):seed.main(self.flags()+level+['--visit-state',str(self.player)])
            with self.assertRaises(ValueError):seed.main(['--source-state',str(self.source),*self.flags()[4:],*level])
            run.assert_not_called()
            self.assertEqual(seed.main(self.flags()+level+extra),0)
            self.assertEqual(run.call_args.args[0][-4:],level+extra)

    def test_stale_or_modified_binary_never_runs(self):
        self.binary.write_bytes(b'changed fixture')
        with patch.object(seed.subprocess,'check_output',side_effect=['a'*40,'']),patch.object(seed,'run_owned') as run:
            with self.assertRaisesRegex(ValueError,'Exact CPU-tested'):seed.main(self.flags())
            run.assert_not_called()

    @unittest.skipUnless((seed.ENGINEERING/'benchmark-launch.py').is_file(), 'needs ORDER1886_ENGINEERING')
    def test_nested_native_diagnostics_reach_the_caller(self):
        binary=ROOT/'out/gpu'/('order-level-recipes-seed.exe' if os.name=='nt' else 'order-level-recipes-seed')
        env=os.environ.copy()
        env['PATH']=env.get('PATH','')
        # No state arguments or writes. Exercise the native parser through the same
        # subprocess chain as a launcher redirecting the wrapper's report.
        code=("import os,sys; from tools.seed_level_recipes import run_owned; "
              "sys.exit(run_owned([sys.argv[1], '--invalid'], dict(os.environ), 5))")
        result=subprocess.run([sys.executable,'-B','-c',code,str(binary)],cwd=ROOT,env=env,
                              capture_output=True,text=True,timeout=10)
        self.assertEqual(result.returncode,1)
        self.assertIn('Recipe seed refused: unknown argument',result.stderr)

    def test_states_must_be_private_separate_plain_paths(self):
        outside=self.root/'outside';outside.mkdir()
        with self.assertRaises(ValueError):seed.plain_state(outside)
        with self.assertRaises(ValueError):seed.plain_state(self.source/'..')
        with patch.object(Path,'is_symlink',return_value=True):
            with self.assertRaisesRegex(ValueError,'Redirected'):seed.plain_state(self.source)
        flags=['--source-state',str(self.player),'--player-state',str(self.player),
               '--feature','native','--compatibility','sb18-sm12-pk10']
        with self.assertRaisesRegex(ValueError,'separate'):seed.main(flags)

    def test_native_tool_obeys_python_player_and_tour_session_locks(self):
        # This is our compiled CPU data tool, not a title or graphics control.
        binary=ROOT/'out/gpu'/('order-level-recipes-seed.exe' if os.name=='nt' else 'order-level-recipes-seed')
        self.assertTrue(binary.is_file(),'build the seed tool before this test')
        env=os.environ.copy()
        env['PATH']=env.get('PATH','')
        command=[str(binary),*self.flags(),'--abi','native-ps4-v1','--apply']
        other=self.engineering/'runs/third-locked-state'
        other.mkdir()
        for state in (self.source,self.player,other):
            with self.subTest(state=state),order1886.session_lock(state):
                extra=['--merge-level','eih_050_front','--visit-state',str(other)] if state==other else []
                result=subprocess.run(command+extra,env=env,capture_output=True,text=True,timeout=10)
                self.assertNotEqual(result.returncode,0)
                self.assertIn('running/being prepared',result.stderr)
                self.assertFalse((self.player/'level-recipes').exists())


if __name__=='__main__':unittest.main()
