# The Order: 1886 Go launcher preview

Wails v2.17.0, Go and locally embedded TypeScript/HTML/CSS. This is an opt-in migration preview; the existing Python launcher remains the default distribution path.

## Develop

Requires Go 1.25+, Node.js compatible with Vite 7, and Python with the existing project's preparation dependencies.

```powershell
rtk proxy npm --prefix frontend ci
rtk proxy npm --prefix frontend run build
rtk proxy go test ./...
rtk proxy go run github.com/wailsapp/wails/v2/cmd/wails@v2.17.0 build -skipbindings
rtk proxy powershell -Command '& "./build/bin/The Order 1886.exe" --project-root ".."'
```

Run from this directory. `prebuild` copies the canonical official artwork without modifying it. Source development uses the worker at `launcher/order1886_worker.py`; portable builds use `bin/order1886-worker.exe` and need no separately installed Python.

The worker owns validation and atomic settings writes. Its JSON-lines v1 allowlist supports state/settings, sessions, saves, shader cache, mods, Steam and shortcuts. Stdout carries only protocol messages; native output remains in durable session logs. The Go process invokes arguments directly and keeps settings/events separate from renderer capability.

## Portable package

From the repository root:

```powershell
rtk proxy powershell -NoProfile -File packaging/windows/order1886-go-build.ps1 -LegacyPackage "<verified portable package folder>" -Python "<build Python with PyInstaller>"
```

The builder produces a separate preview under `out/order1886-go-package/<UTC timestamp>/The Order 1886`. It is **Go only**: the previous Python GUI is no longer shipped, and an installation that still contains `The Order 1886 Legacy.exe` loses that file during the first update. Both normal and direct-play executable names are preserved, the dedicated native runtime and worker are included, the manifest advertises `order1886-update-2`, and relocated smoke checks run with a restricted PATH.

Windows needs WebView2. Startup was checked on the development machine with WebView2 installed; clean-machine missing-runtime and offline-install qualification remain open. Linux's existing preview is unchanged.

## Current boundaries



Updates check the selected channel, verify the GitHub asset, receipt, source, runtime and full file manifest, download into a private stage and replace only manifest-owned files. The replacement runs from a copy of the launcher before any window or worker exists, holds the installation and player-session locks, and writes a journal first; an interrupted update is recovered at startup and its previous payload is retained for rollback. Player saves, settings, unknown keys, mods and patches are never rewritten. `automatic_updates` is a startup check only and never installs without a click. HTILE metadata adaptation stays off unless the player opts in with a runtime that declares it.



## Engineering workspace

Started without `--project-root`, the exe looks upwards from its own folder for a worker (`launcher-go\build\bin` and the workspace top both find this source tree). Inside a workspace that has `releases\` and `engineering\` it then uses `engineering\tools\python\Scripts\python.exe`, `engineering\tools\msys64` (`MSYS2_ROOT`, `ucrt64\bin` and `clang64\bin` on `PATH`), the player state `engineering\runs\states\preview-837f238` and that profile's driver shader cache, and starts from the tested 4K settings of `Play-Preview.cmd`.

The Home page chooses the Development build (`out\`) or a local release. A release is started with its own `Play-*.cmd`; nothing under `releases\` is written, and its settings are fixed by that script.

Each setting is marked "Applies now" or "Needs restart". Live ones reach a runtime whose `runtime-build.json` declares `live_controls`, through `live-tuning.txt` (ambient occlusion, `vk_order_ao.cpp`) and `live-settings.txt` (`ps4_settings.cpp`, `PollLive`) in the state folder. Add a setting to `LIVE_KEYS` in `scripts/order1886_live.py` only after tracing where the running game reads it again. The frame rate shown beside the `nvidia-smi` readings is the runtime's own `Frame stats` log line, which it prints with Record performance data on.
