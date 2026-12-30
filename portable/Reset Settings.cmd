@echo off
setlocal
cd /d "%~dp0"
if not exist "package-manifest.json" (echo Run this from the game folder.& exit /b 1)
for %%P in ("The Order 1886.exe" "order1886-runtime.exe") do (
  tasklist /FI "IMAGENAME eq %%~P" 2>nul | find /I ".exe" >nul && (echo Close the launcher and the game first.& pause& exit /b 1)
)
if /I "%~1"=="/y" goto reset
echo This deletes downloaded libraries, shaders, settings, profiles and logs.
echo Saves and trophies are kept.
choice /M "Continue"
if errorlevel 2 exit /b 0
:reset
for %%D in (runtimes shaders configs settings gamedata\prepared) do if exist "%%D" rmdir /s /q "%%D"
mkdir configs shaders gamedata 2>nul
>"configs\launcher-config.json" echo {}
echo Done.
if /I not "%~1"=="/y" pause
