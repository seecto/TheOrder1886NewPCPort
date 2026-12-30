"""openNR and DLSS INT8 options: absent, the launcher sends what it sent before; present, only what
they name. The routes by graphics card are the bridge's (gpu/dlss_bridge/tests/multihardware.cpp).
Fake files only; no NVIDIA or community file is read, loaded or run."""
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

import order1886

ROOT = Path(__file__).resolve().parents[1]
BRIDGE = ROOT / 'gpu' / 'dlss_bridge'
sys.path.insert(0, str(ROOT / 'tools'))
import order1886_verify_runtimes as verifier  # noqa: E402

NEW = ('ORDER1886_NR_COMPAT_DIR', 'ORDER1886_NR_COMPAT_FORCE', *order1886.MFG_VARIABLES,
       'ORDER1886_VRAM_RESERVE_MB', *order1886.INT8_VARIABLES)


class Options(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name)
        self.runtime, self.user = self.base / 'runtime.exe', self.base / 'state'
        for name, value in (('display_driver', '610.88'), ('display_gpu', 'NVIDIA GeForce RTX 3070')):
            patch = mock.patch.object(order1886, name, lambda *_, value=value: value)
            patch.start()
            self.addCleanup(patch.stop)

    def environment(self, settings, inherited=None):
        return order1886.runtime_environment(self.runtime, self.user, settings, dict(inherited or {}))

    def test_without_the_new_variables_nothing_changes(self):
        for settings in ({}, {'temporal': 'dlss'}, {'temporal': 'dlss', 'live_controls': 0},
                         {'temporal': 'fsr3'}):
            plain = self.environment(settings)
            for name in NEW:
                self.assertNotIn(name, plain)
            # A force flag or an INT8 folder alone selects nothing.
            self.assertEqual(plain, self.environment(settings, {
                'ORDER1886_NR_COMPAT_FORCE': '1', 'ORDER1886_DLSS_INT8_FORCE': '1',
                'ORDER1886_DLSS_INT8_DIR': 'C:\\int8'}))
            self.assertEqual(order1886.prepare_int8(plain, self.user, self.fail), plain)
        self.assertEqual(order1886.neural_environment(
            {'temporal': 'dlss', 'neural_rendering': 1}, {'ORDER1886_NR_DIR': 'C:\\nr'})['ORDER1886_NR_DIR'],
            'C:\\nr')

    def test_the_video_memory_reserve_reaches_the_runtime_only_when_asked_for(self):
        env = self.environment({}, {'ORDER1886_VRAM_RESERVE_MB': '256'})
        self.assertEqual(env['ORDER1886_VRAM_RESERVE_MB'], '256')

    def test_amd_switchable_layer_is_disabled_on_laptops_only(self):
        name = 'DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1'
        process = order1886.runtime_process_environment
        with mock.patch.object(order1886, 'laptop', lambda: False):
            self.assertNotIn(name, process(self.runtime, {}))
        with mock.patch.object(order1886, 'laptop', lambda: True):
            self.assertEqual(process(self.runtime, {})[name], '1')
            self.assertEqual(process(self.runtime, {name: '0'})[name], '0')

    def test_the_ssbo_barrier_switch_reaches_the_runtime(self):
        process = order1886.runtime_process_environment
        self.assertEqual(process(self.runtime, {'ORDER1886_SSBO_BARRIER': '1'})['ORDER1886_SSBO_BARRIER'], '1')
        self.assertNotIn('ORDER1886_SSBO_BARRIER', process(self.runtime, {}))

    def test_opennr_folder(self):
        neural = order1886.neural_environment
        on = {'temporal': 'dlss', 'neural_rendering': 1}
        only = neural(on, {'ORDER1886_NR_COMPAT_DIR': 'C:\\open'})
        self.assertEqual(only['ORDER1886_NR_COMPAT_DIR'], 'C:\\open')
        self.assertEqual(only['ORDER1886_NR'], '1')
        self.assertNotIn('ORDER1886_NR_DIR', only)
        self.assertNotIn('ORDER1886_NR_COMPAT_FORCE', only)
        both = neural(on, {'ORDER1886_NR_COMPAT_DIR': 'C:\\open', 'ORDER1886_NR_DIR': 'C:\\nr',
                           'ORDER1886_NR_COMPAT_FORCE': '1'})
        self.assertEqual((both['ORDER1886_NR_DIR'], both['ORDER1886_NR_COMPAT_DIR'],
                          both['ORDER1886_NR_COMPAT_FORCE']), ('C:\\nr', 'C:\\open', '1'))
        self.assertEqual(neural({'temporal': 'dlss'}, {'ORDER1886_NR_COMPAT_DIR': 'C:\\open'}), {})
        with self.assertRaisesRegex(ValueError, 'ORDER1886_NR_COMPAT_DIR'):
            neural(on, {})
        with self.assertRaisesRegex(ValueError, 'requires --temporal dlss'):
            neural({'neural_rendering': 1}, {'ORDER1886_NR_COMPAT_DIR': 'C:\\open'})

    def test_int8_variables(self):
        int8 = order1886.int8_environment
        source = {'ORDER1886_DLSS_INT8_DIR': 'C:\\int8', 'ORDER1886_DLSS_INT8_MODE': 'L-FP16'}
        self.assertEqual(int8({'temporal': 'dlss'}, source), source)
        self.assertEqual(int8({'temporal': 'fsr3'}, source), {})
        forced = {**source, 'ORDER1886_DLSS_INT8_FORCE': '1'}
        self.assertEqual(int8({'temporal': 'dlss'}, forced), forced)
        with self.assertRaisesRegex(ValueError, 'must be one of'):
            int8({'temporal': 'dlss'}, {**source, 'ORDER1886_DLSS_INT8_MODE': 'fast'})
        with self.assertRaisesRegex(ValueError, 'requires ORDER1886_DLSS_INT8_DIR'):
            int8({'temporal': 'dlss'}, {'ORDER1886_DLSS_INT8_MODE': 'M-INT8'})

    def package(self):
        folder = self.base / 'package'
        for name in order1886.INT8_MEMBERS:
            (folder / name).parent.mkdir(parents=True, exist_ok=True)
            (folder / name).write_text('fake ' + name)
        return folder

    def int8_run(self, folder, said):
        env = self.environment({'temporal': 'dlss'}, {'ORDER1886_DLSS_INT8_DIR': str(folder),
                                                      'ORDER1886_DLSS_INT8_MODE': 'M-INT8'})
        return order1886.prepare_int8(env, self.user, said.append)

    def test_int8_is_staged_and_the_package_folder_is_not_written(self):
        folder, said = self.package(), []
        before = {path: path.stat().st_mtime_ns for path in folder.rglob('*')}
        env = self.int8_run(folder, said)
        staged = Path(env['ORDER1886_DLSS_INT8_DIR'])
        self.assertEqual(staged, self.user.resolve() / 'dlss-int8')
        for name in order1886.INT8_MEMBERS:
            self.assertEqual((staged / name).read_text(), 'fake ' + name)
        self.assertEqual({path: path.stat().st_mtime_ns for path in folder.rglob('*')}, before)
        (folder / 'dlssg_sm86.dll').write_text('a newer package')
        self.int8_run(folder, said)
        self.assertEqual((staged / 'dlssg_sm86.dll').read_text(), 'a newer package')
        self.assertEqual(said, [])
        (folder / order1886.INT8_MEMBERS[1]).unlink()
        env = self.int8_run(folder, said)
        self.assertNotIn('ORDER1886_DLSS_INT8_MODE', env)
        self.assertIn('incomplete', said[-1])

    def test_a_failure_of_the_package_keeps_it_off_until_the_driver_changes(self):
        folder, said = self.package(), []
        env = self.int8_run(folder, said)
        log = self.base / 'run.log'
        log.write_text('nothing')
        for code in (0, 1, 130, None):
            self.assertFalse(order1886.record_int8_failure(env, code, log))
        self.assertFalse(order1886.record_int8_failure({}, 0xE0D55001, log))
        for code in (0xE0D55001, 0xE0D55001 - (1 << 32)):
            self.assertTrue(order1886.record_int8_failure(env, code, log))
        log.write_text('Unhandled exception 0xE0D55001')
        self.assertTrue(order1886.record_int8_failure(env, 3, log))
        off = self.int8_run(folder, said)
        for name in order1886.INT8_VARIABLES:
            self.assertNotIn(name, off)
        self.assertIn('0xe0d55001', said[-1])
        with mock.patch.object(order1886, 'display_driver', lambda: '620.00'):
            self.assertIn('ORDER1886_DLSS_INT8_MODE', self.int8_run(folder, said))

    def test_a_dlss_that_does_not_start_with_the_package_is_recorded_after_any_exit(self):
        folder, said = self.package(), []
        env = self.int8_run(folder, said)
        log = self.base / 'run.log'
        # Printed at start-up, so far from the end of the log of a long session.
        log.write_bytes(b'Upscaler: DLSS\nDLSS INT8: DLSS failed with NGX 0xbad00001\n' + b'frame\n' * 20000)
        record = self.user / order1886.INT8_FAILED_RECORD
        for code in (0, 1, 130, None):
            record.unlink(missing_ok=True)
            self.assertEqual(order1886.record_int8_failure(env, code, log), '0xbad00001')
            self.assertEqual(json.loads(record.read_text(encoding='utf-8'))['code'], '0xbad00001')
        record.unlink()
        self.assertIsNone(order1886.record_int8_failure({}, 1, log))
        self.assertFalse(record.exists())
        order1886.record_int8_failure(env, 0, log)
        self.assertNotIn('ORDER1886_DLSS_INT8_MODE', self.int8_run(folder, said))
        self.assertIn('0xbad00001', said[-1])
        # The line the bridge prints is the one looked for.
        source = (BRIDGE / 'order1886_dlss.cpp').read_text(encoding='utf-8')
        printed = re.search(r'"(DLSS INT8: DLSS failed with NGX 0x%08x)\\n"', source)[1]
        self.assertTrue(order1886.INT8_DLSS_FAILED.search((printed % 0xbad00001).encode()))

    @unittest.skipUnless(os.name == 'nt', 'Windows exit codes')
    def test_the_exit_code_is_recorded_from_a_real_child_process(self):
        self.user.mkdir(parents=True)
        env = {**os.environ, 'ORDER1886_USER_DIR': str(self.user), 'ORDER1886_DLSS_INT8_MODE': 'M-INT8'}
        child = [sys.executable, '-c', 'import ctypes; ctypes.windll.kernel32.ExitProcess(0xE0D55001)']
        result = order1886.run_process(child, env, self.base / 'run.log')
        self.assertEqual(result['runtime_exit_code'] & 0xFFFFFFFF, 0xE0D55001)
        record = json.loads((self.user / order1886.INT8_FAILED_RECORD).read_text(encoding='utf-8'))
        self.assertEqual((record['mode'], record['driver']), ('M-INT8', '610.88'))


    def test_the_mfg_unlocker_is_sent_only_for_3x_and_4x_and_staged(self):
        folder, said = self.base / 'unlocker', []
        folder.mkdir()
        (folder / order1886.MFG_MEMBER).write_text('fake unlocker')
        source = {'ORDER1886_MFG_UNLOCKER_DIR': str(folder)}
        for settings in ({'temporal': 'dlss'}, {'temporal': 'dlss', 'frame_generation': 1},
                         {'temporal': 'dlss', 'frame_generation': 1, 'live_controls': 1},
                         {'temporal': 'fsr3', 'frame_generation': 2},
                         {'temporal': 'dlss', 'frame_generation': 2, 'fg_provider': 'fsr'}):
            self.assertEqual(order1886.mfg_environment(settings, source), {}, settings)
        three = {'temporal': 'dlss', 'frame_generation': 2}
        self.assertEqual(order1886.mfg_environment(three, {}), {})
        self.assertEqual(order1886.mfg_environment({**three, 'frame_generation': 3}, source), source)
        # The experimental override goes only with the unlocker, and only when it is exactly 1.
        assume = {'ORDER1886_MFG_UNLOCKER_ASSUME': '1'}
        self.assertEqual(order1886.mfg_environment(three, {**source, **assume}), {**source, **assume})
        self.assertEqual(order1886.mfg_environment(three, {**source, 'ORDER1886_MFG_UNLOCKER_ASSUME': '0'}),
                         source)
        self.assertEqual(order1886.mfg_environment(three, assume), {})
        env = self.environment(three, source)
        before = {path: path.stat().st_mtime_ns for path in folder.rglob('*')}
        ready = order1886.prepare_mfg(env, self.user, said.append)
        staged = self.user.resolve() / 'mfg-unlocker'
        self.assertEqual(ready['ORDER1886_MFG_UNLOCKER_DIR'], str(staged))
        self.assertEqual((staged / order1886.MFG_MEMBER).read_text(), 'fake unlocker')
        for name in ('RTX_MFG_CONFIG_PATH', 'RTX_MFG_STATUS_PATH'):
            self.assertEqual(Path(ready[name]).parent, staged)
        self.assertEqual({path: path.stat().st_mtime_ns for path in folder.rglob('*')}, before)
        self.assertEqual(said, [])
        for other in ('ORDER1886_DLSS_INT8_MODE', 'ORDER1886_NR_COMPAT_DIR'):
            off = order1886.prepare_mfg({**env, other: 'x'}, self.user, said.append)
            self.assertNotIn('ORDER1886_MFG_UNLOCKER_DIR', off)
            self.assertIn('not used together', said[-1])
        (folder / order1886.MFG_MEMBER).unlink()
        self.assertNotIn('ORDER1886_MFG_UNLOCKER_DIR', order1886.prepare_mfg(env, self.user, said.append))
        self.assertIn('missing', said[-1])
        plain = self.environment(three)
        self.assertEqual(order1886.prepare_mfg(plain, self.user, self.fail), plain)


class Contracts(unittest.TestCase):
    def test_a_candidate_refuses_bridge_libraries_of_other_sources(self):
        sys.path.insert(0, str(ROOT / 'packaging'))
        import order1886_candidate as candidate
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            sources = {'gpu/dlss_bridge/int8.cpp': 'aa'}
            for name in candidate.BRIDGE_DLLS:
                (folder / name).write_text('fake ' + name)
            with self.assertRaisesRegex(ValueError, 'is missing'):
                candidate.check_bridge(folder, sources)
            (folder / 'bridge-build.json').write_text(json.dumps({
                'sources': sources, 'dlls': {name: candidate.sha(folder / name) for name in candidate.BRIDGE_DLLS}}))
            candidate.check_bridge(folder, sources)
            for changed in ({'gpu/dlss_bridge/int8.cpp': 'bb'}, {**sources, 'gpu/dlss_bridge/new.h': 'cc'}, {}):
                with self.assertRaisesRegex(ValueError, 'not built from these sources'):
                    candidate.check_bridge(folder, changed)
            (folder / candidate.BRIDGE_DLLS[1]).write_text('an older build')
            with self.assertRaisesRegex(ValueError, 'is not the file'):
                candidate.check_bridge(folder, sources)

    def test_python_and_bridge_name_the_same_package_and_modes(self):
        self.assertEqual(tuple(verifier.int8_members()), order1886.INT8_MEMBERS)
        source = (BRIDGE / 'int8.cpp').read_text(encoding='utf-8')
        modes = re.search(r'for \(const char\* known : \{([^}]+)\}', source)[1]
        self.assertEqual(tuple(re.findall(r'"([^"]+)"', modes)), order1886.INT8_MODES)

    def test_the_helper_resolves_the_five_vulkan_calls(self):
        self.assertEqual(verifier.helper_exports(), [
            'NVSDK_NGX_VULKAN_' + name for name in
            ('Init_Ext2', 'CreateFeature1', 'EvaluateFeature', 'ReleaseFeature', 'Shutdown1')])
        # Its name answers the library's caller check.
        self.assertIn('add_library(order1886_nvngx SHARED', (BRIDGE / 'CMakeLists.txt').read_text())

    def test_a_candidate_still_verifies_after_the_unlocker_wrote_its_log(self):
        sys.path.insert(0, str(ROOT / 'packaging'))
        import order1886_candidate as candidate
        with tempfile.TemporaryDirectory() as temporary:
            release = Path(temporary)
            (release / 'out').mkdir()
            (release / 'out' / 'order1886-runtime.exe').write_text('runtime')
            candidate.write_record(release, {})
            candidate.seal(release)
            for name in ('RTXMFG-order1886-runtime-0123456789ABCDEF.log',
                         'RTXMFG-order1886-runtime-0123456789ABCDEF.previous.log',
                         'RTXMFG-order1886-runtime-0123456789ABCDEF.crash.dmp'):
                (release / 'out' / name).write_text('written by the run')
            self.assertEqual(candidate.verify(release), 0)
            # Anything else added beside the runtime is still reported.
            for name in ('RTXMFG.dll', 'other.log'):
                (release / 'out' / name).write_text('added')
                self.assertEqual(candidate.verify(release), 1, name)
                (release / 'out' / name).unlink()

    def test_a_release_candidate_carries_the_helper(self):
        sys.path.insert(0, str(ROOT / 'packaging'))
        import order1886_candidate
        self.assertEqual(order1886_candidate.BUILT['out/order1886_nvngx.dll'],
                         'out/dlss-bridge/Release/order1886_nvngx.dll')

    def test_the_verifier_reports_missing_and_changed_files(self):
        with tempfile.TemporaryDirectory() as folder:
            problems, _ = verifier.verify(folder, signatures=False)
            self.assertEqual(len(problems), len(verifier.expected()))
            changed = Path(folder) / verifier.INT8 / 'THIRD_PARTY_NOTICES.txt'
            changed.parent.mkdir(parents=True)
            changed.write_text('not the pinned notices')
            problems, _ = verifier.verify(folder, signatures=False)
            self.assertTrue(any(line.startswith('hash differs') for line in problems))

    @unittest.skipUnless(os.environ.get('ORDER1886_VERIFY_RUNTIMES'),
                         'set ORDER1886_VERIFY_RUNTIMES to a downloaded runtimes folder')
    def test_downloaded_runtimes_match(self):
        problems, _ = verifier.verify(os.environ['ORDER1886_VERIFY_RUNTIMES'], signatures=False)
        self.assertEqual(problems, [])


if __name__ == '__main__':
    unittest.main()
