# Guidelines: one code base, Linux and Windows

Rules for changes that touch both systems. The general code rules are in [`AGENTS.md`](../../AGENTS.md), "Code and
evidence". Where these rules came from: [`history/linux/`](../history/linux) (HOST-BUILD, L1-GAME-LIBRARY, L1-VULKAN,
L2-PERFORMANCE, WINDOWS-CROSS).

## Source code

- **The Windows compiler sees the same code as before.** Linux code sits behind `#ifndef _WIN32` (or `#ifdef
  _WIN32` around the Windows original) or in `cmake/Linux*.cmake`. Windows builds are `native/CMakeLists.txt`; never
  make it read a Linux CMake file.
- **POSIX stand-ins go in `native/host_compat.hpp`** (`_putenv_s`, `fopen_s`, `tmpfile_s`,
  `GetEnvironmentVariableA`, `DWORD`). It defines nothing on Windows. Keep Windows semantics: an empty `_putenv_s`
  value removes the variable.
- **Paths are the host's own.** Linux paths are bytes: read them with `getenv`, not wide-character APIs. A backslash is
  an ordinary file-name character on Linux, so path checks use the host's separator rules (decision 0075 checks run
  with POSIX paths on Linux). Open: a portable folder made on Windows stores `ISOs\gt4.iso`, which Linux reads as one
  name; moving portable folders between systems needs a defined rule first.
- **Timing and CPU**: TSC through `<cpuid.h>`/`__rdtsc` and `CLOCK_MONOTONIC`, thread time through
  `CLOCK_THREAD_CPUTIME_ID`; sleeps with `std::this_thread::sleep_for` instead of waitable timers.
- **Vulkan on Linux** loads `libvulkan.so.1` with `dlopen`; X11 and Wayland surface entry points are each optional.

## Recipes and receipts

- **Two recipes, never mixed.** The qualified Windows producer recipe (`verify_toolchain`,
  `QUALIFIED_OBJECT_INVENTORY`, `library.json`) never accepts a Linux receipt; the Linux recipe
  (`verify_linux_toolchain`) writes only `linux-library.json`. The generated-source gate is the same on both.
- **Line endings are part of the inputs.** The donor is checked out with `core.autocrlf=true` because its pins were
  taken on Windows. The Windows port is CRLF text, and the cross build compares runtime capsule receipts in CRLF form.
  Never convert a pinned text file. Files with mixed endings are listed in AGENTS.md, "Gotchas".
- **Linux outputs are compared with the Windows pins**, never repinned: a Linux-derived capsule, VU table, shader set
  or unit inventory must match the existing pin byte for byte. When it cannot (a deliberate change), it gets its own
  new pin.

## Pinned donor code

- The donor's GS shaders (`gs.wgsl`) and runtime sources are pinned. A behaviour fix there (for example the RADV
  blend rounding seen against the CPU rasterizer, at most 3 per channel) is a separate reviewed step, with a fixture
  that shows the difference first.
- Driver bugs in our own shaders are worked around in the shader so every driver computes the same value (the RADV
  push-constant array, `hw_tone_strips.comp`), and recorded in AGENTS.md, "Gotchas".

## Checking

- Every change that can affect Windows is built with the cross build (`scripts/windows-cross/build.sh`) before it is
  committed; wine shows that the games still boot, not that Windows-only parts work.
- Frame identity: the same headless run on the reference and the candidate, compared frame by frame (CoreGS 2.0 at
  1x; 3x is not deterministic on Linux).
