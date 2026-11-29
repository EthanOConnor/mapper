#!/usr/bin/env bash
# One-time setup of a Linux (Ubuntu 24.04+/WSL) host for check-all.sh,
# mirroring the CI Linux job. Run over SSH:
#   ssh <host> 'bash -s -- <qt-version> <cargo-about-version> <vcpkg-baseline>' < tools/check/setup-linux-host.sh
# Idempotent: rerunning updates what changed. Everything lives in ~/oom-check.
set -euo pipefail
qt_version=$1 cargo_about_version=$2 vcpkg_baseline=$3
root=$HOME/oom-check
mkdir -p "$root"
export PATH=$HOME/.local/bin:$HOME/.cargo/bin:$PATH

echo "== system packages"
sudo -n apt-get update -qq
sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq \
  build-essential pkg-config git curl zip unzip tar \
  autoconf autoconf-archive automake libtool bison flex nasm gperf python3-venv \
  doxygen graphviz libegl1 libgl1-mesa-dev libvulkan1 libxcb-cursor0 libxkbcommon-x11-0 \
  libxcb-icccm4 libxcb-keysyms1 libxcb-shape0 libxcb-image0 libxcb-render-util0 \
  libxcb-xinerama0 libxcb-xkb1 libxcb-randr0 libxcb-sync1 libxcb-xfixes0 \
  mesa-vulkan-drivers xvfb >/dev/null
# The CI Qt installer adds the xcb libraries above itself (install-deps).

echo "== build tools (CMake, Ninja, aqtinstall)"
[[ -x "$root/tools/bin/python" ]] || uv venv --quiet "$root/tools"
uv pip install --quiet --python "$root/tools/bin/python" cmake==4.4.2 ninja aqtinstall

echo "== Qt $qt_version"
if [[ ! -d "$root/Qt/$qt_version/gcc_64" ]]; then
  "$root/tools/bin/aqt" install-qt linux desktop "$qt_version" linux_gcc_64 \
    -m qtimageformats qtpositioning qtsensors qtserialport qtconnectivity \
    -O "$root/Qt" </dev/null
fi

echo "== Rust"
command -v rustup >/dev/null || { echo "rustup missing"; exit 1; }
if ! "$root/cargo-about/bin/cargo-about" --version 2>/dev/null | grep -qx "cargo-about $cargo_about_version"; then
  nice -n 10 cargo install --quiet cargo-about --version "$cargo_about_version" --locked --features cli --root "$root/cargo-about"
fi

echo "== vcpkg $vcpkg_baseline"
[[ -d "$root/vcpkg/.git" ]] || git clone --quiet https://github.com/microsoft/vcpkg.git "$root/vcpkg"
git -C "$root/vcpkg" fetch --quiet origin
git -C "$root/vcpkg" checkout --quiet --detach "$vcpkg_baseline"
[[ -x "$root/vcpkg/vcpkg" ]] || "$root/vcpkg/bootstrap-vcpkg.sh" -disableMetrics >/dev/null
mkdir -p "$root/vcpkg-cache"

cat > "$root/env.sh" <<EOF
export PATH="$root/tools/bin:$root/Qt/$qt_version/gcc_64/bin:$root/cargo-about/bin:\$HOME/.cargo/bin:\$HOME/.local/bin:\$PATH"
export CMAKE_PREFIX_PATH="$root/Qt/$qt_version/gcc_64"
export VCPKG_ROOT="$root/vcpkg"
export VCPKG_DEFAULT_BINARY_CACHE="$root/vcpkg-cache"
EOF
echo "== done: $root/env.sh"
