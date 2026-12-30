THE ORDER: 1886 FOR PC - COMPATIBILITY RUNTIME AND LAUNCHER

Read QUICKSTART.txt first. Extract the entire package to a short, writable
folder and open The Order 1886.exe. Choose your own extracted game folder,
pick a graphics preset, press Prepare shaders, then Play. No Python or compiler is required.
Game content is not included.

This is emulator-backed compatibility software for The Order: 1886, not an
official source-native PC port. It runs the original PS4 executable with a
dedicated runtime and a Vulkan renderer derived from shadPS4. Full campaign
progression and long sessions are not verified.

FOLDERS
  bin\                 Engine, libraries and the bundled interpreter
  scripts\             Start and preparation scripts
  configs\             Launcher configuration and folder choices
  settings\launcher\   Graphics profiles, launcher window and logs
  settings\port\       Port settings file and game logs
  gamedata\            Game saves, trophies and prepared game files
  shaders\             Prepared shaders, one folder for each version
  versions\            Optional older engine versions, one folder each (vX.Y.Z)
                       with order1886-runtime.exe and runtime-build.json
  runtimes\            Libraries downloaded from the launcher
  notices\             Licences and attribution

Keep the gamedata and settings folders when moving or updating. Reset Settings.cmd returns
the package to a clean state and keeps saves and trophies.

The version is shown at the bottom left of the launcher, where an older one
from the versions folder can be chosen.

package-manifest.json records the hash of every shipped file and
bin\runtime-build.json identifies the runtime. LICENSE and the notices folder
hold the licences and upstream attribution. Corresponding source must
accompany any public redistribution. Game assets, the launcher artwork and
trademarks belong to their owners.
