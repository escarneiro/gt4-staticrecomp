#!/usr/bin/env bash
# TASK-074: start the Linux build of GT4 v2.00 (or Spec II) with the settings the Windows launcher passes by default
# (launcher/crates/gt4l-core/src/launch.rs: add_common and coregs20_environment), until a Linux launcher exists.
#
# Usage: scripts/linux/play.sh <disc image> <memory card file> [game arguments...]
#
# Environment (each optional):
#   GT4_LINUX_GAME      gt4 (default: GT4 v2.00) or spec2 (Spec II, docs/linux/L2-SPEC2.md)
#   GT4_LINUX_BUILD     build folder holding gt4_linux_window (default: the game's PGO and ThinLTO build of
#                       scripts/linux/pgo-build.sh, else its plain build: private/linux074-pgo-build or
#                       linux074-release-build for gt4, private/linux074-spec2-pgo-build or linux074-spec2-build for spec2)
#   GT4_LINUX_ELF       the game executable (default: private/linux074-ee-producer/SCUS_973.28.elf for gt4,
#                       private/linux074-spec2-elf/SCUS_974.36 for spec2)
#   GT4_LINUX_RENDERER  coregs2 (default) or coregs1 (the native Vulkan backend)
#   GT4_HW_SCALE        CoreGS 2.0 internal resolution multiplier, 1..12 (default 3)
#   GT4_LINUX_FXAA      1 (default) or 0; 0 by default with GT4_COREGS3=present (the HUD split refuses FXAA)
#   GT4_LINUX_FRAME_RATE  CoreGS 2.0 races: 60 (default, frames left out only when behind), 30 or off; the frame skip
#                       needs a build with the slice376 guard capsule (docs/linux/L2-FRAME-SKIP.md)
#   GT4_WHEEL_FILE      a wheel.toml with enabled = true: the racing wheel drives the virtual Driving Force Pro
#                       (docs/features/WHEEL-NATIVE-DFP.md; the build needs -DGT4_LINUX_USB_RUNTIME)
# Any other GT4_* variable already set (GT4_FULLSCREEN=1, GT4_OUTPUT_SIZE=2560x1080, GT4_PRESENT_MODE=mailbox,
# GT4_TRIGGER_FULL_RANGE=0, GT4_CAMERA_360=0, ...) is passed on unchanged.
set -euo pipefail

if [[ $# -lt 2 ]]; then
    echo "Usage: scripts/linux/play.sh <disc image> <memory card file> [game arguments...]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
disc=$1
card=$2
shift 2
case ${GT4_LINUX_GAME:-gt4} in
    gt4)   optimised=linux074-pgo-build; plain=linux074-release-build
           default_elf=$root/private/linux074-ee-producer/SCUS_973.28.elf ;;
    spec2) optimised=linux074-spec2-pgo-build; plain=linux074-spec2-build
           default_elf=$root/private/linux074-spec2-elf/SCUS_974.36 ;;
    *)     echo "GT4_LINUX_GAME must be gt4 or spec2" >&2; exit 2 ;;
esac
build=${GT4_LINUX_BUILD:-$root/private/$optimised}
[[ -n ${GT4_LINUX_BUILD:-} || -x $build/gt4_linux_window ]] || build=$root/private/$plain
elf=${GT4_LINUX_ELF:-$default_elf}

# The launcher's fixed settings: races at 480p, the game's own 16:9, the display aspect from the window, fifo.
export GT4_FORCE_480P=${GT4_FORCE_480P:-1}
export GT4_FORCE_WIDESCREEN=${GT4_FORCE_WIDESCREEN:-1}
export GT4_DISPLAY_ASPECT=${GT4_DISPLAY_ASPECT:-auto}
export GT4_PRESENT_MODE=${GT4_PRESENT_MODE:-fifo}
export GT4_TRIGGER_FULL_RANGE=${GT4_TRIGGER_FULL_RANGE:-1}

if [[ ${GT4_LINUX_RENDERER:-coregs2} == coregs2 ]]; then
    export GT4_RENDERER=hw GT4_HW_CORE=2
    export GT4_HW_SCALE=${GT4_HW_SCALE:-3}
    # TASK-090: the CoreGS 3.0 live layer (GT4_COREGS3=present) keeps the HUD on its own layer only without FXAA (the
    # 2D split refuses an FXAA frame, and the native 3D is then drawn over the HUD), so FXAA defaults to off there.
    fxaa_default=1
    if [[ ${GT4_COREGS3:-off} == present ]]; then
        fxaa_default=0
        [[ ${GT4_LINUX_FXAA:-0} == 1 ]] && echo "play.sh: FXAA with GT4_COREGS3=present hides the HUD under the native 3D" >&2
    fi
    if [[ ${GT4_LINUX_FXAA:-$fxaa_default} == 1 ]]; then export GT4_HW_POSTFX=${GT4_HW_POSTFX:-fxaa}; fi
    # The launcher's Frame rate (TASK-082/TASK-146): 60 (default) leaves frames out in a race only when the PC falls behind,
    # 30 draws one frame in two; the game keeps its 60 Hz speed. GT4_LINUX_FRAME_RATE=off draws every frame.
    case ${GT4_LINUX_FRAME_RATE:-60} in
        60)  export GT4_FRAME_SKIP=${GT4_FRAME_SKIP:-1} ;;
        30)  export GT4_FRAME_SKIP_FORCE=${GT4_FRAME_SKIP_FORCE:-2} ;;
        off) ;;
        *)   echo "GT4_LINUX_FRAME_RATE must be 60, 30 or off" >&2; exit 2 ;;
    esac
    export GT4_HW_SHADER_CACHE=${GT4_HW_SHADER_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gt4recomp/shaders}
    mkdir -p "$GT4_HW_SHADER_CACHE"
fi

exec "$build/gt4_linux_window" "$elf" --window --ntsc --disc "$disc" --memcard "$card" "$@"
