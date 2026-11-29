#!/usr/bin/env bash
# One-time setup of a macOS (Apple silicon) host for check-all.sh, mirroring
# the CI macOS job (ci-macos preset: Qt from the Qt installer, vcpkg deps).
# Xcode must be installed. Run over SSH:
#   ssh <host> 'bash -s -- <qt-version> <cargo-about-version> <vcpkg-baseline>' < tools/check/setup-macos-host.sh
# Idempotent. Everything lives in ~/oom-check.
set -euo pipefail
qt_version=$1 cargo_about_version=$2 vcpkg_baseline=$3
root=$HOME/oom-check
mkdir -p "$root"
export PATH=/opt/homebrew/bin:$HOME/.cargo/bin:$PATH
export HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_CLEANUP=1

echo "== Homebrew tools"
for formula in uv doxygen pkg-config autoconf autoconf-archive automake libtool nasm; do
  brew list --versions "$formula" >/dev/null || brew install --quiet "$formula" </dev/null
done

echo "== build tools (CMake, Ninja, aqtinstall)"
[[ -x "$root/tools/bin/python" ]] || uv venv --quiet "$root/tools" </dev/null
uv pip install --quiet --python "$root/tools/bin/python" cmake==4.4.2 ninja aqtinstall </dev/null

echo "== Qt $qt_version"
if [[ ! -d "$root/Qt/$qt_version/macos" ]]; then
  "$root/tools/bin/aqt" install-qt mac desktop "$qt_version" clang_64 \
    -m qtimageformats qtpositioning qtsensors qtserialport qtconnectivity \
    -O "$root/Qt" </dev/null
fi

echo "== Rust"
if ! command -v rustup >/dev/null; then
  curl -fsSL https://sh.rustup.rs -o "$root/rustup-init.sh" </dev/null
  sh "$root/rustup-init.sh" -y --no-modify-path --profile minimal --default-toolchain none </dev/null
fi
if ! "$root/cargo-about/bin/cargo-about" --version 2>/dev/null | grep -qx "cargo-about $cargo_about_version"; then
  rustup toolchain install stable --profile minimal </dev/null >/dev/null
  nice -n 10 cargo +stable install --quiet cargo-about --version "$cargo_about_version" --locked --features cli --root "$root/cargo-about" </dev/null
fi

echo "== vcpkg $vcpkg_baseline"
[[ -d "$root/vcpkg/.git" ]] || git clone --quiet https://github.com/microsoft/vcpkg.git "$root/vcpkg" </dev/null
git -C "$root/vcpkg" fetch --quiet origin </dev/null
git -C "$root/vcpkg" checkout --quiet --detach "$vcpkg_baseline"
[[ -x "$root/vcpkg/vcpkg" ]] || "$root/vcpkg/bootstrap-vcpkg.sh" -disableMetrics </dev/null >/dev/null
mkdir -p "$root/vcpkg-cache"

cat > "$root/env.sh" <<EOF
export PATH="$root/tools/bin:$root/Qt/$qt_version/macos/bin:$root/cargo-about/bin:\$HOME/.cargo/bin:/opt/homebrew/bin:\$PATH"
export CMAKE_PREFIX_PATH="$root/Qt/$qt_version/macos"
export VCPKG_ROOT="$root/vcpkg"
export VCPKG_DEFAULT_BINARY_CACHE="$root/vcpkg-cache"
EOF
echo "== done: $root/env.sh"
