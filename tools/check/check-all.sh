#!/usr/bin/env bash
# Fast cross-platform check of one Mapper commit on our own machines.
#
#   tools/check/check-all.sh [--hosts a,b] [--post] [commit-ish]
#
# Builds the commit incrementally in a persistent build directory on each
# configured host, in parallel, runs the full CTest suite, and prints one line
# per host. With --post, each result is also posted as a GitHub commit status
# "local/<host>" (the commit must be on origin). See tools/check/README.md.
#
# Configuration (environment):
#   MAPPER_CHECK_HOSTS     hosts file, default ~/.config/mapper-check/hosts.conf;
#                          without it, only this Mac is checked
#   MAPPER_CHECK_LOGS      log directory (default: artifacts/check in the OOM
#                          workspace, else check-logs next to the repository)
#   MAPPER_CHECK_WORKTREE  local Mac worktree (default: worktrees/check-mac in
#                          the OOM workspace, else check-mac next to the repository)
#   CMAKE                  cmake for the local Mac build, default Homebrew's

set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
common_dir=$(cd "$(git -C "$here" rev-parse --git-common-dir)" && pwd) || exit 2
repo_admin=$(dirname "$common_dir")        # the directory holding .git
oom_workspace=$(dirname "$repo_admin")
conf=${MAPPER_CHECK_HOSTS:-$HOME/.config/mapper-check/hosts.conf}
if [[ -d "$oom_workspace/worktrees" && -d "$oom_workspace/artifacts" ]]; then
  default_worktree=$oom_workspace/worktrees/check-mac
  default_logs=$oom_workspace/artifacts/check
else
  default_worktree=$oom_workspace/check-mac
  default_logs=$oom_workspace/check-logs
fi
mac_worktree=${MAPPER_CHECK_WORKTREE:-$default_worktree}
cmake_bin=${CMAKE:-/opt/homebrew/bin/cmake}
ctest_bin=${CTEST:-$(dirname "$cmake_bin")/ctest}

hosts_filter=""
post=0
ref="HEAD"
while (($#)); do
  case "$1" in
    --hosts) hosts_filter=$2; shift 2 ;;
    --post) post=1; shift ;;
    -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
    *) ref=$1; shift ;;
  esac
done

# Resolve the commit in the caller's checkout when possible.
if git rev-parse --git-dir >/dev/null 2>&1; then
  sha=$(git rev-parse --verify "$ref^{commit}") || exit 2
else
  sha=$(git -C "$here" rev-parse --verify "$ref^{commit}") || exit 2
fi
short=${sha:0:10}
logdir=${MAPPER_CHECK_LOGS:-$default_logs}/$short
mkdir -p "$logdir"

# name platform target remote_dir [ssh options...]
entries=()
if [[ -f "$conf" ]]; then
  while read -r name platform target remote_dir ssh_opts; do
    [[ -z "${name:-}" || "$name" == \#* ]] && continue
    entries+=("$name $platform $target ${remote_dir:--} ${ssh_opts:-}")
  done < "$conf"
else
  entries+=("mac macos local -")
fi

check_local_mac() {
  local log=$1
  local wt=$mac_worktree
  if [[ ! -d "$wt" ]]; then
    git -C "$here" worktree add --detach "$wt" "$sha" || return 1
  fi
  git -C "$wt" checkout --quiet --detach "$sha" || return 1
  # Corrosion caches the Rust toolchain at configure time: keep one build tree
  # per rust-toolchain.toml, so a toolchain bump never builds with the old one.
  local key build_dir
  key=$(cksum < "$wt/rust-toolchain.toml" | cut -d' ' -f1)
  build_dir=$wt/build/dev-macos-$key
  (cd "$wt" && "$cmake_bin" --preset dev-macos -B "$build_dir" \
    -DCMAKE_PREFIX_PATH="/opt/homebrew/opt/qt;/opt/homebrew/opt/icu4c;/opt/homebrew") || return 1
  "$cmake_bin" --build "$build_dir" || return 1
  # A locked screen never presents windows (cf. check-host.sh).
  if [[ "$(ioreg -l -w0 2>/dev/null)" == *'"CGSSessionScreenIsLocked"=Yes'* ]]; then
    export MAPPER_TEST_SKIP_ONSCREEN=1
    echo "check-host: on-screen tests skipped: the console screen is locked"
  fi
  "$ctest_bin" --test-dir "$build_dir" --output-on-failure -j"$(sysctl -n hw.perflevel0.physicalcpu 2>/dev/null || echo 6)" || return 1
  # The suite must not modify tracked files (cf. symbol_set_t).
  if [[ -n "$(git -C "$wt" status --porcelain --untracked-files=no)" ]]; then
    echo "check-all: the test suite modified tracked files:"; git -C "$wt" status --short
    git -C "$wt" checkout --quiet -- .
    return 1
  fi
}

check_remote() {
  local platform=$1 target=$2 remote_dir=$3 ssh_opts=$4
  # shellcheck disable=SC2086  # options are words from the hosts file
  ssh() { command ssh -o BatchMode=yes $ssh_opts "$@"; }
  export GIT_SSH_COMMAND="ssh -o BatchMode=yes $ssh_opts"
  # Deliver the commit over SSH, so unpushed commits work and hosts need no
  # GitHub credentials. The relay is a bare repository created by check-host.sh.
  ssh "ssh://$target" "bash -s -- init '$remote_dir'" < "$here/check-host.sh" || return 1
  if [[ "$platform" == windows ]]; then
    ssh "ssh://$target" "cat > '$remote_dir/check-windows.ps1'" < "$here/check-windows.ps1" || return 1
  fi
  local url="ssh://$target/$remote_dir/relay.git"
  [[ "$remote_dir" == /* ]] && url="ssh://$target$remote_dir/relay.git"
  push_commit "$url" || return 1
  ssh "ssh://$target" "bash -s -- run '$remote_dir' '$platform' '$sha'" < "$here/check-host.sh"
}

# Hosts can share a relay (mac-ci and android-m1 on one Mac): when another
# run is pushing the same commit, its ref already being there counts.
push_commit() {
  local url=$1 attempt
  for attempt in 1 2 3; do
    git -C "$here" push --quiet --force "$url" "$sha:refs/check/$sha" 2>/dev/null && return 0
    git -C "$here" ls-remote "$url" "refs/check/$sha" | grep -q "^$sha" && return 0
    sleep 2
  done
  git -C "$here" push --quiet --force "$url" "$sha:refs/check/$sha"
}

post_status() {
  local name=$1 state=$2 description=$3
  ((post)) || return 0
  gh api --silent -X POST "repos/EthanOConnor/mapper/statuses/$sha" \
    -f state="$state" -f context="local/$name" -f description="$description" \
    || echo "check-all: could not post status for $name (is $short on origin?)"
}

pids=() names=()
for entry in "${entries[@]}"; do
  read -r name platform target remote_dir ssh_opts <<<"$entry"
  if [[ -n "$hosts_filter" && ",$hosts_filter," != *",$name,"* ]]; then
    continue
  fi
  # Android and iOS build hosts serve deliver.sh; they have no tests to check unless named.
  [[ ( "$platform" == android || "$platform" == ios ) && ",$hosts_filter," != *",$name,"* ]] && continue
  log="$logdir/$name.log"
  (
    start=$SECONDS
    if [[ "$target" == local ]]; then
      check_local_mac "$log" >"$log" 2>&1
    else
      check_remote "$platform" "$target" "$remote_dir" "${ssh_opts:-}" >"$log" 2>&1
    fi
    status=$?
    elapsed=$((SECONDS - start))
    summary=$(grep -E "tests passed|tests failed" "$log" | tail -1)
    grep -q "on-screen tests skipped" "$log" && summary="$summary (on-screen tests skipped: screen locked)"
    if ((status == 0)); then
      printf 'PASS  %-10s %4ss  %s\n' "$name" "$elapsed" "$summary"
      post_status "$name" success "${summary:-passed} (${elapsed}s)"
    else
      printf 'FAIL  %-10s %4ss  %s  log: %s\n' "$name" "$elapsed" "${summary:-build or setup failed}" "$log"
      post_status "$name" failure "${summary:-build or setup failed}"
    fi
    exit $status
  ) &
  pids+=($!) names+=("$name")
done

echo "check-all: $short on ${names[*]:-no hosts}"
failed=0
for pid in "${pids[@]}"; do
  wait "$pid" || failed=1
done
exit $failed
