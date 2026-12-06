#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Keeps the git-ignored private/ working directory small without losing anything a build, a pin or a script needs.

Dry run by default: it prints what it would keep and delete, and why, then the space it would free. --apply deletes.

What it keeps, by evidence rather than by name:
  * every private/ entry named by a build configuration (private/**/CMakeCache.txt), a pinned input manifest
    (docs/inputs/*.json) or a tracked script, CMake file or agent guide (their default paths);
  * every top-level file (memory cards, input recordings, configuration) except old *.log files;
  * every entry or evidence run listed in private/KEEP (one name or relative path per line, '#' comments, shell globs);
  * in evidence trees, every file that is not inside a run (the comparison sheets, *.png).

What it removes:
  * evidence runs (a directory under private/evidence or a private/*-evidence tree holding log.txt or dumped
    frame_*.ppm) older than --evidence-days, unless kept;
  * top-level *.log files older than --log-days.

Build directories (holding CMakeCache.txt) are never removed unless --builds is given, and then only the ones no other
kept entry needs and that are older than --build-days; the report always lists them with their size and age so the
owner can decide. Nothing outside private/ is touched, and a symbolic link is removed as a link, never followed.
"""

from __future__ import annotations

import argparse
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

REFERENCE = re.compile(r"private/([A-Za-z0-9_.-]+)")
RUN_MARKERS = ("log.txt",)
DAY = 86400.0


@dataclass
class Item:
    path: Path
    size: int
    age_days: float
    action: str = "keep"  # keep | delete | candidate
    reasons: list[str] = field(default_factory=list)


def tree_size(path: Path) -> int:
    if path.is_symlink() or path.is_file():
        return path.lstat().st_size
    total = 0
    for root, _dirs, files in os.walk(path, followlinks=False):
        for name in files:
            try:
                total += (Path(root) / name).lstat().st_size
            except OSError:
                pass
    return total


def newest_mtime(path: Path) -> float:
    """The newest modification time inside `path` (a run is as old as its newest file)."""
    newest = path.lstat().st_mtime
    if path.is_dir() and not path.is_symlink():
        for root, _dirs, files in os.walk(path, followlinks=False):
            for name in files:
                try:
                    newest = max(newest, (Path(root) / name).lstat().st_mtime)
                except OSError:
                    pass
    return newest


def references_in(paths: list[Path]) -> dict[str, set[str]]:
    found: dict[str, set[str]] = {}
    for file in paths:
        try:
            text = file.read_text(errors="ignore")
        except OSError:
            continue
        for name in set(REFERENCE.findall(text)):
            found.setdefault(name, set()).add(str(file))
    return found


def tracked_files(repo: Path, pathspecs: list[str]) -> list[Path]:
    result = subprocess.run(["git", "-C", str(repo), "ls-files", "--", *pathspecs], capture_output=True, text=True)
    return [repo / line for line in result.stdout.splitlines() if line]


def read_keep_file(private: Path) -> list[str]:
    keep = private / "KEEP"
    if not keep.exists():
        return []
    patterns = []
    for line in keep.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            patterns.append(line.rstrip("/"))
    return patterns


def kept_by_pattern(relative: str, patterns: list[str]) -> str | None:
    for pattern in patterns:
        if fnmatch.fnmatch(relative, pattern) or fnmatch.fnmatch(relative.split("/")[-1], pattern):
            return pattern
    return None


def is_run(directory: Path) -> bool:
    if any((directory / marker).exists() for marker in RUN_MARKERS):
        return True
    return any(directory.glob("frame_*.ppm"))


def evidence_runs(root: Path) -> list[Path]:
    """The run directories of an evidence tree: the shallowest directories that look like a run."""
    runs = []
    for current, dirs, _files in os.walk(root, followlinks=False):
        here = Path(current)
        if here != root and is_run(here):
            runs.append(here)
            dirs[:] = []  # a run's sub-directories belong to it
    return runs


def human(size: int) -> str:
    value = float(size)
    for unit in ("B", "KB", "MB", "GB"):
        if value < 1024 or unit == "GB":
            return f"{value:.1f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024
    return f"{value:.1f} GB"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2], help="repository root")
    parser.add_argument("--evidence-days", type=float, default=7.0, help="keep evidence runs newer than this")
    parser.add_argument("--log-days", type=float, default=7.0, help="keep top-level *.log files newer than this")
    parser.add_argument("--builds", action="store_true", help="also remove unreferenced build directories")
    parser.add_argument("--build-days", type=float, default=14.0, help="with --builds: keep builds newer than this")
    parser.add_argument("--apply", action="store_true", help="delete (the default is a dry run)")
    parser.add_argument("--verbose", action="store_true", help="list every kept entry too")
    args = parser.parse_args()

    repo = args.repo.resolve()
    private = repo / "private"
    if not private.is_dir():
        print(f"no private/ directory in {repo}", file=sys.stderr)
        return 1
    now = time.time()
    patterns = read_keep_file(private)

    # Who names which private/ entry.
    caches = list(private.glob("*/CMakeCache.txt")) + list(private.glob("*/*/CMakeCache.txt"))
    by_cache = references_in(caches)
    by_pin = references_in(sorted((repo / "docs" / "inputs").glob("*.json")))
    by_text = references_in(tracked_files(repo, ["scripts", "cmake", "native", "tools", "tests", "AGENTS.md",
                                                 "CMakeLists.txt"]))

    items: list[Item] = []
    for entry in sorted(private.iterdir()):
        name = entry.name
        relative = name
        is_dir = entry.is_dir() and not entry.is_symlink()
        item = Item(entry, tree_size(entry), (now - newest_mtime(entry)) / DAY)
        pattern = kept_by_pattern(relative, patterns)
        owners = {Path(c).parent.name for c in by_cache.get(name, set())} - {name}
        if pattern:
            item.reasons.append(f"private/KEEP: {pattern}")
        if owners:
            item.reasons.append("needed by build " + ", ".join(sorted(owners)))
        if name in by_pin:
            item.reasons.append(f"named by {len(by_pin[name])} pin(s)")
        if name in by_text:
            item.reasons.append(f"named by {len(by_text[name])} tracked file(s)")

        if (name == "evidence" or name.endswith("-evidence")) and is_dir:
            # An evidence tree: decide run by run; everything else in it (sheets, notes) stays.
            items.append(Item(entry, 0, item.age_days, "keep", ["evidence tree (decided per run below)"]))
            for run in evidence_runs(entry):
                run_relative = str(run.relative_to(private))
                run_item = Item(run, tree_size(run), (now - newest_mtime(run)) / DAY)
                run_pattern = kept_by_pattern(run_relative, patterns)
                if run_pattern:
                    run_item.reasons.append(f"private/KEEP: {run_pattern}")
                elif run_item.age_days < args.evidence_days:
                    run_item.reasons.append(f"newer than {args.evidence_days:g} days")
                else:
                    run_item.action = "delete"
                    run_item.reasons.append(f"evidence run older than {args.evidence_days:g} days")
                items.append(run_item)
            continue

        if not is_dir:
            if name.endswith(".log") and not item.reasons and item.age_days >= args.log_days:
                item.action = "delete"
                item.reasons.append(f"log older than {args.log_days:g} days")
            elif not item.reasons:
                item.reasons.append("top-level file")
            items.append(item)
            continue

        if (entry / "CMakeCache.txt").exists() and not item.reasons:
            if args.builds and item.age_days >= args.build_days:
                item.action = "delete"
                item.reasons.append(f"unreferenced build older than {args.build_days:g} days")
            else:
                item.action = "candidate"
                item.reasons.append("unreferenced build (kept; --builds removes it)")
        elif not item.reasons:
            item.action = "candidate"
            item.reasons.append("nothing names it (kept; add it to private/KEEP or remove it by hand)")
        items.append(item)

    deletions = [i for i in items if i.action == "delete"]
    candidates = [i for i in items if i.action == "candidate"]
    for title, group in (("DELETE", deletions), ("CANDIDATE (kept, nothing names it)", candidates)):
        if not group:
            continue
        print(f"== {title}: {len(group)} entries, {human(sum(i.size for i in group))}")
        for i in sorted(group, key=lambda i: -i.size):
            print(f"  {human(i.size):>9}  {i.age_days:5.1f} d  {i.path.relative_to(private)}  ({'; '.join(i.reasons)})")
    if args.verbose:
        print("== KEEP")
        for i in items:
            if i.action == "keep":
                print(f"  {human(i.size):>9}  {i.path.relative_to(private)}  ({'; '.join(i.reasons)})")
    freed = sum(i.size for i in deletions)
    print(f"== private/ {human(tree_size(private))}; this run {'frees' if args.apply else 'would free'} {human(freed)}"
          f"{'' if args.apply else ' (dry run: --apply deletes)'}")

    if args.apply:
        for i in deletions:
            target = i.path
            if not str(target.resolve() if not target.is_symlink() else target).startswith(str(private)):
                print(f"refusing to delete outside private/: {target}", file=sys.stderr)
                continue
            if target.is_symlink() or target.is_file():
                target.unlink()
            else:
                shutil.rmtree(target)
        print(f"deleted {len(deletions)} entries")
    return 0


if __name__ == "__main__":
    sys.exit(main())
