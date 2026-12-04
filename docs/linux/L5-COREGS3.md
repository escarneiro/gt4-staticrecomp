# TASK-090 on Linux: CoreGS 3.0 builds, passes its tests and its identity gate

Milestone A of the fork's TASK-090 roadmap: upstream's CoreGS 3.0 work (`origin/task/090-coregs3` at `b987f50e`,
2026-11-17) merged into the Linux line (`task/074-linux-compat`) on branch `task/090-linux`, built and checked on Linux.
Nothing of CoreGS 3.0 changes a normal build: the hooks exist only with `GT4_COREGS3=ON` and their own units, and every
mode is chosen at run time by `GT4_COREGS3` (unset = `off`). What CoreGS 3.0 is and where it stands upstream:
`docs/COREGS3-PLAN.md`, `docs/COREGS3-NATIVE-PIPELINE-HANDOFF.md`, `docs/COREGS3-HOOKS.md`.

## What was ported

| Piece | Linux file | Note |
|---|---|---|
| The CoreGS 3.0 library, 21 fixtures, the offline tools (`gt4_coregs3_render`, `_tap`, `_gs`, `_texture`) | `cmake/LinuxCoreGS3.cmake` | the TASK-090 blocks of `native/CMakeLists.txt`; included before CoreGS 2.0 (its backend links the library) and again after it (the texture part needs CoreGS 2.0's libraries) |
| The live `present` layer, the 2D overlay split and their shaders | `cmake/LinuxCoreGS.cmake` | `hw_coregs3_present.cpp` in `gt4_hw_backend`, `core2_2d_split.cpp` and its fixture; the shader list is the shared `native/hw_gs/shaders/CMakeLists.txt` |
| The VU1 tap and the `.gt4gs` recorder | `cmake/LinuxHost.cmake` | in `gt4_mtvu_runtime`, as on Windows (an unconfigured tap is one branch) |
| The hooks (`GT4_COREGS3=ON`) | `cmake/LinuxHost.cmake`, `native/linux/linux_main.cpp`, `native/linux/sdl_window.cpp` | `coregs3_hooks.cpp` in `gt4_patch_hooks`; `configure_from_environment` at start and `at_vblank` at every VBlank (window, replay, frame skip and plain headless runs), as `game_main.cpp` and `window.cpp` |
| The units check | `cmake/LinuxHost.cmake` | with `GT4_COREGS3=ON`, `GT4_LINUX_GAME_UNITS` must be `scripts/coregs3_units.py`'s output: the check removes the insertions, requires that re-applying them gives the files byte for byte, and the result must equal the slice408 release pin |
| The identity gate | `scripts/linux/coregs3-check.sh`, `scripts/linux/coregs3-b1.sh` | replaces `scripts/coregs3_bench/coregs3-check.sh` and `coregs3-night-check.sh`, which need the owner's bench card and recordings |

Not ported: `crash_dump.cpp` (a Windows exception handler; `GT4_CRASH_DUMP` does nothing on Linux). No upstream source
file needed a change for Linux. The upstream code had no Windows-only parts after all (an earlier count of "about ten
Windows-only files" came from `draw.cmd_*` field names matching a `.cmd` search).

## Recipe

```
# the hook units: the release units (the camera360/aspect output pinned by slice408) plus the CoreGS 3.0 calls
private/tooling-venv/bin/python scripts/coregs3_units.py private/linux074-release-units private/linux090-units
# reference build (no hooks): the rc15 plain recipe in a fresh folder
cmake -S . -B private/linux090-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ <the GT4_* values of
      private/linux074-frameskip-build/CMakeCache.txt>
# candidate build: the same line with the hook units and the switch
cmake -S . -B private/linux090-coregs3-build ... -DGT4_LINUX_GAME_UNITS=$PWD/private/linux090-units -DGT4_COREGS3=ON
# the gate on licence test B-1 (the card is copied per run, never written)
CARD=private/my-card.ps2 scripts/linux/coregs3-b1.sh private/linux090-build private/linux090-coregs3-build
```

The Python controls need Pillow, numpy and scipy in `private/tooling-venv` (installed 2026-12-03: Pillow 13.0.0,
numpy 2.5.5, scipy 1.18.1).

## The B-1 scene

`scripts/linux/coregs3-b1.sh` reaches licence test B-1 (Mazda Demio, acceleration and braking) by scripted presses from a
GT Mode card, headless. Measured on the user's card: intro movie to ~12000, world map with the cursor on Home at ~12300,
down = License Center, then cross four times (B licence, test 1, Start Test); the race object exists from VBlank 13730,
the pre-race camera shows the car at ~13900-14050, the race clock runs from 14209, and accelerate is held from 14250 for
600 VBlanks. 15,500 VBlanks, 1,291 of them racing; 1,770 distinct simulation digests (the car moves). A different card
may start elsewhere: the frames in the evidence folder show where the presses went.

## Results (2026-12-03, Tumbleweed, clang 23.1.4, RADV)

| Check | Result | Label |
|---|---|---|
| Merge | conflicts in `core2_renderer.cpp` (an include), `TASKS.md` (upstream's side was LF; kept CRLF), STATUS and two journals (both sides kept) | Confirmed |
| Build, reference (`GT4_COREGS3` off) and candidate (on) | both build with no error; `gt4_linux_window` sha256 `46b89cdf…` (reference), `6623522e…` (candidate) | Confirmed |
| Units check | the hook units give the slice408 release inventory `833876822d81…` once the insertions are removed; the hook units without the switch and the release units with the switch are both refused | Confirmed |
| CTest | 294/294 in both builds, 1 skipped (`hw_replace_q07_pcsx2_dumps`), including the 21 `native_coregs3*` tests | Confirmed |
| Python `test_coregs3_units.py` | 18/18 | Confirmed |
| Gate, B-1 at 1x | `off` and `shadow` against the reference: race clock, simulation digest (15,497 VBlanks, 1,291 racing), the 128 KiB state dump at 15000 and 18 of 18 frames identical; capture 4,606,416 bytes, 32 frames, 0 read failures, 0 overflow, 49,450 car draws seen | Confirmed |
| Gate, B-1 at 3x (three runs) | clock, digest and state identical every time; frames: 1 to 3 of 18 differ per run, in different frames each run | Confirmed |
| Determinism control at 3x (`SELF=1`, two runs) plus the three gate runs | over all 13 runs, each odd frame appears in exactly one run and every run agrees on the majority image; the reference build is the odd run 3 times out of 7 (up to 1,385 pixels), the candidate 4 times (1 to 5,076 pixels) | Confirmed |
| Offline render of the capture | `gt4_coregs3_render --list` reads it (version 6, 32 frames, the pass journal); `--frame 10 --object` draws the Demio flat-shaded (22 draws, lighting fallback, no texture: no tap or GS-memory sidecar was recorded) | Confirmed |

**3x frames are not an oracle on Linux.** The Windows bench treats 3x frames as deterministic; here the reference build
differs from itself at 3x, about as often as the hook build does. This is CoreGS 2.0 behaviour on this machine, not a
CoreGS 3.0 effect, and probably the same cause as the known `hw_cache_equals_writeback` CTest flake (scale-3 frames that
differ, ~5%). Cause: Unknown (not investigated). The gate therefore reports frame differences and counts them only with
`STRICT_FRAMES=1`; clock, digest and state stay strict.

## Next (milestone B)

Capture with the VU1 tap and the GS-memory sidecar on Linux and render textured pictures offline; run
`GT4_COREGS3=present` in the window on RADV with the validation layers; a per-subsystem baseline (F7/F8) for B-1 and a
race with cars in view.
