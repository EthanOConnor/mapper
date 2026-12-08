# Native Windows build and test, started by check-host.sh through WSL interop.
# check-all.sh copies it to <Root>. <Root> holds relay.git, src\ and the
# toolchain that setup-windows-host.sh installs (env.ps1 sets the paths).
# check-host.sh passes the pins of the commit under test: the vcpkg baseline,
# the Qt directory and a build directory keyed by those pins.
param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$Sha,
    [Parameter(Mandatory = $true)][string]$Baseline,
    [Parameter(Mandatory = $true)][string]$QtDir,
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [string]$CMakeDir = '',
    # Comma-separated subset of build,package,test (see check-host.sh).
    [string]$Steps = 'build,test'
)
$ErrorActionPreference = 'Continue'
$src = Join-Path $Root 'src'
$Relay = Join-Path $Root 'relay.git'
. (Join-Path $Root 'env.ps1')  # git, cmake etc. for the steps below

# Move vcpkg to the commit's baseline.
$stamp = Join-Path $env:VCPKG_ROOT '.mapper-baseline'
if (-not ((Test-Path $stamp) -and ((Get-Content $stamp -Raw).Trim() -eq $Baseline))) {
    Write-Output "check-host: moving vcpkg to $Baseline"
    git -C $env:VCPKG_ROOT cat-file -e "$Baseline^{commit}" 2>$null
    if ($LASTEXITCODE) { git -C $env:VCPKG_ROOT fetch --quiet origin }
    git -C $env:VCPKG_ROOT checkout --quiet --detach $Baseline; if ($LASTEXITCODE) { exit 1 }
    & (Join-Path $env:VCPKG_ROOT 'bootstrap-vcpkg.bat') -disableMetrics | Out-Null; if ($LASTEXITCODE) { exit 1 }
    Set-Content -Path $stamp -Value $Baseline
}

# Check out the committed bytes, as on Linux and macOS. With Git for Windows'
# default core.autocrlf=true, files without an eol attribute (e.g. the .ts
# translations that symbol_set_t regenerates) came out with CRLF, and the
# tests' LF rewrites then showed up as modified tracked files.
if (-not (Test-Path (Join-Path $src '.git'))) { git -c core.autocrlf=false clone --quiet $Relay $src }
Set-Location $src
if ((git config core.autocrlf) -ne 'false') {
    git config core.autocrlf false
    git rm -r --cached --quiet . ; git reset --quiet --hard
}
# Each run pushes its own ref (see check-host.sh); tracked-file edits in this
# check-only clone come from builds or tests, so checkout overwrites them.
git fetch --quiet $Relay "refs/check/$Sha"; if ($LASTEXITCODE) { exit 1 }
git checkout --quiet --force --detach $Sha; if ($LASTEXITCODE) { exit 1 }

# Load the MSVC environment for this process.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}
# vcvars sets VCPKG_ROOT to Visual Studio's bundled vcpkg: apply ours again.
. (Join-Path $Root 'env.ps1')
# The commit's Qt version.
$env:CMAKE_PREFIX_PATH = $QtDir
$env:PATH = (Join-Path $QtDir 'bin') + ';' + $env:PATH
# The commit's CMake version, if check-host.sh provided one.
if ($CMakeDir -and (Test-Path (Join-Path $CMakeDir 'bin\cmake.exe'))) { $env:PATH = (Join-Path $CMakeDir 'bin') + ';' + $env:PATH }

# Windows never presents to windows on a locked desktop (LogonUI showing).
# Skip only the tests that need a visible window, and say so.
if (Get-Process LogonUI -ErrorAction SilentlyContinue) {
    $env:MAPPER_TEST_SKIP_ONSCREEN = '1'
    Write-Output 'check-host: on-screen tests skipped: the console screen is locked'
}

$jobs = [Math]::Max(2, [Environment]::ProcessorCount / 2)
$env:CMAKE_BUILD_PARALLEL_LEVEL = $jobs
# A configure against another vcpkg root (e.g. Visual Studio's bundled one)
# stays cached; start that build directory over.
$cache = Join-Path $BuildDir 'CMakeCache.txt'
if ((Test-Path $cache) -and -not (Select-String -Path $cache -SimpleMatch -Quiet ("Z_VCPKG_ROOT_DIR:INTERNAL=" + ($env:VCPKG_ROOT -replace '\\', '/')))) {
    Remove-Item -Recurse -Force $BuildDir
}
New-Item -ItemType Directory -Force $BuildDir | Out-Null
(Get-Item $BuildDir).LastWriteTime = Get-Date
cmake --preset ci-windows -B $BuildDir; if ($LASTEXITCODE) { exit 1 }
cmake --build $BuildDir --config Release; if ($LASTEXITCODE) { exit 1 }
$stepList = $Steps -split ','
if ($stepList -contains 'package') {
    # As CI: the software GPU runtime that the tests use must not ship. Move
    # it aside while CPack runs, so later test runs in this tree still have it.
    $warp = Join-Path $BuildDir 'test\Release\d3d10warp.dll'
    $warpAside = "$warp.aside"
    if (Test-Path $warp) { Move-Item -Force $warp $warpAside }
    Get-ChildItem -Path (Join-Path $BuildDir 'OpenOrienteering-Mapper-*.zip') -ErrorAction SilentlyContinue | Remove-Item -Force
    cmake --build $BuildDir --config Release --target package
    $packageStatus = $LASTEXITCODE
    if (Test-Path $warpAside) { Move-Item -Force $warpAside $warp }
    if ($packageStatus) { exit 1 }
}
if ($stepList -contains 'test') {
    ctest --test-dir $BuildDir -C Release --output-on-failure --parallel 4; if ($LASTEXITCODE) { exit 1 }
    if (git status --porcelain --untracked-files=no) { Write-Output 'check-windows: tests modified tracked files'; git status --short; git checkout -- .; exit 1 }
}
exit 0
