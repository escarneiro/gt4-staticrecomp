#!/usr/bin/env bash
# TASK-074 L4: the steps of scripts/linux/compat-build.sh that run inside the Ubuntu 24.04 container. Not meant to be
# run on the host.
#
#   inside.sh games      both games, from the GT4_* settings of the Tumbleweed PGO builds
#   inside.sh appimage   scripts/linux/appimage.sh with the container's game builds
set -euo pipefail

root=$(cd "$(dirname "$0")/../../.." && pwd)
[[ -f /etc/os-release ]] && . /etc/os-release
[[ ${ID:-} == ubuntu ]] || { echo "inside.sh runs in the compat container (scripts/linux/compat-build.sh)" >&2; exit 2; }

glslang=$(readlink -f /usr/local/bin/glslangValidator)
llvm_bin=/usr/lib/llvm-23/bin

# The settings of a Tumbleweed build as -D arguments, without the ones that name host programs or the PGO step.
base_arguments() {  # <build dir>
    grep -E '^(CMAKE_BUILD_TYPE|GT4_[A-Z0-9_]+):[A-Z]+=' "$1/CMakeCache.txt" \
        | grep -vE '^GT4_(LINUX_PGO|LINUX_PGO_PROFILE|LINUX_THINLTO|LLVM_AR|LLVM_RANLIB|PYTHON|HW_GLSLANG|HW_GLSLANG_SHA256|LINUX_GLSLANG|LAVAPIPE_ICD):' \
        | sed 's/^/-D/'
}

build_game() {  # <Tumbleweed build with the settings> <profile folder> <output build dir>
    local base=$1 profiles=$2 out=$3
    [[ -f $base/CMakeCache.txt ]] || { echo "no settings in $base" >&2; exit 2; }
    mapfile -t arguments < <(base_arguments "$base")
    local optimisation=(-DGT4_LINUX_PGO= -DGT4_LINUX_THINLTO=OFF)
    if [[ -z ${GT4_COMPAT_PLAIN:-} ]]; then
        [[ -f $profiles/game.profdata ]] || { echo "no PGO profile $profiles/game.profdata (or set GT4_COMPAT_PLAIN=1)" >&2; exit 2; }
        optimisation=(-DGT4_LINUX_PGO=use "-DGT4_LINUX_PGO_PROFILE=$profiles/game.profdata" -DGT4_LINUX_THINLTO=ON
            "-DGT4_LLVM_AR=$llvm_bin/llvm-ar" "-DGT4_LLVM_RANLIB=$llvm_bin/llvm-ranlib")
    fi
    rm -rf "$out"
    cmake -S "$root" -B "$out" -G Ninja "${arguments[@]}" "${optimisation[@]}" \
        -DCMAKE_C_COMPILER=/usr/bin/clang-23 -DCMAKE_CXX_COMPILER=/usr/bin/clang++-23 \
        -DGT4_PYTHON=/opt/gt4-venv/bin/python \
        "-DGT4_HW_GLSLANG=$glslang" "-DGT4_HW_GLSLANG_SHA256=$(sha256sum "$glslang" | cut -d' ' -f1)" \
        "-DGT4_LINUX_GLSLANG=$glslang" -DGT4_LAVAPIPE_ICD=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json \
        -DSDL3_DIR=/usr/local/lib/cmake/SDL3
    cmake --build "$out" --target gt4_linux_window
    ( cd "$out" && sha256sum gt4_linux_window | tee receipt.txt )
}

case ${1:-} in
games)
    build_game "$root/private/linux074-pgo-build" "$root/private/linux074-pgo" "$root/private/linux074-compat-build"
    build_game "$root/private/linux074-spec2-pgo-build" "$root/private/linux074-spec2-pgo" \
        "$root/private/linux074-compat-spec2-build"
    ;;
appimage)
    tauri=$HOME/tauri-cli/bin/cargo-tauri
    GT4_LINUX_GT4_BUILD=$root/private/linux074-compat-build GT4_LINUX_SPEC2_BUILD=$root/private/linux074-compat-spec2-build \
    GT4_LINUX_APPIMAGE_OUT=$root/private/linux074-compat-appimage CARGO_TARGET_DIR=$root/private/linux074-compat-target \
    GT4_TAURI_CLI=$tauri GT4_APPIMAGE_RUNTIME=$root/private/tooling/appimage/runtime-x86_64 \
        bash "$root/scripts/linux/appimage.sh"
    ;;
*)
    echo "usage: $0 games | appimage" >&2
    exit 2
    ;;
esac
