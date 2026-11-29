#!/usr/bin/env bash
# Runs on a build host, fed over SSH by check-all.sh:
#   check-host.sh init <dir>
#   check-host.sh run  <dir> <linux|windows> <sha>
#
# <dir> holds relay.git (bare, receives commits), src/ (checkout) and the
# persistent build directory src/build/<preset>. One-time toolchain setup is
# described in tools/check/README.md. Windows builds run natively through WSL interop
# (powershell.exe) from a checkout on the Windows side.

set -uo pipefail
action=$1 dir=${2/#\~/$HOME}

case "$action" in
init)
  mkdir -p "$dir"
  [[ -d "$dir/relay.git" ]] || git init --quiet --bare "$dir/relay.git"
  ;;
run)
  platform=$3 sha=$4
  if [[ "$platform" == linux || "$platform" == macos ]]; then
    # Toolchain paths from setup-linux-host.sh / setup-macos-host.sh.
    [[ -f "$dir/env.sh" ]] && source "$dir/env.sh"
    [[ -d "$dir/src/.git" ]] || git clone --quiet "$dir/relay.git" "$dir/src" || exit 1
    cd "$dir/src" || exit 1
    git fetch --quiet origin refs/check/head || exit 1
    git checkout --quiet --detach "$sha" || exit 1
    preset=ci-$platform
    cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu)
    # Lower priority: these machines also run rating-pool, GPU and household jobs.
    export CMAKE_BUILD_PARALLEL_LEVEL=${CHECK_JOBS:-$(( cores / 2 ))}
    run_tests=(ctest --preset "$preset" --output-on-failure --parallel "${CHECK_JOBS:-4}")
    # Qt print support asks CUPS for the default printer; on a host whose CUPS
    # client config points at an unreachable server, that blocks for minutes in
    # connect(). The tests need no printer: fail fast, as on CI runners.
    [[ "$platform" == linux ]] && export CUPS_SERVER=/nonexistent/mapper-check-cups.sock
    [[ "$platform" == linux ]] && run_tests=(xvfb-run --auto-servernum "${run_tests[@]}")
    # (Not "ioreg | grep -q": with pipefail, grep's early exit fails the pipeline.)
    if [[ "$platform" == macos && "$(ioreg -l -w0 2>/dev/null)" == *'"CGSSessionScreenIsLocked"=Yes'* ]]; then
      # macOS never presents windows on a locked console. Skip only the tests
      # that need a visible window, and say so in the summary.
      export MAPPER_TEST_SKIP_ONSCREEN=1
      echo "check-host: on-screen tests skipped: the console screen is locked"
    fi
    nice -n 10 cmake --preset "$preset" || exit 1
    nice -n 10 cmake --build --preset "$preset" || exit 1
    nice -n 10 "${run_tests[@]}" || exit 1
    [[ -z "$(git status --porcelain --untracked-files=no)" ]] \
      || { echo "check-host: tests modified tracked files"; git status --short; git checkout -- .; exit 1; }
  elif [[ "$platform" == windows ]]; then
    # The Windows checkout fetches from the relay through the WSL share.
    # <dir> is on a Windows drive (e.g. /mnt/d/...), shared by both sides.
    root_win=$(wslpath -w "$dir") || exit 1
    /mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe -NoProfile -ExecutionPolicy Bypass \
      -File "$root_win\\check-windows.ps1" -Root "$root_win" -Sha "$sha" </dev/null | tr -d '\r'
    exit "${PIPESTATUS[0]}"
  else
    echo "check-host: unknown platform $platform"; exit 2
  fi
  ;;
*)
  echo "check-host: unknown action $action"; exit 2 ;;
esac
