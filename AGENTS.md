# AGENTS.md

This file guides every AI coding agent (Claude Code, Codex, OpenCode and others) working in this repository.
Claude Code reads this file directly (v2.1.277 or later); do not add a `CLAUDE.md` or `CLAUDE.local.md`, which would stop it loading.

**This is a personal fork** (`escarneiro/gt4-staticrecomp`, remote `fork`) of `moesuito/gt4-staticrecomp` (remote
`origin`, upstream). The fork develops on and for **Linux**: the native Linux port (TASK-074), Windows builds
cross-compiled from Linux, and CoreGS 3.0 on Linux (TASK-090). It no longer follows upstream; anything wanted from
it is copied by hand (see "Upstream" below). Upstream's own agent guide, written for its Windows workflow, stays in history:
`git show origin/main:AGENTS.md`.

If `private/OWNER.md` exists, read it at the start of every session and follow it together with this file.

## Read first

| What | Where |
|---|---|
| Where the work stands | the journal and the commit messages (`docs/STATUS.md` and `docs/README.md` were deleted by the owner on 2026-12-11) |
| Linux port: plan and per-step records | `docs/history/linux/` (plan, L1, L2, L4); CoreGS 3.0 on Linux: the L5 record below |
| Linux build from a clean checkout | `docs/html/build-linux.html` |
| CoreGS 3.0 on Linux (TASK-090): fixes and measurements up to 2026-12-07 (later ones: the journal and the commit messages) | `docs/linux/L5-COREGS3.md` was deleted (owner, 2026-12-07); read it with `git show 1fbd6bf5:docs/linux/L5-COREGS3.md` |
| CoreGS 3.0 design (upstream) and its handoff | `docs/coregs3/COREGS3-PLAN.md`, `docs/coregs3/COREGS3-NATIVE-PIPELINE-HANDOFF.md` (read before editing native graphics or MTVU) |
| User and developer docs (build, Windows build, releases, architecture, pins) | `docs/index.html`, `docs/html/` |
| Windows builds made on Linux | `docs/html/build-windows.html` |
| Topic rules (portability, releases, evidence and claims) | `docs/guidelines/*.md` |
| Superseded records, kept as written | `docs/history/` |
| What was done each day | `docs/journal/YYYY-MM-DD.md` |
| Architecture, decisions | `docs/html/architecture.html`, `docs/decisions/` |

`docs/history/upstream/` holds upstream's `TASKS.md`, `STATUS.md`, `BUILD.md`, `AGENT-BRIEF-COREGS2.md` and `CONTRIBUTING.md`:
upstream's (Windows) state up to the fork point, kept as history, not kept current. Documents are grouped by subject
(`docs/coregs3`, `gs`, `runtime`, `features`, `ports`, `project`); a new document goes into the folder of its subject.
The docs will be reorganized on their own branch once CoreGS 3.0 works well (owner, 2026-12-11); until then links to
the deleted `docs/STATUS.md` and `docs/README.md` may remain in other documents.

## Mission and scope

GT4Recomp is a static recompilation of Gran Turismo 4 NTSC-U (SCUS-97328, disc labelled v2.00; its CORE.GT4 is
byte-identical to the gt4-decomp target), plus the Spec II target (SCUS-97436, `docs/decisions/0072-spec2-second-target.md`).

- **No JIT, ever.** Guest code (EE, VU, IOP) is compiled ahead of time; interpreters remain only as explicit, counted
  fallbacks. GPU driver shader compilation is allowed. Never claim zero emulation or full PS2 fidelity.
- **Faithful by default.** The original game, running natively, is the default experience. Physics, timing, AI, saves and
  gameplay read-backs stay exact in every faithful mode. A decompilation-based source port is out of scope.
- **Game patches** that leave gameplay and progression alone are in scope (chase camera on the right stick, FoV, screen
  ratios, control comfort). Each needs a switch, CTest fixtures and identity evidence: with the switch off the game is
  identical to the reference; with it on the race clock is identical and the simulation differs only by the patch's
  own state. Third-party (PCSX2 community) patch code is a reference only, never copied.
- **Gameplay mods** are in scope only opt-in, off by default, labelled, with their replay/save effects documented
  (`docs/decisions/0073-mod-support-in-bundle.md`).
- **Renderers.** CoreGS 2.0 (our hardware GS renderer) is the faithful default on Linux; CoreGS 1.1 is the fallback.
  GSdx (the PCSX2 GS process) is not ported to Linux. **CoreGS 3.0** (TASK-090) is the opt-in modern pipeline: it may
  draw effects approximately or not at all at first, but every difference is measured against CoreGS 2.0, never
  assumed, and it stays opt-in.

## Licensing and clean room

- **No GPL code in the game executable** (it contains game code). PCSX2 is a reference only (decision 0070).
- **Clean room for `native/hw_gs/`** (CoreGS 2.0 and the CoreGS 3.0 present layer, TASK-027): an agent that edits it
  never opens PCSX2 sources, the `gt4recomp-gs` fork, `private/tooling/pcsx2-*` or any PCSX2-derived reference. Only
  final frame images of a PCSX2 build may be used as a black-box reference.
- Our code is MIT (`LICENSE`). The user supplies the disc; nothing derived from it is ever committed.

## Workflow

- **Talk to the owner in English.** Repository docs, comments, commit messages and reports are en-US.
- **Branches.** Work happens on a `task/NNN-name` branch tracking the fork (current: `task/090-linux`). Commit freely
  and locally; **push to `fork` only when the owner asks**; never push to `origin`, never open pull requests upstream.
  Never rewrite history.
- **Commits.** One subject per commit, structural moves separate from behaviour changes. End every commit message with
  `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>` (or the line the harness gives).
- **The owner decides; the agent measures.** Ask the owner only for decisions and in-game tests, not for code review.
  Every visual or speed change is measured headless against a reference (below) and reported with numbers and a sheet.
- **One variable per candidate.** Keep an A/B switch (an environment variable) for every behaviour change, so the
  previous behaviour can be compared in one run. Do not stack untested changes.
- **Documentation.** After a change, append the day's journal (`docs/journal/YYYY-MM-DD.md`) and write a full commit
  message (what, cause marked Confirmed / High confidence / Hypothesis / Unknown, fix, A/B switch, measured result,
  sheet path). Nothing else under `docs/` is written for a change: no records in `docs/linux/` (owner, 2026-12-07).
  Journals are dated records: add to them, never rewrite them. Any file that tracks tasks or status, other than the
  journals, lives under `private/`, never under `docs/` (owner, 2026-12-11).
- **Keep `private/` small.** At the end of every task run `python3 scripts/dev/private_tidy.py` (a dry run: read what it
  would delete), then the same command with `--apply`. It keeps every `private/` entry a build configuration, a pinned
  manifest or a tracked script names, every top-level file (cards, recordings) and everything listed in `private/KEEP`;
  it removes evidence runs older than `--evidence-days` (default 7) and old top-level logs. Add a run that a later
  comparison needs (a CoreGS 2.0 reference, the current result of a recording) to `private/KEEP` first, and drop
  superseded entries from it. Unreferenced build directories are only reported; remove them by hand or with
  `--builds` when the owner agrees.
- **Releases** (fork only, `scripts/linux/release.sh`, `scripts/windows-cross/release.sh`) are uploaded as GitHub
  **drafts**; publishing, and every release decision, is the owner's.

## Upstream

The fork does not follow upstream (owner, 2026-12-06). Any file may change to suit the fork, upstream's Windows
recipe (`native/CMakeLists.txt`, `scripts/make_distribution.py`) included; keep upstream's own Windows build working
where it costs nothing (new settings default to the old behaviour). If something from upstream is wanted, clone it
into a sandbox outside this checkout and copy over only what matters, by hand, with its pins; never merge or
cherry-pick. The local clone still fetches `origin/main`, `origin/release/*` and the tags (`refs/tags/upstream/*`) for
reference.

## Repository layout

| Path | What |
|---|---|
| `native/` | The native adapter and runtime around the translated game: host (window, input, audio, pacing; Linux in `native/linux/`), `hw_gs/` (CoreGS 2.0 and the CoreGS 3.0 present layer, clean room), `coregs3/` (CoreGS 3.0 hooks, capture, decode, lighting) |
| `tools/` | Producers and recompilers: EE producer, `vu_recomp`, shader compiler |
| `scripts/linux/` | Linux build, play, bench, capture and release scripts |
| `scripts/windows-cross/` | Windows games, launcher and installer built on Linux |
| `scripts/dev/` | Repository upkeep (`private_tidy.py`) |
| `cmake/` | `LinuxHost.cmake`, `LinuxCoreGS3.cmake`; the Windows path came from upstream |
| `launcher/` | The Tauri launcher (Windows and Linux) |
| `pins/` | Pinned input manifests: the reviewed hashes of every game-derived input (moved from `docs/inputs/` on 2026-12-06). The build, the launcher and the tools refuse anything that differs. Never edit, rename or regenerate a pin; a new input gets a new pin (`scripts/pin_*.py`) |
| `private/` | Git-ignored working directory: inputs derived from the disc and the donor, builds, evidence. **Never stage anything under `private/`** |

`private/` holds three kinds of thing:
- **Inputs**, all derived from the disc and checked against their pins: `deps/` (the EE producer and ELF, VU0/VU1
  AOT output, runtime capsules, shaders, port, release and CoreGS 3.0 units, CMake initial caches; list in
  `deps/README`), made by `scripts/linux/bootstrap.sh` with the donor (`references/`, path fixed by the pins), the
  Python venv (`tooling-venv`) and `fingerprint-check/CORE.GT4`. Delete `deps/` and rerun the script to recreate it.
  Spec II: `scripts/linux/spec2-inputs.sh <Spec II disc>` adds `deps/spec2/` and `deps/linux-spec2.cmake`.
- **Builds**: `build/` (CoreGS 3.0, from `deps/linux-coregs3.cmake`), `build-ref/` (plain v2.00, from `deps/linux.cmake`:
  the B-1 gate's reference and the release fallback) and `build-spec2/` (from `deps/linux-spec2.cmake`): disposable,
  rebuilt with the recipe below. `release/` holds what a release makes (PGO builds and profiles, AppImage, launcher
  folder, `compat/`, and the Windows packages in `windows/`). `windows-cross-build/` holds everything else of the
  Windows cross build: the Windows port, tooling and builds; its other inputs come straight from `deps/` (`native/CMakeLists.txt` takes their pin names as
  `GT4_*_PIN` settings). Never recreate `slice*` folders in `private/`.
- **Evidence** (`evidence/`): headless runs and comparison sheets, kept per `private/KEEP`.

The owner's memory card (`private/my-card.ps2`) is copied for every run, never written. Input recordings
(`private/*.rec`) drive headless replays. `launcher-user/` keeps the replays and config of the old portable launcher.

## Build and test (Linux)

Toolchain: clang++, Ninja, CMake, glslangValidator; the machine is a Ryzen 5 9600X with an RX 6600 (RADV).

```
# from a fresh clone: venv, donor, CORE.GT4 and every derived input (checked against its pin) into private/deps/,
# plus the CMake initial caches linux.cmake (plain) and linux-coregs3.cmake (CoreGS 3.0); ~2 minutes, the build ~3.5
scripts/linux/bootstrap.sh <GT4 v2.00 ISO>
cmake -C private/deps/linux-coregs3.cmake -S . -B private/<build> -G Ninja
cmake --build private/<build>
ctest --test-dir private/<build> -j8 --output-on-failure
# play (window); GT4_LINUX_BUILD picks the build, GT4_COREGS3=present the CoreGS 3.0 layer
GT4_COREGS3=present scripts/linux/play.sh ../GT4.V1.01.SCUS97328.iso private/my-card.ps2
```

The build is `private/build` (CoreGS 3.0 hooks; play.sh's default for v2.00). With `GT4_COREGS3` unset it plays as
CoreGS 2.0.

**Headless measurement** (the usual way to check a renderer change):
- `CARD=private/my-card.ps2 REPLAY=private/<recording>.rec PERF_VBLANKS=a-b KEEP="<vblanks>" scripts/linux/coregs3-speed.sh
  <name> [ENV=value ...]` replays an owner recording, dumps the kept frames into `private/evidence/speed/<name>/`
  and prints VBlanks/s. `GT4_COREGS3=off` gives the CoreGS 2.0 reference of the same frames; compare with the per-pixel
  mean difference and look at a sheet. Without `REPLAY`, the script drives licence test B-1 from the card (frames
  14400 and 14550).
- `GT4_COREGS3_PRESENT_TIMING=1` prints the build and tick phase times; `GT4_COREGS3_ASYNC_BUILD=0` builds inline
  (deterministic); `GT4_COREGS3_WORLD_PROBE=<first>-<last>:<x>,<y>` names the world items over one pixel.
- Each CoreGS 3.0 switch is named in the commit message of the fix it compares (switches up to 2026-12-07 also in
  the deleted L5 record: `git show 1fbd6bf5:docs/linux/L5-COREGS3.md`).

Windows release builds: `docs/html/build-windows.html` (`scripts/windows-cross/*.sh`; run under wine with
`WINEPREFIX=private/windows-cross-build/wine`, never `~/.wine`).

## Code and evidence

All code and tooling must be human readable: descriptive names, straightforward flow, explicit guest addresses and
fixed-width state, defined wrapping, no host undefined behaviour standing in for guest semantics. New behaviour needs
automated controls in CTest (and the Python fixtures where they exist). Never silently accept unsupported
instructions, programs or states: refuse and count them. Never weaken a check to make a test pass. Label claims
Confirmed / High confidence / Hypothesis / Unknown and record hashes, addresses, method and limits. Keep Linux changes
Linux-only where possible (`#ifndef _WIN32`, `cmake/Linux*.cmake`) so the Windows build keeps working; never repin a
Windows pin.

## Gotchas

- `docs/history/upstream/TASKS.md`, `native/hw_gs/shaders/CMakeLists.txt` and `native/hw_gs/shaders/hw_shader_blobs.hpp` mix CRLF and LF
  line endings: edit them bytes-exact, never with a text-mode rewrite.
- Headless frame dumps on Linux are written as `<dir>\frame_N.ppm` (a backslash in the name;
  `hw_gs_stream_sink.cpp`); `coregs3-speed.sh` renames them.
- CoreGS 2.0 frames at 3x are not deterministic on Linux even reference against reference; compare at 1x.
- An input recording replays exactly only with the same card and the same build inputs; re-recorded files change
  every VBlank number, so a reference must be remade from the same recording.
- Mesa RADV: a push-constant array bug is worked around in `hw_tone_strips.comp`; Vulkan validation layers are not
  installed.
- The `ptrace_scope` is 1: to sample a running game with `eu-stack`, preload a library that calls
  `prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY)`.
