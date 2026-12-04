#!/usr/bin/env bash
# TASK-090 on Linux, milestone B4 (docs/linux/L5-COREGS3.md): the per-subsystem baseline, headless and unpaced, on a fixed
# VBlank interval of a scripted scene (default: licence test B-1 while the throttle is held). One run per mode:
#   ref      the reference build (no hooks)
#   off      the hook build, GT4_COREGS3=off
#   present  the hook build, GT4_COREGS3=present (native world and cars over CoreGS 2.0)
# Each run uses GT4_PERF=1 and GT4_PERF_VBLANKS (the window's F7/F8 at fixed VBlanks) and the frame-skip log; the table
# takes the probe's interval report and the GS worker's busy time per drawn frame (skip.csv gs_cost_us, a 1/16 moving
# average kept by hw_gs_stream_sink.cpp) averaged over the interval.
#
# Usage: CARD=<GT Mode card> scripts/linux/coregs3-baseline.sh <reference build> <GT4_COREGS3=ON build>
# env:   PERF_VBLANKS=<a-b, default 14250-14800>  SCALE=<default 3>  MODES=<default "ref off present">  OUT=<folder>
#        PRESSES/FRAMES (default: the B-1 scene, FRAMES = b + 50)  DISC, ELF as in coregs3-check.sh
# Headless limits: no pacing, no presentation and no audio device; the native present layer draws only when a frame is
# dumped, so its GPU cost is not in this table (the window's F7/F8 measures it).
set -euo pipefail
if [[ $# -ne 2 ]]; then sed -n '2,17p' "$0" >&2; exit 2; fi
root=$(cd "$(dirname "$0")/../.." && pwd)
ref_build=$(cd "$1" && pwd)
cand_build=$(cd "$2" && pwd)
python=${PYTHON:-$root/private/tooling-venv/bin/python}
card=$(realpath "${CARD:?CARD must name a memory card file (it is copied, never written)}")
disc=$(realpath "${DISC:-$root/../GT4.V1.01.SCUS97328.iso}")
elf=$(realpath "${ELF:-$root/private/linux074-ee-producer/SCUS_973.28.elf}")
interval=${PERF_VBLANKS:-14250-14800}
last=${interval#*-}
frames=${FRAMES:-$((last + 50))}
scale=${SCALE:-3}
presses=${PRESSES:-"12700:down:8 12850:cross:10 13100:cross:10 13300:cross:10 13700:cross:10 14250:cross:600"}
grep -q '^GT4_COREGS3:BOOL=ON' "$cand_build/CMakeCache.txt" || { echo "not a GT4_COREGS3=ON build: $cand_build" >&2; exit 2; }
if grep -q '^GT4_COREGS3:BOOL=ON' "$ref_build/CMakeCache.txt"; then echo "the reference has the hooks" >&2; exit 2; fi
out=${OUT:-$root/private/linux090-evidence/baseline-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$out"
out=$(cd "$out" && pwd)
args=()
for press in $presses; do args+=(--press "$press"); done
echo "evidence: $out (VBlanks $interval, scale $scale)"

run() {  # <mode>
    local mode=$1 build=$cand_build folder=$out/$1
    local extra=(GT4_COREGS3=$mode)
    [[ $mode == ref ]] && { build=$ref_build; extra=(); }
    rm -rf "$folder"
    mkdir -p "$folder"
    cp "$card" "$folder/card.ps2"
    (cd "$folder" && env -u GT4_COREGS3 GT4_RENDERER=hw GT4_HW_CORE=2 GT4_FORCE_480P=1 GT4_FORCE_WIDESCREEN=1 \
        GT4_HW_SCALE=$scale GT4_FRAME_SKIP_FORCE=1 GT4_FRAME_SKIP_LOG=skip.csv LC_ALL=C \
        GT4_PERF=1 GT4_PERF_VBLANKS=$interval "${extra[@]}" \
        "$build/gt4_linux_window" "$elf" --ntsc --disc "$disc" --memcard card.ps2 --frames "$frames" "${args[@]}" \
        > log.txt 2>&1) || { echo "$mode: the run failed, see $folder/log.txt" >&2; return 1; }
    echo "$mode: done"
}
for mode in ${MODES:-ref off present}; do run "$mode"; done

"$python" -I - "$out" "$interval" ${MODES:-ref off present} <<'EOF' | tee "$out/baseline.md"
import csv, re, sys
from pathlib import Path
out, (first, last), modes = Path(sys.argv[1]), map(int, sys.argv[2].split('-')), sys.argv[3:]

def number(pattern, text, default=float('nan')):
    match = re.search(pattern, text)
    return float(match.group(1)) if match else default

rows = []
for mode in modes:
    log = (out / mode / 'log.txt').read_text(errors='replace')
    start = log.find('[perf] manual (F8)')
    report = log[start:log.find('[perf] diagnostics disabled', start)] if start >= 0 else ''
    with open(out / mode / 'skip.csv', newline='') as f:
        gs = [int(r['gs_cost_us']) for r in csv.DictReader(f) if first < int(r['vblank']) <= last]
    rows.append({
        'mode': mode,
        'vblanks_per_s': number(r'= ([\d.]+) VBlanks/s', report),
        'ee_median': number(r'frame ms: median ([\d.]+)', report),
        'ee_p95': number(r'p95 ([\d.]+)', report),
        'ee_cpu': number(r'measured_thread_cpu_ms/frame=([\d.]+)', report),
        'ee_dispatch': number(r'exclusive wall ms/frame[^:]*: ee_dispatch=([\d.]+)', report),
        'vu0_aot': number(r'exclusive wall ms/frame.* vu0_aot=([\d.]+)', report),
        'vif_gif': number(r'exclusive wall ms/frame.* vif_gif=([\d.]+)', report),
        'vu1_program': number(r'worker ms/frame: vu1_program=([\d.]+)', report),
        'vu1_output': number(r'output_path12=([\d.]+)', report),
        'gs_cost': sum(gs) / len(gs) / 1000 if gs else float('nan'),
    })

print(f'VBlanks {first}-{last} ({last - first} samples per run), ms per VBlank unless noted\n')
print('| Mode | VBlanks/s | EE frame median / p95 | EE thread CPU | EE dispatch | VU0 AOT | VIF/GIF | MTVU VU1 programs '
      '| MTVU output | GS worker busy |')
print('|---|---|---|---|---|---|---|---|---|---|')
for r in rows:
    print(f"| {r['mode']} | {r['vblanks_per_s']:.1f} | {r['ee_median']:.3f} / {r['ee_p95']:.3f} | {r['ee_cpu']:.3f} "
          f"| {r['ee_dispatch']:.3f} | {r['vu0_aot']:.3f} | {r['vif_gif']:.3f} | {r['vu1_program']:.3f} "
          f"| {r['vu1_output']:.3f} | {r['gs_cost']:.2f} |")
EOF
