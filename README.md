<div align="center">

# The Order: 1886 for Windows — RTX Enhanced

**Your own copy of The Order: 1886, running natively on Windows with Vulkan: DLSS and DLSS 5,
frame generation, ray-traced ambient occlusion, a new launcher and an in-game menu.**

**Ray-traced ambient occlusion, screen-space reflections** · **DLSS, FSR 3 and frame generation** ·
**10,077 pipelines prepared before you play** · [How it works](#what-this-fork-adds)

**[▶ Watch the gameplay video](https://www.youtube.com/watch?v=M0BoW5JlE3c)** ·
**[⬇ Download the latest release](https://github.com/seecto/TheOrder1886NewPCPort/releases/latest)** ·
[Report a problem](https://github.com/seecto/TheOrder1886NewPCPort/issues) ·
[Support the port on Ko-fi](https://ko-fi.com/seecto)

[![The Order: 1886 running on PC](docs/images/port/hero.jpg)](https://www.youtube.com/watch?v=M0BoW5JlE3c)

</div>

The game's code runs directly on your processor; there is no CPU emulation. Only what differs
between the PS4 and the PC is translated: Sony's system functions and the graphics processor, whose
commands and shaders become Vulkan. Point the launcher at your game folder, prepare the shaders and
press Play.

If you like it, a star at the top of the page helps others find the project.

> **No game files are included.** You need your own extracted copy, **updated to version 1.02**.
> CUSA00076 is the edition that has been run; other 1.02 editions are experimental. This is an
> unofficial project, not affiliated with or endorsed by Sony, Ready at Dawn or NVIDIA.

## Screenshots

Captured on an RTX 5080 at 4K output.

| | |
|---|---|
| ![London skyline](docs/images/port/skyline.jpg) | ![Rooftops](docs/images/port/rooftops.jpg) |
| ![Interior](docs/images/port/interior.jpg) | ![Market square](docs/images/port/square.jpg) |
| ![Street](docs/images/port/street.jpg) | ![At the gate](docs/images/port/gate.jpg) |

### The launcher

![The launcher: graphics presets and settings](docs/images/launcher.jpg)

### The in-game menu (F10)

![The in-game menu](docs/images/port/menu.jpg)

## Features

**Picture**
- **DLSS Super Resolution and DLAA** in place of the game's own temporal resolve, with preset choice.
- **DLSS 5 neural rendering**, with strength, style, detail, tone, resolution and pass controls.
- **Ray-traced ambient occlusion** with skinned characters, heads, hair and cut-out materials.
- **Screen-space reflections** with a strength slider, and higher-resolution shadow maps.
- **FSR 3.1** upscaling for those without DLSS, and RCAS, NIS or CAS sharpening.
- **Framing:** the original cinematic picture, Zoom, Stretch, or an experimental 16:9 mode.

**Frame rate and latency**
- **DLSS Frame Generation** 2x, 3x and 4x, or **FSR 3 frame interpolation**.
- A frame-rate limit up to 120, **NVIDIA Reflex** and **Reflex 2 Frame Warp** (bring your own
  library, see [Licence](#licence)).

**Less stutter**
- Shaders are **built from your game files and prepared before you play**.
- Recorded per-level lists are loaded at level changes, the next level first.

**Launcher and menu**
- Quality presets from Max FPS to Ultra Quality, matched to your PC, and saved profiles.
- An **F10 menu** in the game (Back + Start on a controller).
- One portable folder: no installer, settings and saves stay inside it.
- Optional NVIDIA libraries are downloaded from **System > Runtimes**.
- **Button mash assist**, Xbox or PlayStation button prompts, mouse camera and a performance overlay.

## What this fork adds

Measured against the original port ([JulioCacko/The-Order-1886_pc](https://github.com/JulioCacko/The-Order-1886_pc), commit `37482884`).

### Lines of code

**26,983 lines of C++ added** (862 removed), in 112 new files and 88 changed ones, plus 7,308 lines of C++ tests.

| C++ by area (approximate, grouped by file name) | Lines added |
|---|---:|
| DLSS, frame generation, neural rendering, FSR, output | 9,113 |
| Ray-traced ambient occlusion, screen-space reflections | 6,648 |
| Shader preparation, level lists, pipeline cache | 5,695 |
| Core renderer, memory, stability, hardware support | 4,041 |
| In-game menu, settings, input, diagnostics | 1,486 |

| Other languages (without tests) | Lines added |
|---|---:|
| Rust (launcher, F10 menu) | 21,084 |
| TypeScript (launcher interface) | 12,235 |
| Python (launch and shader scripts) | 11,628 |
| CSS | 4,118 |
| GLSL (compute shaders) | 1,440 |
| PowerShell and C | 970 |

About 78,000 lines without tests and 12,500 lines of tests. The counts include comments, blank lines and code adapted from the projects credited below. Third-party libraries, binaries and documentation are not counted.

### Shader preparation engine

The original port had no step that built shaders before you play. This one does:

- the shader table lists **9,394 shader variants** of **7,739 game shader programs**;
- the programs are cut out of your own game files and translated to Vulkan SPIR-V on your PC;
- per-level lists cover **10,077 unique pipelines**, built ahead with a progress screen.

The table holds no game code and no compiled shaders.

### Architecture

![Main components and how they connect](docs/images/port/architecture.svg)

How it fits together:

1. **Launcher** stores your choices, gets the runtimes and starts the Python scripts. A live settings file lets the running game pick up changes.
2. **Launch scripts** prepare a patched copy of the game image from your files, run the shader build and start the runtime.
3. **Runtime** (the original port) loads the PS4 game and runs its code natively. The game's engine still draws the frame: it sends PS4 GPU commands, which the shadPS4-derived renderer turns into Vulkan.
4. **Inside the renderer**, this fork adds level preparation, ray-traced ambient occlusion, screen-space reflections and an output chain for upscaling and frame generation. The F10 menu is drawn over the game.
5. **Vendor layers** are reached through separate provider DLLs: NVIDIA NGX for DLSS, DLSS-G and neural rendering, AMD FidelityFX for FSR 3.

## Controls

Xbox and PlayStation controllers both work, and the game's button prompts can show either. The
keyboard and mouse press the same buttons.

| Xbox controller | PS4 controller | Keyboard and mouse |
|---|---|---|
| Left stick (move) | Left stick | W A S D |
| Right stick (camera) | Right stick | Mouse, or arrow keys |
| LT (aim) / RT (fire) | L2 / R2 | Right click / left click, or R / F |
| A / B | Cross / Circle | Space / Left Shift |
| X / Y | Square / Triangle | E / Q |
| LB / RB | L1 / R1 | 1 / 3 |
| Left / right stick click | L3 / R3 | Z / C |
| D-pad | D-pad | I K J L |
| View (right half of the touchpad) | Touchpad left / right | Tab / Backspace |
| Menu (pause) | Options | Enter |

**F10** opens the port's menu, **F9** shows or hides the performance overlay, and **Alt+Enter**
switches the window mode.

## Performance

Approximate figures from ordinary play on one PC: RTX 5080 (16 GB), Ryzen 9 9900X3D, 31 GB of
memory, NVIDIA driver 621.47, 4K output, DLSS preset K. They are not a repeatable benchmark.

| Settings (frame generation 2x) | Drawn size | Real fps | Shown fps | Video memory |
|---|---|---|---|---|
| **Ultra Quality**: DLSS Quality, DLSS 5 neural rendering, ray-traced ambient occlusion, reflections, high shadows | 2560 wide | 45 to 60 | 80 to 120 | 7.3 to 8.8 GB, peak 9.6 GB |
| No ray tracing, no neural rendering, original shadows | 2224 wide | 60 (the limit) | 120 | 4.7 GB, peak 6.0 GB |

The presets include lighter settings for smaller cards. They have not been measured on one yet:
if you run it on other hardware, please share your result in an issue.

## Requirements

- Your own extracted PS4 copy of the game, update 1.02 merged in.
- 64-bit Windows 10 or 11 and the Microsoft Edge WebView2 Runtime.
- A graphics card with a current Vulkan 1.3 driver. DLSS needs an NVIDIA RTX card.

## How to play

1. Download `TheOrder1886-Portable.zip` from
   [Releases](https://github.com/seecto/TheOrder1886NewPCPort/releases/latest).
2. Extract it to a short, writable folder on an NTFS drive, and **wait for extraction to finish**.
3. Put your game in `TheOrder1886PKG\CUSA00076`, or pick your `CUSA00076` folder in the launcher.
4. Start `The Order 1886.exe` and choose a graphics preset.
5. Optional: open **System > Runtimes** for DLSS 5 and the other optional libraries.
6. Press **Prepare shaders**, then **Play**. Prepare again after a driver, graphics card or version
   change.

The game folder must contain `eboot.bin`, `archivemap.bin`, `_data`, `sce_sys` and `sce_module`.
A `.pkg` file cannot be used as it is, and this project does not convert or decrypt one.

Saves are in `gamedata\savedata`. `Reset Settings.cmd` returns to a clean state and keeps saves.

## Known issues

- **16:9** is experimental: the picture can flash or blink. Use Zoom or Stretch instead.
- Frame generation works best from a steady 60 frames per second.
- Some shaders can still compile during play the first time a scene is seen.
- Developed and tested mainly on one PC (RTX 5080); other hardware has had limited testing.

## Problems and feedback

Open an [issue](https://github.com/seecto/TheOrder1886NewPCPort/issues) with:
- the newest log from `settings\port\logs` (check it for personal folder names before posting),
- your graphics card, driver and memory,
- where it happened (chapter and scene), and a screenshot if you can.

## Thank you

This exists only because of other people's work.

- **Ready at Dawn**, for creating The Order: 1886.
- **[Julio Cacko](https://github.com/JulioCacko)**, author of
  [The-Order-1886_pc](https://github.com/JulioCacko/The-Order-1886_pc): the runtime, the PS4
  system layer and native-resolution rendering that everything here is built on.
- **deadinside, Felipe Prado, devLucasEmiliano (Lucas Emiliano), Supermedo and weversonl**,
  contributors to that project.
- **[TOport](https://github.com/IgorAugustoHH/The-Order-1886-PC-Port) by Igor Augusto**: renderer
  fixes (memory locking, deferred readbacks, draw draining, depth bias and the HTILE diagnosis).
- **BBPort / Bloodborne for Windows, by deadinside and Supermedo**: the native loader and launcher
  groundwork that The Order ports grew from.
- **[illusion](https://github.com/illusionyy/PS-Game-Patch)**: the published patches for The Order
  that showed where its frame rate, resolution and aspect ratio are set.
- **The [shadPS4](https://github.com/shadps4-emu/shadPS4) team**, whose video core translates the
  console's GPU commands and shaders to Vulkan.
- NVIDIA (DLSS, Reflex), AMD (FidelityFX), SDL, Unicorn, Pillow, MSYS2 and the other libraries
  listed in [`portable/notices`](portable/notices).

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
