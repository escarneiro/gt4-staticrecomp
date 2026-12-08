#!/usr/bin/env bash
# TASK-090 on Linux (L5-COREGS3.md at git 1fbd6bf5): the CoreGS 3.0 identity gate, as scripts/coregs3_bench/coregs3-check.sh
# and coregs3-night-check.sh on Windows, for one headless scene.
#
# Usage: scripts/linux/coregs3-check.sh <reference build> <candidate build>
#
#   <reference build>  a build folder without the hooks (GT4_COREGS3=OFF, the release units)
#   <candidate build>  a build folder with GT4_COREGS3=ON (scripts/coregs3_units.py units)
#
# Three headless runs of the same scene (CoreGS 2.0, no window), each with the race clock and the simulation digest of
# every VBlank (GT4_FRAME_SKIP_LOG, nothing left out: GT4_FRAME_SKIP_FORCE=1), the state dump at DUMP_AT, and frames from
# FROM every EVERY:
#   ref     the reference build;
#   off     the candidate with GT4_COREGS3=off: clock, digest, state and frames must equal the reference;
#   shadow  the candidate with GT4_COREGS3=shadow (capturing, drawing nothing): the same identity, and a capture file.
# SELF=1 is the determinism control instead: the reference build twice (ref and ref2), no candidate run; give the same
# folder twice. With two different folders, both without the hooks, SELF=1 compares two builds the same way (ref2 is the
# second folder): for example a new release build against the game program of a published AppImage.
# Exit code 1 on any clock, digest or state difference. Frame differences are reported and counted only with
# STRICT_FRAMES=1: on Linux (RADV, 2026-12-03) the reference build is not frame-deterministic against itself even at 3x
# (B-1 at 3x: 5 of 18 frames had one odd run among 13, the reference build being the odd one 3 times; up to 5,076
# pixels), whereas the Windows bench treats 3x frames as an oracle. L5-COREGS3.md at git 1fbd6bf5 has the measurement.
#
# The scene: the boot, intro and menus without input by default (no race: the state dump needs a race object). A race
# comes from PRESSES (scripted pad presses, "<vblank>:<button>:<vblanks>" separated by spaces, as --press) or from
# REPLAY=<GT4_INPUT_RECORD file>, both with the CARD they were made on (copied per run, the original is never written).
# scripts/linux/coregs3-b1.sh drives licence test B-1 from a GT Mode card.
#
# Environment: CARD (required; copied), PRESSES, REPLAY, DISC (default ../GT4.V1.01.SCUS97328.iso), ELF (default
# private/deps/ee-producer/SCUS_973.28.elf), FRAMES=4000, DUMP_AT=<FRAMES-100>, FROM=<FRAMES/2>, EVERY=250,
# SCALE=1, CAPTURE_VBLANKS=<a-b, default DUMP_AT-100..DUMP_AT>, OUT=<folder, default private/evidence/<time>>.
set -euo pipefail

if [[ $# -ne 2 ]]; then
    sed -n '2,27p' "$0" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
ref_build=$(cd "$1" && pwd)
cand_build=$(cd "$2" && pwd)
python=${PYTHON:-$root/private/tooling-venv/bin/python}
card=${CARD:?CARD must name a memory card file (it is copied, never written)}
disc=${DISC:-$root/../GT4.V1.01.SCUS97328.iso}
elf=${ELF:-$root/private/deps/ee-producer/SCUS_973.28.elf}
frames=${FRAMES:-4000}
dump_at=${DUMP_AT:-$((frames - 100))}
from=${FROM:-$((frames / 2))}
every=${EVERY:-250}
scale=${SCALE:-1}
capture_vblanks=${CAPTURE_VBLANKS:-$((dump_at - 100))-$dump_at}
out=${OUT:-$root/private/evidence/$(date +%Y%m%d-%H%M%S)}
for file in "$card" "$disc" "$elf" "$ref_build/gt4_linux_window" "$cand_build/gt4_linux_window"; do
    [[ -e $file ]] || { echo "missing: $file" >&2; exit 2; }
done
if [[ -n ${REPLAY:-} && ! -f $REPLAY ]]; then echo "missing: $REPLAY" >&2; exit 2; fi
if [[ ${SELF:-0} == 1 ]]; then
    if grep -qs '^GT4_COREGS3:BOOL=ON' "$cand_build/CMakeCache.txt"; then echo "SELF=1: the second build has the hooks" >&2; exit 2; fi
else
    grep -q '^GT4_COREGS3:BOOL=ON' "$cand_build/CMakeCache.txt" || { echo "the candidate is not a GT4_COREGS3=ON build" >&2; exit 2; }
fi
if grep -qs '^GT4_COREGS3:BOOL=ON' "$ref_build/CMakeCache.txt"; then echo "the reference has the hooks" >&2; exit 2; fi
mkdir -p "$out"
out=$(cd "$out" && pwd)
card=$(realpath "$card")
disc=$(realpath "$disc")
elf=$(realpath "$elf")
[[ -z ${REPLAY:-} ]] || REPLAY=$(realpath "$REPLAY")
echo "evidence: $out"

run() {  # <name> <build> [ENV=VAL ...]
    local name=$1 build=$2 folder=$out/$1
    shift 2
    local presses=()
    for press in ${PRESSES:-}; do presses+=(--press "$press"); done
    rm -rf "$folder"
    mkdir -p "$folder/frames"
    cp "$card" "$folder/card.ps2"
    # Frame dumps are named "<dir>\frame_N.ppm" on Linux (docs/history/linux/L4-COMPAT.md), so the run works inside the folder
    # and the dump directory is a bare name; the files are moved into frames/ afterwards.
    (cd "$folder" && env -u GT4_COREGS3 GT4_RENDERER=hw GT4_HW_CORE=2 GT4_FORCE_480P=1 GT4_FORCE_WIDESCREEN=1 \
        GT4_HW_SCALE=$scale GT4_HW_DUMP_SOURCE=upscaled GT4_HW_DUMP_DIR=frames GT4_HW_DUMP_EVERY=$every \
        GT4_HW_DUMP_FROM=$from GT4_FRAME_SKIP_FORCE=1 GT4_FRAME_SKIP_LOG=skip.csv GT4_FRAME_SKIP_DUMP_AT=$dump_at \
        GT4_FRAME_SKIP_DUMP_FILE=state.bin ${REPLAY:+GT4_INPUT_REPLAY=$REPLAY} LC_ALL=C "$@" \
        "$build/gt4_linux_window" "$elf" --ntsc --disc "$disc" --memcard card.ps2 --frames "$frames" "${presses[@]}" > log.txt 2>&1) ||
        { echo "$name: the run failed, see $folder/log.txt" >&2; return 1; }
    shopt -s nullglob
    for frame in "$folder"/frames\\frame_*.ppm "$folder"/frames/frame_*.ppm; do
        [[ $frame == "$folder"/frames/* ]] || mv "$frame" "$folder/frames/${frame##*\\}"
    done
    shopt -u nullglob
    echo "$name: $(ls "$folder/frames" | wc -l) frames, $(tail -n +2 "$folder/skip.csv" | wc -l) VBlanks logged"
}
run ref "$ref_build"
if [[ ${SELF:-0} == 1 ]]; then
    run ref2 "$cand_build"
else
    run off "$cand_build" GT4_COREGS3=off
    run shadow "$cand_build" GT4_COREGS3=shadow GT4_COREGS3_CAPTURE="$out/shadow/capture.gt4scene" \
        GT4_COREGS3_CAPTURE_VBLANKS="$capture_vblanks"
fi

wrong=0
compare() {  # <a> <b>: clock, digest, state and frames
    "$python" -I - "$out/$1" "$out/$2" "$scale" "${STRICT_FRAMES:-0}" <<'EOF' || wrong=1
import csv, hashlib, sys
from pathlib import Path
a_dir, b_dir, scale, strict = Path(sys.argv[1]), Path(sys.argv[2]), int(sys.argv[3]), sys.argv[4] == '1'
def rows(folder):
    with open(folder / 'skip.csv', newline='') as f:
        return {int(r['vblank']): (r['clock'], r['digest']) for r in csv.DictReader(f)}
a, b = rows(a_dir), rows(b_dir)
both = sorted(set(a) & set(b))
racing = [v for v in both if a[v][0] != '0' or b[v][0] != '0']
clock = [v for v in both if a[v][0] != b[v][0]]
digest = [v for v in both if a[v][1] != b[v][1]]
sa, sb = (a_dir / 'state.bin').read_bytes(), (b_dir / 'state.bin').read_bytes()
words = None if len(sa) != len(sb) else sum(sa[i:i + 4] != sb[i:i + 4] for i in range(0, len(sa), 4))
def frames(folder):
    return {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted((folder / 'frames').glob('frame_*.ppm'))}
fa, fb = frames(a_dir), frames(b_dir)
names = sorted(set(fa) | set(fb))
frame_diff = [n for n in names if fa.get(n) != fb.get(n)]
label = f'{b_dir.name} against {a_dir.name}'
print(f'{label}: VBlanks {len(both)} (only in one run: {len(set(a) ^ set(b))}), racing {len(racing)}, '
      f'clock differs {len(clock)}, digest differs {len(digest)}, '
      f'state {"size differs" if words is None else str(words) + " words differ"} ({len(sa)} bytes), '
      f'frames {len(names) - len(frame_diff)} of {len(names)} identical')
if clock[:5]: print(f'  first clock differences at {clock[:5]}')
if digest[:5]: print(f'  first digest differences at {digest[:5]}')
if frame_diff[:5]: print(f'  first frame differences: {frame_diff[:5]}' + ('' if strict else ' (reported, not counted)'))
ok = both and not clock and not digest and words == 0 and len(set(a) ^ set(b)) == 0 and names
if frame_diff and strict: ok = False
sys.exit(0 if ok else 1)
EOF
}
if [[ ${SELF:-0} == 1 ]]; then
    compare ref ref2
    [[ $wrong == 0 ]] && echo COREGS3-LINUX-SELF-OK || echo COREGS3-LINUX-SELF-WRONG
    exit $wrong
fi
compare ref off
compare ref shadow
capture=$out/shadow/capture.gt4scene
if [[ -f $capture ]]; then
    echo "capture: $(stat -c %s "$capture") bytes at $capture"
else
    echo "capture: MISSING (GT4_COREGS3=shadow wrote no file)"
    wrong=1
fi
grep -h '^\[coregs3\]' "$out/shadow/log.txt" | tail -5 || true
[[ $wrong == 0 ]] && echo COREGS3-LINUX-CHECK-OK || echo COREGS3-LINUX-CHECK-WRONG
exit $wrong
