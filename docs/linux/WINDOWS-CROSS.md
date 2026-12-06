# TASK-074: Windows builds cross-compiled on Linux (games, launcher, setup program, portable zip)

Started as a test build (2026-11-23: does the Windows code of this branch compile and start under wine); since 2026-12-02
it also makes the fork's **Windows release packages**, the same files as the upstream release:
`GT4Recomp-Setup-<version>.exe` and `GT4Recomp-<version>-portable.zip` (owner's choice: added to the fork's published
v1.3.0-rc15 beside the Linux AppImages).

Limits, still true: the CRT and SDK come from xwin, not Visual Studio; the executables never equal an upstream release pin
(they get their own, `docs/inputs/wincross-<version>-*.json`); the games are plain Release (no PGO); the port's `main.cpp`
is the slice191 one (`GT4_WINDOWS_CROSS_TEST`, below); wine is not Windows (decision 0076's responsiveness timer, XInput,
WebView2 and driver behaviour are not tested by it).

## Release recipe (2026-12-02)

```
scripts/windows-cross/tooling.sh                      # once: every tool under private/windows-cross-build/tooling (xwin licence)
scripts/windows-cross/prepare-inputs.sh               # the Windows port; every private/deps input checked against its pin
scripts/windows-cross/build.sh ee v200   && scripts/windows-cross/build.sh game v200
scripts/windows-cross/build.sh ee spec2  && scripts/windows-cross/build.sh game spec2
GT4_RELEASE_LABEL=rc15 scripts/windows-cross/launcher.sh installer
GT4_RELEASE_LABEL=rc15 scripts/windows-cross/launcher.sh portable
scripts/windows-cross/package.sh 1.3.0-rc15           # private/windows-cross-build/dist; writes or checks the wincross pins
scripts/windows-cross/release.sh v1.3.0-rc15          # uploads to the fork release (+ docs/release-notes/windows/)
```

- **Tools** (`tooling.sh`): xwin 0.10.0 splat (MSVC CRT 14.44, SDK 10.0.26100); `msvc-redist/` = vcruntime140.dll,
  msvcp140.dll, msvcp140_atomic_wait.dll from Microsoft's `Microsoft.VC.14.44.17.14.CRT.Redist.X64.base` package of the
  same VS manifest (SHA-256 checked against the manifest), the DLLs `make_distribution.py` ships beside the games; SDL3
  3.4.18 (pins of slice210); Vulkan import library; rustup (stable, `x86_64-pc-windows-msvc`) in `private/windows-cross-build/tooling/rust`;
  the WebView2 Evergreen bootstrapper; makensis 3.09 in the docker image `gt4recomp-nsis:ubuntu24.04`.
- **Launcher** (`launcher.sh`): `cargo tauri build --no-bundle --target x86_64-pc-windows-msvc`, with lld-link, clang-cl
  and llvm-rc against the xwin sysroot, the path remapping of `build-release.ps1` and its scan for build paths. Cargo
  feature **`no-self-update`** (owner, 2026-12-02): the fork's builds never ask for, offer or install a launcher version
  (the update stream reads the upstream repository); gt4-gs updates stay. Static CRT, as the upstream launcher.
- **Packages** (`package.sh`): `make_distribution.py` (game folder: gt4.exe, gt4-spec2.exe, the nine CoreGS 1.1 shaders,
  SDL3, the CRT DLLs, licences, MANIFEST.json), `make_portable_zip.py`, and `installer/gt4recomp.nsi` unchanged. The portable
  zip has exactly the file names of the upstream rc15 zip.
- **Release** (`release.sh`): uploads the two packages with one `.sha256` file each; on a published release it never
  replaces an asset (and leaves `SHA256SUMS`, which lists the AppImage, alone); appends the notes section after a marker.

### Results (2026-12-02, commit 082dffb8, clang 23, wine 11.21 Staging, RX 6600 RADV)

| Check | Result | Label |
|---|---|---|
| Inputs of both targets | all equal their pins (port main.cpp = slice191) | Confirmed |
| gt4.exe / gt4-spec2.exe | `67423ee1...` / `5dbed7fd...` (pins `docs/inputs/wincross-1.3.0-rc15-*.json`) | Confirmed |
| GT4Recomp.exe | installer and portable builds, no build path; imports no vcruntime (static CRT) | Confirmed |
| Portable zip | same 27 names as upstream's rc15 zip | Confirmed |
| v2.00 from the unpacked zip, headless, 60 s under wine | IOPRP300 reboot, 31,800 VBlanks, CoreGS 2.0 draws on the GPU, no halt | Confirmed |
| Spec II from the unpacked zip, headless, 60 s under wine | DNAS310 reboot (LOADFILE 3100), IRX loads, no halt | Confirmed |
| Portable launcher under wine | starts as `1.3.0-rc15 (Portable build)`; stops at its own "WebView2 missing" message (no WebView2 in wine) | Confirmed |
| Launcher tests (Linux) | 779 pass, 14 fail (the known Linux failures; 778/14 before), update tests pass with `no-self-update` and `appimage` | Confirmed |
| On a Windows PC (setup, launcher window, play) | not done | Unknown |

## The 2026-11-23 test build

## Toolchain

- clang-cl and lld-link of the system LLVM (23 here), with `llvm-rc-23`, `llvm-mt-23`, `llvm-lib-23`:
  `scripts/windows-cross/clang-cl-xwin.cmake` (`GT4_XWIN_SYSROOT`, `GT4_LLVM_SUFFIX=-23`). Release only: xwin has no debug CRT.
- MSVC CRT and Windows SDK 10.0.26100: `xwin` 0.10.0 (`cargo install xwin --locked --root private/tooling/xwin-bin`), then
  `xwin --accept-license --arch x86_64 --cache-dir private/tooling/xwin-cache splat --output private/tooling/msvc-sysroot`
  (the person running it accepts the Microsoft licence; 631 MB).
- SDL3 3.4.18: the two packages of `docs/inputs/slice210-sdl3.json`, downloaded from the SDL release, unpacked to
  `private/tooling/sdl3-3.4.18` (`devel/`, `runtime/`); the three pinned files match.
- Vulkan: `private/tooling/vulkan-sdk-cross`, `Include/` = links to the system `vulkan/` and `vk_video/` headers,
  `Lib/vulkan-1.lib` = `llvm-dlltool` import library from the `vk*` exports of the system loader. The donor backend's
  headers come from the same folder (`GT4_VULKAN_HEADERS`, new; the default path is unchanged).
- CoreGS 2.0 shaders: the system glslangValidator with its own hash as the pin, as the Linux build.

## Inputs (`scripts/windows-cross/prepare-inputs.sh`)

Each folder of `scripts/coregs2_bench/game/configure.cmd` (v2.00) is made under its own `private/` name, checked against
its pin, and never overwritten:

| Folder | From | Check |
|---|---|---|
| `slice200-port` | `prepare_external_vulkan.py --gs-stream-hooks`, CRLF | gpu.cpp, gpu.hpp, gs.cpp = slice262 manifest; **main.cpp = slice191** (see below) |
| `slice153-pacing-shaders` | `linux074-shaders` | 9/9 = slice262 manifest |
| `slice262-frame-cost-runtime` | `linux074-frame-cost-runtime`, receipt as CRLF | 7/7 sources and the receipt |
| `slice376-frame-render-license-guard-runtime` | `linux074-frameskip-guard-runtime` | 3/3 sources and the receipt |
| `slice200-memcard-runtime`, `slice365-ipu-fast-runtime`, `slice396-spu2-runtime` | `prepare_memcard_flush.py`, `prepare_ipu_fast.py`, `prepare_spu2_runtime.py` | slice408 pins |
| `slice409-usb-runtime` | `linux074-usb-runtime` | slice409 pin |
| `slice397-vu1-gen`, `slice394-v200-vu0-gen`, `slice160-vu0-image` | `linux074-vu1-gen`, `-vu0-gen`, `-vu0-image` | slice408 pins |

**The port's main.cpp.** The slice200 port's `main.cpp` (TASK-059: `--portable-check` and the windowless exit flush) was
edited by hand on the owner's machine; that edit is not in this repository, so its pin cannot be reproduced. The
derivation gives the slice191 `main.cpp` exactly (the file it was edited from). `GT4_WINDOWS_CROSS_TEST=ON` (new, off by
default) lets the port's `main.cpp` equal the slice191 pin, and says so at configure time; every other input keeps its
pin. So this build has no `--portable-check`, and without a window it does not flush the card at exit (the window path
does, in `window.cpp`).

The VU1 corpus (`slice155-vu1-full-corpus`) only feeds an optional CTest differential and is left out.

## Build and run (paths since 2026-12-06)

Needs `private/deps` with its Spec II inputs (`scripts/linux/bootstrap.sh`, `scripts/linux/spec2-inputs.sh`) and
`tooling.sh` once.

```
scripts/windows-cross/prepare-inputs.sh
scripts/windows-cross/build.sh ee v200   && scripts/windows-cross/build.sh game v200    # build/gt4vulkan.exe
scripts/windows-cross/build.sh ee spec2  && scripts/windows-cross/build.sh game spec2   # spec2-build/gt4vulkan-spec2.exe

# The game loads SDL3.dll and shaders/ from its own folder: links, not copies.
W=private/windows-cross-build
for b in build spec2-build; do
    ln -sfn ../tooling/sdl3-3.4.18/runtime/SDL3.dll $W/$b/SDL3.dll
    ln -sfn ../../deps/shaders $W/$b/shaders
done

export WINEPREFIX=$PWD/$W/wine      # its own prefix, never ~/.wine (made by the first wine run)
w() { winepath -w "$1"; }
cp private/my-card.ps2 /tmp/wine-card.ps2      # optional: the game writes to the card it is given

GT4_FORCE_480P=1 GT4_FORCE_WIDESCREEN=1 GT4_DISPLAY_ASPECT=auto GT4_PRESENT_MODE=fifo \
GT4_RENDERER=hw GT4_HW_CORE=2 GT4_HW_SCALE=3 GT4_FRAME_SKIP=1 \
wine $W/build/gt4vulkan.exe "$(w private/deps/ee-producer/SCUS_973.28.elf)" \
    --window --ntsc --disc "$(w <GT4 v2.00 disc>)" --memcard "$(w /tmp/wine-card.ps2)"
```

Spec II: `$W/spec2-build/gt4vulkan-spec2.exe`, the ELF `private/deps/spec2/elf/SCUS_974.36` and the Spec II disc.
Without `--window` and with `--frames <n>` the game runs headless and stops after n frames; frame dumps
(`GT4_HW_DUMP_DIR=frames`, `GT4_HW_DUMP_EVERY`, `GT4_HW_DUMP_FROM`) need the `frames` folder to exist (Windows paths).

Checked 2026-12-06 (commit aa11cb39, wine 11.21 Staging, RX 6600 RADV through winevulkan): both games headless for 3,600
frames, no halt; v2.00 plays the intro movie, Spec II reaches the language menu.

## Results (2026-11-23, wine 11.21 Staging, RX 6600 RADV through winevulkan)

- The EE library (326 units) and `gt4vulkan.exe` (`72db3a51...`) compile and link with no error.
- Without a window: boots through the IOPRP300 reboot and the IRX modules; the frame skip hook counts every frame
  (31,197 in 60 s).
- With a window, CoreGS 2.0 at 2x: the window, pacing, responsiveness timer, cursor auto-hide, CORE2 renderer and the GS
  worker start; it runs until stopped. Wine reports the swapchain "suboptimal at the same size" (2560x1080) about every
  frame; the game keeps it and goes on (wine behaviour, Hypothesis).
- Not done: Spec II, the CTest fixtures under wine, a session played by a person, the launcher and installer.

## Paths since 2026-12-06

`private/` was reorganised (`docs/README.md` glossary). The Windows games now build from the Linux inputs in
`private/deps` directly; everything else of the Windows cross build lives in `private/windows-cross-build/`:

```
private/windows-cross-build/
  port/                    the Windows port: the --gs-stream-hooks derivation as CRLF, main.cpp the slice191 one
                           (prepare-inputs.sh; the only input deps does not hold)
  tooling/                 tooling.sh: msvc-sysroot, msvc-redist, xwin-*, rust, sdl3-3.4.18, vulkan-sdk-cross, webview2
  ee-build/ build/ spec2-ee-build/ spec2-build/   build.sh
  launcher-target/ launcher-target-portable/      launcher.sh
  dist/                                           package.sh (release.sh uploads from here)
  wine/                                           WINEPREFIX for wine tests
```

`native/CMakeLists.txt` used to recognise the port, shaders, runtime capsules and license guard by their folder name
under `private/` (`slice200-port`, `slice153-pacing-shaders`, `slice262-frame-cost-runtime`,
`slice276-spec2-iop-runtime`, `slice376-frame-render-license-guard-runtime`): the name chooses the pin file, the
expected file list and the features. It now also takes that name as a setting (`GT4_PORT_PIN`, `GT4_SHADER_PIN`,
`GT4_PERF_RUNTIME_PIN`, `GT4_LICENSE_GUARD_PIN`), so `build.sh` passes the deps folders with their pin names; without
the settings the folder name is used, as before. Every content check is the same. The runtime capsule receipts are
pinned as CRLF; with `GT4_WINDOWS_CROSS_TEST` the build compares the CRLF form of the LF receipt in deps.
`prepare-inputs.sh` makes the port and checks every deps input against the Windows pins; `make_distribution.py` takes
`--sdl3-dir` and `--shaders`. The Tauri CLI and the AppImage runtime stay in `private/tooling` (the Linux AppImage uses
them too). The pins of 1.3.0-rc15 name the old paths; their check compares only sizes and hashes.
