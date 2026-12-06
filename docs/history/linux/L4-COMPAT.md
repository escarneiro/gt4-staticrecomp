# TASK-074 L4: the Linux release for older distributions (Ubuntu 24.04 and newer)

The AppImage built on Tumbleweed (`docs/history/linux/L4-APPIMAGE.md`) needs glibc 2.39 (launcher) and 2.43 (games), so it does
not run on Ubuntu 24.04 LTS, Debian 13, Linux Mint 22 or Fedora 40-43. `scripts/linux/compat-build.sh` builds the
launcher and both games in an **Ubuntu 24.04 container** (glibc 2.39) from the same inputs, so the AppImage runs on
Ubuntu 24.04 and every distribution at least as new. The games give the same frames as the Tumbleweed builds.

```
scripts/linux/compat-build.sh image      # once: docker image gt4recomp-compat:ubuntu24.04 (about 5 minutes)
scripts/linux/compat-build.sh games      # both games, PGO + ThinLTO from private/linux074{,-spec2}-pgo/game.profdata
GT4_RELEASE_LABEL=rc15 scripts/linux/compat-build.sh appimage
                                         # private/linux074-compat-appimage/GT4Recomp-<version>-x86_64.AppImage
scripts/linux/compat-build.sh shell      # a shell in the container, for checks
```

| Folder | What |
|---|---|
| `private/linux074-compat-build`, `linux074-compat-spec2-build` | the games built in the container |
| `private/linux074-compat-target` | the launcher's cargo folder |
| `private/linux074-compat-appimage` | the AppImage and its `.sha256` |
| `private/linux074-compat/home` | the container's HOME: cargo registry, Tauri CLI, linuxdeploy |

`games` copies every `GT4_*` setting from the Tumbleweed PGO builds' CMake caches (`private/linux074-pgo-build`,
`linux074-spec2-pgo-build`): the same translated units, capsules, VU tables, shaders and pins, checked by CMake as
before. Only the programs are replaced by the container's: clang 23, Python 3.12 venv with pycdlib, glslang. The tree is
mounted at its own path, so those settings stay valid. `GT4_COMPAT_PLAIN=1` builds plain Release games instead.

## The container (`scripts/linux/compat/Dockerfile`)

Ubuntu 24.04 with the versions of the Tumbleweed builds where they decide the output:

| Part | Version | Why |
|---|---|---|
| clang, lld, llvm | 23.1.6 (apt.llvm.org) | the PGO profiles are LLVM 23 profiles (Tumbleweed: clang 23.1.4) |
| glslang | 16.6.0, built from its tag | the CoreGS shaders must come out the same |
| Vulkan-Headers | 1.4.363 | as Tumbleweed |
| SDL | 3.4.20, built from its tag | 24.04 has no SDL3; bundled in `game/lib` |
| WebKitGTK 4.1, GTK 3 | Ubuntu 24.04's (WebKitGTK 2.52.6) | bundled by linuxdeploy |
| Rust | stable (rustup) | the launcher |

The glslang pin (`GT4_HW_GLSLANG_SHA256`) is the container binary's hash; the shaders it produces are compared with the
Tumbleweed ones below.

## atan2f: the game's own copy

The VU EFU instructions EATANxy and EATANxz (donor `vu_ops.hpp`, `vu_micro.cpp`) call the C library's `atan2f`, so
their results depend on the system the game runs on. glibc 2.43 switched to CORE-MATH's correctly rounded `atan2f`;
older glibc does not round correctly. `scripts/linux/compat/atan2f_probe.c` evaluates `atan2f` on 2^27 fixed inputs
(half random finite bit patterns, half values of game size):

| System / build | Digest | Inputs differing from Tumbleweed |
|---|---|---|
| Tumbleweed, glibc 2.43 (`atan2f@GLIBC_2.43`) | `759e481f5ec5c7a6` | reference |
| Tumbleweed, program linked on 24.04 (`atan2f@GLIBC_2.2.5`) | `759e481f5ec5c7a6` | 0 (the old symbol is the new code) |
| Ubuntu 24.04, glibc 2.39 | `30b3d7c2149d907c` | **25,864,734 (19%)**, one unit in the last place, mostly near ±π/2 |
| Ubuntu 24.04, with `native/linux/libm_atan2f.cpp` | `759e481f5ec5c7a6` | **0** |

So the Linux game programs now define `atan2f` themselves (`native/linux/libm_atan2f.cpp`, compiled with
`-ffp-contract=off`): CORE-MATH's file unchanged in `native/linux/third_party/core_math_atan2f.c` (MIT, NOTICE.md;
SHA-256 `13f6f7be...80bf7`), compiled as C++ with C linkage. The executable's definition wins at link time, so the
game's `atan2f` never reaches the system libm (`nm`: `T atan2f`; no `atan2f` import). It applies to every Linux
game build, Tumbleweed too, where it gives the results glibc 2.43 already gives. Windows is unchanged (the file is in
the Linux CMake only).

## Checks (2026-11-29)

| Check | Result | Label |
|---|---|---|
| Image | builds from `ubuntu:24.04`; clang 23.1.6, glslang 16.6.0, glibc 2.39 | Confirmed |
| Games build | v2.00 and Spec II, PGO + ThinLTO from the rc15 profiles, all CMake input pins pass | Confirmed |
| glibc needed by the games | at most GLIBC_2.38 (was 2.43) | Confirmed |
| CoreGS shaders (`hw_gs/shaders/*.spv`) | **38 of 38 byte-identical** to the Tumbleweed PGO build | Confirmed |
| Frames, v2.00, headless CoreGS 2.0 1x, every 250th of 4,000 | **16 of 16 byte-identical** to the Tumbleweed PGO build (16 distinct images); the same 19,661,277,185 EE cycles | Confirmed |
| Frames, Spec II, every 300th of 9,600 | **32 of 32 byte-identical** (14 distinct images); the same 47,185,938,008 EE cycles | Confirmed |
| AppImage, highest glibc in any program or library | GLIBC_2.39 (the launcher); bundled libraries at most 2.38 | Confirmed |
| Clean `ubuntu:24.04` container + Xvfb + Mesa | no missing library; `gt4 --help` runs on glibc 2.39; the launcher draws its first screen (399 ms) | Confirmed |
| Tumbleweed desktop | the launcher draws its first screen (520 ms), finds the RX 6600 | Confirmed |
| Playing a race on Ubuntu 24.04 | not tested (no 24.04 machine with a GPU here) | Unknown |

The frame runs used the container-built games on this machine (RADV), against the Tumbleweed builds, so they check
the compiler and the libraries; with `atan2f` inside the game, the remaining runtime difference on 24.04 is the
system's other libraries (Vulkan driver, sound, SDL back ends), as for any distribution.

What the system must provide, as on any desktop: glibc 2.39+, the Vulkan loader and driver, and the libraries
linuxdeploy leaves out on purpose: fontconfig, FreeType, HarfBuzz, FriBidi, libGLESv2/libEGL (Mesa). A bare server
container lacks them; Ubuntu Desktop has them.

## Notes

- linuxdeploy runs inside the container without FUSE (`APPIMAGE_EXTRACT_AND_RUN=1`).
- The frame dumps of `GT4_HW_DUMP_DIR` are named `<dir>\frame_NNNNN.ppm` on Linux (a Windows path separator in
  `native/hw_gs/hw_gs_stream_sink.cpp`): they land beside the folder, not in it. Not changed here.
- The launcher log still prints the Windows "WebView2 runtime" lines on Linux (cosmetic).

## Paths since 2026-12-06

`compat/inside.sh games` configures each game from the CMake initial caches of `private/deps` (`linux.cmake`,
`linux-spec2.cmake`) with the container's compilers, Python and glslang given after them, and the PGO profiles of
`private/release/{gt4,spec2}-pgo`. Outputs and the container's HOME are under `private/release/compat/` (`gt4-build`,
`spec2-build`, `appimage`, `target`, `home`).
