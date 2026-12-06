#!/usr/bin/env bash
# TASK-074 Windows cross build: GT4Recomp.exe (the launcher) for x86_64-pc-windows-msvc, built on Linux. The Linux
# counterpart of launcher/tools/build-release.ps1: the same `cargo tauri build --no-bundle`, the same path remapping and
# the same scan for build paths left in the executable; Rust from private/windows-cross-build/private/tooling/rust,
# the MSVC CRT and Windows SDK from the xwin sysroot, lld-link, clang-cl and llvm-rc (scripts/windows-cross/tooling.sh).
#
# The fork's Windows builds carry the Cargo feature `no-self-update` (owner, 2026-12-02): they never offer or install a
# launcher version (the updater would read the upstream repository); gt4-gs updates stay.
#
# Usage: scripts/windows-cross/launcher.sh installer|portable
#   output: private/windows-cross-build/launcher-target{,-portable}/x86_64-pc-windows-msvc/release/GT4Recomp.exe
# Environment (each optional): GT4_RELEASE_LABEL=rc<N> (the launcher reports <version>-rc<N>), GT4_XWIN_SYSROOT,
# GT4_LLVM_SUFFIX (default -23).
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
wx=$root/private/windows-cross-build
tooling=$wx/private/tooling
kind=${1:-}
case $kind in
installer) features=no-self-update target_dir=$wx/launcher-target ;;
portable)  features=no-self-update,portable target_dir=$wx/launcher-target-portable ;;
*) echo "usage: $0 installer|portable" >&2; exit 2 ;;
esac
label=${GT4_RELEASE_LABEL:-}
[[ -z $label || $label =~ ^rc[1-9][0-9]*$ ]] || { echo "GT4_RELEASE_LABEL must be empty or rc<N>, got '$label'" >&2; exit 2; }
export GT4_RELEASE_LABEL=$label

sysroot=${GT4_XWIN_SYSROOT:-$tooling/msvc-sysroot}
suffix=${GT4_LLVM_SUFFIX:--23}
[[ -f $sysroot/crt/include/vcruntime.h ]] || { echo "no xwin sysroot at $sysroot (run scripts/windows-cross/tooling.sh)" >&2; exit 2; }
export RUSTUP_HOME=$tooling/rust/rustup CARGO_HOME=$tooling/rust/cargo
export PATH=$CARGO_HOME/bin:$PATH
export CARGO_TARGET_DIR=$target_dir
# cargo-tauri is shared with the Linux AppImage (scripts/linux/appimage.sh), so it stays in private/tooling.
tauri=${GT4_TAURI_CLI:-$root/private/tooling/tauri-cli/bin/cargo-tauri}
[[ -x $tauri ]] || cargo install tauri-cli --version "^2" --locked --root "$root/private/tooling/tauri-cli"
triple=x86_64-pc-windows-msvc

# C/C++ of the crates (cc), the resource compiler (embed-resource) and the linker, all against the xwin sysroot.
includes=("$sysroot/crt/include" "$sysroot/sdk/include/ucrt" "$sysroot/sdk/include/um" "$sysroot/sdk/include/shared" "$sysroot/sdk/include/winrt")
cflags="--target=$triple -Wno-unused-command-line-argument"
for dir in "${includes[@]}"; do cflags+=" /imsvc$dir"; done
export CC_x86_64_pc_windows_msvc=clang-cl CXX_x86_64_pc_windows_msvc=clang-cl
export AR_x86_64_pc_windows_msvc=llvm-lib$suffix
export CFLAGS_x86_64_pc_windows_msvc=$cflags CXXFLAGS_x86_64_pc_windows_msvc=$cflags
export RC_x86_64_pc_windows_msvc=llvm-rc$suffix RC=llvm-rc$suffix
INCLUDE=$(IFS=';'; echo "${includes[*]}")
export INCLUDE
export CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER=lld-link
export GT4_SDL3_ROOT=$tooling/sdl3-3.4.18

# Path remapping (as build-release.ps1): the broad prefixes first, rustc uses the last match. One flag per entry.
flags=()
for pair in "$HOME=/home" "$root=/gt4recomp" "$target_dir=/target" "$RUSTUP_HOME=/rustup" "$CARGO_HOME=/cargo"; do
    flags+=("--remap-path-prefix=$pair")
done
for dir in crt/lib/x86_64 sdk/lib/um/x86_64 sdk/lib/ucrt/x86_64; do flags+=("-Lnative=$sysroot/$dir"); done
CARGO_ENCODED_RUSTFLAGS=$(IFS=$'\x1f'; echo "${flags[*]}")
export CARGO_ENCODED_RUSTFLAGS

# The Tauri CLI may rewrite Cargo.toml files: keep their bytes and put them back.
saved=$(mktemp -d)
trap 'rm -rf "$saved"' EXIT
mapfile -t manifests < <(cd "$root/launcher" && find . -name Cargo.toml -not -path '*/target/*')
for manifest in "${manifests[@]}"; do mkdir -p "$saved/$(dirname "$manifest")"; cp "$root/launcher/$manifest" "$saved/$manifest"; done
restore() {
    for manifest in "${manifests[@]}"; do
        cmp -s "$saved/$manifest" "$root/launcher/$manifest" || { cp "$saved/$manifest" "$root/launcher/$manifest"; echo "restored $manifest"; }
    done
}
status=0
(cd "$root/launcher/crates/gt4l-tauri" && "$tauri" build --no-bundle --target "$triple" --features "$features") || status=$?
restore
[[ $status == 0 ]] || { echo "cargo tauri build failed ($status)" >&2; exit "$status"; }

exe=$target_dir/$triple/release/GT4Recomp.exe
# No build path may stay in the executable (ASCII or UTF-16).
python3 -I -c '
import sys
data = open(sys.argv[1], "rb").read().lower()
hits = [needle for needle in dict.fromkeys(sys.argv[2:]) if len(needle) >= 4 and
        (needle.lower().encode() in data or needle.lower().encode("utf-16-le") in data)]
for needle in hits:
    print("build path left in the executable:", needle)
sys.exit(1 if hits else 0)
' "$exe" "$HOME" "$root" "$target_dir" "$RUSTUP_HOME" "$CARGO_HOME" "/$USER/" "/home/" || { echo "build paths left in $exe" >&2; exit 1; }
echo "GT4Recomp.exe ($kind build${label:+, label $label}): $(stat -c %s "$exe") bytes, sha256 $(sha256sum "$exe" | cut -c1-64); no user or build path found"
