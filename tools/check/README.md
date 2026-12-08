# Fast checks on our own machines

GitHub CI takes 30–90 minutes per push, mostly to rebuild dependencies and
wait for runners. The full test suite takes about a minute. These scripts
build a commit incrementally on our own Mac, Linux and Windows machines in
parallel and run the full suite, so a three-platform answer takes minutes.

| When | What | Where |
| --- | --- | --- |
| Every edit | incremental build, full `ctest` | your own build directory |
| Trying a change by hand | `tools/check/deliver.sh <platform> <commit>` | a warm build host, delivered to the test machine |
| Before a commit lands on `main` | `tools/check/check-all.sh <commit>` | all configured hosts, in parallel |
| Nightly, if `main` changed | full clean matrix incl. Android and iOS | GitHub CI (schedule) |
| Release | tag `v*`: clean matrix, packages, draft release | GitHub CI |

## Running a check

```sh
tools/check/check-all.sh                      # HEAD, all hosts
tools/check/check-all.sh --hosts linux,windows topic/foo
tools/check/check-all.sh --post HEAD          # also post GitHub statuses local/<host>
```

Each host prints one PASS or FAIL line with the test summary and duration. The
full logs are kept per commit and host. The commit is delivered over SSH, so
hosts need no GitHub credentials and unpushed commits work. A host fails the
check if the test suite modifies tracked files.

## Delivering a test build

```sh
tools/check/deliver.sh windows HEAD     # build on green, unpack on the Windows test machine
tools/check/deliver.sh macos HEAD       # build on the spare Mac, install on this Mac
tools/check/deliver.sh android HEAD     # build on the spare Mac, sign here, adb install
tools/check/deliver.sh ios HEAD         # build on the spare Mac, sign here, install on the iPhone
tools/check/deliver.sh --no-test macos  # skip the test run afterwards
```

`deliver.sh` builds the commit in the build host's warm check tree (the same
tree `check-all.sh` uses), packages it with CPack (or as an APK) and delivers
the package first. Then it runs the test suite in the same tree and reports it
on a separate line, so a failing test never delays the build you want to try,
and is never hidden. Each delivery gets its own folder,
`Mapper-<version>-<commit>`, so a copy that is still running is never
overwritten.

Typical times for a small change: macOS about a minute, Windows 5–10 minutes
(packaging on green is slow). The first Android build at a new Qt or vcpkg
baseline builds Qt for Android's dependencies and takes much longer.

Destinations are set in `~/.config/mapper-check/deliver.conf`, one line per
platform:

```text
# platform build-host  destination
windows    windows     ssh:me@winbox:2222:/mnt/c/Users/me
macos      mac-ci      local:~/Applications/Mapper Builds
android    android-m1  adb:~/Downloads/Mapper Builds
ios        ios-m1      devicectl:<device-udid>:~/Downloads/Mapper Builds
```

`build-host` names a line of `hosts.conf`. Destinations:

- `ssh:<target>:<dir>`: unpack the ZIP on a Windows machine through its WSL
  (`<dir>` is a `/mnt/<drive>/…` path; the target may end in `:<port>`).
- `local:<dir>`: copy the app out of the DMG on this Mac.
- `adb:<dir>`: sign the APK on this Mac with its Android debug key
  (`~/.android/debug.keystore`, as Qt Creator and Android Studio builds made
  here are), keep it in `<dir>`, and `adb install -r` it over the existing app
  on the attached phone, keeping its data. If the installed app was signed by
  another key, the install is refused and nothing is uninstalled. With no
  phone attached, the signed APK is left in `<dir>`.
- `devicectl:<device>:<dir>`: sign the unsigned iOS app on this Mac with its
  Apple Development identity (the team is read from the certificate, or set
  `MAPPER_IOS_TEAM`), keep it in `<dir>`, and install it over the existing app
  with `xcrun devicectl` (`xcrun devicectl list devices` shows the UDID).
  Free-team provisioning profiles last seven days; when none is valid, Xcode
  renews one through a stub project (Xcode must be signed in to the team).

Runs on one build host are serialized by a lock in its directory, so a delivery
and a check never share a build tree at the same time.

## Hosts

`~/.config/mapper-check/hosts.conf` (kept out of the repository), one host
per line:

```text
# name    platform  ssh-target (alias or user@host:port)  remote-dir  [ssh options]
mac       macos     local                                  -
mac-ci    macos     me@buildmac                            ~/oom-check  -i ~/.ssh/id_buildmac
linux     linux     me@linuxbox:2222                       ~/oom-check
windows   windows   winbox-wsl                             /mnt/d/oom-check
```

- `local` builds the `dev-macos` preset (Homebrew Qt) in a dedicated detached
  worktree. A full build and test run makes the Mac it runs on sluggish. Leave
  `local` out (comment the line) on a Mac someone is working at, and let a
  spare Mac (`mac-ci` above) cover macOS. That's how ours is set up: the M1
  checks macOS and the M3 stays free for interactive work.
- Remote `linux` and `macos` hosts build the `ci-linux` / `ci-macos` presets:
  Qt from the Qt installer plus vcpkg, as in CI.
- `android` builds the `ci-android` APK for `deliver.sh`, on a Linux or macOS
  host with the Android SDK (the NDK pinned in `ci.yml`) and JDK 21. It can
  share a machine and directory with that machine's own check host.
  `check-all.sh` skips Android hosts unless they are named with `--hosts`.
- `ios` builds the `ios-release` preset unsigned on a Mac with Xcode, for
  `deliver.sh`; like `android`, it is skipped unless named with `--hosts`.
- `windows` builds `ci-windows` natively. It reaches the Windows side through
  the WSL on that machine; `remote-dir` must be on a Windows drive.
- The commit under test sets its own pins: the Qt version and modules
  (`ci.yml`), the vcpkg baseline (`vcpkg.json`), the Rust toolchain
  (`rust-toolchain.toml`) and CMake (`requirements-build.txt`). The host
  installs a missing Qt or CMake version (aqtinstall, falling back to its git
  head for Qt releases the PyPI version doesn't know yet), moves vcpkg to that
  baseline, and builds in `src/build/<preset>-<pin key>`. Branches
  with different pins therefore each keep a warm, consistent tree; CMake and
  Corrosion would otherwise keep a cached Qt or Rust. Each host keeps the three
  most recent trees per preset. The local Mac keys its tree by the Rust
  toolchain.
- Builds are incremental after the first run in a tree. The first configure
  at a new vcpkg baseline builds the changed dependencies, which can take from
  20 minutes to well over an hour; the vcpkg binary cache keeps everything
  already built.
- Builds run at lower priority with half the cores (`CHECK_JOBS` overrides
  this), since our build machines also run other work.

## Setting up a host

Each setup script is idempotent. Feed it over SSH with the versions pinned in
`.github/workflows/ci.yml` and `vcpkg.json`:

```sh
v="6.10.3 0.9.1 $(python3 -c 'import json;print(json.load(open("vcpkg.json"))["builtin-baseline"])')"
ssh linuxbox 'bash -s -- '"$v" < tools/check/setup-linux-host.sh
ssh buildmac 'bash -s -- '"$v" < tools/check/setup-macos-host.sh
ssh winbox-wsl 'bash -s -- "D:\oom-check" '"$v"' 1.97.1' < tools/check/setup-windows-host.sh
```

Requirements:

- **Linux:** Ubuntu 24.04 or newer with passwordless `sudo` for apt.
- **macOS:** Xcode and Homebrew.
- **Windows:** Visual Studio 2026 with the C++ workload (the owner accepts its
  licence), and WSL with interop enabled.

Traps found while setting these up:

- **stdin:** programs started inside a script fed over SSH, including Windows
  programs through interop, read the rest of the script from stdin. Every such
  call needs `</dev/null`.
- **vcpkg root:** `vcvars64.bat` sets `VCPKG_ROOT` to Visual Studio's bundled
  vcpkg. `check-windows.ps1` re-applies ours afterwards, and starts the build
  directory over if a configure cached another vcpkg root.
- **Line endings on Windows:** Git for Windows defaults to `core.autocrlf=true`.
  Files without an eol attribute then come out with CRLF, and tests that
  regenerate them make them show as modified. The Windows check clone uses
  `core.autocrlf=false`, giving exactly the committed bytes.
- **Upstream download outages:** a vcpkg source mirror can be down (e.g.
  `download.osgeo.org` returning 502 for GEOS). Copy the archive from another
  host's `vcpkg/downloads/` (same baseline; vcpkg verifies the SHA-512) and
  rerun.
- **CUPS hangs:** Qt print support asks CUPS for the default printer. On a host
  whose CUPS client points at an unreachable server, that blocks every printing
  test for minutes. `check-host.sh` points `CUPS_SERVER` at a missing socket on
  Linux hosts.
- **Locked console (macOS and Windows):** a locked desktop never presents
  windows, so the three tests that need a visible window time out. On a locked
  host (macOS: `CGSSessionScreenIsLocked`; Windows: `LogonUI` running), the
  check sets `MAPPER_TEST_SKIP_ONSCREEN=1`, those tests skip, and the PASS line
  says so. An unlocked Mac and GitHub CI still run them. Locking found a real
  bug: wgpu could not configure the swap chain on a locked Windows desktop,
  and Mapper treated that as a GPU fault (fixed in 5725797a).
- **Qt xcb libraries:** the CI Qt installer adds the X libraries itself
  (`libxcb-icccm4`, `-keysyms1`, `-shape0`, …), so a plain host needs them
  installed explicitly.

## What this does not cover

Release packaging and signing, iOS builds, sanitizers, repeated stress runs and clean
builds from scratch. Those belong to release preparation and GitHub CI.
