"""The release kit's PAL 60 Hz projects (sources only).

  make_pal60_kit.py --kind eu   --out <kit>/versions/PAL60
  make_pal60_kit.py --kind frde --base <kit>/versions/FrDe --out <kit>/versions/PAL60FrDe

eu: this project's tracked files (like tools/make_disc_project.py --kit);
frde: a copy of the kit's FrDe project. Then pal60/<kind>/game.toml and
tsr_pal60.c, the plugin in CMakeLists.txt and in the mod manifest."""
import argparse, os, re, shutil, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = 'mods/preloaded/packages/toystoryracer.widescreen/1.0.0/manifest.toml'

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--kind', choices=('eu', 'frde'), required=True)
    ap.add_argument('--base')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    out = a.out
    if os.path.exists(out): shutil.rmtree(out)
    if a.kind == 'eu':
        files = subprocess.run(['git', 'ls-files'], cwd=ROOT, capture_output=True, text=True, check=True).stdout.split('\n')
        skip = ('psxrecomp', 'recomp-ui', 'patches/', '.github/', 'docs/', 'tools/make_disc_project.py',
                'tools/map_', 'tools/sync_disc_project.py', 'versions/', 'pal60/')
        for f in files:
            if not f or f.startswith(skip): continue
            dst = os.path.join(out, f)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(os.path.join(ROOT, f), dst)
        os.makedirs(os.path.join(out, 'disc'), exist_ok=True)
    else:
        shutil.copytree(a.base, out)
    src = os.path.join(ROOT, 'pal60', a.kind)
    toml = open(os.path.join(src, 'game.toml'), encoding='utf-8').read()
    toml = re.sub(r'(?m)^memcard_dir = ".*"', 'memcard_dir = "../../saves"', toml)
    open(os.path.join(out, 'game.toml'), 'w', encoding='utf-8', newline='\n').write(toml)
    shutil.copy2(os.path.join(src, 'tsr_pal60.c'), os.path.join(out, 'plugins', 'tsr_pal60.c'))
    p = os.path.join(out, 'CMakeLists.txt')
    t = open(p, encoding='utf-8').read()
    line = '"${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_online.c"'
    assert t.count(line + ')') == 2, 'CMakeLists: tsr_online.c lines'
    t = t.replace(line + ')', line + '\n    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_pal60.c")')
    open(p, 'w', encoding='utf-8', newline='\n').write(t)
    p = os.path.join(out, MANIFEST)
    t = open(p, encoding='utf-8').read()
    anchor = '[[plugin]]\nfeature = "version"\nid = "toystoryracer.versions"\n'
    assert anchor in t and 'toystoryracer.pal60' not in t
    t = t.replace(anchor, anchor + '\n[[plugin]]\nfeature = "version"\nid = "toystoryracer.pal60"\n')
    # its own standard by default: with "pal" a fresh PAL 60 Hz game (no
    # saved choice) asks for the PAL game, and with none built it reopens
    # the disc setup instead of starting (plugins/tsr_versions.c)
    t, n = re.subn(r'(id = "standard"\n(?:(?!\[\[).*\n)*?default = )"pal"', r'\1"pal60"', t)
    assert n == 1, 'manifest: standard default'
    open(p, 'w', encoding='utf-8', newline='\n').write(t)
    # online: a PAL 60 Hz game plays only with PAL 60 Hz games of its disc
    p = os.path.join(out, 'plugins', 'tsr_online.c')
    t = open(p, encoding='utf-8').read()
    t, n = re.subn(r'(const char\* disc = "SLE[SU]-\d+)"', r'\1-PAL60"', t)
    assert n == 1, 'tsr_online.c: game code'
    open(p, 'w', encoding='utf-8', newline='\n').write(t)
    p = os.path.join(out, '.recomp.json')
    if os.path.exists(p):
        t = open(p, encoding='utf-8').read()
        t = re.sub(r'ToyStoryRacerRecomp(\w*)"', lambda m: 'ToyStoryRacerRecomp%sPAL60"' % m.group(1), t, count=1)
        open(p, 'w', encoding='utf-8', newline='\n').write(t)
    print('PAL 60 Hz project in', out)

if __name__ == '__main__':
    main()
