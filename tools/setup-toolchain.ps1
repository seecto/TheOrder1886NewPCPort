<#
Prepares everything needed to build the engine, the runtime and the launcher.
Downloads go into ..\local\toolchain, beside the repository (or $env:ORDER_LOCAL). Only the Visual Studio 2022
C++ Build Tools and Git are installed for the whole PC (by winget, if missing).

    powershell -NoProfile -File tools\setup-toolchain.ps1
#>
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$repo = Split-Path -Parent $PSScriptRoot
$local = if ($env:ORDER_LOCAL) { $env:ORDER_LOCAL } else { Join-Path (Split-Path -Parent $repo) 'local' }
$tc = Join-Path $local 'toolchain'
$downloads = Join-Path $tc 'downloads'
New-Item -ItemType Directory -Force -Path $downloads | Out-Null

$RustVersion = '1.98.1'
$NodeVersion = '26.14.0'
$PnpmVersion = '10'
$CmakeVersion = '4.5.1'

function Get-Download([string]$Url, [string]$Name) {
    $path = Join-Path $downloads $Name
    if (-not (Test-Path -LiteralPath $path)) {
        Write-Host "Downloading $Url"
        & "$env:SystemRoot\System32\curl.exe" -fL --silent --show-error --retry 5 --retry-all-errors -o "$path.part" $Url
        Assert-Ok "Download of $Url"
        Move-Item -LiteralPath "$path.part" -Destination $path
    }
    return $path
}
function Assert-Ok([string]$What) { if ($LASTEXITCODE) { throw "$What failed (exit $LASTEXITCODE)." } }

# 1. Git and the Visual Studio C++ tools (Rust's linker and the DLSS DLLs need them).
if (-not (Get-Command git -ErrorAction SilentlyContinue) -and -not (Test-Path 'C:\Program Files\Git\cmd\git.exe')) {
    winget install --id Git.Git -e --accept-source-agreements --accept-package-agreements
    Assert-Ok 'Git installation'
}
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = if (Test-Path $vswhere) {
    & $vswhere -products * -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (-not $vs) {
    winget install --id Microsoft.VisualStudio.2022.BuildTools -e --accept-source-agreements --accept-package-agreements `
        --override '--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended'
    Assert-Ok 'Visual Studio Build Tools installation'
}

# 2. MSYS2 with the exact CLANG64 packages the released binaries were built with.
$msys = Join-Path $tc 'msys64'
if (-not (Test-Path "$msys\usr\bin\bash.exe")) {
    $sfx = Get-Download 'https://github.com/msys2/msys2-installer/releases/latest/download/msys2-base-x86_64-latest.sfx.exe' 'msys2-base.sfx.exe'
    & $sfx -y "-o$tc" | Out-Null
    Assert-Ok 'MSYS2 extraction'
}
$bash = "$msys\usr\bin\bash.exe"
$env:MSYSTEM = 'CLANG64'
$env:CHERE_INVOKING = '1'
& $bash -lc 'true'; Assert-Ok 'MSYS2 first start'
& $bash -lc 'test -f /etc/pacman.d/gnupg/trustdb.gpg || { pacman-key --init && pacman-key --populate msys2; }'
Assert-Ok 'MSYS2 keyring'
& $bash -lc 'pacman -Sy --noconfirm --needed git patch diffutils'; Assert-Ok 'MSYS2 base packages'
& $bash "$PSScriptRoot\toolchain\install-packages.sh".Replace('\', '/')
Assert-Ok 'Pinned MSYS2 packages'

# 3. Rust, kept inside the repository.
$env:RUSTUP_HOME = Join-Path $tc 'rustup'
$env:CARGO_HOME = Join-Path $tc 'cargo'
if (-not (Test-Path "$env:CARGO_HOME\bin\cargo.exe")) {
    $init = Get-Download 'https://static.rust-lang.org/rustup/dist/x86_64-pc-windows-msvc/rustup-init.exe' 'rustup-init.exe'
    & $init -y --no-modify-path --default-toolchain $RustVersion --profile minimal
    Assert-Ok 'Rust installation'
}

# 4. Node and pnpm for the launcher's web pages.
$node = Join-Path $tc "node-v$NodeVersion-win-x64"
if (-not (Test-Path "$node\node.exe")) {
    $zip = Get-Download "https://nodejs.org/dist/v$NodeVersion/node-v$NodeVersion-win-x64.zip" "node-v$NodeVersion.zip"
    Expand-Archive -LiteralPath $zip -DestinationPath $tc -Force
}
if (-not (Test-Path "$node\pnpm.cmd")) {
    $env:PATH = "$node;$env:PATH"
    & "$node\npm.cmd" install --global --prefix $node "pnpm@$PnpmVersion"
    Assert-Ok 'pnpm installation'
}

# 5. CMake for the Visual Studio build of the DLSS libraries.
if (-not (Test-Path "$tc\cmake-$CmakeVersion-windows-x86_64\bin\cmake.exe")) {
    $zip = Get-Download "https://github.com/Kitware/CMake/releases/download/v$CmakeVersion/cmake-$CmakeVersion-windows-x86_64.zip" "cmake-$CmakeVersion.zip"
    Expand-Archive -LiteralPath $zip -DestinationPath $tc -Force
}

# Stop the MSYS2 key agent, so the toolchain folder is not left locked.
& $bash -lc 'gpgconf --homedir /etc/pacman.d/gnupg --kill all'

Write-Host 'Toolchain ready. Build with: powershell -NoProfile -File tools\build.ps1'
