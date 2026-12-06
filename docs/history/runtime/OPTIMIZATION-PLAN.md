# Optimization Plan: Recompile Everything Feasible, No JIT

2026-10-14, slice 151. Owner-requested replanning: make GT4 light and fast on
Windows, compile ahead of time every guest processor that can be compiled, keep
no JIT, and stay portable to Android/iOS later. A dedicated renderer is out of
scope; a PCSX2-class GS renderer (upscaling, dithering control, texture
replacement) is a later goal. This document supersedes the ordering of
[HYBRID-PORT-PLAN](../ports/HYBRID-PORT-PLAN.md) H1/H2 where they conflict; its safety
gates and no-JIT definition still apply. Planning only: no build, run or code
change in this slice.

## 0. Status (2026-10-15)

| Stage | State |
|---|---|
| O0 local baseline | Done (slice 149 rebuilt on this machine) |
| O1 VU1 AOT | Done (slice 151; 102 entries; in-game verify 0 mismatches) |
| O2 async GS | Done (slice 152; readback staging and render thread still open) |
| O4 pacing | Done (slice 153; race 60.00 VBlanks/s, flat frametime) |
| VU1+ (flags, full entry coverage, MTVU) | In progress (slice 154 flags; slice 155 full static entry table, candidate) |
| O3 (VU0 AOT, EE coverage, IOP, build) | Next |
| Fixes (license crash, title, fixed 16:9) | Queued |
| O5 renderers, launcher, wheels, O6 mobile, phase 2 | Planned |

Order rule: attack whatever the F8 report shows as the largest cost; O4 ran
before O3 for that reason.

## 1. Where the time goes (slice 150 baseline, historical)

Owner interval, slice 150 (Prius, external camera, Nordschleife, 149 candidate):

| Category | ms per VBlank sample | Share |
|---|---:|---:|
| Whole interval, median | 42.7 | ~23 fps |
| VU1 microprograms, interpreted | 27.0 | 62.5% |
| GS submission fence wait | 9.4 | 21.7% |
| EE (AOT C++) | 2.3 | 5% |

## 2. Findings from source (read-only, donor 1b48087 + `native/`)

**Confirmed — VU1 AOT was never activated for GT4.** The donor's intended port
flow records VU1 programs and compiles them offline (`scripts/port.sh:121`
runs with `PS2_VU_RECORD`, `:149-150` runs `vurecomp`). `vu_micro.cpp:794`
tries a compiled program first and only interprets on a miss (`:812`). Our
build links an empty registry, so every VU1 call takes the interpreter. The
27 ms is the miss path, not an inherent VU1 cost.

**Confirmed — the interpreter is slow by construction.** `run_fast` is scalar
per lane; every operand/result goes through `fin()`/`fout()` clamping
(`vu_micro.cpp:291-298`), lower ops are re-decoded through a two-level switch
each step (`:436`), and a flag pipe ring is updated per op. The emitter
`recomp/vurecomp.cpp` instead emits straight-line code per program with clang
vector-extension SIMD (`vu_ops.hpp:124-189`), VI registers in locals and flag
liveness analysis. **Hypothesis:** 5–15x on transform loops; not measured.

**Confirmed — GS work is fully synchronous and serial.** `finish_commands`
(`native/native_vulkan.cpp:507-530`) submits and immediately waits on a single
fence; one command buffer exists, and every dispatch is followed by a full
compute barrier (`:585-588`). `download_async` is a synchronous download
(`native/gpu_tail.inc:18-24`). Presentation uses FIFO (`native_vulkan.cpp:712`)
and then waits on a present fence (`:887-892`). All of it runs on the EE/VU
thread: the donor's render thread and VU thread (`system.cpp:422-423`) are
never started by `native/`.

**Confirmed — remaining interpreters.**

| Guest unit | Current execution | Plan |
|---|---|---|
| EE | AOT C++ (326 units) | keep; tune build (LTO/PGO) |
| VU0 macro (COP2 in EE) | AOT, inline in EE C++ | keep |
| VU1 micro | interpreted (empty registry) | **AOT first** |
| VU0 micro (VCALLMS) | interpreted, slower uncached path `vu_micro.cpp:921-967` | AOT after VU1 (emitter is VU1-only) |
| IOP (R3000) | fetch/decode/switch interpreter, mostly HLE modules | measure, then AOT the IRX set |

**High confidence:** IOP costs a few ms at most (EE/8 clock, idle skipping,
HLE modules); not yet separated in the probe.

## 3. Principle: "no interpreter" for a fixed disc

GT4 USA v2.00 is one fixed binary. Its EE code, IOP modules and VU microcode
are finite sets, so each can be compiled offline for every target (x86-64,
ARM64). The interpreters stay linked only as an **explicit, counted fallback**
for unseen variants, never as the normal path. The end state is a fallback
counter of zero across the qualified scenes. Coverage starts from recording,
because that is what the donor already supports. Static extraction of VIF MPG
packets from the disc follows later to close the gaps without gameplay.

No JIT means no runtime generation of host machine code from guest code, on
any platform. GPU shader/pipeline compilation by the driver is allowed.

## 4. Phases

Each phase is one variable, one candidate, measured in the same owner-chosen
scene against the previous candidate. Owner gameplay stays manual.

### O0 — Local baseline on this machine (agent only)

Rebuild the 149 VU-split candidate here (private outputs 116–150 are not on
this machine). Verify pins, CTest/Python. Reuse the slice 150 numbers as
reference; one owner interval confirms this machine matches.

### O1 — VU1 AOT (largest lever)

1. Recording mode: an opt-in runtime switch writes each missed VU1 program
   (16 KiB image, entry, key) into a fresh private corpus directory, with
   count/quota limits. Uses the existing `lookup` miss hook.
2. Owner plays menus, showroom, one race with recording on. This is one session.
3. Harden `vurecomp` before trusting it (gates in [VU-AOT-FEASIBILITY](VU-AOT-FEASIBILITY.md)):
   exact-size reads, fresh output directory only, a step budget with fallback,
   full-content identity next to the 64-bit key.
4. Differential verification mode: on sampled calls, run interpreter and AOT
   from the same state and compare VU registers/flags/memory/XGKICK output.
   The donor already has the hook shape (`check_jit`, `vu_micro.cpp:797-798`).
   Fixtures in CTest for the emitter on authored programs.
5. Generate the provider library, link it, report compiled vs interpreted
   calls at F8. Owner runs the same scene: AOT on vs `PS2_VU_INTERPRET`.

Exit: interpreted VU1 calls near zero in recorded scenes, differential mode
clean, measurable drop of the VU1 category, audio/input/saves unchanged.

### O2 — Asynchronous GS submission

1. Ring of N command buffers and fences; submit without waiting; wait only when
   the CPU needs GPU results (readbacks) or the ring is full.
2. Replace the barrier after every dispatch with barriers only where a
   read-after-write hazard exists in the batch (keep a full-barrier switch).
3. Presentation: frames in flight instead of the present-fence wait; MAILBOX or
   IMMEDIATE as options, FIFO kept as the vsync option.
4. Then evaluate the donor render thread so GS work leaves the EE/VU thread.

Exit: GS wait category mostly gone, pixel-identical headless frames against the
synchronous path, no new tearing/corruption reports from the owner.

### O3 — Close the remaining interpreters

- VU0 micro AOT: extend the emitter for unit 0 (4 KiB code, VU0 memory map,
  shared registers with COP2). Only after VU1 is done; its measured cost is ~0.
- IOP: add a separate probe category first. If material, translate the fixed
  IRX set offline with the same EE-style approach; HLE modules stay native.
- EE: clang ThinLTO, then PGO from an owner-played profile (offline), each as
  its own candidate. No fast-math or guest rounding changes.

### O4 — Frame budget and pacing

With VU1 and GS addressed, re-attribute. Target the H1 screening gate from the
hybrid plan (correct speed, p99 ≤ 20 ms), then the stricter stable-60 gate.
Evaluate the donor VU thread (MTVU-style) only if VU1 AOT is still the critical
path. Investigate the intermittent 43/60 fps menu pacing here.

Pacing findings (slice 151 study, read-only): audio is the only wall-clock
throttle today. `native/host_io.cpp` blocks in `wait_for` on a 4 x 512-frame
WinMM queue, so waits are quantized to 10.67 ms while a frame is 16.67 ms; a mix
of 16.7/33.3 ms frames explains about 43 fps menus (Hypothesis). The guest clock
is virtual (`system.cpp` `now()`, `idle()` skips) with no catch-up when the host
falls behind. Design: one authoritative clock (audio device sample counter),
smaller submit granularity, a 50-80 ms audio ring, non-blocking presentation,
and a VBlank-interval histogram control (mean 60 ± 0.1 Hz, p95 < 18 ms).

**Status (slice 153, candidate):** implemented as `--mode pacing` (`GT4_PACING=audio` for the old clock). One wall-clock VBlank grid at the donor 60 Hz rate; non-blocking audio with a 60 ms ring target and +-0.5 % resample control; FIFO default with `GT4_PRESENT_MODE` experiments; interval histogram and queue counters in F8. Local evidence: pure and device fixtures, CTest 18/18, Python 217 OK, 42 identical headless frames. Owner frame measurement is open, and the start-up queue transient (about 8 s) is not corrected; see [journal 2026-10-15](../../journal/2026-10-15.md).

**Status (slice 154, candidate):** `--mode vu1-flags` on the slice153 pacing build with a per-program VU1 table. MAC is computed only where a later reader or the program exit observes it (FlagPipe windows 4 and 3, exit state exact); VU1 status is not kept when the image has no status instruction, which the corpus image lacks. The fixed-budget micro-benchmark halves generated-code time per call on the timed states (0.47, random seeds, not gameplay). Owner frame measurement is open. Next VU1 lever: a VU1 worker thread (O4) if the showroom stays VU1-bound.

**Status (slice 155, candidate):** full static VU1 entry coverage (TASK-008): `--mode vu1-full` uses a table of 426 entries generated from the decrypted, pinned image instead of recordings. The 2,048-entry set was measured (51.5 MB source, 21.8 times the slice154 table) and not used under the size rule; the targeted set has 4.3 times the source. Corpus differential over the 426 programs: 0 failures; headless frames identical to slice154; interpreted calls 0 on the headless schedule, which does not reach the new entries. Owner measurement is open; the MSCAL and VIF entry addresses are not verified. See [journal 2026-10-15](../../journal/2026-10-15.md).

### Backlog from slice 151 studies

| Item | Phase | Source |
|---|---|---|
| Build speed: parallel jobs inside one build, compiler cache, lld-link | now, any time | owner request |
| Translate the 5,676 decomp functions that have no EE entry (crash risk in unplayed modes) | O3, stability | [DECOMP-INTEGRATION](../../runtime/DECOMP-INTEGRATION.md) |
| VU1 static entry coverage: MSCAL targets from EE code, or compile every plausible entry of the 2,046-instruction image (10 E-bit blocks, 9 seen) | O1 follow-up: **slice 155 candidate** (426 static entries, targeted policy; MSCAL and VIF targets still unverified; see [journal 2026-10-15](../../journal/2026-10-15.md)) | [VU1-MICROCODE-SOURCE](../../runtime/VU1-MICROCODE-SOURCE.md) |
| Static flag elimination per program (microVU-style last-4-writers) | O1 follow-up: **implemented, slice 154 candidate** (MAC computed at 642 of 6,024 writes, no status, exit state exact; see [journal 2026-10-15](../../journal/2026-10-15.md)) | [PCSX2-LESSONS](../gs/PCSX2-LESSONS.md) |
| Wait-loop and INTC_STAT spin skipping (no game-time change) | O3 | [PCSX2-LESSONS](../gs/PCSX2-LESSONS.md) |
| Check whether disc read timing is modeled slower than needed (loading time) | O3 | owner observation (GT2 port) |
| Decomp names in generated code (comments, identical object code) | any time | [DECOMP-INTEGRATION](../../runtime/DECOMP-INTEGRATION.md) |
| Boot directly in 480p (game boots 480i): locate the video-mode setting via decomp names and set it at startup, as a launcher option. Menus stay interlaced (owner check: Spec II in PCSX2 is also interlaced in menus, 480p only in races); menu flicker is handled by a deinterlacing filter in the renderer (O5), not by forcing 480p menus | any time, small | owner request |
| Future custom PC build reusing Spec II data (car sounds etc.) on the retail executable: per-file format/reference compatibility (Adhoc 7 vs 5, SpecDB GT4_PREMIUM_US2560 vs GT4_US2560), volume rebuild tooling, permission and credit from the Spec II authors | after phase 1 | owner idea, [SPEC2-STUDY](../../features/SPEC2-STUDY.md) |
| Mobile renderer case study: ARMSX2 (PCSX2 fork for Android and iOS, with a Metal renderer on iOS). Owner fork checkout at `C:/Antigravity/armsx2`, upstream `ARMSX2/ARMSX2` fetched at `cd6e8fcbb0` (2026-10-14); study its GS/Vulkan/Metal mobile changes before the O6 renderer port | O5/O6 | owner request |
| Two selectable renderers (owner decision 2026-10-15): **Vulkan (GS)** = the current accurate compute GS emulation, kept and improved (internal scale 1-3x from the donor, then other options) for strong PCs; **Vulkan (Custom)** = the PCSX2-based hardware renderer, first imported from PCSX2 then specialized for GT4, for mobile and weaker PCs. Launcher selects. Owner notes the RX 9060 XT runs this game at about 30 W of 180 W and 1.7 of 3.2 GHz, so 3x on the GS renderer is worth testing early | O5 | owner request |
| Donor LWR fidelity: lone LWR with offset != 0 does not sign-extend to 64 bits (masked in LWL+LWR pairs); fix through an overlay and scan generated units for lone LWR | O3 | slice 153 check |
| EE build flags: -ffp-contract=off control, x86-64-v3 on runtime, dispatch divide removal, ThinLTO, PGO | O3 | EE build study |

### O5 — Graphics (later, not part of the speed work)

First the donor's scale 1..3 compute path (`gs.wgsl` `SCALE` override,
`gpu.cpp:1174-1180`), which `gpu_init.inc:3-5` currently rejects. A PCSX2 GS
hardware renderer is the path to upscaling, dithering control and texture
replacement. **License note:** PCSX2 is GPL-3.0; importing its GS makes the
distributed binary GPL-3.0 (the MIT donor is compatible). That decision belongs
to the owner before any import.

### O6 — ARM64, Android, iOS (later)

All guest code is C++ produced offline, so the same generators target ARM64
(Android NDK, Xcode). The `vu_ops.hpp` clang vector extensions compile to NEON.
Win32/WinMM/XInput host layers need platform implementations; Vulkan on
Android, MoltenVK on iOS (no JIT is also an iOS App Store requirement).

### After O6 — Phase 2: source-like game code

Owner direction (2026-10-14). Once the recompiled port runs fast and as
natively as possible, apply [gt4-decomp](../../runtime/DECOMP-IDENTITY.md) (byte-identical
CORE) function by function: translated functions are replaced by readable,
natively compiled decomp C++ behind a guest-memory/ABI bridge, each swap
checked against the translated version. Goal: code that reads like original
source, is moddable and portable to any hardware, and enables an own renderer
(removing VU/GS models) and physics decoupled from frame rate. This is not a
speed task. A cheap early step, importing decomp names into generated code,
may happen at any time.

## 5. Expected outcome (Hypothesis)

If VU1 AOT reaches the low end of its estimate (~5x → ~5 ms) and asynchronous
submission hides most of the 9.4 ms wait, the race interval moves from ~43 ms
toward the 16.7 ms budget. This is an estimate to choose the order of work,
not a claim. Only owner-run intervals in the same scene decide it.

## 6. Process

Keep evidence (hashes, pins, Confirmed/Hypothesis labels), but batch per
phase: one report per candidate, one owner session per comparison. Agents do
builds, fixtures and headless controls; the owner only plays and presses F7/F8.
