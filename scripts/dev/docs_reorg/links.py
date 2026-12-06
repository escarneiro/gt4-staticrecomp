# SPDX-License-Identifier: MIT
# Lists relative Markdown links that resolve to no file (journals and release notes excluded). Run from the repository root.
import os,re,subprocess,sys
rev=sys.argv[1] if len(sys.argv)>1 else None
files=[f for f in subprocess.run(['git','ls-files','*.md'],capture_output=True,text=True).stdout.split() if not f.startswith(('docs/journal/','docs/release-notes/'))]
pat=re.compile(r'\]\(([^)\s#]+)(#[^)\s]*)?\)')
broken=[]
for f in files:
    s=open(f,encoding='utf-8',errors='replace').read()
    for m in pat.finditer(s):
        t=m.group(1)
        if re.match(r'^[a-z]+:',t) or t.startswith('/'): continue
        p=os.path.normpath(os.path.join(os.path.dirname(f),t))
        if not os.path.exists(p): broken.append((f,t))
print('broken relative links:',len(broken))
for f,t in broken[:15]: print(' ',f,'->',t)
