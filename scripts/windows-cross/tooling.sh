#!/usr/bin/env bash
# TASK-074 Windows cross build: the tools a Windows release build needs on Linux, all under
# private/windows-cross-build/private/tooling (never in the user's home). Each step is skipped when its result is already there; every download is checked against a pin.
#
#   xwin-bin/, msvc-sysroot/   xwin 0.10.0 and its splat of the MSVC CRT and the Windows SDK. Running this script
#                              accepts the Microsoft licence of those packages (xwin --accept-license) for the person
#                              running it.
#   msvc-redist/               vcruntime140.dll, msvcp140.dll, msvcp140_atomic_wait.dll: Microsoft's redistributable CRT
#                              (package Microsoft.VC.<crt>.CRT.Redist.X64.base of the same VS manifest, its SHA-256
#                              checked against the manifest), the DLLs the game folder ships (make_distribution.py)
#   sdl3-3.4.18/               the two SDL packages of docs/inputs/slice210-sdl3.json (devel/, runtime/), pins checked
#   vulkan-sdk-cross/          Include/ = links to the system Vulkan headers; Lib/vulkan-1.lib = import library
#   rust/                      rustup with a stable toolchain and the x86_64-pc-windows-msvc standard library
#                              (RUSTUP_HOME and CARGO_HOME here), for the launcher
#   webview2/                  MicrosoftEdgeWebview2Setup.exe, Microsoft's Evergreen bootstrapper (the installer's
#                              WEBVIEW2_BOOTSTRAPPER); its SHA-256 is printed and kept in webview2/SHA256SUMS
#   docker image gt4recomp-nsis:ubuntu24.04   makensis (Ubuntu's nsis), for the setup program
#
# Usage: scripts/windows-cross/tooling.sh            docs/linux/WINDOWS-CROSS.md
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
tooling=$root/private/windows-cross-build/private/tooling
mkdir -p "$tooling"
cd "$tooling"
die() { echo "tooling: $*" >&2; exit 2; }
sha() { sha256sum "$1" | cut -c1-64; }
fetch() {  # <url> <file>
    curl -fsSL --connect-timeout 20 --max-time 900 --retry 3 -o "$2.part" "$1"
    mv "$2.part" "$2"
}

# xwin and the MSVC sysroot.
if [[ ! -x xwin-bin/bin/xwin ]]; then
    cargo install xwin --version 0.10.0 --locked --root "$tooling/xwin-bin"
fi
if [[ ! -f msvc-sysroot/crt/include/vcruntime.h ]]; then
    xwin-bin/bin/xwin --accept-license --arch x86_64 --http-retry 3 --cache-dir xwin-cache splat --output msvc-sysroot
fi
echo "ok  msvc-sysroot"

# The redistributable CRT DLLs, from the VS manifest xwin downloaded (same CRT version as the sysroot).
if [[ ! -f msvc-redist/vcruntime140.dll ]]; then
    vsman=$(ls xwin-cache/dl/pkg_manifest_*.vsman | head -n1)
    crt=$(ls xwin-cache/dl | sed -n 's/^Microsoft\.VC\.\([0-9.]*\)\.CRT\.Headers\.base\.vsix$/\1/p' | head -n1)
    [[ -n $vsman && -n $crt ]] || die "no VS manifest or CRT headers package in xwin-cache/dl"
    read -r url digest < <(python3 -I - "$vsman" "Microsoft.VC.$crt.CRT.Redist.X64.base" <<'EOF'
import json, sys
for package in json.load(open(sys.argv[1]))['packages']:
    if package['id'] == sys.argv[2]:
        payload = package['payloads'][0]
        print(payload['url'], payload['sha256'].lower())
        break
EOF
)
    [[ -n ${url:-} ]] || die "the VS manifest has no Microsoft.VC.$crt.CRT.Redist.X64.base"
    rm -rf msvc-redist-stage && mkdir msvc-redist-stage
    fetch "$url" msvc-redist-stage/redist.vsix
    [[ $(sha msvc-redist-stage/redist.vsix) == "$digest" ]] || die "redist package SHA-256 differs from the VS manifest"
    (cd msvc-redist-stage && unzip -q redist.vsix)
    mkdir -p msvc-redist-stage/out
    for dll in vcruntime140.dll msvcp140.dll msvcp140_atomic_wait.dll; do
        found=$(find msvc-redist-stage -path '*x64/Microsoft.VC143.CRT/*' -iname "$dll" | head -n1)
        [[ -n $found ]] || die "$dll not in the redist package"
        cp "$found" "msvc-redist-stage/out/$dll"
    done
    (cd msvc-redist-stage/out && sha256sum *.dll > SHA256SUMS && echo "Microsoft.VC.$crt.CRT.Redist.X64.base $digest" > SOURCE)
    mv msvc-redist-stage/out msvc-redist
    rm -rf msvc-redist-stage
fi
echo "ok  msvc-redist ($(cat msvc-redist/SOURCE | cut -d' ' -f1))"

# SDL3 3.4.18, both packages, checked against docs/inputs/slice210-sdl3.json.
pins=$root/docs/inputs/slice210-sdl3.json
pin() { python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1]))
for key in sys.argv[2:]: d=d[key]
print(d)' "$pins" "$@"; }
if [[ ! -f sdl3-3.4.18/runtime/SDL3.dll ]]; then
    rm -rf sdl3-stage && mkdir -p sdl3-stage/devel sdl3-stage/runtime
    for zip in SDL3-devel-3.4.18-VC.zip SDL3-3.4.18-win32-x64.zip; do
        fetch "https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/$zip" "sdl3-stage/$zip"
        [[ $(sha "sdl3-stage/$zip") == "$(pin downloads "$zip" sha256)" ]] || die "$zip differs from its pin"
    done
    unzip -q sdl3-stage/SDL3-devel-3.4.18-VC.zip -d sdl3-stage/devel
    unzip -q sdl3-stage/SDL3-3.4.18-win32-x64.zip -d sdl3-stage/runtime
    rm sdl3-stage/*.zip
    mv sdl3-stage sdl3-3.4.18
fi
for key in lib runtime license; do
    [[ $(sha "sdl3-3.4.18/$(pin files $key path)") == "$(pin files $key sha256)" ]] || die "SDL3 $key differs from its pin"
done
echo "ok  sdl3-3.4.18"

# Vulkan: the system headers and an import library of vulkan-1.dll made from the exports of the system loader.
if [[ ! -f vulkan-sdk-cross/Lib/vulkan-1.lib ]]; then
    dlltool=$(command -v llvm-dlltool-23 || command -v llvm-dlltool) || die "llvm-dlltool not found"
    loader=""
    for candidate in /usr/lib64/libvulkan.so.1 /usr/lib/x86_64-linux-gnu/libvulkan.so.1; do
        [[ -f $candidate ]] && { loader=$candidate; break; }
    done
    [[ -n $loader ]] || die "no system Vulkan loader (libvulkan.so.1)"
    rm -rf vulkan-stage && mkdir -p vulkan-stage/Include vulkan-stage/Lib
    ln -s /usr/include/vulkan vulkan-stage/Include/vulkan
    ln -s /usr/include/vk_video vulkan-stage/Include/vk_video
    { echo "LIBRARY vulkan-1.dll"; echo "EXPORTS"
      nm -D --defined-only "$loader" | awk '$3 ~ /^vk/ { print "    " $3 }' | sort -u; } > vulkan-stage/Lib/vulkan-1.def
    "$dlltool" -m i386:x86-64 -d vulkan-stage/Lib/vulkan-1.def -l vulkan-stage/Lib/vulkan-1.lib
    mv vulkan-stage vulkan-sdk-cross
fi
echo "ok  vulkan-sdk-cross"

# Rust for the launcher: rustup in $tooling/rust with the Windows MSVC standard library.
export RUSTUP_HOME=$tooling/rust/rustup CARGO_HOME=$tooling/rust/cargo
if [[ ! -x $CARGO_HOME/bin/cargo ]]; then
    mkdir -p rust
    fetch https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init rust/rustup-init
    fetch https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init.sha256 rust/rustup-init.sha256
    [[ $(sha rust/rustup-init) == "$(cut -c1-64 rust/rustup-init.sha256)" ]] || die "rustup-init SHA-256 differs"
    chmod +x rust/rustup-init
    rust/rustup-init -y --no-modify-path --profile minimal --default-toolchain stable --target x86_64-pc-windows-msvc
fi
"$CARGO_HOME/bin/rustup" target list --installed | grep -qx x86_64-pc-windows-msvc \
    || "$CARGO_HOME/bin/rustup" target add x86_64-pc-windows-msvc
echo "ok  rust ($("$CARGO_HOME/bin/rustc" --version))"

# The WebView2 Evergreen bootstrapper (Microsoft; the installer runs it only when the runtime is missing).
if [[ ! -f webview2/MicrosoftEdgeWebview2Setup.exe ]]; then
    mkdir -p webview2
    fetch "https://go.microsoft.com/fwlink/p/?LinkId=2124703" webview2/MicrosoftEdgeWebview2Setup.exe
    [[ $(head -c 2 webview2/MicrosoftEdgeWebview2Setup.exe) == MZ ]] || die "the WebView2 bootstrapper is not a Windows program"
    (cd webview2 && sha256sum MicrosoftEdgeWebview2Setup.exe > SHA256SUMS)
fi
echo "ok  webview2 ($(cut -c1-16 webview2/SHA256SUMS)...)"

# makensis in a container (openSUSE has no nsis package).
if ! docker image inspect gt4recomp-nsis:ubuntu24.04 > /dev/null 2>&1; then
    docker build -t gt4recomp-nsis:ubuntu24.04 - <<'EOF'
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends nsis && rm -rf /var/lib/apt/lists/*
EOF
fi
echo "ok  makensis ($(docker run --rm gt4recomp-nsis:ubuntu24.04 makensis -VERSION))"
