# Guidelines: releases

How releases are made: [`html/release.html`](../html/release.html). These are the rules behind it. Where they came
from: [`history/linux/L4-APPIMAGE.md`](../history/linux/L4-APPIMAGE.md),
[`history/linux/L4-COMPAT.md`](../history/linux/L4-COMPAT.md),
[`history/linux/WINDOWS-CROSS.md`](../history/linux/WINDOWS-CROSS.md), decision 0069.

## Publishing

- **Scripts upload drafts only.** Publishing a draft, and every release decision, is the owner's. A release
  candidate is published as a pre-release and never marked Latest.
- **A published release is never changed** by the scripts: no replaced or removed file.
- A release ships game programs built from translated game code (decision 0069), and never anything read from a disc.
- Releases go to the fork only, never upstream.

## Reproducibility

- **The release is built from a commit**: `release.sh` refuses uncommitted changes to tracked files and tags `HEAD`.
- **Container versions match where they decide the output.** The compat container uses the same LLVM major as the
  machine that recorded the PGO profiles (profiles are version-specific), and the same glslang release as the
  Linux builds (16.6.0), so the CoreGS shaders come out the same. Any other library may differ.
- **Windows executables are pinned per version** (`pins/wincross-<version>-*.json`) at their first packaging; later
  packaging of the same version must reproduce them byte for byte.
- The games carry their own `atan2f` (`native/linux/libm_atan2f.cpp`), so they do not need the newest glibc symbol
  version; the compat games give the same frames as
  the Tumbleweed builds.

## Reach

- **File names say the system**: `GT4Recomp-<version>-linux-x86-64.AppImage` (up-to-date distributions),
  `-compat-x86-64.AppImage` (less up-to-date systems), `-win64.setup.exe` and `-win64.portable.zip`. Release notes
  say which Linux file is for which systems.

- An AppImage runs only on systems at least as new as the glibc it was built against. `appimage.sh` on Tumbleweed
  gives a rolling-distribution build; `compat-build.sh` builds in Ubuntu 24.04 (glibc 2.39), for Ubuntu 24.04, Debian
  13, Linux Mint 22, Fedora 40 and newer. Say in the release notes which one a release ships.
- The Vulkan loader, GPU drivers, sound server and glibc come from the player's system; everything else is in the
  image.

## Build machine notes

- linuxdeploy's bundled `strip` is older than current binaries: the AppImage build sets `NO_STRIP=true`.
- appimagetool fetches its runtime on every build and can stall: `appimage.sh` downloads `runtime-x86_64` once, with
  a time limit and retries, into `private/tooling/appimage/`.
- WebKitGTK's helper programs live in `/usr/libexec/libwebkit2gtk-4_1-0` on openSUSE, where the bundler does not look;
  `appimage.sh` copies that folder into the image at the same path.
