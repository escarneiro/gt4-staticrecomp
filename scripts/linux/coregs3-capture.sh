#!/usr/bin/env bash
# TASK-090 on Linux, milestone B1 (docs/linux/L5-COREGS3.md): one headless run of a GT4_COREGS3=ON build in `shadow`
# mode that records everything the offline renderer reads, for a few VBlanks of a scripted scene:
#   capture.gt4scene  the EE/PGL draws (GT4_COREGS3_CAPTURE, every draw: GT4_COREGS3_ALL_DRAWS=1)
#   capture.gt4tap    what the VU1 emitted (GT4_COREGS3_TAP; window longer than the capture: the worker lags ~2 VBlanks)
#   capture.gt4vram   the GS-memory sidecar, per-job texture snapshots (upstream's pass-textures recipe, §24.4)
#   capture.gt4gs     the PATH2/PATH3 stream (post chain, HUD)
# and the CoreGS 2.0 frames of the same VBlanks (frames/frame_N.ppm), which the offline pictures are compared with.
#
# Usage: CARD=<GT Mode card> scripts/linux/coregs3-capture.sh <GT4_COREGS3=ON build>
# env:   AT=<first captured VBlank, default 14300>  COUNT=<captured VBlanks, default 5>  SCALE=<default 3>
#        PRESSES/FRAMES (default: the B-1 scene of coregs3-b1.sh, FRAMES = AT + COUNT + 12)  OUT=<folder>
#        REPLAY=<input recording> drives the game from a recording instead of the presses (GT4_INPUT_REPLAY)
#        ALL_DRAWS=0 records the car pass only (what the offline car render reads; 1 = every pass, for --world)
#        DISC, ELF as in coregs3-check.sh. The card is copied, never written.
set -euo pipefail
if [[ $# -ne 1 ]]; then sed -n '2,18p' "$0" >&2; exit 2; fi
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$(cd "$1" && pwd)
card=$(realpath "${CARD:?CARD must name a memory card file (it is copied, never written)}")
disc=$(realpath "${DISC:-$root/../GT4.V1.01.SCUS97328.iso}")
elf=$(realpath "${ELF:-$root/private/linux074-ee-producer/SCUS_973.28.elf}")
at=${AT:-14300}
count=${COUNT:-5}
scale=${SCALE:-3}
last=$((at + count - 1))
frames=${FRAMES:-$((at + count + 12))}
presses=${PRESSES:-"12700:down:8 12850:cross:10 13100:cross:10 13300:cross:10 13700:cross:10 14250:cross:600"}
grep -q '^GT4_COREGS3:BOOL=ON' "$build/CMakeCache.txt" || { echo "not a GT4_COREGS3=ON build: $build" >&2; exit 2; }
out=${OUT:-$root/private/linux090-evidence/capture-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$out/frames"
out=$(cd "$out" && pwd)
cp "$card" "$out/card.ps2"
args=()
replay=()
if [[ -n ${REPLAY:-} ]]; then
    replay=(GT4_INPUT_REPLAY="$(realpath "$REPLAY")")
else
    for press in $presses; do args+=(--press "$press"); done
fi
echo "evidence: $out (VBlanks $at-$last, scale $scale)"
(cd "$out" && env -u GT4_COREGS3 GT4_RENDERER=hw GT4_HW_CORE=2 GT4_FORCE_480P=1 GT4_FORCE_WIDESCREEN=1 \
    GT4_HW_SCALE=$scale GT4_HW_DUMP_SOURCE=upscaled GT4_HW_DUMP_DIR=frames GT4_HW_DUMP_EVERY=1 \
    GT4_HW_DUMP_FROM=$((at - 1)) GT4_FRAME_SKIP_FORCE=1 GT4_FRAME_SKIP_LOG=skip.csv LC_ALL=C \
    GT4_COREGS3=shadow $([[ ${ALL_DRAWS:-1} == 0 ]] || echo GT4_COREGS3_ALL_DRAWS=1) \
    GT4_COREGS3_CAPTURE=capture.gt4scene GT4_COREGS3_CAPTURE_VBLANKS=$at-$last \
    GT4_COREGS3_TAP=capture.gt4tap GT4_COREGS3_TAP_VBLANKS=$at-$((last + 4)) \
    GT4_COREGS3_VRAM=capture.gt4vram GT4_COREGS3_VRAM_VBLANKS=$at-$((last + 1)) \
    GT4_COREGS3_VRAM_BLOCKS=0x2BC0-0x3FFF GT4_COREGS3_VRAM_PASSES=5 GT4_COREGS3_VRAM_DRAWS=0 \
    GT4_COREGS3_VRAM_MAX_FRAMES=8192 \
    GT4_COREGS3_GS=capture.gt4gs GT4_COREGS3_GS_VBLANKS=$at-$last "${replay[@]}" \
    "$build/gt4_linux_window" "$elf" --ntsc --disc "$disc" --memcard card.ps2 --frames "$frames" "${args[@]}" \
    > log.txt 2>&1) || { echo "the run failed, see $out/log.txt" >&2; exit 1; }
shopt -s nullglob
for frame in "$out"/frames\\frame_*.ppm; do mv "$frame" "$out/frames/${frame##*\\}"; done
shopt -u nullglob
ls -l "$out"/capture.* | awk '{print $5, $9}'
echo "frames: $(ls "$out/frames" | wc -l)"
grep -iE 'coregs3|refus|overflow' "$out/log.txt" | tail -20 || true
"$build/gt4_coregs3_render" "$out/capture.gt4scene" --list | head -20
