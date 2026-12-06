#!/usr/bin/env bash
# TASK-074 side tool: the inputs of a Windows game build (scripts/coregs2_bench/game/configure.cmd), on Linux, from
# private/deps (scripts/linux/bootstrap.sh) and its Spec II inputs (scripts/linux/spec2-inputs.sh). Every file is checked
# against its pin first; nothing is copied that deps already holds.
#
# Upstream's native/CMakeLists.txt finds four inputs by name under <assets root>/private/ (the port, the shaders, the
# runtime capsules and the license guard: their pins are chosen by folder name). build.sh passes
# private/windows-cross-build as that assets root, so those names live in private/windows-cross-build/private/:
#   references                                  -> private/references (the donor)
#   slice153-pacing-shaders                     -> private/deps/shaders
#   slice376-frame-render-license-guard-runtime -> private/deps/frameskip-guard-runtime
#   slice262-frame-cost-runtime/                links to private/deps/frame-cost-runtime, plus runtime.json as CRLF
#   slice276-spec2-iop-runtime/                 links to private/deps/spec2/iop-runtime, plus runtime.json as CRLF
#   slice200-port/                              the Windows port (the --gs-stream-hooks derivation as CRLF)
# The CRLF files are the only differences from deps: their pins were taken on a CRLF checkout. Every other input
# (memory card, IPU, SPU2, USB, VU tables, VU0 images) is checked here and passed to CMake straight from private/deps.
# A name that already exists is checked and never overwritten. docs/linux/WINDOWS-CROSS.md.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
private=$root/private
deps=$private/deps
names=$private/windows-cross-build/private
python=$private/tooling-venv/bin/python
[[ -d $deps/spec2 ]] || { echo "no $deps/spec2: run scripts/linux/bootstrap.sh and scripts/linux/spec2-inputs.sh" >&2; exit 2; }
mkdir -p "$names"
# The port derivation writes only to immediate children of private/; folders are assembled as hidden siblings of their
# final name (so relative links resolve the same) and moved into place once complete.
stage=wincross-stage-$$
cleanup() { rm -rf "$private/$stage"-* "$names"/.stage-$$-*; }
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
link() {  # <name> <target relative to the name's folder>: a link to a deps folder
    local target=$names/$1
    if [[ -L $target && $(readlink "$target") == "$2" ]]; then echo "kept   $1 -> $2"
    elif [[ -e $target || -L $target ]]; then echo "$target exists and is not the link to $2; not overwritten" >&2; exit 1
    else ln -s "$2" "$target"; echo "linked $1 -> $2"; fi
}
folder() { mkdir "$names/.stage-$$-$1"; echo "$names/.stage-$$-$1"; }  # <name>: an empty staging folder for it
keep() {  # <name>: move its staging folder into place, or check an existing folder holds the same files
    local staged=$names/.stage-$$-$1 target=$names/$1
    if [[ -e $target ]]; then
        diff -rq "$staged" "$target" > /dev/null || { echo "$target exists and differs; not overwritten" >&2; exit 1; }
        echo "kept   $1 (already there, same files)"
    else
        mv "$staged" "$target"
        echo "made   $1"
    fi
}
capsule() {  # <name> <deps folder> <pin file> <sources...>: links to the sources, the receipt as CRLF
    local name=$1 from=$2 manifest=$3 work f; shift 3
    work=$(folder "$name")
    for f in "$@"; do
        expect "$from/$f" "$(pin "$manifest" source_sha256 "$f")" "$name"
        ln -s "../../../${from#"$private"/}/$f" "$work/$f"
    done
    crlf "$from/runtime.json" "$work/runtime.json"
    expect "$work/runtime.json" "$(pin "$manifest" receipt_sha256)" "$name receipt"
    keep "$name"
}

inputs=$root/docs/inputs
release=$inputs/slice408-pcsx2.json
frame=$inputs/slice262-frame-cost-runtime.json
spec2=$inputs/slice408-spec2.json

# The donor: native/CMakeLists.txt reads it at <assets root>/private/references/ps2-web-recomp.
link references ../../references

# Port: the slice200 adapter. gpu.cpp, gpu.hpp and gs.cpp are the --gs-stream-hooks derivation as CRLF; main.cpp is the
# slice191 derivation (GT4_WINDOWS_CROSS_TEST), since the slice200 edit is not in the repository.
"$python" "$root/scripts/prepare_external_vulkan.py" "$private/$stage-port" --gs-stream-hooks > /dev/null
work=$(folder slice200-port)
for f in gpu.cpp gpu.hpp gs.cpp; do
    crlf "$private/$stage-port/$f" "$work/$f"
    expect "$work/$f" "$(pin "$frame" inputs PORT "$f")" port
done
crlf "$private/$stage-port/main.cpp" "$work/main.cpp"
expect "$work/main.cpp" "$(pin "$inputs/slice191-gs-stream-runtime.json" inputs PORT main.cpp)" "port (slice191 main)"
keep slice200-port

# Shaders: exactly the nine SPIR-V files of the frame-cost manifest (CMake refuses any other file in the folder).
shaders=$(python3 -c 'import json,sys; print(" ".join(sorted(json.load(open(sys.argv[1]))["inputs"]["SHADERS"])))' "$frame")
[[ $(cd "$deps/shaders" && ls | sort | xargs) == "$shaders" ]] || { echo "$deps/shaders holds other files than $shaders" >&2; exit 1; }
for f in $shaders; do expect "$deps/shaders/$f" "$(pin "$frame" inputs SHADERS "$f")" shaders; done
link slice153-pacing-shaders ../../deps/shaders

# Runtime capsules: the Linux frame-cost capsule and the Spec II one (slice276: plus the IOP reboot rule, sif.cpp).
capsule slice262-frame-cost-runtime "$deps/frame-cost-runtime" "$frame" \
    dmac.cpp gif.cpp hw.cpp memory.cpp system.cpp vif.cpp vu_micro.cpp
capsule slice276-spec2-iop-runtime "$deps/spec2/iop-runtime" "$inputs/slice276-spec2-iop-runtime.json" \
    dmac.cpp gif.cpp hw.cpp memory.cpp sif.cpp system.cpp vif.cpp vu_micro.cpp

# License guard with the frame skip hook (docs/linux/L2-FRAME-SKIP.md); configure.cmd uses it for both games.
guard=$inputs/slice376-frame-render-license-guard-runtime.json
[[ $(cd "$deps/frameskip-guard-runtime" && ls | xargs) == "cdvdfsv.cpp dispatch.cpp kernel.cpp runtime.json" ]] \
    || { echo "$deps/frameskip-guard-runtime holds other files" >&2; exit 1; }
for f in cdvdfsv.cpp dispatch.cpp kernel.cpp; do expect "$deps/frameskip-guard-runtime/$f" "$(pin "$guard" source_sha256 "$f")" guard; done
expect "$deps/frameskip-guard-runtime/runtime.json" "$(pin "$guard" receipt_sha256)" "guard receipt"
link slice376-frame-render-license-guard-runtime ../../deps/frameskip-guard-runtime

# The inputs build.sh passes straight from deps: memory card, IPU, SPU2, USB, VU tables and VU0 images.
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
echo "checked the deps inputs build.sh uses directly (memory card, IPU, SPU2, USB, VU tables, VU0 images)"

echo "all Windows inputs equal their pins (port main.cpp: the slice191 one)"
