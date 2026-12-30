# Building the port

Windows 10 or 11, 64-bit, with an internet connection for the first setup.

```powershell
powershell -NoProfile -File tools\setup-toolchain.ps1   # once
powershell -NoProfile -File tools\build.ps1             # add -Test to run the tests
```

Everything the scripts download or build goes into `local`, a folder beside the
repository (set `ORDER_LOCAL` to put it elsewhere). The repository itself is never
written to.

The result is `..\local\dist\TheOrder1886-Portable`. Copy your own `TheOrder1886PKG` folder
into it, then start `The Order 1886.exe`. The game, saves and compiled shaders are
never part of this repository.

| Folder | Content |
|---|---|
| repository root (`src`, `gpu`, `scripts`, `build.sh`) | the runtime and GPU library |
| `gpu\dlss_bridge` | the DLSS libraries |
| `launcher-tauri` | the launcher and the F10 menu |
| `portable` | files shipped as they are: third-party DLLs, Python, scripts, settings, notices |
| `third-party` | the few Vulkan SDK files the build uses |
| `tools` | toolchain setup, build and packaging |

The build downloads the DLSS SDK from NVIDIA and checks its hash; the SDK is not stored here. To
include Frame Warp in a package you build for yourself, put your own `nvngx_latewarp.dll` in
`..\local\nvidia` before building.

The player-facing scripts that ship are the ones in `portable\scripts`; edit those
when a change must reach the package.

Runtime libraries that players download themselves are not in the repository. Put
copies in `..\local\runtimes` to include them in your own packaged folder, or let
the launcher download them.

The original project is the `upstream` remote (fetch only).
