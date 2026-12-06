#!/usr/bin/env bash
# TASK-074 L4: the steps of scripts/linux/compat-build.sh that run inside the Ubuntu 24.04 container. Not meant to be
# run on the host.
#
#   inside.sh games      both games, from the CMake initial caches of private/deps and the host's PGO profiles
#   inside.sh appimage   scripts/linux/appimage.sh with the container's game builds
set -euo pipefail

root=$(cd "$(dirname "$0")/../../.." && pwd)
[[ -f /etc/os-release ]] && . /etc/os-release
[[ ${ID:-} == ubuntu ]] || { echo "inside.sh runs in the compat container (scripts/linux/compat-build.sh)" >&2; exit 2; }

glslang=$(readlink -f /usr/local/bin/glslangValidator)
llvm_bin=/usr/lib/llvm-23/bin

# The settings come from a deps CMake initial cache (-C); the -D arguments after it replace the entries that name host
# programs (compilers, Python, glslang) and set the PGO step.
build_game() {  # <CMake initial cache> <profile folder> <output build dir>
    local preset=$1 profiles=$2 out=$3
    [[ -f $preset ]] || { echo "no $preset (scripts/linux/bootstrap.sh, spec2-inputs.sh)" >&2; exit 2; }
    local optimisation=(-DGT4_LINUX_PGO= -DGT4_LINUX_THINLTO=OFF)
    if [[ -z ${GT4_COMPAT_PLAIN:-} ]]; then
        [[ -f $profiles/game.profdata ]] || { echo "no PGO profile $profiles/game.profdata (or set GT4_COMPAT_PLAIN=1)" >&2; exit 2; }
        optimisation=(-DGT4_LINUX_PGO=use "-DGT4_LINUX_PGO_PROFILE=$profiles/game.profdata" -DGT4_LINUX_THINLTO=ON
            "-DGT4_LLVM_AR=$llvm_bin/llvm-ar" "-DGT4_LLVM_RANLIB=$llvm_bin/llvm-ranlib")
    fi
    rm -rf "$out"
    cmake -C "$preset" -S "$root" -B "$out" -G Ninja "${optimisation[@]}" \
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
    build_game "$root/private/deps/linux.cmake" "$root/private/release/gt4-pgo" "$root/private/release/compat/gt4-build"
    build_game "$root/private/deps/linux-spec2.cmake" "$root/private/release/spec2-pgo" \
        "$root/private/release/compat/spec2-build"
    ;;
appimage)
    tauri=$HOME/tauri-cli/bin/cargo-tauri
    GT4_LINUX_GT4_BUILD=$root/private/release/compat/gt4-build GT4_LINUX_SPEC2_BUILD=$root/private/release/compat/spec2-build \
    GT4_LINUX_APPIMAGE_OUT=$root/private/release/compat/appimage CARGO_TARGET_DIR=$root/private/release/compat/target \
    GT4_TAURI_CLI=$tauri GT4_APPIMAGE_RUNTIME=$root/private/tooling/appimage/runtime-x86_64 GT4_APPIMAGE_FLAVOUR=compat \
        bash "$root/scripts/linux/appimage.sh"
    ;;
*)
    echo "usage: $0 games | appimage" >&2
    exit 2
    ;;
esac
