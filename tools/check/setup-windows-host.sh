#!/usr/bin/env bash
# One-time setup of a native Windows build host for check-all.sh, driven from
# that machine's WSL through interop. Visual Studio 2026 with the C++ workload
# must already be installed (its license is the owner's to accept). Run:
#   ssh <wsl-host> 'bash -s -- <win-root> <qt-version> <cargo-about-version> <vcpkg-baseline> <rust-version>' \
#     < tools/check/setup-windows-host.sh
# <win-root> is a Windows path such as 'D:\Cascadia\oom-check'. Idempotent.
set -euo pipefail
win_root=$1 qt_version=$2 cargo_about_version=$3 vcpkg_baseline=$4 rust_version=$5
root=$(wslpath -u "$win_root")
ps=/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe
export PATH=$HOME/.local/bin:$PATH
mkdir -p "$root/downloads"
cd "$root"

vsw="/mnt/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
# Windows programs started through interop read stdin, which is this script
# when it is fed over SSH: give every one of them </dev/null.
vs=$("$vsw" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath </dev/null | tr -d '\r')
[[ -n "$vs" ]] || { echo "Visual Studio with the C++ workload is required"; exit 1; }
git_win="$vs\\Common7\\IDE\\CommonExtensions\\Microsoft\\TeamFoundation\\Team Explorer\\Git\\cmd"

fetch() {  # url file
  [[ -s "downloads/$2" ]] || curl -fsSL -o "downloads/$2" "$1" </dev/null
}

echo "== CMake 4.4.2"
if [[ ! -x cmake/bin/cmake.exe ]]; then
  fetch https://github.com/Kitware/CMake/releases/download/v4.4.2/cmake-4.4.2-windows-x86_64.zip cmake.zip
  rm -rf cmake cmake-4.4.2-windows-x86_64 && python3 -m zipfile -e downloads/cmake.zip . && mv cmake-4.4.2-windows-x86_64 cmake
fi

echo "== Doxygen"
if [[ ! -f doxygen/doxygen.exe ]]; then
  fetch https://github.com/doxygen/doxygen/releases/download/Release_1_18_0/doxygen-1.18.0.windows.x64.bin.zip doxygen.zip
  mkdir -p doxygen && python3 -m zipfile -e downloads/doxygen.zip doxygen
fi

echo "== Qt $qt_version (msvc2022_64)"
if [[ ! -d "Qt/$qt_version/msvc2022_64" ]]; then
  uv tool run --quiet --from aqtinstall aqt install-qt windows desktop "$qt_version" win64_msvc2022_64 \
    -m qtimageformats qtpositioning qtsensors qtserialport qtconnectivity -O "$root/Qt" </dev/null
fi

echo "== Rust $rust_version (MSVC host)"
export WSLENV="RUSTUP_HOME/p:CARGO_HOME/p${WSLENV:+:$WSLENV}"
export RUSTUP_HOME="$root/rustup" CARGO_HOME="$root/cargo"
if [[ ! -f cargo/bin/rustup.exe ]]; then
  fetch https://static.rust-lang.org/rustup/dist/x86_64-pc-windows-msvc/rustup-init.exe rustup-init.exe
  ./downloads/rustup-init.exe -y --no-modify-path --profile minimal \
    --default-host x86_64-pc-windows-msvc --default-toolchain "$rust_version" </dev/null | tr -d '\r' | tail -2
fi
./cargo/bin/rustup.exe toolchain install "$rust_version" --profile minimal --component clippy,rustfmt </dev/null | tr -d '\r' | tail -1
if ! ./cargo-about/bin/cargo-about.exe --version </dev/null 2>/dev/null | tr -d '\r' | grep -qx "cargo-about $cargo_about_version"; then
  # cargo needs the MSVC linker: run it inside the Visual Studio environment.
  "$ps" -NoProfile -Command "
    \$env:RUSTUP_HOME='$win_root\\rustup'; \$env:CARGO_HOME='$win_root\\cargo'
    cmd /c '\"$vs\\VC\\Auxiliary\\Build\\vcvars64.bat\" >nul && \"$win_root\\cargo\\bin\\cargo.exe\" +$rust_version install cargo-about --version $cargo_about_version --locked --features cli --root \"$win_root\\cargo-about\"'
    exit \$LASTEXITCODE" </dev/null | tr -d '\r' | tail -3
fi

echo "== vcpkg $vcpkg_baseline"
"$ps" -NoProfile -Command "
  \$env:PATH = '$git_win;' + \$env:PATH
  if (-not (Test-Path '$win_root\\vcpkg\\.git')) { git clone --quiet https://github.com/microsoft/vcpkg.git '$win_root\\vcpkg' }
  git -C '$win_root\\vcpkg' fetch --quiet origin
  git -C '$win_root\\vcpkg' checkout --quiet --detach $vcpkg_baseline
  if (-not (Test-Path '$win_root\\vcpkg\\vcpkg.exe')) { & '$win_root\\vcpkg\\bootstrap-vcpkg.bat' -disableMetrics | Out-Null }
  exit \$LASTEXITCODE" </dev/null | tr -d '\r' | tail -3
mkdir -p vcpkg-cache

cat > env.ps1 <<EOF
\$env:RUSTUP_HOME = '$win_root\\rustup'
\$env:CARGO_HOME = '$win_root\\cargo'
\$env:VCPKG_ROOT = '$win_root\\vcpkg'
\$env:VCPKG_DEFAULT_BINARY_CACHE = '$win_root\\vcpkg-cache'
\$env:CMAKE_PREFIX_PATH = '$win_root\\Qt\\$qt_version\\msvc2022_64'
\$env:PATH = '$win_root\\cmake\\bin;$win_root\\doxygen;$win_root\\cargo\\bin;$win_root\\cargo-about\\bin;$win_root\\Qt\\$qt_version\\msvc2022_64\\bin;$git_win;' + \$env:PATH
EOF
echo "== done: $win_root\\env.ps1"
