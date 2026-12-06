#!/usr/bin/env bash
# TASK-074 L2 performance: profile-guided optimisation (PGO) and ThinLTO of the whole Linux game, the Linux counterpart
# of scripts/coregs2_bench/pgo-all.sh (cmake/LinuxHost.cmake: GT4_LINUX_PGO, GT4_LINUX_THINLTO). Three steps:
#
#   scripts/linux/pgo-build.sh instrument            build the instrumented game (private/release/gt4-pgo-gen)
#   scripts/linux/pgo-build.sh train <disc> <card>   play it through play.sh; close the window normally to write the
#                                                    profile (Ctrl-C or a crash writes nothing). Run it more than once
#                                                    to cover more scenes: every session adds a profile.
#   scripts/linux/pgo-build.sh optimize              merge the profiles, build with PGO and ThinLTO
#                                                    (private/release/gt4-pgo-build); play it with
#                                                    GT4_LINUX_BUILD=private/release/gt4-pgo-build scripts/linux/play.sh ...
#
# GT4_LINUX_GAME=spec2 does the same for Spec II (docs/history/linux/L2-SPEC2.md): private/release/spec2-pgo-gen, spec2-pgo and
# spec2-pgo-build.
#
# The settings are the plain release build's: the CMake initial cache of private/deps (linux.cmake for v2.00,
# linux-spec2.cmake for Spec II; GT4_LINUX_PRESET names another), so the PGO build gets the same units, capsules and
# pins. The profiles (private/release/<game>-pgo) hold only function hashes and counters, but of code translated from
# the game: they stay in private/. Needs llvm-profdata, llvm-ar and llvm-ranlib of the clang in use (openSUSE: zypper
# install llvm).
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
case ${GT4_LINUX_GAME:-gt4} in
    gt4)   game=gt4; preset=linux.cmake ;;
    spec2) game=spec2; preset=linux-spec2.cmake ;;
    *)     echo "GT4_LINUX_GAME must be gt4 or spec2" >&2; exit 2 ;;
esac
release=$root/private/release
gen=$release/$game-pgo-gen
use=$release/$game-pgo-build
profiles=$release/$game-pgo
preset=${GT4_LINUX_PRESET:-$root/private/deps/$preset}
[[ -f $preset ]] || { echo "no $preset (scripts/linux/bootstrap.sh; Spec II: scripts/linux/spec2-inputs.sh)" >&2; exit 2; }
step=${1:-}

tool() {  # <name>: the LLVM tool next to the preset's clang, else on PATH
    local clang dir major
    clang=$(sed -n 's/^set(CMAKE_CXX_COMPILER "\(.*\)" CACHE.*/\1/p' "$(dirname "$preset")/linux.cmake")
    clang=$(command -v "${clang:-clang++}")
    dir=$(dirname "$(readlink -f "$clang")")
    major=$("$clang" --version | sed -n 's/.*clang version \([0-9]*\).*/\1/p' | head -1)
    for candidate in "$dir/$1" "$1" "$1-$major"; do
        if command -v "$candidate" > /dev/null; then command -v "$candidate"; return; fi
    done
    echo "$1 not found (openSUSE: zypper install llvm)" >&2
    exit 2
}

configure_and_build() {  # <build dir> <extra -D arguments...>
    local dir=$1; shift
    cmake -C "$preset" -S "$root" -B "$dir" -G Ninja "$@"
    cmake --build "$dir" --target gt4_linux_window
}

case $step in
instrument)
    configure_and_build "$gen" -DGT4_LINUX_PGO=generate -DGT4_LINUX_THINLTO=OFF
    echo "instrumented game: $gen/gt4_linux_window"
    ;;
train)
    [[ $# -ge 3 ]] || { echo "usage: $0 train <disc image> <memory card> [game arguments...]" >&2; exit 2; }
    [[ -x $gen/gt4_linux_window ]] || { echo "run '$0 instrument' first" >&2; exit 2; }
    mkdir -p "$profiles/raw"
    shift
    # %p: one file per process; %m: per binary signature, so a rebuilt instrumented game never merges into old files.
    GT4_LINUX_BUILD=$gen LLVM_PROFILE_FILE="$profiles/raw/play-%p-%m.profraw" "$root/scripts/linux/play.sh" "$@"
    ls -l "$profiles"/raw/*.profraw
    ;;
optimize)
    shopt -s nullglob
    raw=("$profiles"/raw/*.profraw)
    [[ ${#raw[@]} -gt 0 ]] || { echo "no profiles in $profiles/raw: run '$0 train' and close the window normally" >&2; exit 2; }
    "$(tool llvm-profdata)" merge -o "$profiles/game.profdata" "${raw[@]}"
    # Objects from an earlier profile must not survive into the ThinLTO link: start from an empty folder.
    rm -rf "$use"
    configure_and_build "$use" -DGT4_LINUX_PGO=use "-DGT4_LINUX_PGO_PROFILE=$profiles/game.profdata" -DGT4_LINUX_THINLTO=ON
    ( cd "$use" && sha256sum gt4_linux_window "$profiles/game.profdata" | tee receipt.txt )
    echo "play it with: GT4_LINUX_GAME=${GT4_LINUX_GAME:-gt4} scripts/linux/play.sh <disc> <card> (uses $use)"
    ;;
*)
    echo "usage: $0 instrument | train <disc> <card> [game arguments...] | optimize" >&2
    exit 2
    ;;
esac
