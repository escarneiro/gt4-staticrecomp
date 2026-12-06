# Active Architecture — Native Windows with PS2 Subsystems

**Update 2026-10-15 (slices 151-153):** VU1 microcode now runs as AOT C++ from
`tools/vu_recomp` (102 entries, interpreter kept as counted fallback); GS work is
submitted asynchronously through a three-slot ring; frames are paced by one
high-resolution clock with rate-controlled audio. Active plan:
[OPTIMIZATION-PLAN](../runtime/OPTIMIZATION-PLAN.md). The table below records the donor as
adopted in slice 114; rows marked "now" give the current state.

2026-10-13, decision 0056 / slice 114. Evidence obtained from frozen code of donor
1b4808793a12c45125262fd2d5f50a9ec9f7c020 and local adapters.

## Confirmed

The program is a Windows x86-64 PE executable, compiled by clang-cl, linked
against a private static library of translated EE code. It does not load a
browser, a WebAssembly module, or a PCSX2 implementation. The EE is not
executed by a generic instruction interpreter: `dispatch.cpp:126–159`
dispatches to translated code and halts when code is missing. `generated/table.cpp`
from the private producer registers 326 EE units.

This does not eliminate subsystem emulation:

| Subsystem | Confirmed implementation in donor |
|---|---|
| IOP | `runtime/src/iop/cpu.cpp:61–74` fetches/decodes R3000 instructions; `iop/kernel.cpp:144–167` binds imports to HLE services |
| VU microprograms | `runtime/src/vu_micro.cpp:788–812` supports registered compiled VU1 microprograms, otherwise interprets. **Now:** VU1 programs are AOT (slice 151 overlay `scripts/vu1_aot_overlay.inc`); VU0 micro is still interpreted |
| VU0 macro operations | `recomp/codegen.cpp:389`, cases around 670–720 emit native C++ helpers with EE code; `Vcallms`/`Vcallmsr` enter separate micro execution |
| VU JIT | `runtime/src/vu_jit_web.cpp:18–30` returns mode 0 outside Emscripten; no Windows JIT is active |
| VU AOT Registration | Donor default is an empty weak registry (`vu_micro.cpp:978`). **Now:** the slice 151+ capsules register the generated table with identity checks |
| Kernel/hardware | Memory models, timers, interrupts, DMA, VIF, disc, SIF/IOP, IPU, SPU2, and memory card |
| GS | PS2 algorithms/memory preserved in batching and compute shaders; our adapter uses Vulkan directly. **Now:** asynchronous submission (slice 152, `GT4_GS_SYNC=1` restores synchronous) |

Therefore, the precise term is **native hybrid recompilation**. The fact that an
interpreter is compiled for x86-64 does not turn the code it interprets into
AOT. Calling the product native does not justify claiming an absence of
emulation or perfect fidelity of hardware models.

## Integration We Implemented

`scripts/prepare_external_vulkan.py` verifies donor sources before generating
the private GPU/GS/host adapter. `native/native_vulkan.cpp` executes Vulkan compute
and presents via Win32; `window.cpp` integrates keyboard/XInput and events.
`host_io.cpp` delivers 48kHz PCM to WinMM and translates controller input to in-game
buttons/analogs. The launcher verifies executable/shaders/inputs and protects the memory card.

The current graphics pipeline uses internal scale 1 and GS readout according to original rules.
The 16:9 viewport matches the original GT4 option for camera/HUD. This does not implement
4K internal resolution, 144 new frames per second, or decoupled physics.

## Separation of Bases

- MIT ps2-web-recomp: runtime and translator used in the current private producer.
- gt4-decomp: reference studied for metadata/decompilation; not our executable.
- PS2Recomp: reference studied; no GPL implementation imported or linked.
- PCSX2: historical comparison tool and source of Khronos headers;
  no PCSX2 emulation core is linked to the game.

## Unknown

Full EE/IOP/VU/GS/SPU2 fidelity, long-term stability, root cause of sluggishness,
input double-triggering, audio continuity, and physical XInput validation.
Performance work since slice 151 is tracked in `docs/history/upstream/TASKS.md`.
The owner separately authorized slice136's keyboard correction: arrows had been
sent as both D-pad and left-stick axes. Host merge now sends digital buttons/
pressures only, retaining XInput axes. Source/native regression controls qualify
this mapping delta, not its live GT4 menu/steering behavior.
This architecture analysis is neither a performance profile nor a fix.

## Proposed Native Scene Renderer

[Native Port Plan](ports/NATIVE-PORT-PLAN.md) describes game-level geometry/material/camera
extraction before PS2 packet generation, a first live-car forward renderer, then
race coverage and retirement of graphics/service models. It is a proposal, not
the current implementation. Initial performance goal: entry-level dedicated
Windows GPU, 1080p/60; exact hardware and measured feasibility remain open.
Retaining a legacy GS HUD or interpreter fallback does not meet the corresponding
full native claim. Content/script VMs are distinct from PS2 instruction emulation.
