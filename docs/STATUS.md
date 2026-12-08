# Status of the fork

Living document: where the fork stands and what is open. Updated at the end of each task; the detail of each item is in
the linked record. Upstream's own status (Windows, up to the fork point) is [`history/upstream/STATUS.md`](history/upstream/STATUS.md).

Last updated: 2026-12-06.

## Released

**GT4Recomp 1.3.0-rc15 (Linux and Windows)**, the previous pre-release on the fork (`v1.3.0-rc15`, 2026-11-27): the Linux AppImage
(both games, CoreGS 2.0) and Windows setup and portable packages cross-compiled on Linux
([`release-notes/linux/1.3.0-rc15.md`](release-notes/linux/1.3.0-rc15.md),
[`release-notes/windows/1.3.0-rc15.md`](release-notes/windows/1.3.0-rc15.md)). The Windows packages were tested under
wine only.

**GT4Recomp 1.3.1-rc1 (Linux and Windows)**, the newest pre-release on the fork (`v1.3.1-rc1`, 2026-12-06, branch
`release/1.3.1`): the `linux` AppImage (up-to-date distributions) and the `compat` AppImage (less up-to-date systems),
both games PGO-built on sessions the owner played, and the Windows `win64` setup program and portable zip
([`release-notes/linux/1.3.1-rc1.md`](release-notes/linux/1.3.1-rc1.md),
[`release-notes/windows/1.3.1-rc1.md`](release-notes/windows/1.3.1-rc1.md)). Checked against the rc15 games: identical
B-1 race and Spec II boot. The Windows packages were tested under wine only.

## TASK-074: Linux port (done for 1.3.0-rc15)

GT4 v2.00 and Spec II play natively on Linux with CoreGS 2.0: SDL3 window, sound, pads (DualShock 4 tested), the
racing wheel (Logitech G29 with force feedback), crash-safe memory cards, the game patches, frame skip, the SPU2 and
IPU capsules, PGO builds, direct start from `game.ini`, the Tauri launcher and an AppImage. Records:
[`history/linux/`](history/linux) (plan, L1, L2, L4).

Open:
- A build for older distributions (Ubuntu 24.04, [`history/linux/L4-COMPAT.md`](history/linux/L4-COMPAT.md)) has a working recipe; it
  was never released and its outputs are no longer kept.
- The Linux launcher still fails 14 of its tests (platform stubs).
- The Windows packages have never run on real Windows.

## TASK-090: CoreGS 3.0 on Linux (in progress, branch `task/090-linux`)

Record: `docs/linux/L5-COREGS3.md`, deleted on 2026-12-07 (`git show 1fbd6bf5:docs/linux/L5-COREGS3.md`); later work is in the journal and the commit messages. Milestones A (builds and passes its checks) and B (see what
upstream sees) are done; C0 (the whole track drawn natively) is in progress.

Where it stands (headless, against CoreGS 2.0 on the owner's recordings):
- High Speed Ring and Tokyo R246 races draw the whole course and the cars natively, mean difference to CoreGS 2.0
  about 12-25 per frame (identical frames score 0).
- The background build takes about 13 ms per frame, so every displayed frame gets a fresh build.
- Opponent cars follow the current frame's positions.

Open, roughly by visibility:
- at race starts with every car in view the layer is still heavy: the GS worker is the bottleneck (headless start
  53.8 VBlanks/s, was 40.3 on 2026-12-06; CoreGS 2.0 alone about 158); the background build about 22 ms wall per frame
  there; the flicker when the 60 FPS mode leaves frames out is fixed;
- the player's rear window: fixed 2026-12-07 (the car pairing gave the glass's alpha-only pass the colour pass's
  streams); the glass is still somewhat darker than CoreGS 2.0, and the window base item draws where the GS does not;
- the owner's car bugs (2026-12-07): the GT-R's black body and the 350z's miniature car and transparent hood are fixed
  (car position runs, uploaded car matrices) and the 350z's white rear-window slab (car 0x0080 items take their emitted
  colour); the E55's black rear window and sky band (not in the replay frames) and its frame 4750 (+2% since the slab
  fix) are open;
- white tail and brake lights (the lamp glow's ALPHA 0x48 was refused) and the S4's white wheels and mirrors
  (unmodelled car programs 0x0960/0x0748): fixed 2026-12-07; the headlight flares are not drawn (the flares pass is
  hidden with the 3D);
- the hood camera's grey slab (the car's own ADC triangles): fixed 2026-12-07; the pace car's wheels (block pattern)
  open;
- `hw_cache_equals_writeback` fails about 1 run in 12 (CoreGS 2.0 CTest, not followed);
- Citta di Aria's course was invisible (program 0x0B48 excluded): fixed 2026-12-07; Tokyo still excludes 0x10A8 and
  Tsukuba 0x0E60/0x0B28 (smaller missing scenery);
- wrong paint on some opponent cars (for example a white RS200 drawn yellow and green);
- after the finish, the 3D layer is drawn over the result screens;
- two frames of the previous shot after each pre-race camera cut;
- the player's rear window (car reflection), and an occasional white player car in the intro close-up;
- the garbled Magneti Marelli banner, the bridge beam's lettering, the fence mesh darker than CoreGS 2.0;
- depth-written blended layers that overlap themselves (not measured);
- milestone C: C1 synthetic raster tests done (2026-12-06; without pixel interlock 4 of 8 scenes fail: overlapping
  draws unordered); C2 opaque items through a native colour attachment, opt-in `GT4_COREGS3_ATTACH=1` (2026-12-06:
  9 of 9 scenes without the interlock, real frames within noise, speed unchanged); C3-C5 done (2026-12-07: routes counted,
  cutouts and exact blends/masks on the attachment, 69% of ranges there; the `0x44`/`0x58` blends and DATE need a
  destination read; about 3% slower on the RX 6600, stays opt-in);
- milestones D-F: independence from the VU1 tap, the real VU1/GS skip, caches.

The branch is pushed to the fork (`fork/task/090-linux`) when the owner asks.

## Repository upkeep

- `private/` holds `deps/` (every input derived from the disc, made by `scripts/linux/bootstrap.sh`), `build/` and
  `build-ref/`, and `evidence/` ([`AGENTS.md`](../AGENTS.md) "Repository layout"); it is kept small with
  `scripts/dev/private_tidy.py`.
- The fork does not follow upstream (owner, 2026-12-06): anything wanted from upstream is cloned into a sandbox and
  copied by hand (AGENTS.md, "Upstream").
- The documentation: user and developer pages in [`index.html`](index.html) and [`html/`](html), the Markdown map in
  [`README.md`](README.md); the 2026-12-05 reorganisation is reproducible with
  `scripts/dev/docs_reorg/`.
