# SPDX-License-Identifier: MIT
"""Rewrites references to the moved documents (see mapping.py). Byte-preserving; run from the repository root."""
import os, re, subprocess, sys
sys.path.insert(0, os.path.dirname(__file__))
from mapping import MAPPING

INVERSE = {new: old for old, new in MAPPING.items()}
SKIP_PREFIXES = ('docs/journal/', 'docs/release-notes/', 'docs/inputs/', 'private/')
TEXT_SUFFIXES = ('.md', '.txt', '.cpp', '.hpp', '.h', '.c', '.inc', '.py', '.sh', '.cmake', '.rs', '.toml', '.json',
                 '.nsi', '.cmd', '.ps1', '.comp', '.frag', '.vert', '.glsl', '.yml', '.yaml', '.html', '.js', '.ts', '.css')

files = subprocess.run(['git', 'ls-files'], capture_output=True, text=True, check=True).stdout.split('\n')
files = [f for f in files if f and not f.startswith(SKIP_PREFIXES) and
         (f.endswith(TEXT_SUFFIXES) or os.path.basename(f) in ('CMakeLists.txt', 'AGENTS.md', 'CLAUDE.md'))]

# (a) repository-relative mentions: docs/X.md and the moved root files, not inside a longer path.
names = sorted(MAPPING, key=len, reverse=True)
path_pattern = re.compile(r'(?<![A-Za-z0-9_./\\-])(' + '|'.join(re.escape(n) for n in names) + r')(?![A-Za-z0-9_-])')
# (b) Markdown links: ](target) with an optional #anchor.
link_pattern = re.compile(r'\]\(([^)\s#]+)(#[^)\s]*)?\)')

changed = 0
for path in files:
    try:
        raw = open(path, 'rb').read()
    except (FileNotFoundError, IsADirectoryError):
        continue
    text = raw.decode('utf-8', errors='surrogateescape')
    new = path_pattern.sub(lambda m: MAPPING[m.group(1)], text)
    if path.endswith('.md'):
        old_location = INVERSE.get(path, path)
        old_dir, new_dir = os.path.dirname(old_location), os.path.dirname(path)
        def fix(m):
            target, anchor = m.group(1), m.group(2) or ''
            if re.match(r'^[a-z]+:', target) or target.startswith('/'):
                return m.group(0)
            resolved = os.path.normpath(os.path.join(old_dir, target))
            if not os.path.exists(MAPPING.get(resolved, resolved)) and target.startswith('docs/'):
                # A root-relative link written inside docs/ (it never resolved): point it at the repository path.
                root_target = os.path.normpath(target)
                if os.path.exists(MAPPING.get(root_target, root_target)):
                    resolved = root_target
            moved_to = MAPPING.get(resolved, resolved)
            if moved_to == resolved and old_dir == new_dir:
                return m.group(0)  # neither the file nor its target moved
            rel = os.path.relpath(moved_to, new_dir or '.')
            return '](' + rel + anchor + ')'
        new = link_pattern.sub(fix, new)
    if new != text:
        open(path, 'wb').write(new.encode('utf-8', errors='surrogateescape'))
        changed += 1
print('files changed', changed)
