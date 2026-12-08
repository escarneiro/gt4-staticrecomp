#!/usr/bin/env bash
# TASK-090 on Linux (L5-COREGS3.md at git 1fbd6bf5): the CoreGS 3.0 identity gate on licence test B-1 (Mazda Demio,
# acceleration and braking), reached by scripted presses from a GT Mode card, like the Windows gate's licenca-b1 scene.
#
# Usage: CARD=<GT Mode card> scripts/linux/coregs3-b1.sh <reference build> <candidate build>
#
# Timeline (v2.00 disc, measured on the user's card 2026-12-03): the intro movie to ~12000, the GT Mode world map with the
# cursor on Home at ~12300; down = License Center, cross, cross = B licence, cross = test 1, cross = Start Test; the race
# object exists from 13730, the pre-race camera shows the car at ~13900-14050, the race clock runs from 14209. Accelerate
# is held from 14250 for 600 VBlanks so the simulation moves. A card whose game does not start on the world map in the
# same state reaches another screen: look at the frames in the evidence folder.
# Any coregs3-check.sh variable can be set; the defaults below are the B-1 scene's.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
export PRESSES=${PRESSES:-"12700:down:8 12850:cross:10 13100:cross:10 13300:cross:10 13700:cross:10 14250:cross:600"}
export FRAMES=${FRAMES:-15500} DUMP_AT=${DUMP_AT:-15000} FROM=${FROM:-13800} EVERY=${EVERY:-100}
export CAPTURE_VBLANKS=${CAPTURE_VBLANKS:-13850-14150}
exec "$here/coregs3-check.sh" "$@"
