# Documentation index

Where to find things in `docs/`, and what the project's recurring words mean. For how agents work in this fork, see
[`AGENTS.md`](../AGENTS.md); for where the work stands, see [`STATUS.md`](STATUS.md).

Every document has one of three lifecycles, stated here per folder:

- **living**: kept current as the code changes;
- **record**: what was found or decided on a date, kept as written (dated, never rewritten);
- **upstream**: written in upstream (`moesuito/gt4-staticrecomp`) before this fork diverged; still useful as reference,
  not kept current here.

## Start here

| Need | Document |
|---|---|
| The fork's current state and open items | [`STATUS.md`](STATUS.md) (living) |
| The user and developer documentation (HTML) | [`index.html`](index.html): build on Linux, the Windows build, releases, architecture, pins (living) |
| CoreGS 3.0 on Linux: every fix and measurement up to 2026-12-07 (later: the journal and the commit messages) | deleted record, `git show 1fbd6bf5:docs/linux/L5-COREGS3.md` |
| What happened on a given day | [`journal/`](journal) (record) |

## Folders

| Folder | What | Lifecycle |
|---|---|---|
| [`index.html`](index.html), [`html/`](html) | The user and developer documentation, hand-written HTML with one stylesheet; each developer page (runtime, CoreGS 2.0, CoreGS 3.0, GSdx) links the Markdown references below | living |
| [`history/`](history) | Superseded records, kept as written under their old sub-paths: the first Linux records (`history/linux/`), the 2026-10 `ARCHITECTURE.md`, and upstream's `upstream/` (STATUS, BUILD, TASKS), `project/` (roadmap, release and agent process), `ports/` (platform plans), `tasks/` (task briefs, reviews and evidence), `studies/`, `lessons/`, `reverse-engineering/`, and the finished plans, studies and progress logs of `hw-renderer-spec/`, `gs/` and `runtime/`. Their rules are in `AGENTS.md` and `guidelines/` | record |
| [`guidelines/`](guidelines) | Topic rules too detailed for `AGENTS.md`: `portability.md`, `releases.md`, `evidence.md` | living |
| `linux/` (removed) | Held `L5-COREGS3.md` (CoreGS 3.0 on Linux, TASK-090), deleted on 2026-12-07 (`git show 1fbd6bf5:docs/linux/L5-COREGS3.md`); the earlier steps (plan, L1, L2, L4) are in `history/linux/` | - |
| [`journal/`](journal) | One file per working day | record |
| [`decisions/`](decisions) | Numbered decisions with their reasons | record |
| [`coregs3/`](coregs3) | CoreGS 3.0 (TASK-090) design: plan, hook map, capture formats, world/car studies, model and VIF records, the native pipeline handoff | upstream |
| [`gs/`](gs) | The GS renderers: CoreGS 2.0 roadmap and contracts, the GS stream protocol, the PCSX2 GS (GSdx) process and its settings, readback and presentation studies | upstream |
| [`hw-renderer-spec/`](hw-renderer-spec) | The clean-room CoreGS 2.0 specification (TASK-026) | upstream |
| [`runtime/`](runtime) | Recompilation and runtime: EE producer and entry ledgers, VU0/VU1 microcode, IOP map, MTVU, optimisation and frame-cost studies, decomp integration, asset readers | upstream |
| [`features/`](features) | Player-facing features: controls, chase camera, FoV, racing wheel, ultrawide, Spec II, settings studies | upstream |
| [`launcher/`](launcher) | The Tauri launcher: design, audits, screenshots, the GS settings allowlist (read by a test) | upstream |
| [`release-notes/`](release-notes) | Full and launcher notes per release, including the fork's Linux and Windows ones | record |
| [`research/`](research) | Studies that the features and the wheel pages cite (trigger sensitivity, DFP facts, wheel map table) | upstream |
| [`controls/`](controls), [`data/`](data), [`images/`](images) | Control presets, the EE name table, images used by the docs | living / upstream |

## Glossary

| Word | Meaning |
|---|---|
| **TASK-NNN** | Upstream's numbered tasks ([`history/upstream/TASKS.md`](history/upstream/TASKS.md)). The fork keeps the numbers of the work it continues: TASK-074 (the Linux port) and TASK-090 (CoreGS 3.0). |
| **slice NNN** | Upstream's numbered build candidates on Windows. A slice's inputs are pinned as `pins/sliceNNN-*.json`; its folders (`private/sliceNNN-*`) lived on upstream's Windows machine; on Linux `scripts/windows-cross/prepare-inputs.sh` recreates them only for a Windows build. |
| **L1-L5** | The steps of the fork's Linux port ([`history/linux/PLAN.md`](history/linux/PLAN.md)): L1 host build, game library and Vulkan; L2 the game's features on Linux (CoreGS 2.0, patches, Spec II, frame skip, sound, video, cards); L3 the PCSX2 GS process (skipped); L4 packaging (AppImage, older distributions); L5 CoreGS 3.0. |
| **`private/deps`, `build`, `build-ref`, `build-spec2`, `release`** | Since 2026-12-06: every input derived from the discs (`scripts/linux/bootstrap.sh`, list in `deps/README`; Spec II in `deps/spec2` from `scripts/linux/spec2-inputs.sh`), the CoreGS 3.0 build, the plain v2.00 and Spec II builds, and what a Linux release makes (PGO, AppImage, launcher folder, compat). |
| **`private/windows-cross-build`** | Since 2026-12-06: the whole Windows cross build (Windows port, tooling, builds; the packages go to `private/release/windows`); every other input comes from `private/deps`, named by `GT4_*_PIN` ([`history/linux/WINDOWS-CROSS.md`](history/linux/WINDOWS-CROSS.md)). |
| **`linux074-*`, `linux090-*`** | The earlier `private/` folders of TASK-074 and TASK-090 (derived inputs and builds), named in the records up to 2026-12-06; the same inputs now live in `private/deps` under the names without the prefix (`linux074-vu1-gen` = `deps/vu1-gen`, `linux090-units` = `deps/coregs3-units`). |
| **Milestones A-F, C0** | TASK-090's small-steps roadmap on Linux: A builds and passes its checks, B see what upstream sees, C native rendering correct (C0: the whole track drawn first), D independent of the VU1 tap, E the real VU1/GS skip, F caches and polish. Recorded in `linux/L5-COREGS3.md` until 2026-12-07 (deleted; `git show 1fbd6bf5:docs/linux/L5-COREGS3.md`), later in the journal and the commit messages. |
| **CoreGS 1.1 / 2.0 / 3.0** | Our renderers. 1.1: the first native Vulkan GS backend (fallback). 2.0: the hardware GS renderer, faithful default (TASK-027, clean room). 3.0: the modern pipeline hooked before the VU1, drawing the game's 3D natively (TASK-090, opt-in). |
| **GSdx, gt4-gs** | The PCSX2 GS in a separate process on Windows (decision 0070); not ported to Linux. |
| **pin** | A manifest in [`pins/`](../pins) (at the repository root; `docs/inputs/` until 2026-12-06, the name older records and the pins themselves still use) with the hashes an input must match; CMake, the launcher, the derivation scripts and the tests refuse inputs that differ. Written once by `scripts/pin_*.py` when an input is accepted, never edited. |
| **capsule, units, donor** | A capsule is a generated runtime overlay of the donor runtime (MIT ps2-web-recomp, `private/references/`); units are the translated EE C++ (`unit_XXXX.cpp`). |
| **tap, job record** | CoreGS 3.0's copy of what the VU1 emitted (GIF records) and of the GS memory each VU1 job sampled; the live layer pairs captured items with them. |
| **B-1, HSR, Tokyo** | The headless test scenes: licence test B-1 (scripted presses), and the owner's High Speed Ring and Tokyo R246 recordings (`private/*.rec`). |
