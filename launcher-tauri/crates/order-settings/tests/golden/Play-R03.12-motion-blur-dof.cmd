@echo off
setlocal
for %%I in ("%~dp0.") do set "REPO=%%~fI"
for %%I in ("%REPO%\..\..") do set "PROJECT=%%~fI"
set "ENG=%PROJECT%\engineering"
set "PYTHON=%ENG%\tools\python\Scripts\python.exe"
set "TEMP=%PROJECT%\tmp"
set "TMP=%TEMP%"
set "TMPDIR=%TEMP%"
set "PYTHONDONTWRITEBYTECODE=1"
set "__GL_SHADER_DISK_CACHE=1"
set "__GL_SHADER_DISK_CACHE_PATH=%ENG%\runs\driver-cache-R03.12-motion-blur-dof"
set "__GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1"
set "MSYS2_ROOT=%REPO%"
set "ORDER1886_NR_DIR=C:\Port\play\dlss"
set "PATH=%REPO%\out;%PATH%"
if not exist "%PYTHON%" exit /b 1
if not exist "%REPO%\out\order1886-runtime.exe" exit /b 1
if not exist "%ENG%\runs\states\release-r03.12-motion-blur-dof-private\session.lock" exit /b 1
pushd "%REPO%" || exit /b 1
"%PYTHON%" "%REPO%\order1886.py" --game-dir "%PROJECT%\TheOrder1886PKG\CUSA00076" --runtime "%REPO%\out\order1886-runtime.exe" --state-dir "%ENG%\runs\states\release-r03.12-motion-blur-dof-private" --render-width 3840 --output-resolution 3840x2160 --presentation-filter linear --display-mode borderless --frame-rate 60 --vsync 1 --anisotropy 16 --async-shaders 0 --shadow-quality high --ambient-occlusion 1 --reflections 1 --level-recipes 1 --reflection-coverage 1 --temporal dlss --menu-preload 1 --pad-snapshot 1 --mailbox-pacing 1 --menu-read-ahead 1 --keep-menu-caches 1 --device-staging-prewarm 1 --successor-drain 1 --ray-traced-ambient 1 --ray-tracing-switch 1 --live-controls 1 --motion-blur auto
set "RESULT=%ERRORLEVEL%"
popd
exit /b %RESULT%
