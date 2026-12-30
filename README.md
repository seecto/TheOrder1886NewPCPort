# The Order: 1886 — PC (RTX Enhanced)

A fork of [JulioCacko/The-Order-1886_pc](https://github.com/JulioCacko/The-Order-1886_pc),
a compatibility runtime that runs your own copy of the PS4 game natively on Windows with Vulkan.
This fork adds a new launcher, an in-game menu, NVIDIA and AMD upscaling and frame generation,
ray-traced ambient occlusion, and a long list of fixes for stutter and stability.

> **No game files are included.** You need your own extracted copy. This is an unofficial
> project, not an official PC release. It is not affiliated with or endorsed by Sony, Ready at Dawn or
> NVIDIA.

![The launcher: graphics presets and settings](docs/images/launcher.jpg)

## Thank you

This exists only because of other people's work.

- **[Julio Cacko](https://github.com/JulioCacko)**, author of
  [The-Order-1886_pc](https://github.com/JulioCacko/The-Order-1886_pc): the runtime, the PS4
  system layer and native-resolution rendering that everything here is built on.
- **deadinside, Felipe Prado, devLucasEmiliano (Lucas Emiliano), Supermedo and weversonl**,
  contributors to that project.
- **The [shadPS4](https://github.com/shadps4-emu/shadPS4) team**, whose video core translates the
  console's GPU commands and shaders to Vulkan.
- NVIDIA (DLSS, Reflex), AMD (FidelityFX), SDL, Unicorn, Pillow, MSYS2 and the other libraries
  listed in [`portable/notices`](portable/notices).

## Prepare your game folder

Use a decrypted, extracted copy of your own game, with update **1.02** merged into it. The folder
(for CUSA00076, the folder of that name) must contain:

- `eboot.bin`
- `archivemap.bin`
- `_data`
- `sce_sys`
- `sce_module`

A `.pkg` file cannot be used as it is, and this project does not convert or decrypt one.

To check the version, start a game or a shader preparation and open **System > Logs** in the
launcher. The line with the title ID should show `APP_VER 01.02`.

## Play from the release (quickest)

You need 64-bit Windows 10 or 11, a GPU with a current Vulkan 1.3 driver (an NVIDIA RTX card for
the DLSS features), the Microsoft Edge WebView2 Runtime, and your own extracted PS4 copy of the game
(update 1.02; CUSA00076 is the edition that has been run).

1. Open this repository's **Releases** page and download `TheOrder1886-Portable.zip`.
2. Extract it to a short, writable folder on an NTFS drive.
3. Put your game in `TheOrder1886PKG\CUSA00076`, or pick its `CUSA00076` folder in the launcher; it can be anywhere.
4. Start `The Order 1886.exe` and choose a graphics preset.
5. Optional: open **System > Runtimes** in the launcher to download DLSS 5 neural rendering and the
   other optional NVIDIA libraries.
6. Press **Prepare shaders** and let it finish. Prepare again after a driver, graphics card or
   version change.
7. In the game, **F10** (or Back + Start on a controller) opens the menu.

Saves are in `gamedata\savedata`. `Reset Settings.cmd` starts again from a clean state and keeps
saves and trophies. Logs are in `settings\launcher\tmp` and `settings\port\logs`.

## Build it yourself

Needs Windows 10 or 11 (64-bit) and an internet connection for the first setup.

```powershell
git clone <this repository> repo
cd repo
powershell -NoProfile -File tools\setup-toolchain.ps1   # once
powershell -NoProfile -File tools\build.ps1             # add -Test to run the tests
```

Everything downloaded or built goes into `..\local`; the repository is not written to. The packaged
game folder is `..\local\dist\TheOrder1886-Portable`. Follow the steps above from step 3. Details: [BUILDING.md](BUILDING.md).

## Make a release

The [release workflow](.github/workflows/release.yml) builds on a GitHub Windows machine and
attaches `TheOrder1886-Portable.zip` to a release. Push a tag such as `v0.4.0`, or run it from the
**Actions** tab and give a tag name.

## What this fork adds

### Launcher and in-game menu
- A new launcher with game-folder selection, graphics presets, saved profiles, and Graphics, Display,
  Advanced and Profiles pages.
- An **F10 in-game menu** that changes many settings while you play, with a close-game button.
- One portable folder: no installer, its own Python, settings and saves kept inside it.
- A **System > Runtimes** page that downloads the optional NVIDIA libraries.
- **Shader preparation** before play, with progress, a chosen shader folder and a clean-up action.
- A performance overlay (simple or full), and `Reset Settings.cmd`.

### NVIDIA and AMD features
- **DLSS Super Resolution and DLAA**, with preset choice, sharper textures and camera-turn motion repair.
- **DLSS Frame Generation** 2x, 3x and 4x, with a clean-HUD option. If extra frames fail, it drops
  back to 2x.
- **DLSS 5 neural rendering**, with strength, style, detail, tone, resolution and pass controls.
- **NVIDIA Reflex** and **Reflex 2 Frame Warp** (Frame Warp needs your own copy of its library, see
  [Licence](#licence)).
- **FSR 3.1** upscaling and **FSR 3 frame interpolation**.
- Sharpening with **RCAS, NIS or CAS**.

### Graphics
- **Ray-traced ambient occlusion**: a ray-tracing scene with skinned characters, heads, hair and
  cut-out materials, two-pass denoising, and live controls. Full-resolution ambient occlusion without
  ray tracing is also available.
- **Screen-space reflections**, with a live strength slider and fixes for materials and fast camera moves.
- Higher-resolution shadow maps, and fixes to shadow depth handling.
- **Framing**: the original cinematic picture, **Zoom** or **Stretch** to fill the screen, or an
  experimental 16:9 mode.
- Fixes for one-frame flashes, character redraw precision, and the blink caused by stale data.

### Smoothness and shader handling
- Shaders are **built from your game files** and prepared before play, so compiling happens up front
  instead of during a fight.
- Recorded **per-level pipeline lists** are loaded at level changes, the next level first, without
  redoing what is already built.
- A shader cache that stays valid across scene visits and keeps working when the graphics card changes.
- The controller is sampled and presentation waits are done off the game's main path.
- Frame and stall records are written by a background thread, to help find a stutter.

### Stability
- Fixed an intermittent crash at startup.
- Longer-running GPU work is bounded at exit, so closing the game does not hang.
- Device loss and Vulkan timeouts are told apart and reported with diagnostics.
- A full video memory falls back instead of stopping the game.
- Invalid shader resources and unsupported modules are rejected instead of reaching the driver.

### Other hardware and input
- CPU, RAM and video-memory rules for smaller PCs and 8–12 GB cards.
- Graphics card selection, and options for cards without native frame generation support.
- **Button mash assist** (x2, x3, x5) that acts only while the game asks for repeated presses.
- Xbox and keyboard button prompts built with a smaller set of Python libraries.

## Performance on one PC

Measured on an RTX 5080 (16 GB), Ryzen 9 9900X3D, 31 GB of memory, NVIDIA driver 621.47, with
4K output and DLSS preset K. These figures are medians from the frame generation log of ordinary
play sessions. They are not a repeatable benchmark: scenes differ between sessions.

| Settings (frame generation 2x) | Drawn size | Real fps | Shown fps | Video memory |
|---|---|---|---|---|
| **Ultra Quality**: DLSS Quality, DLSS 5 neural rendering, ray-traced ambient occlusion, reflections, high shadows | 2560 wide | 45 to 60 | 80 to 120 | 7.3 to 8.8 GB, peak 9.6 GB |
| No ray tracing, no neural rendering, original shadows | 2224 wide | 60 (the limit) | 120 | 4.7 GB, peak 6.0 GB |

The Ultra Quality row covers three sessions of 4 to 8 minutes; the second row one of 24 minutes.
Frame rates without frame generation are not logged and are not given here. The NVIDIA app's DLSS
override was on, so the driver may have used its own DLSS file and preset.

## Known limits

- **16:9** is experimental: the picture can flash or blink, and menus and effects are not checked.
  Use Zoom or Stretch instead.
- Frame generation works best from a steady 60 frames per second.
- Some shaders can still compile during play the first time a scene is seen.
- Developed and tested mainly on one PC (RTX 5080); other hardware has had limited testing.

## Licence

- This port is a modified version of the original project, changed in December 2026. The combined
  work is **GPL-3.0-or-later** ([LICENSE](LICENSE)). Engine source files are GPL-2.0-or-later, as
  their headers state ([LICENSE.GPL-2.0](LICENSE.GPL-2.0)). The DLSS bridge in `gpu/dlss_bridge`
  keeps the MIT licence in that folder.
- **NVIDIA files are not GPL and are not in this repository.** The build downloads the DLSS SDK
  310.9.16 from [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) and checks it. Release packages
  include `nvngx_dlss.dll` and `nvngx_dlssg.dll` under
  [NVIDIA's licence](portable/notices/NVIDIA-DLSS-LICENSE.txt). This software contains source code
  provided by NVIDIA Corporation.
- **Frame Warp:** NVIDIA publishes no download for `nvngx_latewarp.dll`, so it is not included. To
  use it, get version 310.7 yourself, for example from
  [this third-party page](https://github.com/zeozeozeo/nvngx-latewarp-dll/releases/tag/v1), and add it
  under **System > Runtimes** with **Import your file**. The launcher accepts only the NVIDIA-signed
  file with SHA-256 `4cd075c1602458f731480db39c8c84965fb15c36e77c5ecc3304a6c199a893d2`. The file is
  NVIDIA's; this project neither supplies nor endorses that page, and using it is your own choice and
  responsibility under NVIDIA's terms.
- Other optional libraries are downloaded only when you press **Download** in the launcher, each
  under its publisher's licence.
- NVIDIA, DLSS and Reflex are trademarks of NVIDIA Corporation. The game's name and artwork belong to
  their owners.

## More

- The original project's README: [docs/UPSTREAM-README.md](docs/UPSTREAM-README.md).
- Third-party notices: [`portable/notices`](portable/notices).
