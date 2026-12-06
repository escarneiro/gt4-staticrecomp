#!/usr/bin/env bash
# From a fresh clone to everything a Linux build of GT4 v2.00 needs, in one command. Each input is derived from the
# user's own disc and checked against its pin in docs/inputs/ (by the scripts below, which stop at the first
# difference). The steps are the ones docs/linux/L1-GAME-LIBRARY.md, L1-VULKAN.md and scripts/linux/v200-inputs.sh
# describe one by one.
#
# Usage: scripts/linux/bootstrap.sh <GT4 v2.00 ISO (SCUS-97328)>
#   CXX   C++ compiler (default clang++)
#   DEPS  output folder (default private/deps); must not exist yet
#
# Writes:
#   private/tooling-venv/                  Python for the derivation scripts (kept if present)
#   private/references/ps2-web-recomp/     the donor at its pinned commit, CRLF checkout (kept if present; its path is
#                                          part of the pins, so it cannot move into DEPS)
#   private/fingerprint-check/CORE.GT4     the game code file from the disc (kept if present)
#   DEPS/<input>/                          every derived build input, named by function (list in DEPS/README)
#   DEPS/linux.cmake                       CMake initial cache: all GT4_* paths for the plain (CoreGS 2.0) build
#   DEPS/linux-coregs3.cmake               the same with the CoreGS 3.0 hooks (TASK-090)
#
# Then:  cmake -C private/deps/linux-coregs3.cmake -S . -B private/build -G Ninja && cmake --build private/build
#
# The derivation scripts only write to immediate children of private/, so each input is made in a staging folder
# there and moved into DEPS once checked. Needs: git, cmake, ninja, the C++ compiler, cargo, python3, glslangValidator,
# SDL3 and Vulkan development files, and network access (pip, the donor, cargo crates).
set -euo pipefail

if [[ $# -ne 1 ]]; then
    sed -n '7,10p' "$0" >&2
    exit 2
fi
iso=$(realpath "$1")
[[ -f $iso ]] || { echo "no ISO at $1" >&2; exit 2; }
root=$(cd "$(dirname "$0")/../.." && pwd -P)
cd "$root"
cxx=${CXX:-clang++}
deps=$(realpath -m "${DEPS:-private/deps}")
[[ ! -e $deps ]] || { echo "$deps exists; remove it or choose another DEPS" >&2; exit 2; }
for tool in git cmake ninja "$cxx" cargo python3 glslangValidator; do
    command -v "$tool" > /dev/null || { echo "missing tool: $tool" >&2; exit 2; }
done

mkdir -p private
venv=private/tooling-venv
py=$root/$venv/bin/python
donor=private/references/ps2-web-recomp
donor_commit=1b4808793a12c45125262fd2d5f50a9ec9f7c020
stage=bootstrap-$$
work=$root/private/$stage
cleanup() { rm -rf "$root/private/$stage"-*; }
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }

step "1/8 Python environment ($venv)"
if [[ ! -x $py ]]; then
    python3 -m venv "$venv"
    "$py" -m pip install --quiet -r scripts/requirements.txt
fi
"$py" -I -c 'import pycdlib' || { echo "$venv lacks scripts/requirements.txt" >&2; exit 1; }

step "2/8 Donor at $donor_commit ($donor)"
if [[ ! -e $donor ]]; then
    git init --quiet "$donor"
    git -C "$donor" config core.autocrlf true  # the source pins were taken on a CRLF checkout
    git -C "$donor" remote add origin https://github.com/snuri00/ps2-web-recomp
    git -C "$donor" fetch --quiet --depth 1 origin "$donor_commit"
    git -C "$donor" -c advice.detachedHead=false checkout --quiet FETCH_HEAD
fi
# ee_producer.py prepare checks the commit, a clean worktree and every source pin.

step "3/8 CORE.GT4 from the disc (private/fingerprint-check)"
# Only CORE is taken: prepare --iso would check the whole disc, which refuses images whose SYSTEM.CNF differs.
if [[ ! -f private/fingerprint-check/CORE.GT4 ]]; then
    mkdir -p private/fingerprint-check
    "$py" -I - "$iso" docs/inputs/usa-v2.00.json private/fingerprint-check/CORE.GT4 <<'EOF'
import json, sys, pycdlib
iso, manifest, out = sys.argv[1:]
size = json.load(open(manifest))['files']['/CORE.GT4;1']['size_bytes']
image = pycdlib.PyCdlib()
image.open(iso)
try:
    with image.open_file_from_iso(iso_path='/CORE.GT4;1') as source:
        data = source.read(size + 1)
finally:
    image.close()
open(out, 'wb').write(data)
EOF
fi

step "4/8 Producer: the game code translated and compiled (several minutes)"
tools/ee_producer/build_linux.sh . "$work-ee-producer" "$cxx"

step "5/8 Shaders (tools/wgsl_spirv on the donor gs.wgsl)"
cargo build --quiet --release --locked --manifest-path tools/wgsl_spirv/Cargo.toml --target-dir "$work-wgsl"
"$work-wgsl/release/gt4-wgsl-spirv" "$donor/runtime/src/gs/gpu/gs.wgsl" "$work-shaders"
# CMake checks the shaders against the slice114 pins when it configures.

step "6/8 VU recompiler (a donor-only configure, one target)"
cmake -S . -B "$work-vurecomp" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$cxx" \
    -DGT4_DONOR="$root/$donor" > /dev/null
cmake --build "$work-vurecomp" --target gt4_vu_recomp > /dev/null

step "7/8 The other inputs: VU tables, capsules, port, release units"
GT4_LINUX_VU_RECOMP="$work-vurecomp/gt4_vu_recomp" scripts/linux/v200-inputs.sh "$stage"
"$py" -I scripts/coregs3_units.py "$work-release-units" "$work-coregs3-units" > /dev/null
echo "ok  CoreGS 3.0 units (the CMake check strips the hooks and compares with the slice408 pin)"

step "8/8 Into $deps"
mkdir -p "$deps"
inputs="ee-producer shaders port-hw vu1-image vu1-gen vu0-image vu0-gen frame-cost-runtime frameskip-guard-runtime
usb-runtime memcard-runtime spu2-runtime ipu-fast-runtime release-units coregs3-units"
for input in $inputs; do
    mv "$work-$input" "$deps/$input"
done
mv "$work-release-units.camera360-units.json" "$deps/release-units.camera360-units.json"
mv "$work-coregs3-units.coregs3-units.json" "$deps/coregs3-units.coregs3-units.json"
# Only the producer's outputs are used from here on (libps2game.a, linux-library.json, the ELF, tool-build/eerecomp);
# its CMake trees still name the staging path and are not reconfigured.

cat > "$deps/linux.cmake" <<EOF
# CMake initial cache written by scripts/linux/bootstrap.sh: cmake -C <this file> -S . -B <build> -G Ninja
set(CMAKE_BUILD_TYPE Release CACHE STRING "")
set(CMAKE_CXX_COMPILER "$cxx" CACHE STRING "")
set(GT4_DONOR "$root/$donor" CACHE PATH "")
set(GT4_PYTHON "$py" CACHE FILEPATH "")
set(GT4_LINUX_HW_GS ON CACHE BOOL "")
set(GT4_LINUX_PRODUCER "$deps/ee-producer" CACHE PATH "")
set(GT4_LINUX_PORT_DIR "$deps/port-hw" CACHE PATH "")
set(GT4_LINUX_SHADER_DIR "$deps/shaders" CACHE PATH "")
set(GT4_LINUX_RUNTIME_CAPSULE "$deps/frame-cost-runtime" CACHE PATH "")
set(GT4_LINUX_LICENSE_GUARD "$deps/frameskip-guard-runtime" CACHE PATH "")
set(GT4_LINUX_VU1_GENERATED_DIR "$deps/vu1-gen" CACHE PATH "")
set(GT4_LINUX_VU0_GENERATED_DIR "$deps/vu0-gen" CACHE PATH "")
set(GT4_LINUX_VU0_IMAGE "$deps/vu0-image/vu0_image.bin" CACHE FILEPATH "")
set(GT4_LINUX_USB_RUNTIME "$deps/usb-runtime" CACHE PATH "")
set(GT4_LINUX_MEMCARD_RUNTIME "$deps/memcard-runtime" CACHE PATH "")
set(GT4_LINUX_SPU2_RUNTIME "$deps/spu2-runtime" CACHE PATH "")
set(GT4_LINUX_IPU_RUNTIME "$deps/ipu-fast-runtime" CACHE PATH "")
set(GT4_LINUX_GAME_UNITS "$deps/release-units" CACHE PATH "")
EOF
cat > "$deps/linux-coregs3.cmake" <<EOF
# CMake initial cache written by scripts/linux/bootstrap.sh: the plain build plus the CoreGS 3.0 hooks (TASK-090).
include("\${CMAKE_CURRENT_LIST_DIR}/linux.cmake")
set(GT4_COREGS3 ON CACHE BOOL "")
set(GT4_LINUX_GAME_UNITS "$deps/coregs3-units" CACHE PATH "" FORCE)  # FORCE: linux.cmake already set it
EOF
cat > "$deps/README" <<'EOF'
Written by scripts/linux/bootstrap.sh from the user's disc; every input equals its pin in docs/inputs/.
Recreate: delete this folder and run the script again.

ee-producer/              the game code (EE) translated to C++ and compiled: libps2game.a, the ELF, the translator
shaders/                  SPIR-V of the donor's GS shaders
port-hw/                  the Vulkan host adapter with the GS stream hooks and Linux surfaces
vu1-image/, vu1-gen/      VU1 microcode and its ahead-of-time table
vu0-image/, vu0-gen/      VU0 microcode and its ahead-of-time table
frame-cost-runtime/       runtime capsule with frame cost and GS stream
frameskip-guard-runtime/  frame render guard capsule with the frame skip hook
usb-runtime/              racing wheel (Driving Force Pro) capsule
memcard-runtime/          memory card flush capsule
spu2-runtime/             sound capsule
ipu-fast-runtime/         video decoder capsule
release-units/            the release game units (aspect patch, camera hooks)
coregs3-units/            the release units with the CoreGS 3.0 hook calls
linux.cmake               CMake initial cache for the plain build
linux-coregs3.cmake       the same with CoreGS 3.0
EOF

printf '\nDone: every input equals its pin. Build with:\n'
printf '  cmake -C %s/linux-coregs3.cmake -S . -B private/build -G Ninja\n' "${deps#"$root"/}"
printf '  cmake --build private/build && ctest --test-dir private/build -j8\n'
