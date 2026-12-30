<#
Builds the runtime, the DLSS and FSR libraries, the F10 menu and the launcher, then
assembles the portable folder in ..\local\dist\TheOrder1886-Portable.
Nothing is written into the repository: the sources are copied to ..\local\work and
built there. Runtime libraries the user downloads go in ..\local\runtimes.

    powershell -NoProfile -File tools\build.ps1 [-Test] [-DebugMode]

-Test       runs the engine, menu and launcher tests.
-DebugMode  adds configs\debug-mode (keeps prepared shaders across rebuilds).
The game is not part of this repository: copy your own TheOrder1886PKG folder into
the assembled folder before playing.
#>
param([switch]$Test, [switch]$DebugMode)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$local = if ($env:ORDER_LOCAL) { $env:ORDER_LOCAL } else { Join-Path (Split-Path -Parent $repo) 'local' }
$tc = Join-Path $local 'toolchain'
$work = Join-Path $local 'work'
$msys = Join-Path $tc 'msys64'
$node = (Get-ChildItem -LiteralPath $tc -Directory -Filter 'node-v*' | Select-Object -First 1).FullName
if (-not (Test-Path "$msys\usr\bin\bash.exe") -or -not $node) { throw 'Run tools\setup-toolchain.ps1 first.' }
function Assert-Ok([string]$What) { if ($LASTEXITCODE) { throw "$What failed (exit $LASTEXITCODE)." } }

$git = (Get-Command git -ErrorAction SilentlyContinue).Source
if (-not $git) { $git = 'C:\Program Files\Git\cmd\git.exe' }
$cmake = Get-ChildItem -LiteralPath $tc -Directory -Filter 'cmake-*' | Select-Object -First 1
if (-not $cmake) { throw 'Run tools\setup-toolchain.ps1 first.' }

# Copy the sources to the work folder, keeping the earlier build output there.
$outputDirs = 'out', 'launcher-tauri\target', 'launcher-tauri\launcher\node_modules', 'launcher-tauri\launcher\dist',
    'launcher-tauri\launcher\.pnpm-store', 'launcher-tauri\launcher\src-tauri\target', 'launcher-tauri\launcher\src-tauri\gen'
$skip = @("$repo\.git") + @($outputDirs | ForEach-Object { "$work\$_"; "$repo\$_" })
& robocopy $repo $work /MIR /R:1 /W:1 /NFL /NDL /NJH /NJS /NP /XD @skip /XF .git | Out-Null
if ($LASTEXITCODE -ge 8) { throw "Copying the sources failed (robocopy $LASTEXITCODE)." }
# Git in the work folder reads the repository's history (the runtime records its source revision).
$gitDir = (& $git -C $repo rev-parse --absolute-git-dir)
[IO.File]::WriteAllText("$work\.git", "gitdir: $gitDir`n")

$env:RUSTUP_HOME = Join-Path $tc 'rustup'
$env:CARGO_HOME = Join-Path $tc 'cargo'
$env:VULKAN_SDK = (Join-Path $work 'third-party\VulkanSDK-1.4.363.1').Replace('\', '/')
$env:MSYS2_ROOT = $msys.Replace('\', '/')
$env:ORDER1886_IDENTITY_GIT = $git
$env:PYTHONDONTWRITEBYTECODE = '1'
$basePath = $env:PATH

# 1. Runtime, GPU library and FSR 3.1 provider (MSYS2 CLANG64).
$env:PATH = "$msys\clang64\bin;$msys\usr\bin;$(Split-Path -Parent $git);$basePath"
$env:MSYSTEM = 'CLANG64'
$env:CHERE_INVOKING = '1'
Push-Location $work
try {
    $flag = if ($Test) { '--test' } else { '' }
    & "$msys\usr\bin\bash.exe" -c "./build.sh $flag"
    Assert-Ok 'Runtime build'
} finally { Pop-Location; $env:MSYSTEM = $null }

# 2. DLSS libraries (Visual Studio).
$env:PATH = "$($cmake.FullName)\bin;$basePath"
& powershell -NoProfile -ExecutionPolicy Bypass -File "$work\gpu\dlss_bridge\build.ps1" `
    -VulkanInclude "$env:VULKAN_SDK/include"
Assert-Ok 'DLSS build'

# 3. F10 menu and launcher (Rust + Tauri).
$env:PATH = "$env:CARGO_HOME\bin;$node;$basePath"
$launcher = Join-Path $work 'launcher-tauri'
Push-Location $launcher
try {
    & cargo build --locked --release -p order-menu; Assert-Ok 'Menu build'
    if ($Test) { & cargo test --locked -p order-menu -p order-settings; Assert-Ok 'Menu tests' }
    Set-Location "$launcher\launcher"
    & pnpm install --frozen-lockfile; Assert-Ok 'pnpm install'
    if ($Test) { & pnpm test; Assert-Ok 'Launcher tests' }
    & pnpm build; Assert-Ok 'Launcher pages'
    & cargo build --locked --release --manifest-path src-tauri\Cargo.toml --bin order-launcher --features order-portable
    Assert-Ok 'Launcher build'
} finally { Pop-Location; $env:PATH = $basePath }

# 4. Assemble the portable folder.
$dist = Join-Path $local 'dist\TheOrder1886-Portable'
New-Item -ItemType Directory -Force -Path "$dist\bin", "$dist\configs" | Out-Null
Copy-Item -Path "$work\portable\*" -Destination $dist -Recurse -Force
$outputs = @{
    "$work\out\order1886-runtime.exe"                               = 'bin\order1886-runtime.exe'
    "$work\out\runtime-build.json"                                  = 'bin\runtime-build.json'
    "$work\out\order1886_fsr3.dll"                                  = 'bin\order1886_fsr3.dll'
    "$work\out\dlss-bridge\Release\order1886_dlss.dll"              = 'bin\order1886_dlss.dll'
    "$work\out\dlss-bridge\Release\order1886_nvngx.dll"             = 'bin\order1886_nvngx.dll'
    "$work\out\dlss-bridge\Release\nvngx_dlss.dll"                  = 'bin\nvngx_dlss.dll'
    "$work\out\dlss-bridge\Release\nvngx_dlssg.dll"                 = 'bin\nvngx_dlssg.dll'
    "$launcher\target\release\order_menu.dll"                       = 'bin\order_menu.dll'
    "$launcher\launcher\src-tauri\target\release\order-launcher.exe" = 'The Order 1886.exe'
}
foreach ($item in $outputs.GetEnumerator()) {
    Copy-Item -LiteralPath $item.Key -Destination (Join-Path $dist $item.Value) -Force
}
# NVIDIA publishes no download for the Frame Warp library. A copy you already have is used.
$warp = Join-Path $local 'nvidia\nvngx_latewarp.dll'
if (Test-Path -LiteralPath $warp) { Copy-Item -LiteralPath $warp -Destination "$dist\bin" -Force }
if (Test-Path "$local\runtimes") { Copy-Item -Path "$local\runtimes" -Destination $dist -Recurse -Force }
if ($DebugMode) { New-Item -ItemType File -Force -Path "$dist\configs\debug-mode" | Out-Null }

$manifest = Get-Content -LiteralPath "$PSScriptRoot\toolchain\reference-manifest.json" -Raw | ConvertFrom-Json
$paths = @($manifest.files.path) + @($outputs.Values | ForEach-Object { $_.Replace('\', '/') }) | Sort-Object -Unique
$manifest.files = @(foreach ($path in $paths) {
    $full = Join-Path $dist $path
    if (Test-Path -LiteralPath $full) {
        [ordered]@{ path = $path; sha256 = (Get-FileHash -LiteralPath $full).Hash.ToLowerInvariant() }
    }
})
$manifest.runtime_sha256 = (Get-FileHash -LiteralPath "$dist\bin\order1886-runtime.exe").Hash.ToLowerInvariant()
$manifest.runtime_build = Get-Content -LiteralPath "$dist\bin\runtime-build.json" -Raw | ConvertFrom-Json
$manifest.built_utc = (Get-Date).ToUniversalTime().ToString('o')
[IO.File]::WriteAllText("$dist\package-manifest.json", ($manifest | ConvertTo-Json -Depth 12))
Write-Host "Portable folder ready: $dist"
