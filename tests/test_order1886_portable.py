"""Making a release fit for another PC (packaging/order1886_portable.py)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'packaging'))
import order1886_portable as portable


class DeviceFilesTests(unittest.TestCase):
    def test_a_release_holds_nothing_made_by_one_gpu(self):
        with tempfile.TemporaryDirectory() as directory:
            release = Path(directory)
            for path in ('out/a.dll', 'shader-table/shaders.table', 'scripts/order1886_build_shaders.py'):
                (release / path).parent.mkdir(parents=True, exist_ok=True)
                (release / path).write_bytes(b'x')
            self.assertEqual(portable.device_specific(release), [])
            self.assertEqual(portable.main(['check', str(release)]), 0)
            for path in ('GLCache/0/x.bin', 'state/pipelines/x.spv', 'level-recipes/a.recipe',
                         'driver-cache-R9/x', 'state2/shaders-prepared.json'):
                (release / path).parent.mkdir(parents=True, exist_ok=True)
                (release / path).write_bytes(b'x')
            self.assertEqual(portable.device_specific(release),
                             ['GLCache', 'driver-cache-R9', 'level-recipes', 'state/pipelines',
                              'state2/shaders-prepared.json'])
            self.assertEqual(portable.main(['check', str(release)]), 1)


# A release script as make_release.py writes it, shortened.
PLAY = "\r\n".join([
    '@echo off', 'setlocal', 'for %%I in ("%~dp0.") do set "REPO=%%~fI"',
    'set "PYTHON=%ENG%\\tools\\python\\Scripts\\python.exe"', 'set "TEMP=%PROJECT%\\tmp"',
    'set "__GL_SHADER_DISK_CACHE_PATH=%ENG%\\runs\\driver-cache-R9"',
    'set "ORDER1886_NR_DIR=C:\\nr"', 'if not exist "%PYTHON%" exit /b 1',
    'if not exist "%ENG%\\runs\\states\\release-r9-private\\session.lock" exit /b 1',
    '"%PYTHON%" "%REPO%\\order1886.py" --state-dir x']) + "\r\n"


class PlayScriptTests(unittest.TestCase):
    def test_a_new_pc_needs_no_session_lock_and_gets_the_release_interpreter(self):
        script = portable.portable_play_script(PLAY)
        lines = script.split('\r\n')
        self.assertNotIn('session.lock', script)
        # Today's values are still set first; the fallback comes before the check.
        self.assertIn('set "PYTHON=%ENG%\\tools\\python\\Scripts\\python.exe"', lines)
        self.assertLess(lines.index(portable.PYTHON_FALLBACK), lines.index('if not exist "%PYTHON%" exit /b 1'))
        self.assertLess(lines.index('set "MSYSTEM="'), lines.index(portable.PYTHON_FALLBACK))
        self.assertIn('set "PYTHONHOME="', lines)
        self.assertIn('if not defined ORDER1886_NR_DIR set "ORDER1886_NR_DIR=C:\\nr"', lines)
        self.assertIn('if not exist "%TEMP%" mkdir "%TEMP%"', lines)
        self.assertIn('if not exist "%__GL_SHADER_DISK_CACHE_PATH%" mkdir "%__GL_SHADER_DISK_CACHE_PATH%"', lines)
        self.assertEqual(lines[-2], PLAY.split('\r\n')[-2])  # the game line is untouched
        self.assertEqual(portable.portable_play_script(script), script)
        with self.assertRaisesRegex(ValueError, 'not a release Play script'):
            portable.portable_play_script('@echo off\r\n')

    @unittest.skipUnless(os.name == 'nt', 'runs cmd.exe')
    def test_the_interpreter_is_chosen_by_running_it(self):
        with tempfile.TemporaryDirectory() as directory:
            check = Path(directory) / 'choose.cmd'
            for first, chosen in ((sys.executable, sys.executable),
                                  ('C:\\no\\python.exe', 'REPO\\python\\bin\\python.exe')):
                check.write_text(f'@echo off\nset "REPO=REPO"\nset "PYTHON={first}"\n'
                                 f'{portable.PYTHON_FALLBACK}\necho %PYTHON%\n', encoding='utf-8')
                said = subprocess.check_output(['cmd', '/d', '/c', str(check)], text=True).strip()
                self.assertEqual(said.lower(), chosen.lower())

class LicenceTests(unittest.TestCase):
    def test_every_copied_file_brings_its_package_licence(self):
        with tempfile.TemporaryDirectory() as directory:
            msys = Path(directory)
            listing = msys / 'var/lib/pacman/local/pkg-1/files'
            listing.parent.mkdir(parents=True)
            listing.write_text('%FILES%\nclang64/bin/\nclang64/bin/a.dll\n'
                               'clang64/share/licenses/pkg/\nclang64/share/licenses/pkg/COPYING\n',
                               encoding='utf-8')
            (msys / 'clang64/share/licenses/pkg').mkdir(parents=True)
            (msys / 'clang64/share/licenses/pkg/COPYING').write_bytes(b'text')
            notices = msys / 'notices'
            self.assertEqual(portable.copy_licences(msys / 'clang64', ['bin/A.dll'], notices), ['pkg'])
            self.assertEqual((notices / 'pkg/COPYING').read_bytes(), b'text')
            with self.assertRaisesRegex(ValueError, 'no MSYS2 package owns clang64/bin/b.dll'):
                portable.copy_licences(msys / 'clang64', ['bin/b.dll'], notices)


if __name__ == '__main__':
    unittest.main()
