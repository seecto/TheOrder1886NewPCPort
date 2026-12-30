import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location('runtime_build_identity',
    Path(__file__).resolve().parents[1] / 'scripts/runtime_build_identity.py')
identity = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(identity)


class BuildIdentityTests(unittest.TestCase):
    def receipt(self, platform, completed=False, script_args=(), msys_root=True,
                source_status='', git_override=None):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            runtime = root / 'order1886-runtime'
            runtime.write_bytes(b'tested runtime')
            (root / 'source.c').write_text('source', encoding='utf-8')
            toolchain = root / 'B-local-tools' / 'msys64'
            suffix = '.exe' if platform == 'win32' else ''
            compiler = 'clang' if platform == 'win32' else 'custom-cc'
            shell = str(toolchain / 'usr' / 'bin' / ('bash' + suffix))
            git_name = git_override or 'git'
            tools = {name: str(toolchain / 'clang64' / 'bin' / (name + suffix))
                     for name in (compiler, 'cmake', 'ninja', git_name)}
            tools[shell] = shell
            git_path = tools[git_name]
            calls = []

            def command(*args):
                calls.append(args)
                if args[:2] == (git_path, 'ls-files'):
                    return 'source.c'
                if args[:2] == (git_path, 'rev-parse'):
                    return 'verified-revision'
                if args[:2] == (git_path, 'status'):
                    return source_status
                if args[:2] == (git_path, 'submodule'):
                    return ''
                if args[:2] == (git_path, 'config'):
                    return 'file:checkout/config\tcore.autocrlf=false'
                if args == ('cygpath', '-w', '/c/isolated/msys64'):
                    return str(toolchain)
                if len(args) == 2 and args[0] in tools.values() and args[1] == '--version':
                    return 'verified tool version\nextra'
                raise AssertionError(args)

            argv = ['identity', str(runtime)]
            if completed:
                argv += ['--completed-build', '--build-shell', shell, '--', *script_args]
            env = {'CC': compiler}
            if msys_root:
                env['MSYS2_ROOT'] = '/c/isolated/msys64'
            if git_override:
                env['ORDER1886_IDENTITY_GIT'] = git_override
            with mock.patch.object(identity, 'ROOT', root), \
                 mock.patch.object(identity, 'command', side_effect=command), \
                 mock.patch.object(identity.shutil, 'which', side_effect=tools.get), \
                 mock.patch.object(identity.sys, 'argv', argv), \
                 mock.patch.object(identity.sys, 'platform', platform), \
                 mock.patch.dict('os.environ', env, clear=True), \
                 contextlib.redirect_stdout(io.StringIO()):
                identity.main()
            receipt = json.loads(runtime.with_name('runtime-build.json').read_text())
            self.assertEqual(receipt['runtime_sha256'], hashlib.sha256(runtime.read_bytes()).hexdigest())
            self.assertEqual(receipt['source_revision'], 'verified-revision')
            self.assertIs(receipt['motion_blur_scaling'], completed)
            self.assertIs(receipt['experimental_sr_dof'], completed)
            self.assertEqual(receipt['source_dirty'], bool(source_status))
            self.assertEqual(receipt['source_status'], source_status.splitlines())
            self.assertEqual(receipt['source_git']['path'], git_path)
            self.assertEqual(receipt['source_git']['version'], 'verified tool version')
            self.assertEqual(receipt['source_git']['status_config_origins'],
                             ['file:checkout/config\tcore.autocrlf=false'])
            for operation in ('ls-files', 'rev-parse', 'status', 'submodule', 'config'):
                self.assertTrue(any(call[:2] == (git_path, operation) for call in calls))
            self.assertEqual(receipt['compiler'], 'verified tool version')
            self.assertEqual(receipt['compiler_path'], tools[compiler])
            self.assertIn((tools[compiler], '--version'), calls)
            self.assertEqual(receipt['identity_command'], [identity.sys.executable, *argv])
            self.assertEqual(receipt['readback_policies'], ['relaxed', 'precise', 'selective'])
            if completed:
                self.assertEqual(receipt['build_command'], [shell, 'build.sh', *script_args])
                for name in ('cmake', 'ninja'):
                    self.assertEqual(receipt['build_tools'][name]['path'], tools[name])
                    self.assertIn((tools[name], '--version'), calls)
            if platform == 'win32':
                self.assertEqual(receipt['msys2_root'], str(toolchain))
            else:
                self.assertIsNone(receipt['msys2_root'])
            return receipt

    def test_windows_completed_build_records_isolated_tools_and_test_argument(self):
        receipt = self.receipt('win32', completed=True, script_args=['--test'])
        self.assertEqual(receipt['receipt_kind'], 'completed_build')
        self.assertTrue(receipt['build_script_completed'])
        self.assertEqual(receipt['native_checks'], 'passed')

    def test_windows_root_can_be_inferred_from_actual_shell(self):
        self.receipt('win32', completed=True, msys_root=False)

    def test_git_override_is_used_for_all_source_queries(self):
        self.receipt('win32', git_override='checkout-native-git')

    def test_nonempty_source_status_remains_dirty_with_git_override(self):
        receipt = self.receipt('win32', git_override='checkout-native-git',
                               source_status=' M gpu/third_party/fsr-vulkan\n?? untracked.cpp')
        self.assertTrue(receipt['source_dirty'])

    def test_linux_completed_build_without_tests_does_not_claim_checks(self):
        receipt = self.receipt('linux', completed=True)
        self.assertEqual(receipt['native_checks'], 'not_run')

    def test_manual_generation_never_claims_completed_build(self):
        receipt = self.receipt('win32')
        self.assertEqual(receipt['receipt_kind'], 'manual_identity')
        self.assertFalse(receipt['build_script_completed'])
        self.assertEqual(receipt['native_checks'], 'not_run')
        self.assertIsNone(receipt['build_command'])
        self.assertNotIn('shell', receipt['build_tools'])

    def test_unresolved_compiler_cannot_produce_identity(self):
        with mock.patch.object(identity.shutil, 'which', return_value=None):
            with self.assertRaisesRegex(RuntimeError, 'Cannot resolve build tool'):
                identity.executable_identity('missing-compiler')

    def test_completed_build_requires_actual_shell(self):
        with mock.patch.object(identity.sys, 'argv', ['identity', 'unused', '--completed-build']), \
             contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as error:
                identity.main()
        self.assertEqual(error.exception.code, 2)

    def test_diagnostics_describe_implemented_controls_only(self):
        caps = self.receipt('linux')['diagnostic_capabilities']
        self.assertEqual(caps['stage_trace']['schema'], 'order-stage-v2')
        self.assertIn('fifo_latest_ready', caps['present_mode_controls'])
        self.assertEqual(caps['swap_images_control'],
                         {'minimum': 1, 'maximum': 8, 'surface_bounds': True})
        self.assertIs(caps['present_thread_control'], True)
        self.assertIs(caps['frame_stats_control'], True)
        self.assertNotIn('present_wait', caps)


if __name__ == '__main__':
    unittest.main()
