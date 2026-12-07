# TASK-090 on Linux: CoreGS 3.0 builds, passes its tests and its identity gate

Milestone A of the fork's TASK-090 roadmap: upstream's CoreGS 3.0 work (`origin/task/090-coregs3` at `b987f50e`,
2026-11-17) merged into the Linux line (`task/074-linux-compat`) on branch `task/090-linux`, built and checked on Linux.
Nothing of CoreGS 3.0 changes a normal build: the hooks exist only with `GT4_COREGS3=ON` and their own units, and every
mode is chosen at run time by `GT4_COREGS3` (unset = `off`). What CoreGS 3.0 is and where it stands upstream:
`docs/coregs3/COREGS3-PLAN.md`, `docs/coregs3/COREGS3-NATIVE-PIPELINE-HANDOFF.md`, `docs/coregs3/COREGS3-HOOKS.md`.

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
# every input, including the hook units (deps/coregs3-units: the slice408 release units plus the CoreGS 3.0 calls)
scripts/linux/bootstrap.sh <GT4 v2.00 ISO>
# reference build (no hooks) and candidate build (hook units and the switch)
cmake -C private/deps/linux.cmake -S . -B private/build-ref -G Ninja && cmake --build private/build-ref
cmake -C private/deps/linux-coregs3.cmake -S . -B private/build -G Ninja && cmake --build private/build
# the gate on licence test B-1 (the card is copied per run, never written)
CARD=private/my-card.ps2 scripts/linux/coregs3-b1.sh private/build-ref private/build
```

Until 2026-12-06 the recipe made the units and both builds by hand, in `private/linux090-units`, `linux090-build` and
`linux090-coregs3-build`; the entries below name those folders. The gate needs only the bootstrap's venv. The comparison
sheets and frame diffs (`scripts/coregs2_bench/`, `scripts/coregs3_bench/`) also need Pillow, numpy and scipy:
`private/tooling-venv/bin/pip install pillow==13.0.0 numpy==2.5.5 scipy==1.18.1` (the versions in use since 2026-12-03).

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
| Merge | conflicts in `core2_renderer.cpp` (an include), `docs/history/upstream/TASKS.md` (upstream's side was LF; kept CRLF), STATUS and two journals (both sides kept) | Confirmed |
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

## Milestone B: see what upstream sees, on Linux (2026-12-04)

Everything below is on licence test B-1 (one car, Twin Ring Motegi test course by day), headless, 3x, from the user's
card; upstream's evidence is the night race with six cars and 116 car draws, which needs the owner's bench card. Builds:
reference `fbaefc2c…`, hooks `c4328bff…` (both with the headless perf interval below).

### B1: capture with the tap, the GS-memory sidecar and the GS stream

`scripts/linux/coregs3-capture.sh <hook build>` runs the scene once in `shadow` and writes `capture.gt4scene`,
`capture.gt4tap`, `capture.gt4vram` (upstream's per-job recipe, §24.4 of `docs/coregs3/COREGS3-HOOKS.md`) and `capture.gt4gs`
for VBlanks `AT..AT+COUNT-1` (default 14300-14304, the car accelerating), plus the CoreGS 2.0 frames of the same VBlanks.
`ALL_DRAWS=0` records the car pass only, which is what the offline car render reads; the default records every pass, for
`--world`. `GT4_COREGS3_ALL_DRAWS` is a presence switch: the script leaves it unset for 0. About 30 s per run.

| Capture (VBlanks 14300-14304) | Result | Label |
|---|---|---|
| All passes | 5 frames, 235 draws per frame (env map 52, sky 4, far underlay 6, course 113, reflection 4, cars 24, flares 24, concourse 8), 0 read failures, 0 overflow, 0 refused | Confirmed |
| Tap | 27,963 records, 55.5 MB, 0 refused | Confirmed |
| Sidecar | 452 records (6 vblank, 6 pass-begin, 440 job), 39.8 MB, 0 refused | Confirmed |
| GS stream | 2,270 records (PATH2 620, PATH3 1,510), 6.9 MB, 5 of 5 frames closed, 0 refused | Confirmed |
| Car pass only (`ALL_DRAWS=0`) | 24 draws per frame, 123 items; tap 27,873 records, 0 refused | Confirmed |

The B1 "116 car draws" acceptance belongs to upstream's scene; B-1 has one car (24 draws). A race with AI cars needs its
own scripted presses (not done).

### B2: offline pictures

```
gt4_coregs3_render capture.gt4scene --frame 0 --out world.png --world --tap capture.gt4tap --vram capture.gt4vram \
    --gs capture.gt4gs --no-post-chain --report world.txt          # the every-pass capture
gt4_coregs3_render capture.gt4scene --frame 0 --out car.png --tap capture.gt4tap --vram capture.gt4vram  # car pass only
```

| Render (frame 0 = VBlank 14300) | Result | Label |
|---|---|---|
| World | 92 draws, 0 refused, 1,166 items textured from their own VU1 job's snapshot (440 job records, 0 refused); course, pits, gantry and sky band drawn; 409 course items of other programs (itop not 0x80) excluded, which leaves black and grey blocks on the road | Confirmed |
| Post chain | refused ("no full-screen wet composite"): upstream's chain is the night race's wet-road composite; `--no-post-chain` is required on a dry scene | Confirmed |
| Car | 24 draws, 0 refused, 86 items textured, 32 reflected, 5 without a record; the Demio's plate, badge and lamps are recognisable, the body is far darker than CoreGS 2.0 | Confirmed |
| A car render from the every-pass capture | draws every pass in car space (a full-screen smear): the car path needs the car-only capture | Confirmed |

Sheet: `private/evidence/b1-capture/render/sheet-f0.png` (CoreGS 2.0, offline world, offline car).

### B3: the live `present` layer on RADV

Headless B-1 in `GT4_COREGS3=present` with frame dumps every 50 VBlanks (`private/evidence/b1-present/`):
no crash, 14,799 frames published, 0 dropped, 0 refused frames or draws; live world 17 frames, 687 draws, 0 refused;
car textures 22,029 textured / 544 reflection / 98 refused; 2D split 1,280 frames, 0 refused. The dumped frames show the
native course and Demio under the CoreGS 2.0 HUD, with the black sky and darker picture upstream documents (sheet
`b1-present/sheet.png`). Headless, the native layer draws only when a frame is dumped (`draw_ticks` = dumps, 0 without).
**In the window (tester, 2026-12-04, Wayland, 1280x720, `GT4_PERF=1`, validation layers on; log
`private/coregs3-window.log`).** Menus hold 60 VBlanks/s with no late frames. In the race the game falls to **6-10
VBlanks/s** (frame median 100-170 ms, audio underruns every frame); no crash, 8,267 of 10,199 claimed frames refused by
the present layer. One validation error in the whole session, at start-up, before the present layer exists: CoreGS 2.0's
`vkCreateRenderPass` self-dependency without `VK_DEPENDENCY_BY_REGION_BIT` (VUID-VkSubpassDependency-srcSubpass-02243);
harmless on RADV, worth a one-line fix in CoreGS 2.0 later.

**Cause (Confirmed).** Headless with a frame dumped every VBlank (so the present layer draws every frame, as in the
window), B-1 VBlanks 14300-14600 at 1x:

| Run | VBlanks/s | MTVU output ms/frame |
|---|---|---|
| reference build, same dumps | 251.4 | 0.36 |
| `present`, live world off (`GT4_COREGS3_LIVE_WORLD=0`, car only) | 27.0 | 33.0 |
| `present` (world and car) | 8.1 | 118.5 |

Eight gdb stack samples of the drawn `present` run (the game started under gdb, SIGINT every 6 s; `ptrace_scope=1`
forbids attaching): in 7 the GS worker thread is inside `PresentLayer::Impl::build_world` (`build_frame_texture_table`,
`decode_texture_state`/`ComputeFormatGKey`, `parse_gif`, `scan_channels`, `live_world::build_tap_snapshot` copying GIF
records, `live_world::find`) or waiting on its fence in `draw_tick`, called from `Backend::scanout` ->
`overlay_coregs3`. The present layer rebuilds the whole native world and car tables on the CPU every frame, on the GS
worker thread; the CoreGS 2.0 stream waits behind it, the MTVU output ring fills (the worker's output time is its wait)
and the EE waits in `GsWorker::push`. It is not a lock problem. Upstream never recorded the live mode's speed; this is
the design state of upstream's `present` (no caches, the tap snapshot rebuilt per frame: handoff P1 and P3), not a
Linux defect. Headless runs without dumps never draw, which is why B4's table did not show it.

### B4: the per-subsystem baseline

The window's F7/F8 now has a headless form: `GT4_PERF_VBLANKS=a-b` (`native/linux/sdl_window.cpp`) starts the interval at
VBlank a and prints the report at b, then stops the accounting. It needs `GT4_PERF=1` for the MTVU worker's times (the
worker joins the accounting only when it is on at start). `scripts/linux/coregs3-baseline.sh <ref> <hook build>` runs
`ref`, `off` and `present` on B-1 VBlanks 14250-14800 (throttle held) and prints the table; GS worker busy is
`skip.csv`'s `gs_cost_us` (a 1/16 moving average of the worker's busy time per drawn frame) averaged over the interval.

Two runs, ms per VBlank (unpaced, so the EE waits for nothing; Ryzen 5 9600X, RX 6600 on RADV, Mesa 26.2.5):

| Mode | VBlanks/s | EE frame median | EE thread CPU | EE dispatch | VU0 AOT | VIF/GIF | MTVU VU1 programs | MTVU output | GS worker busy |
|---|---|---|---|---|---|---|---|---|---|
| ref | 261.9 / 257.7 | 3.79 / 3.84 | 2.80 / 2.97 | 1.20 / 1.30 | 0.70 / 0.71 | 0.50 / 0.54 | 2.57 / 2.64 | 0.28 / 0.25 | 3.84 / 3.91 |
| off | 264.8 / 261.6 | 3.77 / 3.80 | 2.77 / 2.84 | 1.19 / 1.22 | 0.70 / 0.70 | 0.50 / 0.51 | 2.57 / 2.61 | 0.29 / 0.29 | 3.80 / 3.85 |
| present | 157.7 / 151.7 | 6.39 / 6.55 | 3.86 / 4.05 | 2.17 / 2.30 | 0.70 / 0.70 | 0.54 / 0.58 | 2.62 / 2.67 | 2.78 / 2.95 | 6.37 / 6.61 |

Reading (Confirmed for the numbers, High confidence for the causes): `off` costs nothing. Headless the run is
GS-bound (EE frame wall ~ GS worker busy). `present` without drawing anything costs ~2.6 ms more per VBlank: the EE side
+1 ms (the capture ring and the hooks), the MTVU worker's output +2.5 ms (every posted packet goes to the live world
store, 36 M sources in the run) and the GS worker +2.5 ms (the 2D split and the 3D replace). The native GPU draw is not
in this table (headless draws only on dumps); the window's F7/F8 measures it. This is the "before" of milestones C-E.

## Speed: the live present's per-frame CPU build (2026-12-04, in progress)

Bench: `CARD=private/my-card.ps2 scripts/linux/coregs3-speed.sh <name> [ENV=VAL ...]`: B-1 in `present`, headless, 1x,
a frame dumped every VBlank (so the layer draws every frame, as in the window), VBlanks 14300-14600, with
`GT4_COREGS3_PRESENT_TIMING=1` (phase times every 300 built frames). The reference build with the same dumps runs 251
VBlanks/s.

| Step | What changed | VBlanks/s | present ms/frame |
|---|---|---|---|
| start | | 8.1 | 119.9 |
| pass filter | `TextureFrameOptions::pass_mask`: the car table is built over the car pass only, the world table over sky, far underlay and course (each was built over every draw and read for its own) | 9.9 | 93.6 |
| no record copies | `JobTexture` holds its windows as a `VramRecord`; the tables point at it instead of copying every job's bytes each frame | 11.6 | 78.2 |
| decode cache | `TextureDecodeCache`: decoded textures kept across frames, keyed by every decode input (register words, options, the 40-byte record's hash, the content hash of the base image and of the job's windows); the job windows are patched into the work image only on a miss. 41,337 hits, 439 misses per 300 frames | 15.4 | 57.2 |
| parse cache, pointer snapshots | `GifParseCache` keyed by the store's unique emission sequence; `build_tap_snapshot(..., keep_alive)` hands out payload pointers instead of copying ~9 frames of records twice per frame | 17.7 | 46.9 |
| prune by sequence, pairing index | the parse cache drops records older than the snapshot's first (a queue pop, not a scan of ~33,000 entries); pairing walks only the streams of the item's vertex count | 27.7 | 28.1 |

Exactness (Confirmed): `GT4_COREGS3_TABLE_VERIFY=1` builds each live table a second time over every pass, uncached and
from copied data, and compares every binding of the filtered passes (state, record, reflection, fog, Q, LOD, sampler
fields and RGBA): after the pass filter 600 tables / 509,904 items, after the decode cache 600 / 510,802, after the parse
cache 600 / 510,597, **0 differences** each time. The offline renders of the B-1 captures (`--world` frames 0 and 2, the
car frame 0) and their reports are byte-identical before and after. CTest 293 passed + 1 skipped, Python 18/18.
A/B switches: `GT4_COREGS3_DECODE_CACHE=0`, `GT4_COREGS3_PARSE_CACHE=0`.

Where the 28 ms go now: the tables 17 (tapped-record streams 7, pairing 4.7, channel scan 1.8, base-image hash 0.9,
decode 0.6), the world mesh and its lighting 6.4, the GPU draw 2.9.

**The build on its own thread** (`GT4_COREGS3_ASYNC_BUILD`, default on; `=0` builds inline as before). Everything a
claimed frame's CPU build produces (the frame copy, the car table and draw states, the job records, the atlas, the
world vertices and ranges) is a `FrameBuild`; there are two. The claim copies the newest frame into `back` and wakes
the builder unless it is still busy (the frame is then skipped and counted); the builder swaps the finished build in
under `world_mutex`, which a presentation tick holds for its whole draw, so every tick of a guest frame sees one build.
The ticks draw `front`: the car geometry, the textures and the world ranges of the build's frame, with each object's
matrix taken from the presentation timeline at the tick's instant (the per-object overrides the layer already applied),
so objects sit where they are now while their pixels may be a frame or two old. An exit handler stops the builder
before exit() destroys the frame ring and the live store (one SIGSEGV at exit was measured before it).

| B-1 drawn bench, 1x | VBlanks/s | GS-thread present ms/tick | build ms/frame |
|---|---|---|---|
| inline (`GT4_COREGS3_ASYNC_BUILD=0`) | 26.5 | 3.29 | 24.9 |
| builder thread | 101.6 (three repeats 98.2 / 99.5 / 101.7) | 1.58 | 22.5 |

Checks (Confirmed): the simulation is untouched: inline and async runs agree on 14,607 VBlanks (401 racing), 0 clock
and 0 digest differences. `GT4_COREGS3_TABLE_VERIFY=1` on the builder thread: 16,000 tables, 58,006 race items, 0
differences. CTest 293 + 1 skipped. The dumped frames of the inline and async runs show the same car, course and HUD
(sheet `private/evidence/speed/async-sheet.png`). Not yet: the window (the tester), and a quit-time SIGSEGV in
the tester's first `present` window session (2026-12-04 09:33, before any of this work): only one thread was left in
the core, at an unmapped address, and the binary has been rebuilt since, so the thread is Unknown.

**Window retest (tester, 2026-12-04 evening): 60 FPS, sound unbroken, no crash at quit; the race full of artifacts and
the timer and the course map mostly hidden.** Cause (Confirmed): `play.sh` turns FXAA on by default and the 2D split
refuses every FXAA frame (`SplitLayoutUsable`: a post-process over the whole picture cannot keep the HUD apart), so the
log shows `2d split frames=0 ... unavailable_draws=8198` and the native 3D was drawn over the HUD. Reproduced headless
(`GT4_HW_POSTFX=fxaa`: split frames 0, the speed/gear/rev HUD under the native car and road; without FXAA 1,090 split
frames, the whole HUD on top; sheet `private/evidence/speed/fxaa-sheet.png`). Fix: with `GT4_COREGS3=present`
`play.sh` defaults FXAA off (`GT4_LINUX_FXAA=1` still forces it, with a note), and the backend prints a warning when the
live layer starts with FXAA on. The remaining artifacts are the native renderer's own state (black sky, darker picture,
course items of programs it does not draw yet): milestone C.

## Milestone C0: the whole track (2026-12-04, in progress)

The tester's third window session: HUD visible, track mostly missing. The log: the live world drew 138,745 course
items and refused 1,734,733 for their VU1 program (`excluded_itop`), and with 3D replace on the base had no 3D either.

**The program census** (`gt4_coregs3_render <capture> --frame N --program-census`, new): items, draws and vertices per
pass and VU1 dispatch, the world rule's verdict, and one example item's UNPACK layout per bucket. B-1 frame 0: the course
runs `0x0080` (1,166 items, 62,161 vertices) and `0x14F8` (409 items, 22,996 vertices, refused). Layouts: `0x0080`
`0C0:V3-32 000:V3-32 080:V4-8 040:V2-32`; `0x14F8` either the same one key or the morph's two keys
`000/020:V3-32 080/0A0:V4-8 040/060:V2-32` (the 3 two-key draws carry a captured morph factor).

**Program `0x14F8`** (`resolve_world_dispatch`, `coregs3_shape.cpp`): a one-key item decodes as the main view `0x0080`, a
two-key item as the morph `0x00A0` with the draw's factor; lighting passthrough (the morph blend happens in the decode, as
for `0x00A0`); the course rule accepts it, the reflection rule keeps its main-view-only program. Evidence (High
confidence): the one-key items have the main view's layout, and every one of them pairs with its own emitted GIF record by
UV equality (with `0x14F8` admitted the course items bound to a paired tapped state go from 1,166 to 1,594), i.e. the
program emitted the first key's UVs unchanged. Not proven from the microcode: the generated VU1 code at this dispatch
belongs to another upload than the `0x00A0` entry, so the two programs were not compared instruction by instruction.
Fixture: `check_world_14f8_program` (one key = main view mesh, two keys = morph mesh, rule and lighting).
Diagnostics: `GT4_COREGS3_MORPH_ALIAS=<hex>[:<hex>]` and `GT4_COREGS3_WORLD_EXTRA_DISPATCH=<hex>` decode a program as
another family (experiments, never defaults); the live layer prints `live world excluded programs` every 600 builds.

**World blending.** The live world drew every PRIM.ABE item opaque ("blend deferred"). With `0x14F8` admitted that
turned its road marks into dark bands (blend-deferred items 17,947 -> 45,368 over the run). The world fragment stage now
applies the item's ALPHA equation exactly as the car stage does (equation packed in flags bits 8..23, read-modify-write
of the display word; the known unordered-RMW hazard of the R32 path, which C1/C2 remove). The car's shadow, a blended
item that was drawn solid black, is fixed by the same change.

**No holes: 3D replace per frame.** Each build counts its course items drawn and lost (excluded, untextured or refused by
the atlas); `PresentLayer::replace_3d_now()` allows the replace only when drawn / (drawn + lost) is at least
`GT4_COREGS3_REPLACE_3D_MIN_COVERAGE` (default 0.98); otherwise core 2 keeps its own 3D under the native layer for that
frame (`Renderer::SetCoregs3Replace3dNow`, counted as `replace3d_withheld` on the split line). B-1: 0 excluded course
items, 1,090 of 1,090 split frames replaced, 0 withheld.

Checks: CTest 294 run, 293 passed + 1 skipped; the track fixture's new checks pass; Python 18/18. Offline world renders
now include `0x14F8` (they differ from the earlier B-1 renders on purpose). Sheets:
`private/evidence/b1-capture/render/sheet-14f8.png` (offline), `private/evidence/speed/c0-sheet2.png`
(live: before / `0x14F8` opaque / `0x14F8` blended).

### C0 on High Speed Ring (tester's race, 2026-12-04)

Tester: a two-lap race on High Speed Ring with the track visible and the HUD, menus, sound and leaderboards right; cars
drawn twice ("ghosts"). The log explains both: the coverage gate withheld the replace on 14,340 of 14,356 split frames,
so CoreGS 2.0's 3D stayed under the native layer; the native course had refused 2,286,896 items of `0x1508`, 463,931 of
`0x12C8` and 133,735 of `0x0EA0`, and the atlas refused 233,304.

The tester recorded the race as input (`private/hsr-race.rec`, 5,965 VBlanks, race clock 3678-5673); it replays headless
from the same card (`REPLAY=` in `coregs3-capture.sh` and `coregs3-speed.sh`). Capture at VBlanks 4300-4304: 0 read
failures, 0 overflow, 0 refusals. Census: the course runs only `0x12C8` (408 items, 22,687 vertices) and `0x1508` (343
items, 15,492 vertices); no `0x0080` at all, so the native course had nothing to draw.

| Change | Result (High Speed Ring, replay, 1x) |
|---|---|
| `0x1508` in the course (the sky's program: decode and three-qword gain lighting already measured) | accepted, every item bound to a paired tapped state |
| `0x12C8` as the main view (positions 0x00, V4-8 colour 0x80, V3-32 at 0x40 read as UV); lighting passthrough | accepted, its items UV-pair with the tap (geometry/UV High confidence; the colour rule Unknown, not yet checked against the emitted RGBA) |
| offline world | course exclusions 0; bridge, boards, walls and road where CoreGS 2.0 has them (sheet `private/evidence/hsr-capture/render/sheet.png`) |
| atlas placement keyed by the decoded pixels, not the sampler | atlas refusals 184,108 -> 168,718 |
| atlas 2048 -> 4096 | atlas refusals 0, speed unchanged (98 VBlanks/s, 2.4 ms per tick on the drawing thread) |
| TME-off items drawn with their colour (`untextured_drawn`) | none on this course: the 5,237 remaining no-record items had neither a paired state nor a record |

Replace now on 1,268 of 2,654 split frames (the rest withheld by the 98% gate: the ~2% no-record items).

**Open (seen in the live frames, `private/evidence/speed/hsr-sheet.png`, `hsr-car.png`):**
- The sky backdrop is garbage: the `0x1508` course items that draw it sample a T4 512x256 texture (TEX0
  `06078CE625423D1E`: TBP 0x3D1E, CBP 0x3C67, CSA 6, palette through TEX2) that decodes to blocky noise, offline too.
  The pattern looks like wrong indices, not a wrong palette. Cause Unknown; next: compare the decode with CoreGS 2.0's
  texture dump of the same frame.
- The player's car is wrong in some frames (VBlank 4300: grey with the 2048 atlas, garbage textures with 4096; 4900 is
  right), already before today's atlas changes. Cause Unknown.

### C0: the texture each item samples (2026-12-04)

**Garbage road textures (Confirmed cause, fixed).** On High Speed Ring two course textures decoded to noise (T4
128x256: TEX0 `04078DA61D40BCCF`, a red/white kerb, and `02078DA61D40BE5E`, asphalt; CoreGS 2.0 dumps them correctly).
The decode was right; the pixels were not: the game loads `0x3C60..0x3EA0` at the start of the frame (GS stream record
38, job 366213), draws the road from it (job 366229), then reloads the region twice for later passes (job 366231 over
`0x3CCF`, job 366239 over `0x3E5E`). The items were decoded against a later image: live, the newest job record for the
packet address (a packet can be posted by several jobs); offline, the first job that posted it; and the car items never
used a job record at all (the frame-end image). Job 366229's own snapshot differs from the frame-end bytes (sha1
`003e5142…` vs `dec62566…`, `8d18b777…` vs `ebcbfe0b…`).
Fix (`stream_job_image`, `coregs3_texture_frame.cpp`): a paired item decodes against the snapshot of the job that
emitted its paired stream (`TapStream::job`); live through `TextureFrameOptions::live_job_records_by_job`, offline
through the sidecar's per-job records; the world, car base and car reflection decodes all use it. Offline High Speed
Ring: both textures decode as CoreGS 2.0's dumps, the garbage over the upper half is gone (sheet
`private/evidence/hsr-capture/render/sheet-fix.png`). Live: 464 of 464 textured car decodes use their job.

**The live base image is the frame's own (fix).** The live layer kept only the newest frame-end image, so a build that
runs a frame or two behind decoded uncovered blocks from a later frame. The store now keeps the last eight
(`kBaseImages`) and a build takes the one noted at its frame + 1 (the sidecar's rule; measured: frame 4312 -> base
4313, 4324 -> 4325).

**Still open:**
- The sky: the 8-bit 800x256 sky textures (TEX0 `000690862933B3C0`, `000620862933B040`) decode to a blue block pattern
  instead of clouds, offline and live. Not investigated yet.
- The player's car at VBlank 4300 is untextured grey with green patches live (right offline, and right live at 4900
  and 5500). Cause Unknown.
- The no-record course items (~2%) that keep the 98% gate from replacing the base 3D on about half the frames.

Tool fix: `gt4_coregs3_render --dump-textures` wrote Windows paths (`dir\name`); it now writes `dir/name`.

### C0: the sky and the car (2026-12-04, late)

**Sky (Confirmed cause, fixed).** `coregs3_texwin.hpp` capped a texture window at 512 blocks; High Speed Ring's sky
(T8, TBW 14, 256 rows = 896 blocks) was cut in two and its lower half decoded from other pixels. Cap now 4096 blocks
(1 MiB); TBW is read as 6 bits (it was masked to 4). The sky decodes as clouds offline and live; the player's car,
whose environment map alone is 1024 blocks, also decodes right in most runs.
**Live store.** Full windows need ~110 MB; the 96 MB bound refused 205,054 jobs (garbage road at VBlank 5500).
`kMaxBytes` is now 256 MB. Refusals are counted by reason (empty / records / window / bytes); the remaining 71,834
are all "empty" (no windows and no stream). Speed: High Speed Ring drawn bench 87-91 VBlanks/s (was 96-109).
**Player's car at VBlank 4300: still wrong in about half the live runs (intermittent; offline right).** Ruled out: the
base image from a later frame (fixed; still intermittent), GPU targets missing from GS memory (write-back before each
snapshot: half the speed and still wrong once in three; `GT4_HW_SYNC_MODE=writeback`: still wrong once in two).
Cause Unknown. Next: dump the live car table's decoded textures in a failing run and compare with a good one.

### C0: the player's car, what is known (2026-12-05)

The intermittent car is not random: it depends on which frame the builder builds. With inline builds
(`GT4_COREGS3_ASYNC_BUILD=0`, every frame builds itself) the player's car on High Speed Ring is wrong in every frame up
to VBlank 4282 and right from 4283 (deterministic); the builder thread only changes which frames get built (runs that
drew builds 4282/4283 were wrong, 4284/4288 right). In the wrong frames the player's car carries another car's look (a
blue body with another car's markings at 4278, black at 4280, grey/white at 4282). The offline renderer gets the same
frame (4280, car-only capture) right.

Ruled out, each measured: the base image from a later frame (now frame-matched); records pruned before a late build
(retention now 16 VBlanks, `kBaseImages` 16, store bound 384 MB, `later_frame 0` in six runs); the job snapshot versus
the frame-end image for the car items (the same wrong frames with either); GPU-drawn CT32 targets missing from GS memory
(writing them back before each job snapshot: still wrong, and 62 instead of 82 VBlanks/s; reverted); the atlas upload
(per-tick log: uploaded = built for every drawn build); the decoded pixels (builds 4280 and 4286 decode 169 of 171
shared textures identically, the environment map included).
Also ruled out: `present` mode's own CoreGS 2.0 changes (inline runs with `GT4_COREGS3_2D_OVERLAY=0` and with
`GT4_COREGS3_REPLACE_3D=0` give the same wrong frames 4278/4280/4282 and the right 4284).
Next: compare the live claimed frame with the capture's frame 4280 directly (the draws, each car item's texture record
index and record bytes): the live layer may bind the player's items to other records than the capture holds.

Kept from this round: `live_world::records_for_frame` (a build takes the job the GS worker ran at its frame + 1, else
the newest older one, never a later frame's unless there is none, counted as `later_frame`), the 16-VBlank retention,
and the diagnostic `GT4_COREGS3_ATLAS_DUMP=<first>-<last>:<path>` (each build's atlas top rows and car item list, plus
a per-tick line naming the drawn build and the atlas upload).

### C0: the B-1 sky (2026-12-05)

Licence test B-1 drew a black sky live and a plain dark gradient offline. Four causes, each measured on the B-1 capture
(`private/evidence/b1-capture`, VBlank 14300) and fixed:

| Cause | Evidence | Fix |
|---|---|---|
| The live tap snapshot was refused on every B-1 frame (and on High Speed Ring's race start): `build_tap_snapshot` walked every GIF record in the store, and with the 16-VBlank retention that exceeds `kMaxSnapshotBytes` (64 MB). The world and car tables then ran without any tapped state: every item kept the default PRIM 0x3C (no blend, no TME-off items), its 40-byte record and the pass journal | live `world table: tap 0 ... paired 0`, `world tap: ... refused 703` | the snapshot walks only the VBlanks of the frame's own jobs plus the one before (the state records the first jobs inherit): `tap 1, paired 1484, defaulted 1`; fixture `coregs3_live_world` |
| The cloud layer (far underlay, program 0x0080) uploads integer positions (x 15169, y -29292, z 1128955) through a V3-32 UNPACK under an explicit STMOD 0; read as floats they are denormals and NaNs, so every triangle was dropped as non-finite (0/2, 0/4) | VIF dump of draws 56-61; the tap's screen positions match the integer reading (draw 56: x 202-329, tap 201.5-317.4) | an item whose V3-32 lanes decode to a denormal or NaN/Inf is read as integer lanes (`read_world_item`, the MODE 2 family's ITOF0 units); fixture `coregs3_track_fixture` |
| The sky's textured strips bound one texture: the four streams (TEX0 0x31A1/0x3120 in job 248788, 0x32C1/0x3240 in 248792) carry the same UVs to within float rounding (3e-8 vs 6e-8), and the pairing took the strict minimum, so the TEX0 tie-break never ran | per-candidate UV errors; each item's own record names its own TEX0 | a tie is a UV match within 1e-5 per vertex (a real UV step is >= 2.4e-4); ties narrow to the item's own VU1 job's streams, then the record TEX0 tie-break. The same rule moved 9 course items that rounding had paired with mirror-view streams back to the main view (they were the only "mirror" items, each inside a main-view draw) |
| The sky dome (60- and 20-vertex items, positions and colours only, PRIM 0x2C, TME off) has no UV to pair by, so it had no tapped state and live left it to the base, which 3D replace removes | `uvs 0` for draws 53/55 | a UV-less world item pairs with its own job's stream of the same vertex count, in emission order (High Speed Ring's dome is four 54-vertex items in one job); counted (`no-UV job pairs`, B-1 5, High Speed Ring 16, 0 ambiguous) |

Live B-1 (`speed/b1-sky-sheet.png`, before/after at VBlank 14550): the sky is the dome's gradient with the clouds
blended over it, the Demio is its own blue (it was blotchy grey: the car table had lost its tap too), and the road
markings show. The sky is still darker than CoreGS 2.0 (about 2.3x at every sampled point), and that is not the sky:
the VU1 emits the dome at RGB 13,22,35 to 15,26,41 (tap record 9359), as dark as the native picture, so the brighter
CoreGS 2.0 sky comes from the game's later full-screen passes, the known "darker picture" of the whole native layer.
Offline High Speed Ring (`hsr-capture2/render/skyfix-ab.png`): the dome draws its own gradient under the cloud layers
instead of every layer repeating one texture.

Speed: B-1 drawn bench 86 VBlanks/s (82 before, when the tables skipped the tap work by being refused), High Speed Ring
82 VBlanks/s (unchanged). CTest 293 passed + 1 skipped.

The player's car on High Speed Ring is not fixed by the snapshot fix: inline builds still show it wrong at VBlanks
4278/4280/4282 and right from 4300 (`speed/hsr-snap-sheet.png`).

### C0: the darker picture (2026-12-05)

The native layer was about half as bright as CoreGS 2.0 everywhere (B-1 whole frame 0.46x, High Speed Ring 0.45-0.48x).
Cause (Confirmed): the game draws its 3D in its own colour range and then brightens the whole frame with two full-screen
multiplies, `(Cd * FIX) >> 7` with FIX 127 and then FIX 255 (B-1 VBlank 14300, GS stream seq 302 and 359,
`full-screen-multiply`), before the CT16 present blit (seq 370); the HUD is drawn after the blit. The present layer
already had this chain (`GT4_COREGS3_POST`), opt-in since 2026-11-11 because it "overshot". That overshoot was the way
it was applied: per fragment, so every GS-blended item read a destination that had already been multiplied and
multiplied it again. On B-1 that made the road 1.5-2x too bright, with bright blocky patches where the skid-mark and
shade decal blends over the asphalt.

| Change | Where |
|---|---|
| core 2 notes whether the split checkpoint is the background alone (the 3D replace ran) in `GpuFrame::replaced3d`; the backend hands it to the present layer (`PresentLayer::note_base`) before each draw | `core2_renderer.cpp`, `hw_gs_backend.cpp` |
| When the base carries no 3D, the world and the cars draw with the chain off (their blends mix the game's own colours) and one compute pass applies it to every pixel of the 3D image after them, before the 2D layer is composited (`coregs3_post.comp`, the same `post_epilogue` and push word as the fragment stages, the faithful CT16 model included) | `hw_coregs3_present.cpp` |
| When the base keeps its own (already post-processed) 3D, the fragment stages still apply the chain, and a blend now reads its destination through `post_undo` (each multiply inverted with a ceiling; exact below the chain's saturation; fixture round trip in `coregs3_wet_composite_fixture`) | `coregs3_post.glsl`, `coregs3_world.frag`, `coregs3_car.frag` |
| `GT4_COREGS3_POST` defaults to on; `0` is the A/B. Counters `post_pass_ticks` / `post_fragment_ticks` on the live-world line | |
| The offline report prints the FOGCOL each fogged item draws toward, per pass | `coregs3_render_main.cpp` |

Measured against CoreGS 2.0 at the same VBlank (sum of RGB means, ratio to the reference):

| Scene | Region | chain off | chain per fragment | one pass (new default) |
|---|---|---|---|---|
| B-1 14400 | whole frame | 0.47 | 1.13 | 0.87 |
| B-1 14400 | sky | 0.49 | 0.95 | 0.88 |
| B-1 14400 | road near the car | 0.53 | 1.96 | 0.95 |
| High Speed Ring 4900 | whole frame | 0.47 | | 0.89 |
| High Speed Ring 4900 | sky | 0.50 | | 0.96 |
| High Speed Ring 5500 | whole frame | 0.45 | | 0.87 |

Sheet: `speed/darker-sheet.png` (reference / chain off / new default, B-1 14400 and High Speed Ring 4900 and 5500).
High Speed Ring run: 1,262 drawn ticks through the pass, 0 per fragment; core 2 replaced 2,506 split frames and
withheld 48. Speed: B-1 84 VBlanks/s, High Speed Ring 70 (78 with `GT4_COREGS3_POST=0`, one run each; the pass is one
640x448 compute dispatch per tick). CTest 293 passed + 1 skipped.

Ruled out for the remaining ~12%: fog. Every B-1 vertex carries its own fog (137,948 XYZF2, no XYZ2), FOGCOL reaches
the items (course 47,52,57 offline and live, sky 94,104,114 where the sky's fog bytes are all 255), and turning world
fog off makes the far stands brighter, not darker. The pass between the two multiplies (seq 300, an additive copy of
a 64x64 target weighted by destination alpha) adds nothing on B-1: the target is cleared, and the one VU1 draw into it
(job 248691, a 4-vertex sun-glare quad) has every vertex address-disabled. What remains is per material and not
global: B-1 far stands fit `ref = 0.8 x native + 20`, the near road `0.92 x native + 4`, the sky is about 13 levels low
at the top; the cars' paint is darker than CoreGS 2.0, flags are missing from their poles, and a High Speed Ring wall is
drawn black. The chain's FIX values are taken as measured (127, 255); a fade that changes them is not followed yet.

### C0: car textures across a GS memory re-pack (2026-12-05)

The player's car on High Speed Ring was drawn in wrong colours for two or three VBlanks at a time (white and blue
patches, garbled windows and lights). In the race recording `private/hsr-race.rec` (2,944 input changes, up to VBlank
15,905) 63 of 696 sampled frames between VBlanks 4,110 and 5,500 were wrong around the player's car; other cars of the
field showed it as well.

Cause (Confirmed). The game re-packs car textures in GS memory during the race: a car's 40-byte texture record gets a
new TEX0 (TBP0, CBP and sometimes PSM) in place, as often as every few dozen VBlanks, and sometimes twice in a row. A car
item is paired with the GS stream the VU1 job emitted for it by vertex count plus the record's TBP0/PSM, in draw order,
and decodes its texels from that stream's job snapshot. The streams lag the records (two VBlanks at 30 fps), so for two
or three VBlanks after a re-pack:

- no stream carries the record's new key and the item falls back to the record alone, whose new address does not hold
  the texture yet in the snapshot (VBlanks 4,333-4,335: 167 car items, the player's body among them); or
- a stream does carry the new key, but in the old layout that address held another texture (a swap), so the item
  pairs with the wrong draw.

Fix. `CarPairMemory` (coregs3_texture_frame.hpp) keeps each texture record's last four keys with the frame VBlank each
appeared at, keyed by the record's guest address (the item address is shared by every car of a model). A candidate
stream emitted at VBlank v must carry the newest key that appeared before v (measured: keys 0x3080 -> 0x3000 at 4,489 ->
0x2FE0 at 4,490; streams 4,488 carry 0x3080, 4,490 0x3000). An item paired with an older key decodes with that stream's
TEX0 (the CLD bits of the record kept), in its own record-cache slot. A stream the history cannot place is accepted with
any kept key and counted (`key_fallback`). Fixture: `native_coregs3_car_pair_memory`.

Result on the same scan: 0 of 696 frames off around the player's car (the car-region difference to CoreGS 2.0 is now
33-38 on every frame, the same as the frames that were already right; before, 63 frames were above 45 and the worst at
100). The whole-frame difference fell from 22.8 to 22.5, with no frame worse. Car table counters over the scan: 27,948
item pairings through an older key, 19 fallbacks. B-1 speed unchanged (best of two runs 79.6 committed, 79.7 with the
fix; this machine varies 59-80 between runs). Sheet: `private/evidence/speed/car-repack-sheet.png`
(CoreGS 2.0, before, after). CTest 294 + 1 skipped.

The atlas dump (`GT4_COREGS3_ATLAS_DUMP`) now writes the whole used atlas and, per car item, its address, record, and
the paired stream's job and VBlank.

### C0: High Speed Ring trees and fences, the course TEST (2026-12-05)

High Speed Ring drew its trees as solid dark blocks and its catch fences as black walls (the concrete wall behind them
hidden). A pixel probe on VBlank 4,642 named the items: a tree and the fence over the right wall carried TEST 0x5800E
(alpha test off) and no blend, so their zero-alpha texels were drawn opaque, while their own GS streams run TEST
0x5820D (ATE on, GREATER 32).

Cause (Confirmed). The course pass replaced every course item's TEST with the pass journal's (0x5800E). That rule
guarded against a UV match landing on an alpha-tested duplicate record of the road on B-1. With the stream-job pairing
the trap no longer shows, so a paired course item now keeps its stream's TEST; the unpaired items keep the
neighbour/journal state as before.

Result: all 696 sampled race frames moved closer to CoreGS 2.0 (whole-frame mean difference 22.48 -> 20.54, no frame
worse). B-1 is unchanged within run-to-run variation (14,400: 13.15 -> 13.06; 14,550: 13.55 -> 13.74, about 13.6 in the
A/B run), and the B-1 pixels that change are closer to CoreGS 2.0 (31.0 -> 27.8). Sheet:
`private/evidence/speed/course-test-sheet.png` (CoreGS 2.0, before, after). CTest 294 + 1 skipped.

Still open on High Speed Ring: the Polyphony boards are grey instead of blue, and the player's car has garbled patches
(rear window and roof) in every frame.

### C0: ordered display-word writes, the pixel interlock (2026-12-05)

The player's car showed 8x8-pixel blocks of the wrong colour in every High Speed Ring frame: black patches on the
paint, garbled glass. Two runs of the same build differed in about 5,800 pixels on the car, in blocks, so this was a
race, not a wrong state. A pixel probe named the layers at one black patch: the car's shadow (seq 197, drawn opaque,
see below), then the body paint (nearest, w 4.1), then the reflection with DATE. The car and world fragment stages
write colour with `imageLoad`/`imageStore` on the R32UI display image, and nothing orders those writes between
overlapping draws (the hazard in `docs/coregs3/COREGS3-NATIVE-PIPELINE-HANDOFF.md` P0). An earlier draw's store, the opaque
shadow, could land after the body's, in the GPU's pixel tiles.

Fix. Where the device has `VK_EXT_fragment_shader_interlock` (pixel, ordered), which the backend already enables for
CoreGS 2.0, the car and world fragment stages run variants (`COREGS3_INTERLOCK=1`) whose display-word read, blend,
FBMSK merge and store sit inside `beginInvocationInterlockARB`/`endInvocationInterlockARB` with a `coherent` image. The
car stage's DATE failure clears a write flag inside the critical section and discards after it. Devices without the
feature keep the unordered stages. `GT4_COREGS3_INTERLOCK=0` is the A/B, and the log names the ordering in use.

Result (RX 6600, RADV, Mesa 26.2.5): two runs of High Speed Ring VBlank 4,642 are now identical (0 pixels differ, was
about 5,800 on the car). The blocks are gone, and the frame's difference to CoreGS 2.0 fell from 20.92 to 20.54. The
cost is a few percent: B-1 80.0 and 78.4 VBlanks/s with interlock against 82.4 and 81.3 without, High Speed Ring
75.6 against 78.7 (single runs). Sheet: `private/evidence/speed/interlock-car.png` (CoreGS 2.0, before, after).
CTest 294 + 1 skipped.

What this does not fix (handoff P0, second half): with `early_fragment_tests` an alpha-test or DATE discard can still
leave its depth written. Still wrong on the car: rainbow noise in the environment reflection (TBP 0x2BC0, CT32) on the
roof and the glass, the spoiler drawn white, and the shadow drawn opaque (an untextured item keeps the offline
"prefetch" write, opaque and without blend).

### C0: car shadows, untextured items with their stream's state (2026-12-05)

The cars' shadows were drawn as opaque black shapes beside and under the cars. Two causes (Confirmed):

- **Pairing.** A car item without a texture record (the shadows) paired by vertex count alone with the first
  same-count stream of the frame, often a textured body draw (High Speed Ring VBlank 4642: the player's shadow on a
  PRIM 0x3C body stream). The shadows' own streams are PRIM 0x6C (TME off, ABE on), ALPHA 0x44, FBMSK 0xFF000000 (RGB
  only), no Z write. Such an item now pairs only with a stream whose PRIM has TME off.
- **Shading.** An untextured car item kept the offline "prefetch" write (lit colour, opaque, no blend, no FBMSK).
  Paired with an untextured stream it now carries `kCarFlagUntexturedState`, and the car stage applies that stream's
  DATE, blend and FBMSK. An item whose texture was refused keeps the prefetch write.

Result: 692 of 696 race frames closer to CoreGS 2.0 (mean 20.54 -> 19.56, none worse by more than 0.5). B-1 is also
closer (14,400: 13.15 -> 12.89; 14,550: 13.55 -> 13.39). Sheet: `private/evidence/speed/shadow-ab.png`
(CoreGS 2.0, before, after).

### C0: the car reflection from CoreGS 2.0's live target (2026-12-05)

The car glass and roof showed rainbow noise. The reflection items sample a 256x256 CT32 texture at 0x2BC0 that the
game renders every frame (Confirmed from the High Speed Ring tap, VBlanks 4640-4642): a PATH2 sprite clears it, then
VU1 job 412853 draws a 128x256 view of the scene into FBP 0x1A40 (FBW 2) and warps it into FBP 350 = 0x2BC0 (FBW 4,
FBMSK 0xFF000000) with three textured strips that sample 0x1A40. CoreGS 2.0 draws that target on the GPU, and its pixels
reach the CPU copy of GS memory only through a readback, so the texture tables decoded stale words.

- `core2::Renderer::Coregs3RenderTarget` (forwarded by `writeback::Renderer`) returns the 32-bit colour target at a
  texture's base and width when it was drawn in the VBlank just flushed, its drawn area covers the texture rectangle and
  no upload made GS memory newer. This is the target CORE2 would sample itself.
- The present build records every CT32 texture it places in the atlas (`target_copy_rect`, hw_coregs3_post.hpp). Each
  tick asks CORE2 for a live target per candidate and, after the atlas upload, a compute pass
  (`coregs3_target_copy.comp`) point-samples it into the texture's atlas place: native texel N reads target pixel
  floor((N + 0.5) * scale), CORE2's reduction rule, and the CT32 word is the atlas texel unchanged. One memory barrier
  from all commands orders CORE2's earlier submissions on the same queue before the reads.
- Ordinary uploaded CT32 textures (64x32 at 0x3720, 0x3880, 0x3920, 0x3960) find no live target and keep the memory
  decode. The F8 line `car textures` counts `target_copies` and `target_misses`.

Result: all 696 race frames closer to CoreGS 2.0 (mean 19.56 -> 17.85, none worse by more than 0.3). B-1 closer
(14,400: 12.89 -> 12.52; 14,550: 13.39 -> 12.91), speed unchanged (81.9 VBlanks/s). Checked at 1x and 3x. Two runs of
VBlank 4642 differ in 2 pixels (at most 4 levels). Sheet: `private/evidence/speed/envcopy-ab.png` (CoreGS 2.0,
before, after). CTest 295 + 1 skipped (new `native_coregs3_target_copy`).

Still open on the cars: the spoiler drawn white, depth committed on a discard (handoff P0, second half). On the course:
grey Polyphony boards.

### C0: the car spoiler, VU1 lighting program 0x00D8 (2026-12-05)

The player's rear spoiler drew white where CoreGS 2.0 draws it almost black. Its base item (High Speed Ring VBlank
4642) runs ITOP 0x1B, dispatch 0x00D8, which the lighting table did not know: the item kept the placeholder vertex
colour 255, and MODULATE doubled its red-and-grey texture to near white. The game emits 38-40 (of 128) there.

0x00D8 is a fourth member of the nine-qword family (Confirmed from the recompiled programs): like 0x0250, 0x03D8 and
0x0B08 it is a two-instruction stub that runs the shared 0x1878 prologue (V3-8 normal x 1/127 at TOPS+0x80) and then
jumps to vi1 + 8, here 0x0118. The 0x0118 body reads the same nine-qword block at TOPS+0xC9 and sums
`q3 + q4*L0 + q5*L1 + q6*L2^4 + q7*L3^4`, clamped to [0, q8], with L2/L3 squared twice in the first vertex and in the
0x01C0..0x0228 loop. It is now `LightProgram::nine_qword_pow4`. The 20 distinct colours it computes for the spoiler
item equal the 20 the tap's emitted strip carries.

Result: 692 of 696 race frames closer to CoreGS 2.0 (17.85 -> 17.59); every 0x00D8 item is lit (6,300 items, no
fallback). Four frames (4198, 4296, 4694, 4758) changed over the whole course, two better and two worse by up to 0.5:
the run built five more course frames (1,447 against 1,442) and nearly every course texture is the previous frame's
record (`texture_stale`), so their course came from a neighbouring frame. Each build is repeatable on its own (two runs
identical). B-1 does not use the program (unchanged). Sheet: `private/evidence/speed/spoiler-ab.png`
(CoreGS 2.0, before, after). CTest 295 + 1 skipped (`native_coregs3_lighting_families` extended).

Still open: depth committed on a discard (handoff P0, second half), grey Polyphony boards, and the course's choice of
texture record being sensitive to the build's timing.

### C0: Polyphony boards and course signs, the frame the present claims (2026-12-05)

The trackside boards came out wrong: on the main straight (High Speed Ring VBlanks 4642, 4858) the "HIGH SPEED" board
next to the navy Polyphony board drew as a second Polyphony board, the Michelin bridge banner showed a blurred copy,
and other signs swapped their art. Every course item was textured from `texture_stale`, a record an older frame had
left at the same packet address (signs that share a packet address across frames take each frame's own texture).

Cause (Confirmed). The present layer claimed the newest frame the game had published, but the GS worker runs about
three VBlanks behind the game: at the claim, the newest job record the worker had stored was the claimed frame's
VBlank - 2 (logged: wanted 4866, newest 4863), so `records_for_frame` fell back to an older frame's record for every
item.

Fix. `present::claim_through(frame, last_vblank)` claims the newest unclaimed frame at or before `last_vblank` and
leaves newer ones in the ring. The present layer passes `worker_vblank - 2` (a frame V's jobs run at the worker's
V + 1, and `vsync_now` has already counted this VBlank), so every item finds its own frame's job record.
`GT4_COREGS3_CLAIM=newest` keeps the old rule for A/B (`worker`, the default, is the new one). The picture is now the
frame the GS worker has drawn, as CoreGS 2.0's base image is; the cost is that the CoreGS 3.0 layer no longer runs
two VBlanks ahead of it.

Result: `texture_stale` 0 and `texture_missing` 0 over the whole race (1,252,732 items live, sync build; the async
build has none stale either). All 696 race frames closer to CoreGS 2.0 (17.59 -> 14.76), none worse; the four
timing-shifted frames of the spoiler change are gone with the stale records. B-1 closer (14,400: 12.52 -> 12.07;
14,550: 12.91 -> 12.44). Speed unchanged (82.6 VBlanks/s on B-1). Sheet:
`private/evidence/speed/claim-ab.png` (VBlanks 4642, 4858, 4560; CoreGS 2.0, before, after). The ring check
in `native_coregs3` covers `claim_through`; CTest 295 + 1 skipped.

Still open: depth committed on a discard (handoff P0, second half; closed in the section below).

### C0: depth only for kept fragments, the depth pre-pass (2026-12-05)

High Speed Ring's trees showed holes: where a tree's transparent texels covered another tree further back, the sky
showed through (VBlank 5,064, the trees on the left). The car and world fragment stages run with
`early_fragment_tests`, so the depth test and the depth write happen before the alpha test: a fragment the alpha test
discards (GS AFAIL KEEP) still left its depth, and everything drawn behind it later was rejected. This is the second
half of handoff P0. Dropping `early_fragment_tests` alone is not a fix: the colour store into the storage image would
then run before the late depth test rejects an occluded fragment.

Fix. A range that writes depth and can discard draws twice:

1. A depth pre-pass with a new fragment variant (`COREGS3_DEPTH_ONLY=1`): late depth tests, GEQUAL, depth write on.
   It runs only the alpha test (and on the car DATE, inside the interlock when the device has it) and stores no
   colour, so depth lands only for fragments the GS would keep.
2. The usual colour stage with depth write off (early tests, GEQUAL). A fragment that fails the alpha test discards
   as before, and one behind a nearer kept fragment of the same range fails the depth test, as on the GS.

Which ranges (`coregs3_alpha_span.hpp`, checked in `native_coregs3`). The rule takes the span of alpha a range can
reach: the texture's level-0 alpha span (taken when it is packed into the atlas; 0..255 for a texture a live CoreGS 2.0
target may replace) times the range's vertex alpha span, as MODULATE computes it, joined with the vertex span. A range
gets the pre-pass only if its alpha test can fail somewhere in that span, or (car) DATE applies. An opaque wall under
`GREATER 32` cannot fail and keeps the single draw. That cut the pre-pass ranges on B-1 from 546,276 to 186,647.

A run of consecutive opaque cutouts (no blend, no FBMSK) shares one pre-pass: all their depth draws, then all their
colours. Under GEQUAL with opaque writes each pixel keeps the nearest kept fragment of the run, the later one at a tie,
as one-by-one drawing does. Blended or masked ranges keep their own pair. Limit (Hypothesis, not measured): a blended
range that writes depth now shows only its nearest kept layer where it overlaps itself; the GS would blend the farther
layer under it.

`GT4_COREGS3_DEPTH_PREPASS=0` is the A/B; the "car textures" log line counts `depth_prepass_draws`.

Result: 691 of 696 race frames closer to CoreGS 2.0 (14.76 -> 14.53); VBlank 4,912 is 0.05 worse. B-1 is unchanged
(12.07 -> 12.06, 12.44 -> 12.43). Narrowing and batching do not change the picture (0.002 mean against pre-passing
every alpha-tested range).

Cost, single runs on the RX 6600:
- B-1: 77.6 and 78.6 VBlanks/s against 83.7 and 82.8 without the pre-pass, about 6%. Pre-passing every alpha-tested
  range cost 30-45%; the span rule brought it to 12%, the shared runs to 6%.
- High Speed Ring 4600-4900: 70.2 against 73.1, about 4%.

Sheet: `private/evidence/speed/prepass-trees.png` (VBlank 5,064; CoreGS 2.0, before, after). CTest 295 + 1
skipped.

### C0: blinking guard rails, the back faces the VU1 culls (2026-12-05)

The owner's recording `private/hsr2-race.rec` (High Speed Ring, braking to a stop beside the guard rail before the
first corner; the car stands still from about VBlank 4,100) shows the rail blinking: from one VBlank to the next,
stretches of it turned dark, with a black rail-and-mesh texture in place of the rail's. CoreGS 2.0 keeps it steady.
A probe on VBlanks 4,195-4,230 (pixel 560,280) named two items covering the rail: draw 29 item 74 (the rail, vertex
colour about 88) and draw 36 item 11 (dark texture, vertex colour 27). Their triangles have exactly the same depth
(0.242115) and opposite screen windings: item 36/11 is the back of the rail. The builds, textures and colours were
identical in every frame; only the game's small camera motion changed, and with it which of the two equal-depth faces
won each pixel. Not caused by today's changes (identical with the pre-pass off, the interlock off, the old claim
rule, a synchronous build or no matrix interpolation).

Cause (Confirmed). The VU1 culls back faces: it emits the vertex that closes a culled triangle without a drawing kick
(XYZ ADC set). Every vertex of item 36/11's stream carries ADC; item 29/74's carries it only on the first two vertices
of each six-vertex strip. The live world drew every triangle (cull mode none).

Fix. The tapped stream keeps each vertex's ADC flag and the world item's binding takes its paired stream's flags
(`TextureBinding::vertex_adc`). The world build drops a triangle whose closing vertex (the highest of its three
item-local indices) has ADC set only when it faces away from the item's front:

- the item's drawn triangles all share one winding: that winding is its front;
- nothing drawn (the whole item culled): the course's front winding. The mesh builder gives every item one winding:
  at VBlank 4,200, 445 single-sided items face "+" under a negative-determinant transform and 5 face "-"; it is
  flipped for a mirroring transform;
- both windings drawn: a double-sided item, nothing is dropped.

A no-draw triangle facing the front is the VU1's clipping (the GPU clips by itself) and is kept. Counted:
`back_faces_culled` and `adc_front_kept` on the "live world frames" line. `GT4_COREGS3_BACK_FACES=draw` is the A/B.

Result: the rail is steady (mean grey over 30 VBlanks 88-89 every frame, CoreGS 2.0 101-103; was 23-72). Sheet:
`private/evidence/speed/rails-ab.png` (VBlanks 4,205 and 4,224; CoreGS 2.0, before, after). The race scan
improved too: 693 of 696 frames closer to CoreGS 2.0 (14.53 -> 14.19), none worse by more than 0.1. B-1 is unchanged
(12.09, 12.47). B-1 speed is unchanged within run-to-run variation: 75.2-76.8 VBlanks/s against 75.9-77.4 with
`draw`, three runs each. CTest 295 + 1 skipped.

Seen while testing, not caused by this change (it appears in every A/B run above at different VBlanks): the player's
rear window shows a yellow-and-blue pattern for a few VBlanks at a time (for example VBlanks 4,200-4,205 in some runs).
The car reflection's live target is the likely cause (Hypothesis, not investigated yet).

### C0: High Speed Ring trees and the fence mesh (2026-12-05)

Same recording. Two more defects, both seen with the car standing still.

**The tree switched between two looks** (crisp, and a lighter, wider tree with two trunks) every few VBlanks, at
different VBlanks from run to run. The two trees of one model (draw 23, items 17 and 18) have the same UVs and the
same VU1 job, so the UV pairing tied them on both of the job's streams and picked one by residual rounding: an item
often took its neighbour's stream, with that tree's ADC flags. The back-face rule then saw both windings drawn (10
against 7), treated the item as double-sided and drew its culled back faces, a second tree. A probe showed the two
items alternating between "10 front, 7 back" and "14 front" from build to build.

Fixes (Confirmed by the probe and the frames):

- *Emission order.* Among UV-tied streams of the item's own job, items take the first stream no earlier item of the
  frame took (the VU1 emits a job's items in packet order), as the UV-less sky items already do. Counted:
  `world_pair_tie_order`, `world_pair_tie_reused` (the offline tool prints them).
- *Majority winding.* The front is the drawn triangles' majority winding, and an item counts as double-sided only
  when the minority is more than one in eight. A triangle seen almost edge-on can come out the other way round in our
  projection.

**The fence's wire mesh was missing.** Its item (draw 39 item 7) draws the grid with ALPHA blend, TEST alpha GREATER
127 and AFAIL RGB_ONLY. Every grid texel (alpha about 0x50) fails, and on the GS a failing fragment still writes its
blended RGB. The stages treated every AFAIL as KEEP (discard). They now apply TEST.AFAIL:

| AFAIL | colour | depth |
| --- | --- | --- |
| KEEP | none | none |
| FB_ONLY | all lanes | none |
| ZB_ONLY | none | depth (the pre-pass writes it) |
| RGB_ONLY | RGB, destination alpha kept | none |

Ranges with AFAIL other than KEEP never join the pre-pass's shared opaque runs. `GT4_COREGS3_AFAIL=keep` is the A/B.

Result: on `hsr2-race.rec` the tree is steady (frame-to-frame change in its area 2-6, CoreGS 2.0 4-8; was up to 26)
and the frames are closer to CoreGS 2.0 (mean 13.12 -> 12.64 over VBlanks 4,200-4,229). Race scan: 574 of 696
frames closer (14.19 -> 14.07). 8 are worse by more than 0.1, the worst VBlank 5,240 (+0.73), where the fence fills the
right of the picture: the mesh now shows but darker and heavier than CoreGS 2.0's light grey. Its vertex colour is
about 49 of 128, which darkens the grey texture (Hypothesis: the item's lighting; not investigated). B-1: 12.16 and
12.55 (was 12.09, 12.47).

Diagnostics: `GT4_COREGS3_WORLD_PROBE=<first>-<last>:<x>,<y>` prints, for each build in the range, every world
range with a triangle over display pixel (x, y). Per range: draw, item, packet address, paired job, TEX0, TEST, flags,
atlas origin, mean vertex colour, and the back-face votes. Per covering triangle: winding, depth and the
perspective-correct UV.

### C0: laggy opponent cars, the car pass and an older build (2026-12-05)

The owner's full-lap recording (`private/hsr2-race.rec`, re-recorded: start to finish and the screens after it, up
to VBlank 10,305) showed the opponents moving jerkily while the game ran at 60 fps.

Cause (Confirmed). The background builder needs about 35 ms per frame in a race (car table 10.7 ms, world table
13.8 ms, world mesh 6.8 ms; `GT4_COREGS3_PRESENT_TIMING=1`). Over the lap it built 4,700 frames for 6,705 drawn
VBlanks, so about a third of the ticks draw an older build. Every tick takes the claimed frame's matrices from the
presentation timeline. The world ranges always apply them, but the textured car pass applied a timeline matrix only
when it was interpolated: for the newest captured frame (every tick at 60 Hz) it kept the build's own draw matrix.
With an older build the cars stood still for a frame and jumped, against a world that moved every frame. The same
mismatch drew wrong pieces (the player's car without its roof at VBlank 5,854).

Fix. The car pass applies the timeline's matrix whenever the build is older than the claimed frame. Its instance
numbering now follows `timeline_frame` exactly: every car draw with a valid, finite matrix, counted before a draw
missing from the car table is skipped. Before, the next car of the same model could take a missing car's matrix.

Result: over VBlanks 5,700-5,900 of the lap, 23 frames closer to CoreGS 2.0 and 8 slightly further (mean 20.09 ->
19.98). The change touches only frames whose build is behind. Sheet: `private/evidence/speed/opponents-ab.png`
(VBlank 5,854; CoreGS 2.0, before, after).

Still open: the build itself is slower than a 60 Hz frame. Its geometry, lighting and textures still update at about
the builder's rate (under 30 builds per second in a race), while positions now follow every frame.

### C0: missing scenery, VU1 program 0x0EA0 (2026-12-05)

On the same lap the cable-stayed bridge (VBlank 6,554), the grandstands and the Shell stand at the corner (6,092) were
missing, with the hills behind showing through. Every one of the lap's 67,332 excluded course items had one VU1
program: dispatch 0x0EA0, which the course rule did not know (`live world excluded programs`).

What 0x0EA0 is (Confirmed from the recompiled program, `L_0EA0` in `private/linux074-vu1-gen`, now `private/deps/vu1-gen`): a point-lit
course program. Per vertex it takes the position (TOPS+0x00) minus a point at TOPS+204 and normalises it with RSQRT.
It dots that with three light rows (TOPS+201..203) and the V3-8 normal at TOPS+0x80, clamps at 0, raises the result
by repeated squaring and scales by the colour at TOPS+205.

Fix:

- **Admitted.** The course rule selects 0x0EA0, decoded with the main view's layout (positions 0x00, UVs 0x40).
  Evidence: its items pair with their emitted GIF records by UV equality, as 0x12C8's do.
- **Colour.** Its lighting is not modelled. An item whose VU1 program has no lighting model takes the RGBA the VU1
  emitted for each vertex, from its paired stream (`TextureBinding::vertex_rgba`, kept with the stream's ADC flags).
  It keeps its decoded colour when the stream carries none. Counted: `colour_emitted`, `colour_emitted_missing`.

Result:
- VBlanks 6,050-6,600: 271 frames closer to CoreGS 2.0 and none worse (20.45 -> 14.94). Every 0x0EA0 item took its
  emitted colour (252,679 items, none missing).
- Whole lap: 2,282 of 3,145 frames closer (16.07 -> 15.49).
- The older race scan and B-1 do not pass this scenery and are unchanged.
- Sheet: `private/evidence/speed/scenery-ab.png` (VBlanks 6,092 and 6,554; CoreGS 2.0, before, after).
- CTest 295 + 1 skipped (the track fixture now selects 0x0EA0 and keeps 0x0F00 as its unmeasured program).

Still open:
- The bridge's top beam shows Polyphony lettering where CoreGS 2.0 has plain grey.
- Intermittent (Confirmed not caused by this change): in the pre-race close-up (VBlanks 3,634-3,648) the player's
  car is sometimes white and black. One of two runs showed it; the synchronous build never did. This is a timing
  race in the car textures during the intro.
- The emitted colour is a tap dependency, like the fog and the texture state (handoff P1): a modelled 0x0EA0 light
  would remove it.

### C0: build speed, round 1 (2026-12-05)

The background build took about 35 ms per race frame, so a third of the ticks drew an older build. Profile: `eu-stack`
samples of the builder thread over the full lap, 300 samples. A preload library calling
`prctl(PR_SET_PTRACER_ANY)` lets a non-ancestor sampler attach under `ptrace_scope` 1.

What it showed, as a share of build time:
- 25% texture state decodes, almost all of it the Format G key (`ComputeFormatGKey` reading every texel through
  `LocalMemory::readPixel`);
- 14% VIF packet decodes, each course packet decoded four times per build (channel scan, UV read, shape rule, mesh);
- 12% allocation;
- about 8% GIF parsing.

Changes, in order. Wall time per build is from `GT4_COREGS3_PRESENT_TIMING=1` (`wall=`), synchronous builds,
`hsr2-race.rec` VBlanks 4,500-6,000:

| Change | Wall ms per build | Switch (A/B) |
|---|---|---|
| start (whole-image decode key, serial) | 28.0 | |
| decode cache keyed on each texture's own GS memory blocks (`texture_footprint_hash`: its pages, palette and mip pages; base image or the job's windows), not the whole 4 MiB image (render targets changed it every frame, so every texture missed every frame): misses 75 -> 6 per frame | 18.2 | `GT4_COREGS3_DECODE_KEY=image` |
| block hashes kept per frame table (`FootprintMemo`) | 17.3 | |
| the car and world halves on two threads: base image copied once, the car table on a helper thread, the world waits for it before packing the atlas (same order as before); one GIF parse cache per half (a shared, locked one measured slower) | about 14.0 | `GT4_COREGS3_PARALLEL_BUILD=0` |
| VIF decodes reuse a packet and clear only the written qwords | 14.7 | |
| decoded VIF packets cached by content across builds (byte comparison on a hit; at most 2,048 entries, 60 builds): 7.1 M hits, 3,507 misses over the lap | 14.2 | `GT4_COREGS3_VIF_CACHE=0` |
| the live table holds the decoded textures and reads their pixels in place instead of copying every texture every frame; the Format G/P passes are skipped live (payloads shared by a hash of the decoded pixels) | 12.9 and 13.1 (two runs) | |

Result: pictures identical within run-to-run variation (largest frame difference to the start 0.017). Full lap in
async mode: 7,133 builds for 6,751 drawn VBlanks (before: 4,700 for 6,705), so every tick now draws a fresh build;
mean difference to CoreGS 2.0 over the lap 15.67 (`lap2-ref`, the re-recorded `hsr2-race.rec`). CTest 295 + 1
skipped.

Left in the build (both halves summed): GIF stream building 4.6 ms, the world mesh 3.5 ms (after the join),
footprint hashing 1.8 ms, the channel scan 1.3 ms. The atlas is still repacked and fully uploaded every build (F1).

### C0: Tokyo R246, the frozen start and the white sections (2026-12-05)

The owner's recording `private/hsr-tokyo-race.rec` (Tokyo R246, up to VBlank 14,663; the race starts near 3,300)
showed two faults against CoreGS 2.0 (`tk-ref`).

**Frozen start (VBlanks ~3,000-3,800).** Our 3D stayed on the pre-race close-up of the car while CoreGS 2.0 showed
the race. Cause (Confirmed): the hooks refused 910 frames with overflow 0x4 (`kOverflowTextures`): the start, with the
grid and the city in view, references more than `kMaxTextureRecords` (512) texture records. A refused frame is never
published, so the layer kept drawing the last one. Fix: the limit is 2,048. The race's busiest frame needs 644
(`max_textures` on the hooks' report). The texture lookup on the game's thread is now a per-frame hash map instead of a
linear search.

**White sections (from about 50 s, VBlanks ~6,200-6,600 and ~7,000-7,800).** The road, trees, walls and boards
vanished: only the far backdrop, the cars and a white background remained. Cause (Confirmed by a shape-refusal count
per program and reason, now logged as `live world shape refusals`): every refused item was VU1 program 0x1278 with
`missing-normal-0x40`. In these sections its 0x40 region holds a V2-32 array plus a masked V1-8 lane, not the V3-8
normal measured on B-1 (layout `0x00 V3-32, 0x40 V2-32 + V1-8 masked, 0x80 V4-8`). 0x1278 is a conversion pre-pass
(ITOF0, 0x40 times 1/127) into the lighting program at 0x12C8 (`0x1278 + 0x50`), which reads 0x40 as the normal.

Fix:
- **Admitted.** The shape rule admits this form as `emitted_attributes`, with the decoded positions; the existing
  heuristic reads its V3-32 positions as floats. Forcing integer lanes measured wrong: VBlank 7,200 went to 164.0
  against 23.4.
- **Colour and texture coordinates** are the ones the VU1 emitted. The item pairs with its stream through the UV-less
  rule (its own job, same vertex count, emission order), and the binding carries the stream's S/Q, T/Q
  (`TextureBinding::vertex_uv`) and RGBA. Counted: `uv_emitted`, `colour_emitted`.

Result, mean difference to CoreGS 2.0 by 400-VBlank stretch:

| Stretch | Before | After |
|---|---|---|
| start (3,000-3,800) | 53.6-58.9 | 23.0-24.5 |
| 6,200-6,600 | 108.6 | 25.1 |
| 7,000-7,800 | 120-135 | 25-27 |

Other stretches are unchanged. 0 refused frames, 0 shape exclusions; 342,848 items drawn with emitted colour and UV. B-1
unchanged. Sheet: `private/evidence/speed/tokyo-ab.png` (VBlanks 3,300, 3,500, 6,300, 7,200; CoreGS 2.0,
before, after).

Still open: at the start some tall buildings show colourful noise textures (VBlanks 3,300-3,500). Fixed below.

### Tokyo building palettes (2026-12-05)

The owner re-recorded a full Tokyo R246 lap (`private/tokyo-lap.rec`, VBlanks to 12,380; the old
`hsr-tokyo-race.rec` was overwritten by a short run and no longer replays the race, so `tk-ref`/`tk-fix` are retired).
New references: CoreGS 2.0 `tl-ref`, CoreGS 3.0 before the fix `tl-base`, after `tl-win2` (one kept frame every 100
VBlanks from 2,000 to 12,300).

**Fault.** At the start, the tall buildings, the trees right of the track, the grandstand boards and the Polyphony
banner drew with coloured noise; the texel structure was right and the colours were not.

**Cause (Confirmed).** The probed items (`GT4_COREGS3_WORLD_PROBE`) are T4 textures with a CT32 CSM1 palette, drawn with
TEX0.CLD = 0 after a TEX2 load of the full 256-entry bank (TEX2 `200775059930BC8E`: T8 class, CBP 0x3BA8, CLD 1) and
sampled at CSA 2/4/6; the decoder's model of that is right. But the decoded bank held packed 4-bit texels, not colours,
while the GS memory at 0x3BA8 at the job's start held a real palette (`801B1D21 801D2023 ...`). The job's texture
windows (the per-VU1-job snapshot, `SnapshotJobTextures`) stopped at `kMaxCaptureWindows` (16) without a word, and the
Tokyo course jobs bind far more: the bank at 0x3BA8 was not among the 16, so the decoder read those blocks from the
frame-end image, where the game had already uploaded other texels.

**Fix.**
- The live per-job snapshot names up to `kMaxJobWindows` (512) windows; the busiest Tokyo job needs 193. The EE draw
  markers keep 16; the `.gt4vram` job record keeps the format's 64 and counts a larger job as refused.
- The window helpers (`coregs3_texwin.hpp`) take a capacity and count what does not fit instead of stopping silently;
  the live world store line reports `job_windows_max`, `jobs_windows_overflow` and `job_windows_dropped` (0 on the lap).
- A TEX2 write adds the bank it loads as a window (`palette_window_from_tex2`), so a palette loaded from a CBP no TEX0
  names is still captured.
- A/B: `GT4_COREGS3_JOB_WINDOWS=16` restores the old bound (its drops are now counted).
- Fixture: `coregs3_sampler_fixture` (18 T4 textures with their own banks: 16 windows drop 20 and count them, the job
  bound holds all 36; the TEX2 bank window).

**Result** (mean difference to CoreGS 2.0 per 1,000-VBlank stretch; `tl-win` is the intermediate 64-window bound,
which still overflowed 13,289 jobs):

| VBlanks | before | 64 windows | 512 windows |
|---|---|---|---|
| 2,000-2,900 | 14.6 | 12.3 | 12.0 |
| 3,000-3,900 | 23.2 | 17.9 | 17.8 |
| 4,000-4,900 | 20.5 | 19.7 | 19.7 |
| 5,000-5,900 | 20.6 | 19.1 | 19.1 |
| 6,000-6,900 | 22.9 | 22.1 | 22.1 |
| 7,000-7,900 | 21.4 | 21.3 | 21.3 |
| 8,000-8,900 | 24.8 | 24.4 | 24.4 |
| 9,000-9,900 | 23.3 | 20.8 | 20.7 |
| 10,000-10,900 | 20.5 | 17.1 | 16.9 |
| 11,000-11,900 | 28.8 | 25.8 | 25.8 |
| 12,000-12,300 | 23.7 | 15.7 | 15.5 |

Speed: 64.5 VBlanks/s headless against 65.7 before (store 187 MB of 384). High Speed Ring (`hsr2-race.rec`, 335 sampled
frames against `lap2-ref`): 15.70 -> 15.55, worst frame +0.47 (build-timing noise). Sheet:
`private/evidence/speed/tokyo-palette-ab.png` (VBlanks 2,900, 3,200, 3,500; CoreGS 2.0, before, after).

### Flicker when the frame skip leaves frames out (2026-12-06)

The owner played Seattle Circuit and Tokyo in a window (`GT4_COREGS3=present`, scale 2, HUD,
`GT4_COREGS3_REPLACE_3D_MIN_COVERAGE=0`): flickering, and about 45 fps at the race start with every car in view; none
of it alone in a time trial.

**Trigger (Confirmed).** `play.sh` runs the 60 FPS mode (`GT4_FRAME_SKIP=1`), which leaves frames out once the host
falls behind, so only in the heavy scenes. Headless, the Tokyo lap (`private/tokyo-lap.rec`, VBlanks 3,300-3,311) with
every second frame left out (`GT4_FRAME_SKIP_FORCE=2`): CoreGS 2.0 alternates a new picture (mean change about 14) and
an exact repeat (0.0); CoreGS 3.0 jumped by 67-82, with a black 3D under the HUD on some frames and the 3D without the
HUD on others.

**Causes (Confirmed), two:**
- **The split composed GS memory on a skipped VBlank.** The 2D overlay split delivers a frame only for the VBlank right
  after its present blit (`ComposeSplitFrame`); a frame left out has none, so `ComposeGpu` fell through to the faithful
  compose of GS memory, and the backend drew the world into that picture and composited a 2D layer of no frame over it.
- **The hooks published the skipped frame's empty scene.** A left-out frame calls no `pgluCallShape`, and the empty
  frame went into the present ring; the builder built it (`car table: VBlank 3301 draws 0`), and the layer sometimes drew
  that empty build: the black 3D.

**Fix:**
- core 2: while the split is on, a VBlank with no draw since the last delivered split frame (`drawCounter_`) re-delivers
  that frame with `GpuFrame::held`; the backend (window and headless paths) shows a held frame as it is, without drawing
  the world or compositing the 2D layer again (its image already holds both). Counted: `held_frames` on the 2D split line.
- hooks: a frame with no draws that the frame skip left out (`frame_skip::Controller::frame_left_out()`) is not
  published, so the layer keeps the last drawn frame. Counted: `left_out_not_published` on the `present published` line.
- A/B for both: `GT4_COREGS3_HOLD_SKIPPED=0`.

**Result.** Same scene, frame-to-frame mean change: before `81.6, 22.3, 2.8, 67.7, 80.6 ...`; after
`0.0, 11.0, 0.0, 11.1, 0.0 ...` (a drawn frame, then its exact repeat, as CoreGS 2.0); the A/B still flickers. 546
left-out frames not published, 40 VBlanks held. Without frame skip neither path acts (held 0, not published 0) and the
frames are those of the A/B within run-to-run variation (the same one-pixel spots differ between two runs of one
setting). CTest 295 + 1 skipped. Sheet: `private/evidence/speed/frameskip-hold-sheet.png` (CoreGS 2.0, before, after;
VBlanks 3,300-3,305).

Not addressed here: the speed that makes the frame skip start. At the Tokyo start the background build takes about
18.5 ms wall per frame (28.5 ms over its two threads: world table 10.5-10.8, car table 6.8-7.4, world mesh 3.9-4.1) and
the drawing thread 10-11 ms per tick for the layer (draw 8-9, geometry 2), on top of CoreGS 2.0.

### Speed: the tick no longer waits for the GPU (2026-12-06)

The frame skip above starts because the host falls behind at race starts. On the GS worker, the layer's tick (Tokyo
start, `tokyo-lap.rec` VBlanks 2,900-3,600, scale 2, HUD) cost 8.9 ms, timed by four new phases inside `draw_tick`
(`GT4_COREGS3_PRESENT_TIMING=1`): waiting for the previous submission 0.0, uploads 1.6, recording and submission 0.3,
and **waiting for this submission 4.9-5.1**, besides the CPU geometry 1.8-2.1. The tick waited for its own pass only to
read the fragment counters, so the GS worker held for the pass's whole GPU time every frame.

Fix: the tick no longer waits. A full memory barrier at the end of the pass (all commands, memory writes -> all
commands, reads and writes) orders its writes before every later command on the queue: the 2D composite, the present
copy (`record_frame`, same queue, then a semaphore to the present queue) and the next frame; CoreGS 2.0 submits on the
same queue. The next tick's fence wait, which already came before any buffer, descriptor or staging rewrite, now also
reads the fragment counters (one tick late in the F8 report) and destroys the previous tick's target view; shutdown
waits for a pending submission first. A/B: `GT4_COREGS3_TICK_WAIT=1`.

Result: the tick 8.9 -> 3.7-3.9 ms per frame; headless over the same start 25.9 -> 40.3 VBlanks/s (headless dumps every
frame, so this is not the window's rate). Pictures, synchronous builds, VBlanks 3,300-3,311 against the A/B: 1 to 11
pixels differ in two spots, (311, 221) and (288, 125-143), which differ by up to 17 pixels between three runs of the
A/B itself: run-to-run variation. CTest 295 + 1 skipped.

Left on the drawing thread per tick: the CPU geometry (1.8-2.1 ms) and the uploads (1.5 ms, the atlas copied whole
for each new build: F1). Left off it: the background build, 18.5 ms wall at the start (above a 60 Hz frame, so the
layer then draws builds a frame old).

### Speed: the GS worker at race starts (2026-12-06)

The owner's window logs at the Tokyo start (scale 2, HUD; F7 on the grid, F8 five seconds after the start): CoreGS 2.0
alone left 0 frames out (worst frame 17.7 ms); with the layer 125 were left out (p99 25.5 ms, worst 32.6 ms), the game
thread's own work 2.7 -> 5.7 ms. `GT4_HW_SCALE` 1, 2 and 3 made no difference, so the start is not pixel-bound.

**Profile.** `eu-stack` samples of every thread over the start (`tokyo-lap.rec` VBlanks 3,000-3,600, headless, a
preload library calling `prctl(PR_SET_PTRACER_ANY)`; `private/evidence/prof/`). The game thread waited for the GS
worker's queue (`GsWorker::push` at the VBlank) in 63-69 of about 100 samples and for the live world store's lock
(`note_job_source`) in 8-11. The GS worker was busy in 90-94 of 95-104: CoreGS 2.0 waiting for a GPU slot 20-26,
`live_world::note_job_textures` (copy and hash of every VU1 job's texture windows) 21, of which the content hash 13-20,
the layer's tick 8-13, and a copy of the whole claimed frame snapshot for the builder (`request_build`) 4-7.

**Hidden 3D (measured, not a fix).** `GT4_CORE2_SKIP_HIDDEN_3D=1` (diagnostic, not identity-safe, off by default)
drops CoreGS 2.0's batches into the hidden 3D target, learned per frame (`=trace` prints the 3D phase's FRAME views:
base block 6,720, width 10, CT32, about 908 batches a frame; the display buffer is CT16S at 0 / 4,480). Dropping all of
them (865,826 over the start) moved the headless start from 42.8 to 44.6 VBlanks/s: CoreGS 2.0's hidden 3D is not what
slows the start, so milestone E is not the lever for it.

**Fixes:**
- The record content hash (the builder's decode-cache key, session-local) is no longer computed on the GS worker: the
  builder lane that indexes a record computes it (`std::atomic_ref`, both lanes may), and the table fills any still
  missing at its read. `GT4_COREGS3_LAZY_HASH=0` hashes on the worker as before. The hash itself is a four-lane
  variant (`content_hash64_wide`), used for this key only.
- `request_build` swaps the claimed snapshot into the build instead of copying it when car textures are on (the draw
  then reads only its VBlank and draw count; the non-textured A/B still copies).

Result, headless start (scale 2, HUD): 40.3 (before the wide hash) -> 42.8 (wide hash) -> 53.8 VBlanks/s; GS worker
frames over the spike threshold 90 -> 62 (mean 25.5 -> 21.3 ms). The build moved the hashing in: about 22 ms wall per
frame at the start (it was 18), so the layer then draws a frame-old scene more often. Pictures, synchronous builds,
VBlanks 3,300-3,311 against `GT4_COREGS3_LAZY_HASH=0`: at most 13 pixels in the spots that differ between two runs of
one setting. CTest 295 + 1 skipped.

Left: CoreGS 2.0's GPU-slot waits (the GPU work the layer adds: its pass about 4.8 ms at the start, the depth pre-pass
1.1 of it), the per-job window copy on the GS worker under the store lock, the tick (3.8 ms), and the build's wall time.

### Milestone C1: synthetic raster tests of the car path (2026-12-06)

`native_coregs3_raster` (`native/hw_gs/coregs3/hw_coregs3_raster_fixture.cpp`, GPU, exit 77 without a usable device)
draws synthetic untextured rectangles (edges on whole pixels, flat colour and depth 1/w) through
`PresentLayer::draw_raster_test`, which installs a build of its own and runs the live `draw_tick` (depth pre-pass,
alpha test, DATE, blend, FBMSK, interlock where the device has it) with the post chain off; the car ranges are packed
by `car_state_flags`, now shared with the live path. Every pixel of the R32_UINT result is compared with a CPU reference
of the GS rules (GEQUAL on 1/w; a fragment that fails the alpha test with AFAIL KEEP, or DATE, writes neither colour nor
depth; ALPHA `((A - B) * C >> 7) + D` clamped with the alpha lane = As; FBMSK keeps the old bits).

Scenes: an opaque pair in both draw orders, an alpha-0 cutout in front of an opaque surface drawn first and last,
equal-depth overlapping parts (later wins), a blended layer (`0x44`, As 0x40, no depth write), DATE (DATM 0) over a
destination-alpha pattern, an FBMSK layer (`0xFF00FF00`).

Results: RX 6600 (RADV) with pixel interlock: 8 of 8; lavapipe: 8 of 8. **Without the interlock**
(`GT4_COREGS3_INTERLOCK=0`, what a device without `VK_EXT_fragment_shader_interlock` runs) **4 of 8 fail**: in the
overlap of two draws the earlier draw's word survives (far over near, the first equal-depth part, an unblended
destination, unmasked bytes), the unordered storage-image hazard of the handoff (P0). The display word is ordered only
by the interlock today; native attachments (C2) order it by the API. Not yet checked: the depth image itself (it has no
transfer usage; its effects are checked through the colour of later draws). CTest 296 + 1 skipped.

### Milestone C2: opaque items through a native colour attachment (2026-12-06, opt-in)

`GT4_COREGS3_ATTACH=1` (A/B; default off). The opaque items (world and car ranges with no alpha-test discard, no blend,
no DATE, no FBMSK) are drawn through a native colour attachment, the display image's `R8G8B8A8_UNORM` view, so the API
orders their writes instead of the pixel interlock. Everything else stays on the storage-image path.

- CoreGS 2.0 (`core2_gpu.cpp`): with the switch, every image, the display image included, is created as its own ROP
  path (IN-481) creates them: `MUTABLE_FORMAT`, view formats R32_UINT and R8G8B8A8_UNORM, colour attachment usage. The
  ROP path itself stays off. The same switch is read by both sides, so the layer never views an image created without it.
- Shaders: `COREGS3_ATTACH=1` variants of `coregs3_car.frag` and `coregs3_world.frag`
  (`coregs3_{car,world}_fragment_attach`): the same colour stage and post chain, with the final word's bytes written to
  `location 0` (`byte / 255` stores the same byte in a UNORM attachment) instead of `imageStore`. They never read the
  display word.
- Present layer: the tick starts in the depth-only pass (depth cleared, now stored with the switch on). A run of
  attachable items switches to `attach_pass` (RGBA8 view + depth, both loaded), and the next storage-image item back to
  `load_pass` (depth loaded). Each switch ends the pass and puts a fragment/attachment barrier between the two kinds of
  write; after the last pass a barrier hands the attachment writes to the post pass and the composite. Counters:
  `attach_draws`, `attach_switches` on the present report line.

Results:
- `native_coregs3_raster` now runs every scene on both paths, over a target created attachable, plus a ninth scene that
  switches paths four times (opaque, blend, opaque, cutout, opaque). With the interlock, 9 of 9 on both paths (RX 6600;
  lavapipe the same). **Without it, the attachment path passes 9 of 9**; the storage path fails 4 or 5 (varies by run).
- Real frames (Tokyo replay, VBlanks 3300-3311, 1x): the attachment run differs from two earlier storage runs by 7 and
  23 pixels in 12 frames, while those two differ from each other by 20 (run-to-run variation). Today's storage run was
  the odd one: 104 pixels on frame 3307 against all three.
- Counters over that run: 60,228 attachment draws, 21,379 pass switches (about 70 per frame).
- Speed (B-1 bench, VBlanks 14300-14600, two runs each): storage 73.1 and 71.1 VBlanks/s; attachment 74.1 and
  79.9. Tick record time 0.33-0.35 against 0.36-0.38 ms. No cost measured on this GPU.

Next: C3 (supported or fallback classification, with counters per reason), C4 (alpha-tested cutouts on the attachment
path: a discard in the attachment variant leaves no colour, and the depth pre-pass already handles their depth), C5
(the blend modes fixed-function blending represents exactly).

### Milestones C3-C5: routes, cutouts and exact blends on the attachment path (2026-12-07, opt-in)

All under `GT4_COREGS3_ATTACH=1`; off, nothing changes.

- **C3, routes.** `attach_route` (`hw_coregs3_present.cpp`) gives every world and car range one route: through the
  colour attachment (`plain`, `add`, `subtract`, `mask_rgb`, `mask_alpha`, `rgb_only`) or the first reason it stays on
  the storage path (`sky`, `legacy`, `date`, `fbmsk`, `afail_rgb`, `unpaired`, `blend_dst`, `blend_post`,
  `blend_state`). Counted whether the switch is on or not: `[coregs3] attach routes: ...` on the present report.
- **C4, cutouts.** An alpha-tested item draws its depth pre-pass and its colour inside the attachment pass (pre-pass
  pipelines with no colour written). KEEP and ZB_ONLY discard the colour, FB_ONLY writes it; a run of opaque cutouts
  still shares one pre-pass.
- **C5, exact blends and masks.** In the attachment variant a blended item returns only its source term
  (`attach_blend_source`) and the fixed-function blend applies it: `Cd + |T|` (A = Cs, B = 0, or A = B), `Cd - |T|`
  (A = 0, B = Cs; T is the GS floor of the negative product, so the result is exact), or the whole result when D is
  not Cd. The UNORM clamps give COLCLAMP; the alpha lane takes As. Only when A and B never read Cd, C is not Ad (unless
  A = B), and the post chain is not run per fragment. FBMSK `FF000000` and `00FFFFFF` (no blend) use the pipeline's
  colour write mask. AFAIL RGB_ONLY without a blend is two draws: RGB from every fragment, then the alpha byte from the
  passing ones (the forced-KEEP flag).

Results:
- `native_coregs3_raster`: 19 scenes (new: FB_ONLY, ZB_ONLY and RGB_ONLY cutouts; add with saturation, subtract with
  FIX on odd values, a blend without the destination, A = B; FBMSK `FF000000` and `00FFFFFF`; a cutout run followed by
  an additive glow). The test packs every blend equation for the car stage, as the world stage does. With the
  interlock 19 of 19 on both paths (RX 6600, lavapipe); without it every attachment-path scene passes and the storage
  path fails 10-11. Each scene prints the routes it took.
- Real frames (Tokyo replay, VBlanks 3300-3311): within 1-3 pixels of the storage path and of earlier runs.
- Routes over that replay: plain 82,411, mask_alpha 1,215 (69% through the attachment); left on the storage path:
  `blend_dst` 26,817 (22%: all the normal blend `0x44`, including the glass with FBMSK `FF000000`, and the additive
  with Ad `0x58`), `date` 9,932 (8%), `sky` 486, `blend_state` 81. No `add` or `subtract` equation occurs there.
  Attachment draws 93,105, switches 11,515 (C2: 60,228 and 21,379).
- Speed (B-1, two runs each): storage 91.6 and 92.2 VBlanks/s, attachment 88.4 and 89.2 (about 3% slower here,
  the pass switches). The path stays opt-in.
- What remains needs a destination read: `0x44` and `0x58` round with the GS's `>> 7`, which fixed-function blending
  does not reproduce, and DATE reads the destination alpha. On the attachment path that means the pixel interlock or
  ordered attachment access (`VK_EXT_rasterization_order_attachment_access`); not done.

Diagnostics (off by default, measurement only): `GT4_COREGS3_CAR_SKIP=<seq>[:<item>],...` leaves those car ranges
undrawn; with `GT4_COREGS3_CAR_DEBUG=<seq>` each item also prints its decoded texels' channel ranges and an alpha
histogram.

### The player's rear window, continued (2026-12-07, open)

High Speed Ring (`private/hsr2-race.rec`), VBlank 8112, pixel 330,300: CoreGS 2.0 (64,72,80), ours (0,0,0) on both
paths; the wedge pixel 285,300 is (80,88,96) against (91,103,107).
- Layers over the black pixel: the body base (156:11), glass 1 (161:1, `0x44`, FBMSK `FF000000`), glass 2 (162:1,
  same), the DATE reflection (164:0), an item behind (165:25).
- Skipping the reflections (164, 165) turns the wedge black: the wedge is reflection item 164:1, the one without
  DATE. Skipping both glass layers leaves 330,300 black: in our render they add almost nothing.
- Lit colours equal the GS's (`gt4_coregs3_tap rgba`, capture draws 59, 64 and 65): base RGB 17..39, glass 1 52..69,
  glass 2 0, all with vertex alpha 128.
- The decoded textures do not fit the GS's grey (Hypothesis: stale palettes): all three items sample the T4 texture
  at TBP 0x3010 through different palettes (CBP 0x314E CSA 4, 0x2FEF CSA 0, 0x314F CSA 6). Glass 1 decodes dark
  (R 8..40, A 75..128), glass 2 bright (A 1..80), and the bright texture is the one modulated by the black lighting.
  CSA is handled (texture-state fixture). Our texture memory is the per-job snapshot; the next step is to find the
  uploads of those palettes in the GS stream before VBlank 8112 (none in its last frame) and compare their bytes with
  what the decode used.

### The player's rear window: cause found and fixed (2026-12-07)

The palette hypothesis above is refuted, and the cause is the car pairing. Fix on by default; A/B switch
`GT4_COREGS3_CAR_PAIR_EXACT=0`.

Palettes (refuted). The game uploads four different texture sets into the same blocks (0x2FC0-0x347F) every frame, one
per car, and the set in memory when the player's car draws (after GS upload 1271; VU1 jobs 1094527/1094531 come after
it) has exactly the palettes we decode (0x314E CSA 4: `0010109D`/`80171717`; 0x2FEF CSA 0: `4B101008`...; 0x314F CSA 6:
alpha 0x50). New tools: `gt4_coregs3_gs --upload-blocks <gs> <seq,...> <blocks>` (a hash per block per upload) and
`--upload-palettes <gs> <seq,...> <cbp:csa,...>` (the palette group after each upload).

Cause (Confirmed). The GS's own pixel history (`gt4_coregs3_tap pixel <tap> <first job> <last job> <x> <y>`: every
tapped primitive over a pixel with its state) shows that one VU1 job draws the glass twice: draw 161 blends colour
(PRIM 0x7C, FBMSK `FF000000`), then draw 162 writes **only alpha** (PRIM 0x3C, FBMSK `00FFFFFF`, ZMSK 1) with the same
geometry, vertex counts and TBP0/PSM, only the palettes (CBP/CSA) differ. The alpha pass leaves Ad = 0x50 under the
glass, and the reflection that follows (`0x58`, Cs x Ad + Cd) adds the environment map at 80/128: the grey. The car
pairing matched an item to the first stream of its frame with the same vertex count and TBP0/PSM, so draw 162's items
0-4 took draw 161's streams and drew as a second colour blend (the black: the tinted texture modulated by the black lit
colour), and Ad stayed the base's 0 or 0x80 (no reflection, or DATE rejecting it: the wedge).

Fix: among the streams that match the key, the car pairing prefers the first whose whole sampling TEX0 (CLD ignored)
equals the item's record; without one the first key match stays (`coregs3_texture_frame.cpp`, counted as
`exact_tex0` on the car textures line).

Results:
- `native_coregs3_wet_reflection` adds the rule: two car draws of one job whose streams differ only in CBP and FBMSK;
  the second item takes the alpha-only stream, and with the switch off the first match. CTest 296 + 1 skipped.
- High Speed Ring, VBlank 8112: all six items of draw 162 alpha-only, as in the GS. The window is no longer black: pixel
  330,300 (0,0,0) -> (45,53,59), CoreGS 2.0 (64,72,80); the wedge 285,300 (91,103,107) -> (59,71,73), CoreGS 2.0
  (80,88,96). Mean difference over the window region (230..430 x 240..340) against CoreGS 2.0: 86.0 -> 54.6. Sheet
  `private/evidence/speed/rw-fix-sheet.png` (CoreGS 2.0, before, after).
- Tokyo replay (VBlanks 3300-3311): the same fault on the player's car (black glass, the seats showing); the change
  is confined to its rear-window box (about 4,690 pixels a frame), where the mean difference against CoreGS 2.0 drops
  from 101-106 to 61-64. With the switch off the frames equal the earlier runs (0-1 pixels). Sheet
  `private/evidence/speed/pairx-tokyo-sheet.png`.
- Speed: not measured (one TEX0 comparison per candidate stream).

Still open: the glass is darker than CoreGS 2.0 (about 20 per channel at 330,300). The pixel history also shows that
the window base item (156:11, palette 0x314E) does not cover 330,300 in the GS, while ours draws it there; not yet
followed.

Tool additions for this: `gt4_coregs3_tap rgba` prints each item's record TEX0 against the paired stream's TEX0 and
last TEX2, and the draw's jobs; `gt4_coregs3_tap uv` prints the emitted positions of items with 8 vertices or fewer.

### The owner's car bugs: GT-R body, 350z miniature car (2026-12-07)

The owner played three cars under CoreGS 3.0 (`GT4_COREGS3=present`, `GT4_COREGS3_REPLACE_3D_MIN_COVERAGE=0`) and
recorded one short drive each on `private/evidence/play-card.ps2`: `private/gtr.rec` (Nissan PENNZOIL Nismo GT-R, Tokyo
R246), `private/350z.rec` (Opera Performance 350z, Tsukuba), `private/e55.rec` (Mercedes E55 AMG, Tokyo R246). Every
bug reproduces headless (`coregs3-speed.sh` with `REPLAY=`, frames every 250 VBlanks from 1500; CoreGS 2.0 references
`private/evidence/cars/<car>-ref`, before `<car>-scan`, after `<car>-fix2`).

GT-R, the body black (Confirmed, two causes):
- The body draws were refused whole. Draw 113 (61 items, program 0x0B08) and draw 119 (23 items, the 0x1058 body
  reflection) each hold one item whose positions are split into five UNPACKs under STMOD 2: V3-16 x16 at qword 0x00,
  V3-8 x9 at 0x10, V3-16 x8 at 0x19, V3-8 x8 at 0x21, V3-16 x22 at 0x29 (63 vertices, the count of its normals, UVs and
  strip table). The car path read only the qword-0 UNPACK, so `build_mesh` failed ("strip table covers 63 vertices, the
  item has 16") and the whole draw was refused (`refused_draws` 4808 over the replay), leaving only the reflection over
  black. Fix: `car_position_run` (`coregs3_shape.cpp`): the qword-0 V3-16 list plus every position_aux UNPACK that starts
  where the run ends, all under the same STMOD (0 or 2), integer (V3-8/V3-16); a MODE 2 run whose 32-bit row sums do not
  fit 16 bits is left out whole (none in these captures). The car texture pairing counts the same run. A/B
  `GT4_COREGS3_CAR_POSITION_RUN=0`. After it: `refused_draws` 0.
- Then the body drew as a miniature car at the right rear wheel: draw 113 uploads its own matrix (PGL valid 1, flag 1,
  value 0 against Cmd value 2.3e-4: the world's `packet` rule), but the car path always built its transform from the
  pre-call VU0 block, which still held the previous draw's (the last wheel's) matrix, scaled by this draw's value. Fix:
  `draw_matrix` uses the captured 0xC1 packet when `world_matrix_columns` says the draw uploads (the packet already carries
  the upload factor: integer positions scale its linear columns by 4096, float positions use it as is). A/B
  `GT4_COREGS3_CAR_MATRIX=vu0`. On the draws whose VU0 block is current the packet equals the block to four decimals.

350z: the miniature car stuck to the right rear wheel and the transparent hood are the same stale-matrix fault (Confirmed:
`CAR_MATRIX=vu0` alone brings VBlank 4000 back from 7848 to 8367; `CAR_POSITION_RUN=0` alone leaves it at 7844).

Mean absolute error against CoreGS 2.0 (16-bit scale, whole frame; the sky and buildings dominate it):

| Car | VBlanks | before | after |
|---|---|---|---|
| GT-R | 3250-5250 | 3923-10165 | 2669-8820 (10-35% lower each frame) |
| 350z | 3000-4250 | 4067-8362 | 3803-7848 (5-8% lower) |
| E55 | 3500-6250 | 3466-6319 | unchanged (within 25) |

Sheets: `private/evidence/cars/cars-fix2-sheet.png` (CoreGS 2.0, before, after: GT-R 3500 and 4250, 350z 3250 and
4000), `gtr-fix-sheet.png` (the body with only the position run: the miniature car).

Still open:
- 350z white slab over the rear window (VBlank 3250, pixel 320,282: ours 255,255,255, CoreGS 2.0 48,48,64). The hatch
  glass is three single-item draws (181 tint, 182 a 0x0080 pass with FBMSK `FF000000` and blend `0x44`, 183 the
  additive reflection); skipping 183 gives 37,39,53. Cause (Confirmed by `gt4_coregs3_tap rgba`, capture
  `private/evidence/cars/z-cap3250`): item 182 runs dispatch 0x0080, which the lighting table treats as passthrough
  (the V4-8 colour unchanged: 255), but the VU1 emitted RGB 49..64 per vertex for it, so on this car item the program
  lights the colour with its carried 9-qword block. Next: derive that formula from the tap, as for the other families.
- E55 (black rear window, black band across the sky, dark smear over the horizon): not reproduced in the 21 replay
  frames; the frames differ from CoreGS 2.0 mostly in the sky and building tones. Needs the frame the owner saw.
- `gt4_coregs3_tap fit` reports large errors (rms 787 px) on every draw of these captures, also the correct ones: not
  usable as the position check here (Unknown why).

Diagnostics added: `GT4_COREGS3_CAR_DEBUG=<seq>` now prints why a car draw is refused before it gets a range, and the
state of untextured items; `gt4_coregs3_render <capture> --list --draw <n>` lists any draw (was the first four), with each
item's position run (pieces, STMOD, lanes wider than 16 bits) and the draw's matrix source (`matrix check`).

### The 350z hatch glass: car pass-through items emit earlier lit colours (2026-12-07)

The white slab over the 350z's rear window (`private/350z.rec`, VBlank 3250, pixel 320,282: ours 255,255,255, CoreGS 2.0
48,48,64). The hatch glass is three one-item draws over the same 30-vertex mesh: 181 (program 0x0B08, a tint blend),
182 (dispatch 0x0080 under MSCAL entry 0x1E30, FBMSK `FF000000`, blend `0x44`), 183 (the additive body reflection).

Cause (Confirmed, `gt4_coregs3_tap rgba`, capture `private/evidence/cars/z-cap3250`): the lighting table treats 0x0080 as
pass-through, so 182 drew its uploaded V4-8 colour (255, white); the VU1 emitted RGB 49..64, exactly the lit colours of
181 (`--carry 14`: worst lane difference 207 -> 0). Across every capture (z-cap3250, gtr-cap3500, rw-, hsr-, hsr-2- and
b1-capture), car 0x0080 items emit either their own colour or the lit colours of an earlier item with the same vertex
count: 1, 2, 5, 6, 8 or 9 item runs back (`gt4_coregs3_tap rgba ... --find-source`), and sometimes not the latest item
with the same positions (350z draw 10 takes a 0x03D8 item 9 runs back, half the brightness of the 0x0B08 item with its
exact geometry; High Speed Ring draw 173 items 1-4 emit their own black). Neither the MSCAL entry, the descriptor nor the
light block separates the cases (identical blocks give x1 and x0.5). Hypothesis: 0x0080 leaves the RGBA slots of its
VU1 output buffer unwritten, so they hold what the last kick into that buffer wrote; reproducing it would mean modelling
the VU1 output buffers. A same-geometry rule was tried and dropped: it fixed 22 items but broke 5 that were right.

Fix: a car item running 0x0080 takes the RGBA its paired stream emitted (`TextureBinding::vertex_rgba`, as the world's
unmodelled programs already do; `coregs3_texture_frame.cpp`, counted as `passthrough_emitted` on the car table debug
line; vertices past the stream counted as `emitted missing`). A/B `GT4_COREGS3_CAR_EMITTED_PASSTHROUGH=0`. This keeps
the tap as a runtime input for these items (the handoff's P1 asks to remove it later).

Results (MAE against CoreGS 2.0, before `<car>-fix2`, after `<car>-fix3`):
- 350z: 3000-4250 about 10% lower (3912 -> 3507, 4150 -> 3742, 4006 -> 3565, 3976 -> 3554, 3803 -> 3424); 4000 (the
  front view) and 4500 unchanged. Pixel 320,282 now 31,33,47 (CoreGS 2.0 48,48,64): the glass is dark, slightly darker
  than CoreGS 2.0. Sheet `private/evidence/cars/z3250-fix3-zoom.png` (CoreGS 2.0, before, after).
- GT-R: within -53..+50 per frame. E55: within -14..+4, except 4750 +120 (5070 -> 5190; deterministic, on vs off 201):
  E55 draw 33 is a 0x0080 item whose own colour is black and whose emitted colour is 14..39 (capture
  `private/evidence/cars/e55-cap4750`), so the colour is now the VU1's, and a later layer over it must differ (Unknown;
  sheet `e55-4750-sheet2.png`, the change above 8% is only on edges).
- CTest 297 (`native_coregs3_wet_reflection`: a 0x0080 car item carries its stream's RGBA; with the switch off, or for a
  0x0B08 item, it does not).

### Citta di Aria: the course invisible, VU1 program 0x0B48 (2026-12-07)

The owner drove Citta di Aria (Audi A4 Touring Car, `private/s4_aria.rec`, card `private/evidence/mycard_pcsx.ps2`):
under CoreGS 3.0 the town (buildings, walls, road) was missing; only the far landscape underlay, the sky, the crowds and
a few poles were drawn. Headless replay reproduces it (CoreGS 2.0 references `private/evidence/aria/aria-ref`, before
`aria-scan`, after `aria-fix`, frames every 250 VBlanks from 1500).

Cause (Confirmed): every excluded course item ran dispatch 0x0B48 (`live world excluded programs`: 370,105 items over
the replay; at VBlank 4500, 274 items and 10,103 vertices, 40% of the course; capture `private/evidence/aria/cap4500`,
`gt4_coregs3_render --program-census`). Its layout: V3-32 positions at 0x00, V2-32 UVs at 0x40, V3-32 float normals at
0x80, a strip table. What it does (Confirmed from the recompiled program, `L_0B48` in `private/deps/vu1-gen`): per
vertex it dots the float normal at TOPS+0x80 with three light rows (TOPS+201..203), clamps at 0, forms an ambient
(TOPS+204) plus a colour matrix (TOPS+205..208) times that, clamps it (TOPS+209), converts it to integers and stores it
back over the normal at TOPS+0x80, then jumps (VI15) into the output routine.

Fix: the course rule selects 0x0B48 and decodes it with the main view's layout; as for 0x0EA0, its lighting is not
modelled, so each vertex takes the RGBA the VU1 emitted (`colour_emitted`). A/B `GT4_COREGS3_WORLD_0B48=0` (off
reproduces the old frame exactly).

Results (MAE against CoreGS 2.0):
- Citta di Aria, VBlanks 3750-5500: 4 to 8 times closer (15668 -> 1961, 23893 -> 3990, 20673 -> 4946, 21150 -> 4645,
  24902 -> 3299, 21012 -> 3780, 18148 -> 4073, 13853 -> 2023). Every 0x0B48 item took its emitted colour (275,360,
  none missing); no course item excluded. Sheet `private/evidence/aria/aria-fix-sheet.png` (VBlanks 4250 and 4750;
  CoreGS 2.0, before, after).
- Tokyo R246 also has a few 0x0B48 items: GT-R within -50..+25, E55 4250 5704 -> 5539 and 4750 5190 -> 5040, the rest
  within 15 (`private/evidence/cars/<car>-fix4`).
- CTest 297 (track fixture: 0x0B48 selected, excluded with the switch off).

Still open: Tokyo R246 still excludes 0x10A8 (900-2,200 items per replay) and Tsukuba 0x0E60 and 0x0B28 (up to 12,858
and 572): the next course programs to admit the same way.

### Audi S4 tail and brake lights drawn white (2026-12-07)

The owner drove the Audi S4 at night on Seattle and Special Stage Route 5 (`private/s4_seattle.rec`,
`private/s4_ss5.rec`, card `private/evidence/mycard_pcsx.ps2`): the tail lights were solid white, and the brake lights
by day too. Reproduced headless (`private/evidence/lights/<track>-ref`, before `-scan`, after `-fix`, a frame every
100 VBlanks from 1000). Seattle VBlank 1900, pixel 250,354: ours 251,251,251, CoreGS 2.0 232,48,48.

Cause (Confirmed): the last layer over the lamp is the glow, draw 76 item 0: textured, PRIM 0x7C, ALPHA 0x48
(`(Cs - 0) * As + Cd`, additive by source alpha), FBMSK `FF000000`. The car binding check accepted only the normal and
the Ad-additive families, so it refused the item (`refused_blend`) and the live path drew its lit colour opaque, with
no texture and no blend: the white lamp. Leaving the item out (`GT4_COREGS3_CAR_SKIP=76`) gives 39,21,23.

Fix: `additive_source` (A Cs, B 0, C As, D Cd) is a measured blend family (`coregs3_sampler.cpp blend_family`), so
the item is sampled and blended; the live shader and the offline `blend_fragment` already take the whole equation.
A/B `GT4_COREGS3_CAR_BLEND_ADD_AS=0` (off: the lamp is 251,251,251 again).

Results (MAE against CoreGS 2.0): every rear-view race frame closer, Seattle 1700-2700 by 58-74 each (4982 -> 4912 at
1900), SS5 1500-1900 by 43-71; front views and menus unchanged. Lamp pixel 229,25,27 (CoreGS 2.0 232,48,48). The
GT-R, 350z, E55 and Citta di Aria replays stay within run-to-run noise (-32..+23). Sheet
`private/evidence/lights/tail-fix-sheet.png` (Seattle 1900, SS5 1700; CoreGS 2.0, before, after). CTest 297
(`native_coregs3_sampler`: 0x48 is the family, the blend result, the switch).

### Audi S4 white wheels and mirrors: unmodelled car lighting programs (2026-12-07)

After the tail-light fix the owner saw white spots on the S4: the wheels and the side mirrors
(`private/s4_ss5.rec`, card `private/evidence/mycard_pcsx.ps2`). Reproduced headless: the wheels were solid white discs,
the mirrors white.

Cause (Confirmed, `gt4_coregs3_tap rgba` on the capture `private/evidence/lights/cap2100`): the S4 draws its wheels with
VU1 program 0x0960 (draws 7-10) and some trim, the mirrors among it, with 0x0748 (draw 11, items of 12 and 22). Neither
has a lighting model, so those items kept their decoded colour (255,255,255, alpha 255) while the VU1 emitted lit colours
(the wheels 2..56, the 0x0748 items 9..94 and 70..225). What they are (recompiled program, `private/deps/vu1-gen`):
0x0960 rotates the normal at TOPS+0x80 by rows 209..211 and lights it with rows 201..205; 0x0748 jumps to an
integer-to-float pre-pass at 0x1878 (positions ITOF0, UVs ITOF12, TOPS+0x80 ITOF0) ahead of its lighting. The GT-R, 350z
and E55 do not use them. Bisected with `GT4_COREGS3_CAR_SKIP` (the wheel spot is draw 54 of the synchronous run);
`GT4_COREGS3_CAR_TEXTURES=0` showed the tyres' lit colour itself was white.

Fix: as the world already does for its unmodelled programs, a car item whose program has no lighting model
(`light_program_of_item == none`) takes the RGBA its paired stream emitted (`coregs3_texture_frame.cpp`, counted as
`unlit_emitted` on the car table debug line). A/B `GT4_COREGS3_CAR_EMITTED_UNLIT=0`.

Results (SS5, reference, before and after run together, MAE against CoreGS 2.0): side views 1800 4927 -> 4522 and 1900
4639 -> 4038, rear views 1300/1400/1700/2100/2200 110-150 lower; three front views 32-48 higher (the headlight flares
CoreGS 2.0 draws are not drawn by CoreGS 3.0: the flares pass is hidden with the 3D, an open item); menus identical. The
GT-R, 350z, E55 and Citta di Aria replays within noise. Sheet `private/evidence/lights/wheels-sheet.png` (VBlanks 1800,
2000; CoreGS 2.0, before, after). CTest 297 (`native_coregs3_wet_reflection`: a 0x0960 item carries its stream's RGBA,
not with the switch off).

Replay timing (Confirmed): this recording's loading screens take a host-dependent time. Six replays at once, or the
synchronous build (`GT4_COREGS3_ASYNC_BUILD=0`), reach the race about 200 VBlanks earlier or show another camera at the
same VBlank. Compare runs only when they were made under the same load (here: reference, before and after started
together). Also seen: `hw_cache_equals_writeback` fails about 1 run in 12, with or without this change (not followed).

Open: the headlight flares (the flares pass draws them in the 3D part of the frame, which the 3D replace hides).

### The pace car's hood camera: grey slab over the road, ADC triangles (2026-12-07)

The owner ran a Family Cup at the Nurburgring Nordschleife in the GT pace car (Nissan Skyline) with the hood camera
(`private/pacecar_nurburgring.rec`, card `private/evidence/mycard_pcsx.ps2`): two grey bars blocked the road and the
car's own hood was missing. Reproduced headless from VBlank 4000 (CoreGS 2.0 `private/evidence/pace/pace-ref`).

Cause (Confirmed): the pixel probe and the draw's coverage show draw 112, the pace car's own body seen from inside, over
two thirds of the screen (192,409 pixels). The VU1 kicks the triangles of the body wrapped around the eye with ADC and
the GS draws nothing for them; the car path ignored ADC, so the GPU drew their visible part. Ruled out: the GPU's near
plane at w = 1 (`gl_Position.z = 1`; moving it to w = 1/16 in all three vertex shaders changed nothing).

Fix: a car item's binding carries its stream's ADC flags (`TextureBinding::vertex_adc`), and the live car path leaves out
an ADC triangle when the GS could not have drawn it: a corner at or behind the eye, or outside the GS's 4096-unit
coordinate window (2048/320 = 6.4 screen half-widths, 2048/224 = 9.14 half-heights, from the captured projection rows),
counted as `adc culled`. Leaving out every ADC triangle also fixed the hood but removed geometry the GS draws (an
opponent's interior seen through its windscreen, chase frames +10..+125); the window rule leaves the chase frames
unchanged (measured rules: behind the eye only: no effect; beyond 2 or 4 half-widths: same result as the window).
A/B `GT4_COREGS3_CAR_ADC=0`.

Results (MAE against CoreGS 2.0, fix and switch-off run together): hood-camera frames 4000-5500 2.6-3.6 times closer
(18069 -> 5068, 18100 -> 5098, 17295 -> 6532, 15321 -> 4615, 14919 -> 4121); every chase and menu frame within 3.
GT-R, 350z, E55 within noise (two frames 142 and 151 closer); Citta di Aria unchanged (same-load triple
`aria-ref3/-off3/-on3`). Sheet `private/evidence/pace/hood-fix-sheet.png` (VBlank 4500; CoreGS 2.0, before, after).
CTest 297 (`native_coregs3_wet_reflection`: the binding carries the stream's ADC flags, not with the switch off).

Also seen in this recording, open: the pace car's wheels drawn as a black-and-white block pattern, and the roof light
bar's glow missing (the flares pass).

The pace car's wheels (investigated, open): at VBlank 2750 the top textured layer over a wheel is draw 37 item 0,
TEX0 `0000000598007EC0`: a 64x64 PSMCT32 texture at TBP 0x3EC0 (TBW 1), blend `0x44`, which the game renders on the GPU
(car textures are otherwise paletted). The job snapshot's decode of it is noise (texels 1..255 in every channel and
alpha), and a target copy replaces it with CoreGS 2.0's target at 0x3EC0 as it stands after the frame
(`Renderer::Coregs3RenderTarget`: the most recently drawn target at that base pointer). Hypothesis: as with the
environment map at 0x2BC0, the game renders this image into one shared place per car just before drawing it, so the
frame-end target is not the pace car's. The comment at the car table build says the GS worker writes CT32 targets back
before each job's snapshot, but `SnapshotJobTextures` / `coregs3_live_textures` read CoreGS 2.0's local memory as it
stands, with no writeback: a per-job target writeback (or a per-job target copy) is the next step.

## Next

The live mode is unusable in a race until the per-frame CPU rebuild leaves the GS worker thread or is cached (the order
of milestones C-F may change for that: see the record above); then milestone C (synthetic Vulkan tests for the
attachment backend). Optional: a scripted race with AI cars, for a scene closer to upstream's 116 car draws.
