#!/usr/bin/env bash
# Runs on a build host, fed over SSH by check-all.sh:
#   check-host.sh init <dir>
#   check-host.sh run  <dir> <linux|macos|windows> <sha>
#
# <dir> holds relay.git (bare, receives commits), src/ (checkout), the
# toolchain from the setup-*-host.sh scripts, and the build directories.
#
# The commit under test decides its own pins: the Qt version and modules
# (ci.yml), the vcpkg baseline (vcpkg.json), the Rust toolchain
# (rust-toolchain.toml) and the CMake version (requirements-build.txt). This script installs a missing Qt version, moves
# vcpkg to the baseline, and builds in a directory keyed by those pins, so
# branches with different pins each keep a warm, consistent build tree
# (CMake and Corrosion cache Qt and Rust paths at configure time).
#
# Windows builds run natively through WSL interop (check-windows.ps1); <dir>
# must then be on a Windows drive.

set -uo pipefail
action=$1 dir=${2/#\~/$HOME}
# Non-interactive SSH sessions lack the usual tool paths (Homebrew on macOS).
export PATH=$HOME/.local/bin:$HOME/.cargo/bin:/opt/homebrew/bin:$PATH

case "$action" in
init)
  mkdir -p "$dir"
  [[ -d "$dir/relay.git" ]] || git init --quiet --bare "$dir/relay.git"
  exit 0
  ;;
run) ;;
*) echo "check-host: unknown action $action"; exit 2 ;;
esac

platform=$3 sha=$4
relay="$dir/relay.git"
pin() { git -C "$relay" show "$sha:$1"; }

# Pins of the commit under test.
ci_yml=$(pin .github/workflows/ci.yml) || exit 1
qt_version=$(sed -n 's/^ *QT_VERSION: *"\([^"]*\)".*/\1/p' <<<"$ci_yml" | head -1)
qt_modules=$(sed -n 's/^ *modules: *//p' <<<"$ci_yml" | head -1)
qt_arch=$(awk -v p="ci-$platform" '$0 ~ "preset: "p"$" {f=1} f && /qt-arch:/ {print $2; exit}' <<<"$ci_yml")
baseline=$(pin vcpkg.json | sed -n 's/.*"builtin-baseline": *"\([0-9a-f]*\)".*/\1/p' | head -1)
rust_pin=$(pin rust-toolchain.toml | cksum | cut -d' ' -f1)
cmake_version=$(pin requirements-build.txt | sed -n 's/^cmake==\([0-9.]*\).*/\1/p' | head -1)
[[ -n "$qt_version" && -n "$qt_arch" && -n "$baseline" ]] \
  || { echo "check-host: could not read pins (qt '$qt_version' arch '$qt_arch' baseline '$baseline')"; exit 1; }
key=$(printf '%s %s %s %s' "$qt_version" "$qt_arch" "$baseline" "$rust_pin" | cksum | cut -d' ' -f1)
preset=ci-$platform
build_dir=build/$preset-$key
echo "check-host: Qt $qt_version ($qt_arch), vcpkg $baseline, build $build_dir"

case "$qt_arch" in
  clang_64) qt_subdir=macos ;;
  linux_*) qt_subdir=${qt_arch#linux_} ;;
  win64_*) qt_subdir=${qt_arch#win64_} ;;
  *) qt_subdir=$qt_arch ;;
esac
qt_dir="$dir/Qt/$qt_version/$qt_subdir"
if [[ ! -d "$qt_dir" ]]; then
  echo "check-host: installing Qt $qt_version $qt_arch"
  case "$platform" in linux) aqt_host=linux ;; macos) aqt_host=mac ;; windows) aqt_host=windows ;; esac
  # The released aqtinstall may not know the newest Qt yet: fall back to its git head.
  installed=0
  for from in aqtinstall git+https://github.com/miurahr/aqtinstall; do
    # shellcheck disable=SC2086  # modules are words
    if uv tool run --quiet --from "$from" aqt install-qt "$aqt_host" desktop "$qt_version" "$qt_arch" \
         -m $qt_modules -O "$dir/Qt" </dev/null >/dev/null; then installed=1; break; fi
  done
  ((installed)) || { echo "check-host: Qt installation failed"; exit 1; }
fi

# Keep the three most recently used build trees of this preset.
prune_builds() {  # <src dir>
  (cd "$1/build" 2>/dev/null && ls -1dt "$preset"-* 2>/dev/null | tail -n +4 | while read -r old; do
     echo "check-host: removing old build tree build/$old"; rm -rf "$old"; done)
  rm -rf "$1/build/$preset"  # unkeyed tree from before keyed builds
}

if [[ "$platform" == windows ]]; then
  root_win=$(wslpath -w "$dir") || exit 1
  cmake_dir="$dir/cmake-$cmake_version"
  if [[ -n "$cmake_version" && ! -x "$cmake_dir/bin/cmake.exe" ]]; then
    echo "check-host: installing CMake $cmake_version for Windows"
    zip="$dir/downloads/cmake-$cmake_version.zip"
    mkdir -p "$dir/downloads"
    curl -fsSL -o "$zip" "https://github.com/Kitware/CMake/releases/download/v$cmake_version/cmake-$cmake_version-windows-x86_64.zip" </dev/null \
      && (cd "$dir" && python3 -m zipfile -e "$zip" . && mv "cmake-$cmake_version-windows-x86_64" "cmake-$cmake_version") \
      || { echo "check-host: CMake installation failed"; exit 1; }
  fi
  prune_builds "$dir/src"
  /mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe -NoProfile -ExecutionPolicy Bypass \
    -File "$root_win\\check-windows.ps1" -Root "$root_win" -Sha "$sha" -Baseline "$baseline" \
    -QtDir "$(wslpath -w "$qt_dir")" -BuildDir "$build_dir" \
    -CMakeDir "$(wslpath -w "$dir/cmake-$cmake_version")" </dev/null | tr -d '\r'
  exit "${PIPESTATUS[0]}"
fi

# Linux and macOS.
[[ -f "$dir/env.sh" ]] && source "$dir/env.sh"  # from setup-*-host.sh
export CMAKE_PREFIX_PATH="$qt_dir" PATH="$qt_dir/bin:$PATH"
if [[ -n "$cmake_version" && "$(cmake --version 2>/dev/null | head -1)" != "cmake version $cmake_version" ]]; then
  echo "check-host: installing CMake $cmake_version"
  uv pip install --quiet --python "$dir/tools/bin/python" "cmake==$cmake_version" </dev/null \
    || { echo "check-host: CMake installation failed"; exit 1; }
fi

vcpkg="${VCPKG_ROOT:-$dir/vcpkg}"
if [[ "$(cat "$vcpkg/.mapper-baseline" 2>/dev/null)" != "$baseline" ]]; then
  echo "check-host: moving vcpkg to $baseline"
  git -C "$vcpkg" cat-file -e "$baseline^{commit}" 2>/dev/null || git -C "$vcpkg" fetch --quiet origin </dev/null
  git -C "$vcpkg" checkout --quiet --detach "$baseline" || exit 1
  "$vcpkg/bootstrap-vcpkg.sh" -disableMetrics </dev/null >/dev/null || exit 1
  echo "$baseline" > "$vcpkg/.mapper-baseline"
fi

[[ -d "$dir/src/.git" ]] || git clone --quiet "$relay" "$dir/src" || exit 1
cd "$dir/src" || exit 1
git fetch --quiet origin refs/check/head || exit 1
git checkout --quiet --detach "$sha" || exit 1
prune_builds "$dir/src"
mkdir -p "$build_dir" && touch "$build_dir"

cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu)
# Lower priority: these machines also run rating-pool, GPU and household jobs.
export CMAKE_BUILD_PARALLEL_LEVEL=${CHECK_JOBS:-$(( cores / 2 ))}
run_tests=(ctest --test-dir "$build_dir" --output-on-failure --parallel "${CHECK_JOBS:-4}")
if [[ "$platform" == linux ]]; then
  run_tests=(xvfb-run --auto-servernum "${run_tests[@]}")
  # Qt print support asks CUPS for the default printer; on a host whose CUPS
  # client points at an unreachable server, that blocks for minutes in
  # connect(). The tests need no printer: fail fast, as on CI runners.
  export CUPS_SERVER=/nonexistent/mapper-check-cups.sock
fi
# (Not "ioreg | grep -q": with pipefail, grep's early exit fails the pipeline.)
if [[ "$platform" == macos && "$(ioreg -l -w0 2>/dev/null)" == *'"CGSSessionScreenIsLocked"=Yes'* ]]; then
  # macOS never presents windows on a locked console. Skip only the tests
  # that need a visible window, and say so in the summary.
  export MAPPER_TEST_SKIP_ONSCREEN=1
  echo "check-host: on-screen tests skipped: the console screen is locked"
fi
nice -n 10 cmake --preset "$preset" -B "$build_dir" || exit 1
nice -n 10 cmake --build "$build_dir" || exit 1
nice -n 10 "${run_tests[@]}" || exit 1
[[ -z "$(git status --porcelain --untracked-files=no)" ]] \
  || { echo "check-host: tests modified tracked files"; git status --short; git checkout -- .; exit 1; }
