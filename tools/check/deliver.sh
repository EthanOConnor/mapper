#!/usr/bin/env bash
# Build a test package of one Mapper commit on a warm build host and put it
# where it is tested, as fast as possible.
#
#   tools/check/deliver.sh [--no-test] <windows|macos|android|ios> [commit-ish]
#
# The build host compiles the commit incrementally in its check tree (the same
# tree check-all.sh uses), packages it with CPack and hands the package over.
# The package is delivered first; the test suite runs afterwards in the same
# tree and is reported on its own line, so a failing test never delays the
# build you want to try (and is never hidden). --no-test skips the tests.
#
# Each delivery goes to a new folder named after the version and commit. If
# that folder already exists (the same commit was delivered before), it is
# left alone, since that copy may be running, and the package is not delivered
# again.
#
# Configuration: ~/.config/mapper-check/deliver.conf (MAPPER_DELIVER_CONF),
# one line per platform:
#
#   # platform build-host  destination
#   windows    windows     ssh:me@winbox:2222:/mnt/c/Users/me
#   macos      mac-ci      local:~/Applications/Mapper Builds
#   android    android-m1  adb:~/Downloads/Mapper Builds
#   ios        ios-m1      devicectl:<device id>:~/Downloads/Mapper Builds
#
# build-host names a line of hosts.conf (see check-all.sh). destination is
# local:<dir> on this Mac, or ssh:<target>:<dir> for a machine reached over
# SSH (a Windows destination through its WSL: <dir> is a /mnt/<drive> path;
# the target may end in :<port>), or adb:<dir> for Android: the APK is signed
# on this Mac with its Android debug key (~/.android/debug.keystore, as Qt
# Creator and Android Studio builds from this Mac are), kept in <dir>, and
# installed over the existing app on the phone attached to adb, keeping its
# data. If the installed app is signed by another key, the install is refused
# and nothing is uninstalled. devicectl:<device>:<dir> signs the unsigned iOS
# app on this Mac with its Apple Development identity and a provisioning
# profile for the app (renewed through Xcode's automatic signing when it has
# expired), keeps it in <dir> and installs it on the paired iPhone <device>
# (an identifier from "xcrun devicectl list devices"). See tools/check/README.md.

set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
hosts_conf=${MAPPER_CHECK_HOSTS:-$HOME/.config/mapper-check/hosts.conf}
deliver_conf=${MAPPER_DELIVER_CONF:-$HOME/.config/mapper-check/deliver.conf}

run_tests=1
args=()
while (($#)); do
  case "$1" in
    --no-test) run_tests=0; shift ;;
    -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
    *) args+=("$1"); shift ;;
  esac
done
platform=${args[0]:-}
ref=${args[1]:-HEAD}
[[ -n "$platform" ]] || { sed -n '2,6p' "$0"; exit 2; }

if git rev-parse --git-dir >/dev/null 2>&1; then
  sha=$(git rev-parse --verify "$ref^{commit}") || exit 2
else
  sha=$(git -C "$here" rev-parse --verify "$ref^{commit}") || exit 2
fi
short=${sha:0:8}

conf_line() {  # <file> <first field>
  [[ -f "$1" ]] || return 1
  awk -v k="$2" '$1 == k && $1 !~ /^#/ {print; exit}' "$1"
}
line=$(conf_line "$deliver_conf" "$platform") \
  && [[ -n "$line" ]] || { echo "deliver: no '$platform' line in $deliver_conf"; exit 2; }
read -r _ build_host destination <<<"$line"
host_line=$(conf_line "$hosts_conf" "$build_host") \
  && [[ -n "$host_line" ]] || { echo "deliver: no '$build_host' line in $hosts_conf"; exit 2; }
read -r _ host_platform target remote_dir ssh_opts <<<"$host_line"
[[ "$host_platform" == "$platform" ]] \
  || { echo "deliver: $build_host builds $host_platform, not $platform"; exit 2; }
[[ "$target" != local ]] \
  || { echo "deliver: $build_host builds on this Mac; deliver from a remote build host"; exit 2; }

# shellcheck disable=SC2086  # options are words from the hosts file
host_ssh() { command ssh -o BatchMode=yes $ssh_opts "ssh://$target" "$@"; }
host_scp() { command scp -q -o BatchMode=yes $ssh_opts "$@"; }
scp_target=${target%:*}  # scp takes the port as an option
[[ "$target" == *:* ]] && host_scp() { command scp -q -o BatchMode=yes -P "${target##*:}" $ssh_opts "$@"; }

start=$SECONDS
stamp() { printf '%4ss' "$((SECONDS - start))"; }

# Deliver the commit to the host's relay, as check-all.sh does.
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
export GIT_SSH_COMMAND="ssh -o BatchMode=yes ${ssh_opts:-}"
host_ssh "bash -s -- init '$remote_dir'" < "$here/check-host.sh" || exit 1
if [[ "$platform" == windows ]]; then
  host_ssh "cat > '$remote_dir/check-windows.ps1'" < "$here/check-windows.ps1" || exit 1
fi
url="ssh://$target/$remote_dir/relay.git"
[[ "$remote_dir" == /* ]] && url="ssh://$target$remote_dir/relay.git"
push_commit "$url" || exit 1

# Logs go beside check-all.sh's, per commit.
common_dir=$(cd "$(git -C "$here" rev-parse --git-common-dir)" && pwd) || exit 2
oom_workspace=$(dirname "$(dirname "$common_dir")")
default_logs=$oom_workspace/check-logs
[[ -d "$oom_workspace/worktrees" && -d "$oom_workspace/artifacts" ]] && default_logs=$oom_workspace/artifacts/check
logdir=${MAPPER_CHECK_LOGS:-$default_logs}/${sha:0:10}
mkdir -p "$logdir"
log="$logdir/deliver-$platform.log"

echo "deliver: building $short for $platform on $build_host (log: $log)"
host_ssh "bash -s -- run '$remote_dir' '$platform' '$sha' build,package" \
  < "$here/check-host.sh" >"$log" 2>&1 \
  || { echo "FAIL  build  $(stamp)  $(tail -3 "$log" | tr '\n' ' ')"; exit 1; }
artifact=$(sed -n 's/^check-host: artifact //p' "$log" | tail -1)
[[ -n "$artifact" ]] || { echo "deliver: the build host reported no package"; exit 1; }
package=$(basename "$artifact")
echo "deliver: built $package  $(stamp)"

staging=$(mktemp -d "${TMPDIR:-/tmp}/mapper-deliver.XXXXXX")
trap 'rm -rf "${staging:?}"' EXIT
host_scp "$scp_target:$artifact" "$staging/" || exit 1

# The folder the package unpacks to: version and commit, e.g. Mapper-0.2.5-63b5b407.
version=$(git -C "$here" show "$sha:CMakeLists.txt" | sed -n 's/^project(Mapper VERSION \([0-9.]*\).*/\1/p')
name="Mapper-$version-$short"

case "$destination" in
local:*)
  dest_dir=${destination#local:}; dest_dir=${dest_dir/#\~/$HOME}
  mkdir -p "$dest_dir" || exit 1
  case "$package" in
  *.dmg)
    if [[ -e "$dest_dir/$name.app" ]]; then
      echo "DELIVERED  $(stamp)  $dest_dir/$name.app (already there from an earlier delivery; left as it was)"
      deliver_skipped=1
    fi
    mnt="$staging/mnt"
    [[ -n "${deliver_skipped:-}" ]] || { hdiutil attach -quiet -nobrowse -readonly -mountpoint "$mnt" "$staging/$package" || exit 1
    app=$(ls -d "$mnt"/*.app | head -1)
    rm -rf "${dest_dir:?}/${name:?}.app.partial"
    ditto "$app" "$dest_dir/$name.app.partial"
    status=$?
    hdiutil detach -quiet "$mnt"
    ((status == 0)) || exit 1
    mv "$dest_dir/$name.app.partial" "$dest_dir/$name.app" || exit 1; }
    where="$dest_dir/$name.app"
    ;;
  *) echo "deliver: cannot deliver $package locally"; exit 1 ;;
  esac
  ;;
adb:*)
  dest_dir=${destination#adb:}; dest_dir=${dest_dir/#\~/$HOME}
  mkdir -p "$dest_dir" || exit 1
  sdk=${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}
  build_tools=$(ls -d "$sdk"/build-tools/* 2>/dev/null | sort -V | tail -1)
  [[ -x "$build_tools/apksigner" ]] || { echo "deliver: no apksigner in $sdk/build-tools"; exit 1; }
  keystore=$HOME/.android/debug.keystore
  [[ -f "$keystore" ]] || { echo "deliver: no Android debug key at $keystore"; exit 1; }
  apk="$dest_dir/$name.apk"
  # The debug keystore's password is the documented public default, "android".
  "$build_tools/apksigner" sign --ks "$keystore" --ks-pass pass:android \
    --ks-key-alias androiddebugkey --out "$apk.partial" "$staging/$package" 2> >(grep -v '^WARNING:\|^$' >&2) || exit 1
  rm -f "$apk.partial.idsig"; mv "$apk.partial" "$apk" || exit 1
  where=$apk
  devices=$(adb devices 2>/dev/null | awk 'NR > 1 && $2 == "device" {print $1}')
  if [[ -z "$devices" ]]; then
    echo "DELIVERED  $(stamp)  $apk (no phone attached to adb: install it with adb install -r)"
    exit 0
  fi
  if (( $(wc -l <<<"$devices") > 1 )) && [[ -z "${ANDROID_SERIAL:-}" ]]; then
    echo "DELIVERED  $(stamp)  $apk (several phones attached: set ANDROID_SERIAL, then adb install -r)"
    exit 0
  fi
  out=$(adb install -r "$apk" 2>&1)
  if [[ "$out" != *Success* ]]; then
    echo "$out" | tail -3
    [[ "$out" == *UPDATE_INCOMPATIBLE* ]] && echo "deliver: the installed Mapper is signed by another key; it was left alone (uninstalling would lose its data)"
    exit 1
  fi
  where="$apk, installed on $(adb shell getprop ro.product.model 2>/dev/null | tr -d '\r')"
  ;;
devicectl:*)
  rest=${destination#devicectl:}
  device=${rest%%:*}
  dest_dir=${rest#*:}; dest_dir=${dest_dir/#\~/$HOME}
  mkdir -p "$dest_dir" || exit 1
  ditto -x -k "$staging/$package" "$staging/unpacked" || exit 1
  app="$staging/unpacked/Mapper.app"
  bundle_id=$(plutil -extract CFBundleIdentifier raw "$app/Info.plist") || exit 1
  identity_line=$(security find-identity -v -p codesigning | grep '"Apple Development' | head -1)
  identity=$(awk '{print $2}' <<<"$identity_line")
  # The team is the certificate's organizational unit. (The code in brackets in
  # the identity's name identifies the certificate, not the team.)
  team=${MAPPER_IOS_TEAM:-$(security find-certificate -a -Z -p -c "Apple Development" | python3 -c '
import re, subprocess, sys
want, text = sys.argv[1], sys.stdin.read()
for sha1, pem in re.findall(r"SHA-1 hash: (\w+)\n(-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----)", text, re.S):
    if sha1.upper() == want.upper():
        subject = subprocess.run(["openssl", "x509", "-noout", "-subject", "-nameopt", "multiline"],
                                 input=pem.encode(), capture_output=True).stdout.decode()
        m = re.search(r"organizationalUnitName\s*=\s*(\S+)", subject)
        print(m.group(1) if m else "")
        break
' "$identity")}
  [[ -n "$identity" && -n "$team" ]] || { echo "deliver: no Apple Development signing identity on this Mac"; exit 1; }

  # The newest unexpired development profile for this app and team.
  find_profile() {
    python3 -c '
import datetime, glob, os, plistlib, subprocess, sys
want, dirs = sys.argv[1], sys.argv[2:]
best = None
for d in dirs:
    for path in glob.glob(os.path.join(d, "*.mobileprovision")):
        raw = subprocess.run(["security", "cms", "-D", "-i", path], capture_output=True).stdout
        try:
            p = plistlib.loads(raw)
        except Exception:
            continue
        app_id = p.get("Entitlements", {}).get("application-identifier", "")
        expires = p["ExpirationDate"].replace(tzinfo=datetime.timezone.utc)
        if app_id in (want, want.split(".")[0] + ".*") and expires > datetime.datetime.now(datetime.timezone.utc):
            if best is None or expires > best[0]:
                best = (expires, path)
if best:
    print(best[1])
' "$team.$bundle_id" "$HOME/Library/Developer/Xcode/UserData/Provisioning Profiles" \
      "$HOME/Library/MobileDevice/Provisioning Profiles"
  }
  profile=$(find_profile)
  if [[ -z "$profile" ]]; then
    # Free-team profiles last seven days. Xcode renews one when it builds a
    # project with this bundle identifier under automatic signing.
    echo "deliver: renewing the provisioning profile for $bundle_id through Xcode"
    mkdir -p "$staging/provision"
    printf 'int main(void) { return 0; }\n' >"$staging/provision/main.c"
    printf '%s\n' 'cmake_minimum_required(VERSION 3.28)' 'project(MapperProvision C)' \
      'add_executable(Mapper MACOSX_BUNDLE main.c)' \
      "set_target_properties(Mapper PROPERTIES XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER $bundle_id" \
      "  XCODE_ATTRIBUTE_DEVELOPMENT_TEAM $team XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic)" \
      >"$staging/provision/CMakeLists.txt"
    cmake -S "$staging/provision" -B "$staging/provision/build" -G Xcode -DCMAKE_SYSTEM_NAME=iOS \
      -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 >/dev/null || exit 1
    xcodebuild -quiet -project "$staging/provision/build/MapperProvision.xcodeproj" -scheme Mapper \
      -configuration Release -destination 'generic/platform=iOS' -allowProvisioningUpdates build 2>&1 \
      | grep -E 'error:' | head -3
    profile=$(find_profile)
  fi
  if [[ -z "$profile" ]]; then
    unsigned="${dest_dir:?}/${name:?}-unsigned.app"
    rm -rf "${unsigned:?}"; mv "$app" "$unsigned"
    echo "deliver: no valid provisioning profile for $bundle_id, and Xcode could not renew it."
    echo "deliver: sign in under Xcode > Settings > Accounts (team $team), then deliver again."
    echo "deliver: the unsigned app is in $unsigned"
    exit 1
  fi
  security cms -D -i "$profile" >"$staging/profile.plist" || exit 1
  /usr/libexec/PlistBuddy -x -c 'Print :Entitlements' "$staging/profile.plist" >"$staging/entitlements.plist" || exit 1
  cp "$profile" "$app/embedded.mobileprovision" || exit 1
  # Nested code first, then the app with the profile's entitlements.
  find "$app" -depth -mindepth 1 \( -name '*.framework' -o -name '*.dylib' -o -name '*.appex' \) -print0 \
    | xargs -0 -n 1 codesign --force --sign "$identity" --timestamp=none 2>/dev/null
  codesign --force --sign "$identity" --timestamp=none --generate-entitlement-der \
    --entitlements "$staging/entitlements.plist" "$app" || exit 1
  signed="${dest_dir:?}/${name:?}.app"
  rm -rf "${signed:?}"; mv "$app" "$signed" || exit 1
  where=$signed
  # devicectl sometimes fails once while it reconnects to the phone.
  for attempt in 1 2; do
    if out=$(xcrun devicectl device install app --device "$device" "$signed" 2>&1); then
      where="$signed, installed on $device"; break
    fi
    ((attempt == 2)) && { echo "$out" | tail -4; echo "deliver: signed but not installed: $signed"; exit 1; }
    sleep 3
  done
  ;;
ssh:*)
  rest=${destination#ssh:}
  dest_dir=/${rest#*:/}
  dest_target=${rest%%:/*}
  dest_port=22
  if [[ "$dest_target" == *:* ]]; then dest_port=${dest_target##*:}; dest_target=${dest_target%:*}; fi
  [[ "$package" == *.zip ]] || { echo "deliver: cannot deliver $package over SSH"; exit 1; }
  command scp -q -o BatchMode=yes -P "$dest_port" "$staging/$package" "$dest_target:/tmp/$package" || exit 1
  # Unpack beside the destination, then move it into place in one step.
  cat >"$staging/unpack.sh" <<EOF
set -e
dest='$dest_dir/$name'
if [ -e "\$dest" ]; then rm -f '/tmp/$package'; echo exists; exit 0; fi
rm -rf "\${dest:?}.partial"; mkdir -p "\$dest.partial"
python3 -m zipfile -e '/tmp/$package' "\$dest.partial"
rm -f '/tmp/$package'
inner=\$(ls "\$dest.partial")
mv "\$dest.partial/\$inner" "\$dest"; rmdir "\$dest.partial"
test -e "\$dest/Mapper.exe"
EOF
  unpacked=$(command ssh -o BatchMode=yes -p "$dest_port" "$dest_target" "bash -s" <"$staging/unpack.sh") || exit 1
  where="$dest_target:$dest_dir/$name"
  [[ "$unpacked" == *exists* ]] && already=" (already there from an earlier delivery; left as it was)"
  case "$dest_dir" in
  /mnt/[a-z]/*) drive=$(tr a-z A-Z <<<"${dest_dir:5:1}"); where="$drive:$(tr / '\\' <<<"${dest_dir:6}/$name")\\Mapper.exe" ;;
  esac
  ;;
*) echo "deliver: unknown destination $destination"; exit 2 ;;
esac
[[ -n "${deliver_skipped:-}" ]] || echo "DELIVERED  $(stamp)  $where${already:-}"

((run_tests)) || exit 0
echo "deliver: running the test suite on $build_host"
if host_ssh "bash -s -- run '$remote_dir' '$platform' '$sha' test" \
     < "$here/check-host.sh" >>"$log" 2>&1; then
  summary=$(grep -E "tests passed|tests failed" "$log" | tail -1)
  grep -q "on-screen tests skipped" "$log" && summary="$summary (on-screen tests skipped: screen locked)"
  echo "PASS  tests  $(stamp)  $summary"
else
  echo "FAIL  tests  $(stamp)  $(grep -E "tests passed|tests failed" "$log" | tail -1)  log: $log"
  exit 1
fi
