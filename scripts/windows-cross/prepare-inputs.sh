#!/usr/bin/env bash
# TASK-074 side tool: the inputs of a Windows game build (scripts/coregs2_bench/game/configure.cmd), on Linux. Every input
# but one is a private/deps folder (scripts/linux/bootstrap.sh) or its Spec II inputs (scripts/linux/spec2-inputs.sh);
# this script checks each of them against the Windows pins, so a build never starts from a wrong file. build.sh passes
# them straight from deps, with their pin names given as GT4_*_PIN (native/CMakeLists.txt).
#
# The one Windows-only input is the port: private/windows-cross-build/port, the --gs-stream-hooks derivation of
# prepare_external_vulkan.py as CRLF (its pins were taken on a CRLF checkout), with the slice191 main.cpp
# (GT4_WINDOWS_CROSS_TEST: the slice200 edit is not in the repository). The runtime capsule receipts are pinned as CRLF
# too; deps holds them with LF, and both this script and the cross build compare their CRLF form.
# An existing port folder is checked and never overwritten. docs/history/linux/WINDOWS-CROSS.md.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
private=$root/private
deps=$private/deps
wx=$private/windows-cross-build
python=$private/tooling-venv/bin/python
[[ -d $deps/spec2 ]] || { echo "no $deps/spec2: run scripts/linux/bootstrap.sh and scripts/linux/spec2-inputs.sh" >&2; exit 2; }
mkdir -p "$wx"
# The port derivation writes only to immediate children of private/; the port is assembled beside its final place.
stage=wincross-stage-$$
cleanup() { rm -rf "$private/$stage"-* "$wx/.port-$$"; }
trap cleanup EXIT

sha() { sha256sum "$1" | cut -c1-64; }
crlf() { sed 's/\r$//; s/$/\r/' "$1" > "$2"; }
pin() { python3 -c 'import json,sys; d=json.load(open(sys.argv[1]))
for key in sys.argv[2:]: d=d[int(key)] if isinstance(d, list) else d[key]
print(d)' "$@"; }
expect() {  # <file> <expected sha256> <what>
    local actual
    actual=$(sha "$1")
    [[ $actual == "$2" ]] || { echo "$3: $1 is $actual, pin $2" >&2; exit 1; }
}
files() {  # <folder> <expected names...>: the folder holds exactly these files (CMake refuses any other)
    local folder=$1; shift
    [[ $(cd "$folder" && ls | sort | xargs) == "$(printf '%s\n' "$@" | sort | xargs)" ]] \
        || { echo "$folder holds other files than: $*" >&2; exit 1; }
}
capsule() {  # <deps folder> <pin file> <sources...>: sources as pinned, the receipt's CRLF form as pinned
    local from=$1 manifest=$2 f; shift 2
    files "$from" runtime.json "$@"
    for f in "$@"; do expect "$from/$f" "$(pin "$manifest" source_sha256 "$f")" "$(basename "$from")"; done
    crlf "$from/runtime.json" "$private/$stage-receipt"
    expect "$private/$stage-receipt" "$(pin "$manifest" receipt_sha256)" "$(basename "$from") receipt (as CRLF)"
}

inputs=$root/pins
release=$inputs/slice408-pcsx2.json
frame=$inputs/slice262-frame-cost-runtime.json
spec2=$inputs/slice408-spec2.json

# Port (pin name slice200-port): gpu.cpp, gpu.hpp and gs.cpp as in the frame-cost manifest, main.cpp the slice191 one.
"$python" "$root/scripts/prepare_external_vulkan.py" "$private/$stage-port" --gs-stream-hooks > /dev/null
work=$wx/.port-$$
mkdir "$work"
for f in gpu.cpp gpu.hpp gs.cpp; do
    crlf "$private/$stage-port/$f" "$work/$f"
    expect "$work/$f" "$(pin "$frame" inputs PORT "$f")" port
done
crlf "$private/$stage-port/main.cpp" "$work/main.cpp"
expect "$work/main.cpp" "$(pin "$inputs/slice191-gs-stream-runtime.json" inputs PORT main.cpp)" "port (slice191 main)"
if [[ -e $wx/port ]]; then
    diff -rq "$work" "$wx/port" > /dev/null || { echo "$wx/port exists and differs; not overwritten" >&2; exit 1; }
    echo "kept   port (already there, same files)"
else
    mv "$work" "$wx/port"
    echo "made   port"
fi

# Shaders (pin name slice153-pacing-shaders): exactly the nine SPIR-V files of the frame-cost manifest.
mapfile -t shaders < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["inputs"]["SHADERS"]))' "$frame")
files "$deps/shaders" "${shaders[@]}"
for f in "${shaders[@]}"; do expect "$deps/shaders/$f" "$(pin "$frame" inputs SHADERS "$f")" shaders; done

# Runtime capsules (slice262-frame-cost-runtime; Spec II slice276-spec2-iop-runtime, plus the IOP reboot rule sif.cpp).
capsule "$deps/frame-cost-runtime" "$frame" dmac.cpp gif.cpp hw.cpp memory.cpp system.cpp vif.cpp vu_micro.cpp
capsule "$deps/spec2/iop-runtime" "$inputs/slice276-spec2-iop-runtime.json" \
    dmac.cpp gif.cpp hw.cpp memory.cpp sif.cpp system.cpp vif.cpp vu_micro.cpp

# License guard with the frame skip hook (slice376-frame-render-license-guard-runtime), for both games.
guard=$inputs/slice376-frame-render-license-guard-runtime.json
files "$deps/frameskip-guard-runtime" cdvdfsv.cpp dispatch.cpp kernel.cpp runtime.json
for f in cdvdfsv.cpp dispatch.cpp kernel.cpp; do expect "$deps/frameskip-guard-runtime/$f" "$(pin "$guard" source_sha256 "$f")" guard; done
expect "$deps/frameskip-guard-runtime/runtime.json" "$(pin "$guard" receipt_sha256)" "guard receipt"

# Memory card, IPU, SPU2, USB, VU tables and VU0 images (no name rule; CMake checks each against its own receipt).
expect "$deps/memcard-runtime/sio2.cpp" "$(pin "$release" memcard_capsule_sha256 sio2.cpp)" memcard
expect "$deps/ipu-fast-runtime/runtime.json" "$(pin "$release" ipu_capsule_sha256)" ipu
expect "$deps/spu2-runtime/runtime.json" "$(pin "$release" spu2_capsule_sha256)" spu2
for index in 0 1; do
    name=$(basename "$(pin "$inputs/slice409-usb-runtime.json" files $index path)")
    expect "$deps/usb-runtime/$name" "$(pin "$inputs/slice409-usb-runtime.json" files $index sha256)" usb
done
expect "$deps/vu1-gen/vu1_generated.cpp" "$(pin "$release" vu1_aot generated_source_sha256)" vu1
expect "$deps/vu1-gen/manifest.json" "$(pin "$release" vu1_aot generated_manifest_sha256)" vu1
expect "$deps/vu0-gen/vu0_generated.cpp" "$(pin "$release" vu0_aot table_sha256)" vu0
expect "$deps/vu0-gen/manifest.json" "$(pin "$release" vu0_aot manifest_sha256)" vu0
expect "$deps/vu0-image/vu0_image.bin" "$(pin "$release" vu0_aot image_sha256)" "vu0 image"
expect "$deps/spec2/vu0-gen/vu0_generated.cpp" "$(pin "$spec2" vu0_aot table_sha256)" "spec2 vu0"
expect "$deps/spec2/vu0-gen/manifest.json" "$(pin "$spec2" vu0_aot manifest_sha256)" "spec2 vu0"
expect "$deps/spec2/vu0-image/vu0_image.bin" "$(pin "$spec2" vu0_aot image_sha256)" "spec2 vu0 image"

echo "all Windows inputs equal their pins: private/deps and private/windows-cross-build/port (main.cpp: the slice191 one)"
