#!/usr/bin/env bash
# TASK-090 on Linux, the live present's speed bench (docs/linux/L5-COREGS3.md, "Speed"): licence test B-1 in
# GT4_COREGS3=present, headless, with a frame dumped every VBlank from DUMP_FROM so the present layer draws every frame as
# it does in the window (without dumps a headless run never draws). Prints VBlanks/s over the perf interval, the MTVU
# worker line and the present layer's phase times (GT4_COREGS3_PRESENT_TIMING=1). The dumped frames are deleted except
# two kept for a look (frame_14400.ppm, frame_14550.ppm).
#
# Usage: CARD=<GT Mode card> scripts/linux/coregs3-speed.sh <name> [ENV=VAL ...]
# env:   BUILD=<GT4_COREGS3=ON build, default private/linux090-coregs3-build>  SCALE=<default 1>
#        PERF_VBLANKS=<default 14300-14600>  OUT=<parent folder, default private/linux090-evidence/speed>
#        REPLAY=<input recording> drives the game from a recording instead of the B-1 presses; KEEP="<vblank> ..."
#        names the dumped frames kept (default 14400 14550)
#        DISC, ELF as in coregs3-check.sh. The card is copied, never written.
set -euo pipefail
if [[ $# -lt 1 ]]; then sed -n '2,14p' "$0" >&2; exit 2; fi
root=$(cd "$(dirname "$0")/../.." && pwd)
name=$1
shift
build=$(cd "${BUILD:-$root/private/linux090-coregs3-build}" && pwd)
card=$(realpath "${CARD:?CARD must name a memory card file (it is copied, never written)}")
disc=$(realpath "${DISC:-$root/../GT4.V1.01.SCUS97328.iso}")
elf=$(realpath "${ELF:-$root/private/linux074-ee-producer/SCUS_973.28.elf}")
interval=${PERF_VBLANKS:-14300-14600}
first=${interval%-*}
last=${interval#*-}
grep -q '^GT4_COREGS3:BOOL=ON' "$build/CMakeCache.txt" || { echo "not a GT4_COREGS3=ON build: $build" >&2; exit 2; }
args=()
replay=()
if [[ -n ${REPLAY:-} ]]; then
    replay=(GT4_INPUT_REPLAY="$(realpath "$REPLAY")")
else
    for press in 12700:down:8 12850:cross:10 13100:cross:10 13300:cross:10 13700:cross:10 14250:cross:600; do
        args+=(--press "$press")
    done
fi
out=${OUT:-$root/private/linux090-evidence/speed}/$name
rm -rf "$out"
mkdir -p "$out/frames"
cp "$card" "$out/card.ps2"
(cd "$out" && env -u GT4_COREGS3 GT4_RENDERER=hw GT4_HW_CORE=2 GT4_FORCE_480P=1 GT4_FORCE_WIDESCREEN=1 \
    GT4_HW_SCALE=${SCALE:-1} GT4_HW_DUMP_SOURCE=upscaled GT4_HW_DUMP_DIR=frames GT4_HW_DUMP_EVERY=1 \
    GT4_HW_DUMP_FROM=$((first - 50)) GT4_FRAME_SKIP_FORCE=1 GT4_FRAME_SKIP_LOG=skip.csv LC_ALL=C \
    GT4_PERF=1 GT4_PERF_VBLANKS=$interval GT4_COREGS3=present GT4_COREGS3_PRESENT_TIMING=1 "${replay[@]}" "$@" \
    "$build/gt4_linux_window" "$elf" --ntsc --disc "$disc" --memcard card.ps2 --frames $((last + 10)) "${args[@]}" \
    > log.txt 2>&1) || { echo "$name: the run failed, see $out/log.txt" >&2; exit 1; }
shopt -s nullglob
for frame in "$out"/frames\\frame_*.ppm; do mv "$frame" "$out/frames/${frame##*\\}"; done
shopt -u nullglob
for keep in ${KEEP:-14400 14550}; do
    for frame in "$out/frames/frame_$keep.ppm" "$out/frames/frame_0$keep.ppm"; do
        [[ -f $frame ]] && mv "$frame" "$out/frame_$keep.ppm"
    done
done
rm -rf "$out/frames"
echo "$name: $out"
sed -n '/manual (F8)/,/diagnostics disabled/p' "$out/log.txt" | grep -E 'manual \(F8\)|worker ms/frame' | cut -c1-170
grep 'present timing' "$out/log.txt" | tail -1 | cut -c1-420 || true
