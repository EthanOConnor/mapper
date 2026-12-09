#!/usr/bin/env bash
# Runs on a build host, fed over SSH by check-all.sh:
#   check-host.sh init <dir>
#   check-host.sh run  <dir> <linux|macos|windows|android|ios> <sha> [steps]
#
# <steps> is a comma-separated subset of build,package,test (default
# build,test). "package" runs CPack in the same tree and prints the package
# path as "check-host: artifact <path>"; deliver.sh uses it. Runs on one host
# are serialized by a lock in <dir>, so a delivery and a check never share the
# build tree at the same time.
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
# android builds the ci-android preset (an APK, no tests) on a Linux or macOS
# host that has the Android SDK with the pinned NDK and a JDK 21. ios builds
# an unsigned device app (ios-release preset, as CI) on a Mac with Xcode and
# zips it; deliver.sh signs it on the Mac the phone is paired with.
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

platform=$3 sha=$4 steps=${5:-build,test}
has_step() { [[ ",$steps," == *",$1,"* ]]; }
relay="$dir/relay.git"

# One run at a time per host directory. A lock left by a run that died is
# taken over once its process is gone.
lock="$dir/.check-lock"
until mkdir "$lock" 2>/dev/null; do
  holder=$(cat "$lock/pid" 2>/dev/null)
  if [[ -n "$holder" ]] && ! kill -0 "$holder" 2>/dev/null; then
    echo "check-host: taking over the lock of finished run $holder"; rm -rf "$lock"; continue
  fi
  [[ -n "${waited:-}" ]] || { echo "check-host: waiting for another run on this host (pid ${holder:-?})"; waited=1; }
  sleep 5
done
echo $$ > "$lock/pid"
trap 'rm -rf "$lock"' EXIT

# The package of this run, if any (the newest CPack output in the tree).
report_artifact() {
  has_step package || return 0
  local artifact
  artifact=$(ls -1t "$dir/src/$build_dir"/OpenOrienteering-Mapper-*.{zip,dmg,tar.gz} \
    "$dir/src/$build_dir"/src/android-build/Mapper.apk "$dir/src/$build_dir"/Mapper-ios-unsigned.zip \
    2>/dev/null | head -1)
  [[ -n "$artifact" ]] || { echo "check-host: no package found in $build_dir"; return 1; }
  echo "check-host: artifact $artifact"
}
pin() { git -C "$relay" show "$sha:$1"; }
# Rust targets go to the toolchain the commit pins, not rustup's default.
add_rust_target() {
  local toolchain
  toolchain=$(pin rust-toolchain.toml 2>/dev/null | sed -n 's/^channel *= *"\(.*\)"/\1/p')
  rustup target add ${toolchain:+--toolchain "$toolchain"} "$1" </dev/null >/dev/null 2>&1 \
    || { echo "check-host: could not add the Rust $1 target${toolchain:+ for $toolchain}"; exit 1; }
}

# Pins of the commit under test.
ci_yml=$(pin .github/workflows/ci.yml) || exit 1
qt_version=$(sed -n 's/^ *QT_VERSION: *"\([^"]*\)".*/\1/p' <<<"$ci_yml" | head -1)
qt_modules=$(sed -n 's/^ *modules: *//p' <<<"$ci_yml" | head -1)
qt_arch=$(awk -v p="ci-$platform" '$0 ~ "preset: "p"$" {f=1} f && /qt-arch:/ {print $2; exit}' <<<"$ci_yml")
baseline=$(pin vcpkg.json | sed -n 's/.*"builtin-baseline": *"\([0-9a-f]*\)".*/\1/p' | head -1)
rust_pin=$(pin rust-toolchain.toml | cksum | cut -d' ' -f1)
cmake_version=$(pin requirements-build.txt | sed -n 's/^cmake==\([0-9.]*\).*/\1/p' | head -1)
ndk_version=""
aqt_source=$(sed -n 's/^ *AQT_SOURCE: *"\([^"]*\)".*/\1/p' <<<"$ci_yml" | head -1)
if [[ "$platform" == android ]]; then
  qt_version=$(sed -n 's/^ *ANDROID_QT_VERSION: *"\([^"]*\)".*/\1/p' <<<"$ci_yml" | head -1)
  qt_modules=$(awk '/target: android/ {f=1} f && /modules:/ {sub(/^ *modules: */, ""); print; exit}' <<<"$ci_yml")
  qt_arch=android_arm64_v8a
  ndk_version=$(sed -n 's/.*"ndk;\([0-9.]*\)".*/\1/p' <<<"$ci_yml" | head -1)
elif [[ "$platform" == ios ]]; then
  qt_version=$(sed -n 's/^ *IOS_QT_VERSION: *"\([^"]*\)".*/\1/p' <<<"$ci_yml" | head -1)
  qt_modules=$(awk '/target: ios/ {f=1} f && /modules:/ {sub(/^ *modules: */, ""); print; exit}' <<<"$ci_yml")
  qt_arch=ios_device  # Qt 6.12+ names the device kit; aqt installs it in ios_device/
fi
[[ -n "$qt_version" && -n "$qt_arch" && -n "$baseline" ]] \
  || { echo "check-host: could not read pins (qt '$qt_version' arch '$qt_arch' baseline '$baseline')"; exit 1; }
key=$(printf '%s %s %s %s%s' "$qt_version" "$qt_arch" "$baseline" "$rust_pin" "${ndk_version:+ $ndk_version}" | cksum | cut -d' ' -f1)
preset=ci-$platform
[[ "$platform" == ios ]] && preset=ios-release
build_dir=build/$preset-$key
echo "check-host: Qt $qt_version ($qt_arch), vcpkg $baseline, build $build_dir"

case "$qt_arch" in
  clang_64) qt_subdir=macos ;;
  linux_*) qt_subdir=${qt_arch#linux_} ;;
  win64_*) qt_subdir=${qt_arch#win64_} ;;
  *) qt_subdir=$qt_arch ;;
esac
qt_dir="$dir/Qt/$qt_version/$qt_subdir"
install_qt() {  # <aqt host> <target> <arch> [aqt options...]
  local host=$1 target=$2 arch=$3; shift 3
  echo "check-host: installing Qt $qt_version $target $arch"
  # The aqtinstall CI pins first (the released one may not know the newest Qt
  # or its new download layout, as with Qt 6.12 for iOS), then the release,
  # then its git head.
  local from
  for from in ${aqt_source:+"$aqt_source"} aqtinstall git+https://github.com/miurahr/aqtinstall; do
    uv tool run --quiet --from "$from" aqt install-qt "$host" "$target" "$qt_version" "$arch" \
      "$@" -O "$dir/Qt" </dev/null >/dev/null && return 0
  done
  echo "check-host: Qt installation failed"; exit 1
}
case "$platform" in linux) aqt_host=linux ;; macos|ios) aqt_host=mac ;; windows) aqt_host=windows ;; esac
if [[ "$platform" == ios ]]; then
  # As CI: the desktop Qt of the same version for host tools, and only the
  # archives the app uses (the full kits do not fit a small disk).
  host_qt_dir="$dir/Qt/$qt_version/macos"
  [[ -d "$host_qt_dir" ]] || install_qt mac desktop clang_64 --archives qtbase qtdeclarative qttools
  if [[ ! -d "$qt_dir" ]]; then
    # shellcheck disable=SC2086  # modules are words
    install_qt mac ios "$qt_arch" --archives qtbase qtsvg qttools qttranslations -m $qt_modules
    find "$qt_dir" -type f -name '*_debug*' -delete
    find "$qt_dir/lib/cmake" -type f -name '*Targets-debug.cmake' -delete
  fi
elif [[ "$platform" == android ]]; then
  # Qt for Android needs the desktop Qt of the same version for its host tools.
  case "$(uname -s)" in
    Darwin) aqt_host=mac host_arch=clang_64 host_subdir=macos ;;
    *) aqt_host=linux host_arch=linux_gcc_64 host_subdir=gcc_64 ;;
  esac
  host_qt_dir="$dir/Qt/$qt_version/$host_subdir"
  [[ -d "$host_qt_dir" ]] || install_qt "$aqt_host" desktop "$host_arch"
  # shellcheck disable=SC2086  # modules are words
  [[ -d "$qt_dir" ]] || install_qt all_os android "$qt_arch" -m $qt_modules
else
  # shellcheck disable=SC2086  # modules are words
  [[ -d "$qt_dir" ]] || install_qt "$aqt_host" desktop "$qt_arch" -m $qt_modules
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
    -CMakeDir "$(wslpath -w "$dir/cmake-$cmake_version")" -Steps "$steps" </dev/null | tr -d '\r'
  status=${PIPESTATUS[0]}
  ((status == 0)) || exit "$status"
  report_artifact
  exit
fi

# Linux and macOS.
[[ -f "$dir/env.sh" ]] && source "$dir/env.sh"  # from setup-*-host.sh
export CMAKE_PREFIX_PATH="$qt_dir" PATH="$qt_dir/bin:$PATH"
if [[ "$platform" == android ]]; then
  # As the Android CI job: SDK with the pinned NDK, JDK 21, Qt's host path,
  # and the NDK compilers for the Rust renderer's C dependencies.
  for sdk in "${ANDROID_SDK_ROOT:-}" "$HOME/Library/Android/sdk" "$HOME/Android/Sdk"; do
    [[ -n "$sdk" && -d "$sdk/ndk/$ndk_version" ]] && break
  done
  [[ -d "$sdk/ndk/$ndk_version" ]] \
    || { echo "check-host: Android NDK $ndk_version not found (sdkmanager \"ndk;$ndk_version\")"; exit 1; }
  export ANDROID_SDK_ROOT=$sdk ANDROID_NDK_ROOT=$sdk/ndk/$ndk_version ANDROID_NDK_HOME=$sdk/ndk/$ndk_version
  if [[ -z "${JAVA_HOME:-}" ]]; then
    for jdk in "$(/usr/libexec/java_home -v 21 2>/dev/null)" /opt/homebrew/opt/openjdk@21 /usr/lib/jvm/java-21-openjdk-amd64; do
      [[ -n "$jdk" && -x "$jdk/bin/java" ]] && { export JAVA_HOME=$jdk; break; }
    done
  fi
  [[ -n "${JAVA_HOME:-}" ]] || { echo "check-host: no JDK 21 (brew install openjdk@21)"; exit 1; }
  export QT_ROOT_DIR=$qt_dir QT_HOST_PATH=$host_qt_dir
  add_rust_target aarch64-linux-android
  case "$(uname -s)" in Darwin) ndk_host=darwin-x86_64 ;; *) ndk_host=linux-x86_64 ;; esac
  ndk_bin=$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$ndk_host/bin
  export CC_aarch64_linux_android=$ndk_bin/aarch64-linux-android28-clang
  export CXX_aarch64_linux_android=$ndk_bin/aarch64-linux-android28-clang++
  export AR_aarch64_linux_android=$ndk_bin/llvm-ar
  export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$CC_aarch64_linux_android
elif [[ "$platform" == ios ]]; then
  export QT_ROOT_DIR=$qt_dir QT_HOST_PATH=$host_qt_dir
  add_rust_target aarch64-apple-ios
fi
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
# Each run pushes its own ref, so runs queued on this host's lock cannot
# replace one another's commit while they wait.
git fetch --quiet origin "refs/check/$sha" || exit 1
# Drop refs of commits made more than a week ago; a run queued for the same
# commit (a check and a delivery) still finds its ref.
cutoff=$(( $(date +%s) - 7 * 86400 ))
git -C "$relay" for-each-ref --format='%(committerdate:unix) %(refname)' refs/check/ \
  | while read -r stamp ref; do
      if (( stamp < cutoff )); then git -C "$relay" update-ref -d "$ref"; fi
    done
# This clone exists only for checks: any edit to a tracked file was made by a
# build or test (symbol_set_t rewrites translations/*.ts), so let checkout
# overwrite it.
git checkout --quiet --force --detach "$sha" || exit 1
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
# vcpkg's binary cache keeps every built package: drop its build scratch, which
# otherwise grows by gigabytes per triplet on hosts short of disk.
if [[ "$platform" != ios ]]; then
  nice -n 10 cmake --preset "$preset" -B "$build_dir" \
    -DVCPKG_INSTALL_OPTIONS="--clean-buildtrees-after-build;--clean-packages-after-build" || exit 1
fi
if [[ "$platform" == ios ]]; then
  # Configure as CI's unsigned archive, but build incrementally (an archive
  # rebuilds everything) and zip the app; signing happens where the phone is.
  nice -n 10 cmake --preset ios-release -B "$build_dir" \
    -DVCPKG_INSTALL_OPTIONS="--clean-buildtrees-after-build;--clean-packages-after-build" \
    -DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=NO -DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED=NO || exit 1
  nice -n 10 xcodebuild -quiet -project "$build_dir/Mapper.xcodeproj" -scheme Mapper -configuration Release \
    -destination 'generic/platform=iOS' CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO build </dev/null || exit 1
  app=$(ls -d "$build_dir"/src/Release-iphoneos/Mapper.app 2>/dev/null | head -1)
  [[ -n "$app" ]] || { echo "check-host: no Mapper.app in $build_dir/src/Release-iphoneos"; exit 1; }
  if has_step package; then
    rm -f "$build_dir/Mapper-ios-unsigned.zip"
    ditto -c -k --keepParent "$app" "$build_dir/Mapper-ios-unsigned.zip" || exit 1
    report_artifact || exit 1
  fi
  has_step test && echo "check-host: no tests on ios"
  exit 0
fi
if [[ "$platform" == android ]]; then
  # The APK is the package; the Android build has no tests (BUILD_TESTING=OFF).
  nice -n 10 cmake --build "$build_dir" --target apk || exit 1
  report_artifact || exit 1
  has_step test && echo "check-host: no tests on android"
  exit 0
fi
nice -n 10 cmake --build "$build_dir" || exit 1
if has_step package; then
  rm -f "$build_dir"/OpenOrienteering-Mapper-*.{dmg,tar.gz}
  nice -n 10 cmake --build "$build_dir" --target package || exit 1
  report_artifact || exit 1
fi
if has_step test; then
  nice -n 10 "${run_tests[@]}" || exit 1
  [[ -z "$(git status --porcelain --untracked-files=no)" ]] \
    || { echo "check-host: tests modified tracked files"; git status --short; git checkout -- .; exit 1; }
fi
