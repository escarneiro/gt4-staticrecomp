#!/usr/bin/env bash
# TASK-074 + TASK-100: derive every Spec II input of the Linux build from the player's Spec II disc, each checked against
# the Windows release pins (docs/history/linux/L2-SPEC2.md). Nothing is written over: every output folder must be new.
#
# Usage: scripts/linux/spec2-inputs.sh <Spec II 1.10 disc image>
# Writes private/deps/spec2/ (must not exist yet; DEPS names another deps folder) and the CMake initial cache
# private/deps/linux-spec2.cmake (the v2.00 linux.cmake with the Spec II inputs):
#     elf/             derived SCUS_974.36 (spec2_elf_patch.py)                    pin pins/spec2-elf.json
#     ee-producer/     entry-seeds.txt and generated/ (the S8c translation)         pin spec2-ee-generated.json
#     release-units/   camera360_units.py spec2 output (GT4_LINUX_GAME_UNITS)       pin slice408-spec2.json
#     vu0-image/, vu0-gen/   the Spec II VU0 image and table                       pin slice408-spec2.json
#     iop-runtime/     prepare_perf_runtime.py ... --spec2-iop (slice276 profile)  pin slice276-spec2-iop-runtime.json
#     guard-runtime/   prepare_license_guard.py --display-aspect --frame-counters  pin slice408-spec2.json (a check
#                      only: the build uses deps/frameskip-guard-runtime, which has the frame skip hook)
# Build: cmake -C private/deps/linux-spec2.cmake -S . -B private/build-spec2 -G Ninja && cmake --build private/build-spec2
#
# Needs scripts/linux/bootstrap.sh's private/deps (the translator deps/ee-producer/tool-build/eerecomp; the VU1 table,
# port, shaders, USB, memory card, SPU2 and IPU capsules are the v2.00 ones, same pins) and gt4_vu_recomp from a
# configured Linux build (GT4_LINUX_VU_RECOMP, default private/build-ref, else private/build). The derivation scripts
# only write to immediate children of private/, so each input is made in a staging folder there and moved once checked.
set -euo pipefail

[[ $# -eq 1 ]] || { echo "usage: $0 <Spec II disc image>" >&2; exit 2; }
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
disc=$1
deps=$(realpath -m "${DEPS:-private/deps}")
py=private/tooling-venv/bin/python
translator=$deps/ee-producer/tool-build/eerecomp
vu_recomp=${GT4_LINUX_VU_RECOMP:-private/build-ref/gt4_vu_recomp}
[[ -n ${GT4_LINUX_VU_RECOMP:-} || -x $vu_recomp ]] || vu_recomp=private/build/gt4_vu_recomp
for tool in "$py" "$translator" "$vu_recomp"; do [[ -x $tool ]] || { echo "missing $tool" >&2; exit 2; }; done
[[ -f $deps/linux.cmake ]] || { echo "no $deps/linux.cmake: run scripts/linux/bootstrap.sh first" >&2; exit 2; }
[[ ! -e $deps/spec2 ]] || { echo "$deps/spec2 exists; remove it to derive the Spec II inputs again" >&2; exit 2; }
stage=spec2-stage-$$
out=private/$stage
trap 'rm -rf "$root/private/$stage"-*' EXIT
pin() { $py -I -c "import json,sys; d=json.load(open(sys.argv[1]))
for k in sys.argv[2].split('/'): d=d[k]
print(d)" "pins/$1" "$2"; }
same() {  # <what> <actual> <pinned>
    if [[ $2 != "$3" ]]; then echo "FAILED $1: $2, pin $3" >&2; exit 1; fi
    echo "ok  $1 ${2:0:16}"
}

# 1. The derived ELF: the plugin injector's 35 stores applied, the data segment split around the plugin.
$py -I scripts/spec2_elf_patch.py --iso "$disc" --output "$out-elf" > /dev/null
elf=$out-elf/SCUS_974.36
same "derived ELF" "$(sha256sum "$elf" | cut -c1-64)" "$(pin spec2-elf.json derived/sha256)"

# 2. The S8c entry seeds. Windows took them as the delta of scripts/spec2_entry_seeds.py against the S7b translation, which
# had seeded the plugin's two literal code pointers (0x0068C6E8, 0x0068C7C4: the plugin tables the dataword scan cannot see).
# That translation is rebuilt here (1,285,650 instructions, 17,080 functions, 148,756 entries, as recorded for S7b).
mkdir -p "$out-ee-producer/s7b"
printf '2\n0x0068C6E8\n0x0068C7C4\n' > "$out-ee-producer/s7b/plugin-seeds.txt"
"$translator" "$elf" --out "$out-ee-producer/s7b/generated" --entries "$out-ee-producer/s7b/plugin-seeds.txt" \
    > "$out-ee-producer/s7b/generation.log"
$py scripts/spec2_entry_seeds.py --elf "$elf" --generated "$out-ee-producer/s7b/generated" \
    --output "$out-ee-producer/entry-seeds.txt" --json "$out-ee-producer/entry-seeds.json" > /dev/null
same "entry seeds" "$(sha256sum "$out-ee-producer/entry-seeds.txt" | cut -c1-64)" "$(pin spec2-ee-generated.json entry_seeds/sha256)"
rm -rf "$out-ee-producer/s7b/generated"

# 3. The Spec II translation (the Linux translator; the check is the output inventory, as for v2.00 in L1).
"$translator" "$elf" --out "$out-ee-producer/generated" --entries "$out-ee-producer/entry-seeds.txt" > "$out-ee-producer/generation.log"
inventory=$($py -I -c "import sys; sys.path.insert(0,'scripts'); import spec2_aspect_patch as a
print(a.inventory_digest(a.inventory(sys.argv[1])))" "$out-ee-producer/generated")
same "translation" "$inventory" "$(pin spec2-ee-generated.json inventory_sha256)"

# 4. TASK-166: the two race HUD instructions patched (spec2_aspect_patch.py's table and checks, with the Linux translator).
$py -I - "$elf" "$out-ee-producer/generated" "$out-aspect" "$translator" "$out-ee-producer/entry-seeds.txt" <<'EOF'
import subprocess, sys
from pathlib import Path
sys.path.insert(0, "scripts")
import spec2_aspect_patch as a
elf, base, out, translator, seeds = map(Path, sys.argv[1:])
out.mkdir()
patched = a.patch_elf(elf.read_bytes())
(out / "SCUS_974.36.aspect.elf").write_bytes(patched)
result = subprocess.run([str(translator), str(out / "SCUS_974.36.aspect.elf"), "--out", str(out / "generated"),
                         "--entries", str(seeds)], capture_output=True, text=True, check=True)
(out / "generation-aspect.log").write_text(result.stdout + result.stderr)
base_records = {row["name"]: row for row in a.inventory(base)}
changed = sorted(row["name"] for row in a.inventory(out / "generated") if row != base_records[row["name"]])
expected = sorted({a.unit_holding(out / "generated", patch.address) for patch in a.PATCHES})
if changed != expected:
    raise SystemExit(f"changed units {changed}, expected {expected}")
print(a.sha256_bytes(patched))
EOF
same "aspect ELF" "$(sha256sum "$out-aspect/SCUS_974.36.aspect.elf" | cut -c1-64)" "$(pin slice408-spec2.json spec2_aspect_units/patched_elf_sha256)"

# 5. The release hook sites (camera, FoV, trigger range, overlay canvas): the units the build compiles.
$py -I scripts/camera360_units.py spec2 "$out-aspect/generated" "$out-release-units" > /dev/null
units=$($py -I -c "import json,sys; print(json.load(open(sys.argv[1]))['output_inventory_sha256'])" "$out-release-units.camera360-units.json")
same "release units" "$units" "$(pin slice408-spec2.json camera360_units/output_inventory_sha256)"

# 6. VU0: the Spec II upload (pins/spec2-vu.json) padded to 4 KiB, the 14 VCALLMS/CMSAR0 entries, the emitter.
mkdir -p "$out-vu0-image"
$py -I - "$elf" "$out-vu0-image" <<'EOF'
import json, sys
from pathlib import Path
elf, folder = Path(sys.argv[1]), Path(sys.argv[2])
vu0 = json.load(open("pins/spec2-vu.json"))["vu0"]
upload = elf.read_bytes()[vu0["file_offset"]:vu0["file_offset"] + vu0["upload_bytes"]]
(folder / "vu0_image.bin").write_bytes(upload + bytes(4096 - len(upload)))
(folder / "entries.txt").write_text("\n".join("0058 0078 00B8 00F8 0258 0268 0490 05C0 0648 07A0 07B0 0848 0850 08B0".split()) + "\n")
EOF
same "VU0 image" "$(sha256sum "$out-vu0-image/vu0_image.bin" | cut -c1-64)" "$(pin slice408-spec2.json vu0_aot/image_sha256)"
"$vu_recomp" --unit 0 --namespace gt4::vugen::vu0 --entry-policy vcallms --image "$out-vu0-image/vu0_image.bin" \
    --entries "$out-vu0-image/entries.txt" "$out-vu0-gen" > /dev/null
same "VU0 table" "$(sha256sum "$out-vu0-gen/vu0_generated.cpp" | cut -c1-64)" "$(pin slice408-spec2.json vu0_aot/table_sha256)"

# 7. The runtime capsule (slice276: frame cost plus the DNAS310 IOP reboot rule) and the license guard capsule.
$py scripts/prepare_perf_runtime.py "$out-iop-runtime" --assets-root "$root" --mtvu --gs-stream --frame-cost --vu0-aot --spec2-iop > /dev/null
for source in system.cpp vif.cpp vu_micro.cpp gif.cpp memory.cpp hw.cpp dmac.cpp sif.cpp; do
    same "capsule $source" "$(sha256sum "$out-iop-runtime/$source" | cut -c1-64)" "$(pin slice276-spec2-iop-runtime.json source_sha256/$source)"
done
$py scripts/prepare_license_guard.py "$out-guard-runtime" --assets-root "$root" --display-aspect --frame-counters > /dev/null
for source in cdvdfsv.cpp dispatch.cpp kernel.cpp; do
    same "guard $source" "$(sha256sum "$out-guard-runtime/$source" | cut -c1-64)" "$(pin slice408-spec2.json license_guard_source_sha256/$source)"
done

mkdir -p "$deps/spec2"
for input in elf ee-producer release-units vu0-image vu0-gen iop-runtime guard-runtime; do
    mv "$out-$input" "$deps/spec2/$input"
done
mv "$out-release-units.camera360-units.json" "$deps/spec2/release-units.camera360-units.json"
cat > "$deps/linux-spec2.cmake" <<EOF
# CMake initial cache written by scripts/linux/spec2-inputs.sh: the v2.00 settings (linux.cmake) with the Spec II inputs.
# cmake -C <this file> -S . -B private/build-spec2 -G Ninja
include("\${CMAKE_CURRENT_LIST_DIR}/linux.cmake")
# FORCE: linux.cmake already set these. A Spec II build takes its game code only from GT4_LINUX_GAME_UNITS.
set(GT4_TARGET spec2 CACHE STRING "" FORCE)
set(GT4_LINUX_PRODUCER "" CACHE PATH "" FORCE)
set(GT4_LINUX_GAME_UNITS "$deps/spec2/release-units" CACHE PATH "" FORCE)
set(GT4_LINUX_RUNTIME_CAPSULE "$deps/spec2/iop-runtime" CACHE PATH "" FORCE)
# The license guard is linux.cmake's deps/frameskip-guard-runtime (slice376, with the frame skip hook), the one capsule
# both games use, as on Windows; guard-runtime/ (the slice408-spec2 pin, no hook) is derived only as a check.
set(GT4_LINUX_VU0_GENERATED_DIR "$deps/spec2/vu0-gen" CACHE PATH "" FORCE)
set(GT4_LINUX_VU0_IMAGE "$deps/spec2/vu0-image/vu0_image.bin" CACHE FILEPATH "" FORCE)
EOF
echo "every Spec II input equals its pin: ${deps#"$root"/}/spec2; build with ${deps#"$root"/}/linux-spec2.cmake"
