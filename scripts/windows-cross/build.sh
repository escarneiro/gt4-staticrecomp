#!/usr/bin/env bash
# TASK-074: the Windows games cross-compiled on Linux (clang-cl, lld-link, xwin): GT4 v2.00 and Spec II. The same CMake
# as scripts/coregs2_bench/game/configure.cmd, with the inputs of prepare-inputs.sh and GT4_WINDOWS_CROSS_TEST=ON;
# CoreGS 2.0 shaders from the system glslangValidator (its own hash, as the Linux build). Plain Release, no PGO; the
# executables never equal a release pin.
#
#   scripts/windows-cross/build.sh ee [v200|spec2]     the EE game library from private/deps{,/spec2}/release-units
#                                                      (private/windows-cross-build/ee-build, spec2-ee-build)
#   scripts/windows-cross/build.sh game [v200|spec2]   the game (private/windows-cross-build/build/gt4vulkan.exe,
#                                                      spec2-build/gt4vulkan-spec2.exe)
# The inputs come straight from private/deps (checked by prepare-inputs.sh), the port from private/windows-cross-build/port.
# native/CMakeLists.txt recognises the port, shaders, runtime capsule and guard by their pin names (GT4_*_PIN).
# Extra arguments after the target go to the game's cmake configure. docs/history/linux/WINDOWS-CROSS.md.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
private=$root/private
wx=$private/windows-cross-build
deps=$private/deps
tooling=$wx/tooling
sysroot=${GT4_XWIN_SYSROOT:-$tooling/msvc-sysroot}
suffix=${GT4_LLVM_SUFFIX:--23}
python=$private/tooling-venv/bin/python
flags="/O2 /Ob2 /DNDEBUG /clang:-msse4.1 /Z7 -gline-tables-only"
toolchain=(-G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_TOOLCHAIN_FILE=$root/scripts/windows-cross/clang-cl-xwin.cmake"
           "-DGT4_XWIN_SYSROOT=$sysroot" "-DGT4_LLVM_SUFFIX=$suffix")
target=${2:-v200}
case $target in
v200)
    ee=$wx/ee-build game=$wx/build units=$deps/release-units
    target_args=(-DGT4_EE_PROFILE=aspect -DGT4_TARGET=v200 "-DGT4_PERF_RUNTIME_SOURCE=$deps/frame-cost-runtime" -DGT4_PERF_RUNTIME_PIN=slice262-frame-cost-runtime
                 "-DGT4_VU0_GENERATED_DIR=$deps/vu0-gen" "-DGT4_VU0_IMAGE_FILE=$deps/vu0-image/vu0_image.bin")
    ;;
spec2)
    ee=$wx/spec2-ee-build game=$wx/spec2-build units=$deps/spec2/release-units
    target_args=(-DGT4_EE_PROFILE=spec2 -DGT4_TARGET=spec2 "-DGT4_PERF_RUNTIME_SOURCE=$deps/spec2/iop-runtime" -DGT4_PERF_RUNTIME_PIN=slice276-spec2-iop-runtime
                 "-DGT4_VU0_GENERATED_DIR=$deps/spec2/vu0-gen" "-DGT4_VU0_IMAGE_FILE=$deps/spec2/vu0-image/vu0_image.bin")
    ;;
*)
    echo "unknown target '$target' (v200 or spec2)" >&2; exit 2 ;;
esac

case ${1:-} in
ee)
    cmake -S "$root/tools/ee_producer" -B "$ee" "${toolchain[@]}" "-DCMAKE_CXX_FLAGS_RELEASE=$flags" \
        "-DGT4_DONOR=$private/references/ps2-web-recomp" "-DGT4_PYTHON=$python" \
        "-DGT4_GENERATED=$units" -DGT4_BUILD_TRANSLATOR=OFF -DGT4_FAST_HEADERS=ON
    cmake --build "$ee" --target ps2game
    sha256sum "$ee/ps2game.lib"
    ;;
game)
    [[ -f $ee/ps2game.lib ]] || { echo "run '$0 ee' first" >&2; exit 2; }
    library_sha=$(sha256sum "$ee/ps2game.lib" | cut -c1-64)
    cmake -S "$root" -B "$game" "${toolchain[@]}" \
        "-DCMAKE_CXX_FLAGS_RELEASE=$flags" "-DCMAKE_C_FLAGS_RELEASE=$flags" \
        "-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/INCREMENTAL:NO /DEBUG /OPT:REF /OPT:ICF /PDBALTPATH:%_PDB%" \
        -DGT4_WINDOWS_CROSS_TEST=ON "-DGT4_VULKAN_HEADERS=$tooling/vulkan-sdk-cross/Include" \
        "${target_args[@]}" \
        -DGT4_HW_GS=ON "-DGT4_HW_VULKAN_SDK=$tooling/vulkan-sdk-cross" "-DGT4_HW_GLSLANG=$(command -v glslangValidator)" \
        "-DGT4_HW_GLSLANG_SHA256=$(sha256sum "$(command -v glslangValidator)" | cut -c1-64)" \
        "-DGT4_IPU_RUNTIME_SOURCE=$deps/ipu-fast-runtime" \
        "-DGT4_LICENSE_GUARD_SOURCE=$deps/frameskip-guard-runtime" \
        -DGT4_LICENSE_GUARD_PIN=slice376-frame-render-license-guard-runtime \
        "-DGT4_MEMCARD_RUNTIME_SOURCE=$deps/memcard-runtime" \
        "-DGT4_SPU2_RUNTIME_SOURCE=$deps/spu2-runtime" \
        "-DGT4_USB_RUNTIME_SOURCE=$deps/usb-runtime" \
        "-DGT4_PORT_DIR=$wx/port" -DGT4_PORT_PIN=slice200-port "-DGT4_PYTHON=$python" -DGT4_RELEASE_DISTRIBUTION=ON \
        "-DGT4_SDL3_ROOT=$tooling/sdl3-3.4.18" \
        "-DGT4_SHADER_DIR=$deps/shaders" -DGT4_SHADER_PIN=slice153-pacing-shaders \
        "-DGT4_VU1_GENERATED_DIR=$deps/vu1-gen" \
        "-DGT4_EE_LIBRARY=$ee/ps2game.lib" "-DGT4_EE_LIBRARY_SHA256=$library_sha" "${@:3}"
    cmake --build "$game" --target gt4vulkan
    sha256sum "$game"/gt4vulkan*.exe
    ;;
*)
    echo "usage: $0 ee|game [v200|spec2] [extra cmake arguments...]" >&2
    exit 2
    ;;
esac
