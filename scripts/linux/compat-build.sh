#!/usr/bin/env bash
# TASK-074 L4: the Linux release for older distributions (docs/history/linux/L4-COMPAT.md). The launcher and both games are built
# in an Ubuntu 24.04 container (scripts/linux/compat/Dockerfile, glibc 2.39), so the AppImage runs on Ubuntu 24.04 and
# every distribution at least as new. The inputs are the host's: private/deps (translated units, capsules, VU tables,
# shaders, its CMake initial caches) and the PGO profiles in private/release; only the compilers' home changes.
#
# Usage: scripts/linux/compat-build.sh image | games | appimage | all | shell
#   image     build the container image gt4recomp-compat:ubuntu24.04
#   games     configure and build both games (PGO + ThinLTO from the host's profiles, as its PGO builds):
#             private/release/compat/gt4-build (v2.00) and private/release/compat/spec2-build (Spec II)
#   appimage  scripts/linux/appimage.sh in the container with those builds: private/release/compat/appimage
#   all       image, games, appimage
#   shell     an interactive shell in the container (the tree mounted at its own path)
#
# Environment (each optional):
#   GT4_COMPAT_PLAIN=1     plain Release builds instead of PGO + ThinLTO
#   GT4_RELEASE_LABEL      passed to appimage.sh (rc<N>)
#
# The tree is mounted at the same absolute path inside the container, so the input paths in the deps CMake initial
# caches stay valid. The container runs as the calling user; its HOME (cargo registry, Tauri CLI, linuxdeploy) is
# private/release/compat/home.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
image=gt4recomp-compat:ubuntu24.04
home=$root/private/release/compat/home

in_container() {  # <command...>: run in the container, in the tree
    mkdir -p "$home"
    local tty=()
    [[ -t 0 && -t 1 ]] && tty=(-it)
    docker run --rm "${tty[@]}" --user "$(id -u):$(id -g)" --network host \
        -v "$root:$root" -w "$root" -e HOME="$home" -e CARGO_HOME="$home/cargo" \
        -e GT4_COMPAT_PLAIN="${GT4_COMPAT_PLAIN:-}" -e GT4_RELEASE_LABEL="${GT4_RELEASE_LABEL:-}" \
        -e APPIMAGE_EXTRACT_AND_RUN=1 "$image" "$@"
}

step_image() { docker build -t "$image" "$root/scripts/linux/compat"; }
step_games() { in_container bash scripts/linux/compat/inside.sh games; }
step_appimage() { in_container bash scripts/linux/compat/inside.sh appimage; }

case ${1:-} in
    image)    step_image ;;
    games)    step_games ;;
    appimage) step_appimage ;;
    all)      step_image; step_games; step_appimage ;;
    shell)    in_container bash ;;
    *)        echo "usage: $0 image | games | appimage | all | shell" >&2; exit 2 ;;
esac
