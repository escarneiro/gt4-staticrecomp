#!/usr/bin/env bash
# TASK-074 Windows cross build: the Windows release packages, made on Linux from the cross builds.
#
#   private/windows-cross-build/dist/GT4Recomp-Setup-<version>.exe       installer/gt4recomp.nsi (makensis in a container)
#   private/windows-cross-build/dist/GT4Recomp-<version>-portable.zip    scripts/make_portable_zip.py
#   private/windows-cross-build/dist/SHA256SUMS
# from the game folder private/windows-cross-build/dist/game (scripts/make_distribution.py: gt4.exe, gt4-spec2.exe, shaders, SDL3,
# the redistributable CRT DLLs of tooling.sh, licences). The same layout as the upstream Windows release.
#
# Pins: each game executable is pinned in docs/inputs/wincross-<version>-{v200,spec2}.json (runtime, shaders, the EE
# library, the commit). The first packaging of a version writes those files (commit them); later runs check the builds
# against them and stop when one differs. A different build of the same version needs its pin files removed by hand.
#
# Usage: scripts/windows-cross/package.sh <version>      e.g. 1.3.0-rc15 (the launcher builds must carry the same label)
# Needs: scripts/windows-cross/build.sh game v200 and game spec2, launcher.sh installer and portable, tooling.sh.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
private=$root/private
# private/windows-cross-build is the assets root of upstream's make_distribution.py (it takes SDL3 from
# <root>/private/tooling and writes only inside <root>/private): every path below is relative to it.
wx=$private/windows-cross-build
cd "$wx"
tooling=$wx/private/tooling
python=$private/tooling-venv/bin/python
die() { echo "package: $*" >&2; exit 2; }
release_version=${1:-}
[[ $release_version =~ ^([0-9]+\.[0-9]+\.[0-9]+)(-(rc[1-9][0-9]*))?$ ]] || die "usage: $0 X.Y.Z[-rcN]"
version=${BASH_REMATCH[1]}
label=${BASH_REMATCH[3]:-}

gt4_exe=build/gt4vulkan.exe
spec2_exe=spec2-build/gt4vulkan-spec2.exe
launcher=launcher-target/x86_64-pc-windows-msvc/release/GT4Recomp.exe
portable=launcher-target-portable/x86_64-pc-windows-msvc/release/GT4Recomp.exe
for file in "$gt4_exe" "$spec2_exe" "$launcher" "$portable"; do [[ -f $file ]] || die "missing $file"; done
# The launchers report the version they were built with; it must be this one.
for exe in "$launcher" "$portable"; do
    grep -qaF "$release_version" "$exe" || die "$exe does not carry $release_version (build it with GT4_RELEASE_LABEL=$label)"
done

# Pins of the two game executables.
pin_build() {  # <target> <exe> <ee library> <shader capsule> <pin file>
    local pin=$5
    if [[ -f $pin ]]; then
        python3 -I -c 'import json,sys,hashlib,os
pin=json.load(open(sys.argv[1])); exe=sys.argv[2]
digest=hashlib.sha256(open(exe,"rb").read()).hexdigest()
if (os.path.getsize(exe), digest) != (pin["runtime"]["size_bytes"], pin["runtime"]["sha256"]):
    sys.exit(f"{exe} differs from {sys.argv[1]}")' "$pin" "$2" || exit 1
        echo "checked $2 against $pin"
        return
    fi
    python3 -I - "$@" "$(git rev-parse HEAD)" "$(clang-cl --version | head -n1)" "$(cat "$tooling/msvc-redist/SOURCE")" <<'EOF'
import hashlib, json, os, sys
target, exe, library, shaders, pin, commit, compiler, redist = sys.argv[1:]
def entry(path):
    return {'path': path, 'size_bytes': os.path.getsize(path), 'sha256': hashlib.sha256(open(path, 'rb').read()).hexdigest()}
names = ('upload', 'copy_read', 'copy_write', 'load_clut', 'display', 'raster', 'resolve', 'snapshot', 'decode')
json.dump({
    'schema_version': 1,
    'purpose': 'TASK-074: Windows game executable cross-compiled on Linux (scripts/windows-cross), for the fork release',
    'target': target,
    'commit': commit,
    'toolchain': {'compiler': compiler, 'linker': 'lld-link', 'sdk': 'xwin 0.10.0 splat (MSVC CRT, Windows SDK)',
                  'crt_redistributable': redist, 'build': 'plain Release, no PGO; GT4_WINDOWS_CROSS_TEST=ON (port main.cpp = slice191)'},
    'runtime': entry(exe),
    'ee_library': entry(library),
    'shader_capsule': shaders,
    'runtime_dependencies': [entry(f'{shaders}/{name}.spv') for name in names],
}, open(pin, 'w'), indent=2)
open(pin, 'a').write('\n')
EOF
    echo "pinned  $2 in $pin (commit it)"
}
pins=$root/docs/inputs
pin_build v200 "$gt4_exe" ee-build/ps2game.lib private/slice153-pacing-shaders "$pins/wincross-$release_version-v200.json"
pin_build spec2 "$spec2_exe" spec2-ee-build/ps2game.lib private/slice153-pacing-shaders "$pins/wincross-$release_version-spec2.json"

out=$wx/dist
rm -rf "$out"
mkdir -p "$out"
# The game folder (relative CRT path: MANIFEST.json records it as given). make_distribution.py writes only inside
# private/, so it is assembled there and moved to dist/.
game=private/.game-$$
trap 'rm -rf "$wx/$game"' EXIT
"$python" "$root/scripts/make_distribution.py" "$game" --assets-root . \
    --exe "$gt4_exe" --runtime-manifest "$pins/wincross-$release_version-v200.json" \
    --second-exe "$spec2_exe" --second-runtime-manifest "$pins/wincross-$release_version-spec2.json" \
    --crt-dir private/tooling/msvc-redist
mv "$game" "$out/game"
for dll in vcruntime140.dll msvcp140.dll msvcp140_atomic_wait.dll; do
    llvm-readobj-23 --coff-imports "$gt4_exe" | grep -qi "Name: $dll" || echo "note: gt4.exe does not import $dll (shipped anyway, as upstream)"
done

# The portable zip.
"$python" "$root/scripts/make_portable_zip.py" "$out" --version "$release_version" --launcher-exe "$portable" \
    --sdl3-dll "$tooling/sdl3-3.4.18/runtime/SDL3.dll" --game-dir "$out/game" --sums-file "$out/SHA256SUMS"

# The setup program: makensis of Ubuntu 24.04 in a container, the checkout mounted read-only at /src.
setup=GT4Recomp-Setup-$release_version.exe
docker run --rm --user "$(id -u):$(id -g)" -v "$root:/src:ro" -v "$out:/out" gt4recomp-nsis:ubuntu24.04 \
    makensis -V2 "-DVERSION=$version" ${label:+"-DLABEL=$label"} \
    "-DLAUNCHER_EXE=/src/private/windows-cross-build/$launcher" "-DGAME_DIR=/out/game" \
    "-DSDL3_DLL=/src/private/windows-cross-build/private/tooling/sdl3-3.4.18/runtime/SDL3.dll" \
    "-DWEBVIEW2_BOOTSTRAPPER=/src/private/windows-cross-build/private/tooling/webview2/MicrosoftEdgeWebview2Setup.exe" \
    "-DOUTFILE=/out/$setup" \
    /src/installer/gt4recomp.nsi
(cd "$out" && sha256sum "$setup" >> SHA256SUMS)
echo
ls -l "$out"
cat "$out/SHA256SUMS"
