"""Adds the translations of tools/manifest_i18n.txt to the mod manifests:
after each feature/option/choice text line `field = "English"` come
`field_it = "..."`, `field_fr = ...` and so on (old ones are replaced)."""
import os, re, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LANGS = ['it', 'fr', 'de', 'es', 'nl']
tr, cur = {}, None
for line in open(os.path.join(ROOT, 'tools', 'manifest_i18n.txt'), encoding='utf-8'):
    line = line.rstrip('\r\n')
    if line.startswith('#'): continue
    if not line.strip(): cur = None; continue
    m = re.match(r'^(it|fr|de|es|nl): (.*)$', line)
    if m and cur is not None:
        tr[cur][m.group(1)] = m.group(2)
        if len(m.group(2).encode('utf-8')) > 511: sys.exit('too long (%s): %s' % (m.group(1), cur[:50]))
    else:
        cur = line; tr[cur] = {}
def tq(s): return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'
def unq(s): return s[1:-1].replace('\\"', '"').replace('\\\\', '\\')
missing = set()
for p in sys.argv[1:]:
    raw = open(p, encoding='utf-8', newline='').read()
    nl = '\r\n' if '\r\n' in raw else '\n'
    out, in_items = [], False
    for line in raw.replace('\r\n', '\n').split('\n'):
        if re.match(r'^(name|label|description|group)_(it|fr|de|es|nl) = ', line): continue
        out.append(line)
        if line.startswith('[[feature]]') or line.startswith('[[option'): in_items = True
        elif line.startswith('[['): in_items = False
        m = re.match(r'^(name|label|description|group) = ("(?:[^"\\]|\\.)*")$', line)
        if in_items and m:
            en = unq(m.group(2))
            if re.fullmatch(r'[0-9:%]+', en) or en in ('PAL 50 Hz', 'NTSC 60 Hz', 'English', 'Français', 'Deutsch', 'Italiano', 'Español', 'Nederlands'):
                continue
            if en not in tr: missing.add(en); continue
            for l in LANGS:
                if tr[en].get(l) and tr[en][l] != en:
                    out.append('%s_%s = %s' % (m.group(1), l, tq(tr[en][l])))
    open(p, 'w', encoding='utf-8', newline='').write(nl.join(out))
    print(p)
for m in sorted(missing): print('MISSING:', m)
