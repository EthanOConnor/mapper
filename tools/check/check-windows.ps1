# Native Windows build and test for check-host.sh, copied to <Root> by
# setup-windows-host.sh. <Root> holds relay.git, src\ and the toolchain that
# setup-windows-host.sh installs (env.ps1 sets the paths).
param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$Sha
)
$ErrorActionPreference = 'Continue'
$src = Join-Path $Root 'src'
$Relay = Join-Path $Root 'relay.git'
. (Join-Path $Root 'env.ps1')  # git, cmake etc. for the steps below

if (-not (Test-Path (Join-Path $src '.git'))) { git clone --quiet $Relay $src }
Set-Location $src
git fetch --quiet $Relay refs/check/head
git checkout --quiet --detach $Sha

# Load the MSVC environment for this process.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}

# vcvars sets VCPKG_ROOT to Visual Studio's bundled vcpkg: apply ours again.
. (Join-Path $Root 'env.ps1')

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
$cache = 'build\ci-windows\CMakeCache.txt'
if ((Test-Path $cache) -and -not (Select-String -Path $cache -SimpleMatch -Quiet ("Z_VCPKG_ROOT_DIR:INTERNAL=" + ($env:VCPKG_ROOT -replace '\\', '/')))) {
    Remove-Item -Recurse -Force 'build\ci-windows'
}
# Configure every time: cheap when nothing changed, and it recovers from a
# failed earlier configure.
cmake --preset ci-windows; if ($LASTEXITCODE) { exit 1 }
cmake --build --preset ci-windows; if ($LASTEXITCODE) { exit 1 }
ctest --preset ci-windows --output-on-failure --parallel 4; if ($LASTEXITCODE) { exit 1 }
if (git status --porcelain --untracked-files=no) { Write-Output 'check-windows: tests modified tracked files'; git status --short; git checkout -- .; exit 1 }
exit 0
