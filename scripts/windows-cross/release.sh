#!/usr/bin/env bash
# TASK-074 Windows cross build: adds the Windows packages of scripts/windows-cross/package.sh to the GitHub release of a tag
# on the fork, beside the Linux AppImages of scripts/linux/release.sh.
#
# Usage: scripts/windows-cross/release.sh <tag>        e.g. v1.3.0-rc15
#
#   1. checks the tag (vX.Y.Z or vX.Y.Z-rcN), that the release exists on GitHub, and that the notes section exists:
#      docs/release-notes/windows/<X.Y.Z[-rcN]>.md;
#   2. checks private/windows-cross-build/dist holds the setup program and the portable zip of that version (package.sh);
#   3. uploads both with one `<file>.sha256` each. On a draft, assets of the same name are replaced; on a published
#      release (owner, 2026-12-02: the Windows files join the published rc15) an asset already there is never replaced:
#      the script stops instead. The release's SHA256SUMS is left alone;
#   4. names Windows in the release title, and appends the notes section to the release body, after a marker line; a later run replaces only that section.
#
# It never publishes a draft and never changes the release's other assets.
# Environment (optional): GT4_RELEASE_REMOTE (default fork), GT4_RELEASE_REPO (default: from the remote's URL).
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd -P)
cd "$root"
die() { echo "release: $*" >&2; exit 2; }
tag=${1:-}
[[ $tag =~ ^v([0-9]+\.[0-9]+\.[0-9]+(-rc[1-9][0-9]*)?)$ ]] || die "usage: $0 vX.Y.Z[-rcN] (got '$tag')"
release_version=${BASH_REMATCH[1]}
notes=docs/release-notes/windows/$release_version.md
[[ -s $notes ]] || die "write the Windows notes section first: $notes"

remote=${GT4_RELEASE_REMOTE:-fork}
url=$(git remote get-url "$remote") || die "no git remote '$remote' (set GT4_RELEASE_REMOTE)"
repo=${GT4_RELEASE_REPO:-$(sed -E 's#^(https://github\.com/|git@github\.com:)##; s#\.git$##' <<<"$url")}
draft=$(gh release view "$tag" --repo "$repo" --json isDraft -q .isDraft) || die "no release $tag on $repo (make it with scripts/linux/release.sh)"

dist=$root/private/windows-cross-build/dist
files=("$dist/GT4Recomp-Setup-$release_version.exe" "$dist/GT4Recomp-$release_version-portable.zip")
for file in "${files[@]}"; do
    [[ -s $file ]] || die "missing $file (run scripts/windows-cross/package.sh $release_version)"
    grep -qF "  $(basename "$file")" "$dist/SHA256SUMS" || die "$(basename "$file") is not in $dist/SHA256SUMS"
done
uploads=()
for file in "${files[@]}"; do
    name=$(basename "$file")
    (cd "$dist" && sha256sum -c --quiet <(grep -F "  $name" SHA256SUMS)) || die "$name differs from $dist/SHA256SUMS"
    grep -F "  $name" "$dist/SHA256SUMS" > "$dist/$name.sha256"
    uploads+=("$file" "$dist/$name.sha256")
done

existing=$(gh release view "$tag" --repo "$repo" --json assets -q '.assets[].name')
if [[ $draft == true ]]; then
    gh release upload "$tag" --repo "$repo" --clobber "${uploads[@]}"
else
    for file in "${uploads[@]}"; do
        if grep -qxF "$(basename "$file")" <<<"$existing"; then
            die "$(basename "$file") is already on the published release $tag; it is never replaced (make a new rc)"
        fi
    done
    gh release upload "$tag" --repo "$repo" "${uploads[@]}"
fi

# The notes: the current body up to the marker, then the Windows section.
marker='<!-- windows-cross-build -->'
body=$(gh release view "$tag" --repo "$repo" --json body -q .body)
body=${body%%"$marker"*}
printf '%s\n\n%s\n\n%s' "${body%$'\n'}" "$marker" "$(cat "$notes")" > "$dist/release-body.md"
title=$(gh release view "$tag" --repo "$repo" --json name -q .name)
title_args=()
[[ $title == *Windows* ]] || title_args=(--title "${title% (*} (Linux and Windows)")
gh release edit "$tag" --repo "$repo" --notes-file "$dist/release-body.md" "${title_args[@]}"
echo "Windows packages added to $tag on $repo: $(gh release view "$tag" --repo "$repo" --json url -q .url)"
