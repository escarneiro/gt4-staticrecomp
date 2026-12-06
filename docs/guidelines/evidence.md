# Guidelines: evidence and claims

What a check proves, and what it does not. The labels (Confirmed / High confidence / Hypothesis / Unknown) and the
basic code rules are in [`AGENTS.md`](../../AGENTS.md), "Code and evidence". Where these came from:
[`history/lessons/`](../history/lessons) (slices 110-114) and
[`history/project/requirements.md`](../history/project/requirements.md) (2026-10-13).

## Three kinds of check

- **Hashes** say exactly what ran: which inputs, which build.
- **Before/after captures and logs** say what an action changed (an input reached the game, a card was written).
- **A contract test** against an independent reference says whether the behaviour is right. Two engines that share
  code are not independent of each other.

State which kind a claim rests on. One kind does not stand in for another.

## Things that look like proof and are not

- **Exit code 0.** A runtime can exit cleanly after it met untranslated code. Check why it stopped and how far it got.
- **Reaching a screen.** A menu or a car on screen shows execution got there, not that a race works or that the pixels
  match a PS2.
- **Displaying a CPU-drawn frame with Vulkan** is not a Vulkan renderer. A GPU path is shown by comparing the memory the
  GPU wrote with an independent CPU render, with the CPU rasterizer off.
- **Tests without the device.** Mapping tests do not prove a controller vibrated; a generated WAV does not prove
  anyone heard it. Name what was not exercised.
- **Rebuilding the host** around a prebuilt game library is not regenerating the game from a disc. Say which one a
  result used.
- **A smaller test count** needs a reason (tests archived with the code they tested), never silence.

## Words and concerns to keep apart

- **"Native"** says where the executable and the translated code run. It does not make every subsystem native: the
  IOP, parts of the vector units and the hardware models are still interpreted or modelled. Never claim zero
  emulation.
- **Aspect ratio, resolution and cadence are separate.** A 16:9 picture needs the game's own 16:9 setting (camera and
  HUD), not a stretched 4:3 image. 480p and 1080i are output modes, not the size the game draws at.
- **High refresh rates** must keep the game at 100% speed with the simulation decoupled from drawing. Repeating frames
  or raising the guest clock does not count.
- **No stand-ins.** Never replace the game's output with replays or prepared frames; never fall back silently.

## Manual tests

- Use a private copy of the memory card, and keep a copy from before each run, so state changes can be inspected or
  undone.
- The session lock belongs to the process that writes the card, not to the launcher.
