# Assassin's Creed IV Black Flag VR release package (PACKAGING_GUIDE.md; made like acbvr / batman_asylum make_package.py):
# builds dist/BlackFlagVR-AC4.zip from one source of truth per file - the mod DLLs from build/Release, the DLSS helper and
# NVIDIA's DLSS library from build64/Release, the launcher from tools/, the installer from install/, JJ's tested VR settings
# from his live %LOCALAPPDATA%\AC4VR\ac4vr.ini. Zip made with zipfile: forward slashes, no top folder (Windows' "Extract All"
# rejects backslash entries). NVIDIA's DLSS library ships in the release zip only - never committed to the repository.
#   python tools/make_package.py [--settings "<ac4vr.ini>"] [--installed "<game folder>"]
import argparse, hashlib, os, re, shutil, sys, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
VERSION = '0.2.0'
ap = argparse.ArgumentParser()
ap.add_argument('--settings', default=os.path.join(os.environ.get('LOCALAPPDATA', ''), 'AC4VR', 'ac4vr.ini'))
ap.add_argument('--installed', default=r"E:\Games\Steam\steamapps\common\Assassin's Creed IV Black Flag")
a = ap.parse_args()

dist = os.path.join(ROOT, 'dist')
stage = os.path.join(dist, 'BlackFlagVR')
zpath = os.path.join(dist, 'BlackFlagVR-AC4.zip')
if os.path.isdir(stage): shutil.rmtree(stage)
os.makedirs(os.path.join(stage, 'files', 'ac4vr'))

def put(src, rel):
    dst = os.path.join(stage, rel)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)

h = lambda p: hashlib.sha256(open(p, 'rb').read()).hexdigest()
inst = os.path.join(ROOT, 'install')
for f in ('Install-BlackFlagVR.bat', 'Install-BlackFlagVR.ps1', 'Uninstall-BlackFlagVR.bat', 'Uninstall-BlackFlagVR.ps1'):
    put(os.path.join(inst, f), f)
for f in ("Assassin's Creed IV Black Flag VR.bat", "Assassin's Creed IV Black Flag VR (SteamVR).bat"):
    put(os.path.join(HERE, f), f)
rel = os.path.join(ROOT, 'build', 'Release')
for f in ('version.dll', 'ac4vr.dll', 'ac4vr_headaim.dll', 'xinput1_3.dll'):
    put(os.path.join(rel, f), f)
ad = os.path.join('files', 'ac4vr')
put(os.path.join(HERE, 'AC4-Launch-VR.ps1'), os.path.join(ad, 'Launch-VR.ps1'))
put(os.path.join(rel, 'aa_xr_config32.exe'), os.path.join(ad, 'aa_xr_config32.exe'))
b64 = os.path.join(ROOT, 'build64', 'Release')
put(os.path.join(b64, 'aa_dlss64.exe'), os.path.join(ad, 'DLSS', 'aa_dlss64.exe'))
put(os.path.join(b64, 'nvngx_dlss.dll'), os.path.join(ad, 'DLSS', 'nvngx_dlss.dll'))
lic = [(os.path.join(ROOT, 'LICENSE-bioshock-vr.txt'), 'LICENSE-bioshock-vr.txt'),
       (os.path.join(ROOT, 'LICENSE-luma-framework.md'), 'LICENSE-luma-framework.md'),
       (os.path.join(ROOT, 'LICENSE-NVAPI.txt'), 'LICENSE-NVAPI.txt'),
       (os.path.join(ROOT, 'third_party', 'minhook', 'LICENSE.txt'), 'LICENSE-MinHook.txt'),
       (os.path.join(ROOT, 'third_party', 'imgui', 'LICENSE.txt'), 'LICENSE-ImGui.txt'),
       (os.path.join(ROOT, 'third_party', 'OpenXR-SDK', 'LICENSE'), 'LICENSE-OpenXR.txt')]
for src, name in lic:
    put(src, os.path.join(ad, name))     # installed next to the mod
    put(src, name)                       # and readable in the zip
put(os.path.join(ROOT, 'THIRD_PARTY_NOTICES.md'), 'THIRD_PARTY_NOTICES.md')
put(os.path.join(ROOT, 'THIRD_PARTY_NOTICES.md'), os.path.join(ad, 'THIRD_PARTY_NOTICES.md'))
put(os.path.join(ROOT, 'README.md'), 'README.md')

# JJ's tested settings; machine-specific and test-only keys are taken out (OFXR is his own add-on, not part of the setup).
raw = open(a.settings, 'rb').read()   # the mod writes UTF-16 once a key holds non-ASCII (WritePrivateProfileStringW); ship plain text
st = raw.decode('utf-16') if raw[:2] in (bytes([0xFF, 0xFE]), bytes([0xFE, 0xFF])) else raw.decode('latin-1')
st = re.sub(r'(?im)^(AllowOfxr)\s*=.*\r?\n?', '', st)
st = re.sub(r'(?im)^Window[ \t]*=[^\r\n]*', 'Window=0', st)   # players start in the full view (JJ's last session may end on the 3D screen)
open(os.path.join(stage, 'files', 'ac4vr.ini'), 'w', encoding='latin-1', newline='\r\n').write(st.replace('\r\n', '\n'))
open(os.path.join(stage, 'files', 'version.txt'), 'w', newline='\n').write(VERSION + '\n')

# checks: batch files CRLF, the proxies are ours, the shipped mod files are the ones JJ last played (the installed build),
# the settings file has no test switch on, the README is the player one
bad = []
for dp, _, fs in os.walk(stage):
    for f in fs:
        if f.lower().endswith('.bat'):
            b = open(os.path.join(dp, f), 'rb').read()
            if b.count(b'\n') != b.count(b'\r\n'): bad.append(f + ': not CRLF')
if b'[ac4vr-proxy]' not in open(os.path.join(stage, 'version.dll'), 'rb').read(): bad.append('version.dll is not ours')
if b'BVR_SetPostGetStateHook' not in open(os.path.join(stage, 'xinput1_3.dll'), 'rb').read(): bad.append('xinput1_3.dll is not ours')
for f in ('version.dll', 'ac4vr.dll', 'ac4vr_headaim.dll', 'xinput1_3.dll'):
    g = os.path.join(a.installed, f)
    if os.path.exists(g) and h(g) != h(os.path.join(stage, f)): bad.append(f + ' differs from the installed (tested) build')
st = open(os.path.join(stage, 'files', 'ac4vr.ini'), encoding='latin-1').read()
if '[AC4VR]' not in st: bad.append('ac4vr.ini lacks [AC4VR]')
if re.search(r'(?im)^(MenuClip|FovLate|CullProj|UvEye)\s*=\s*1', st): bad.append('ac4vr.ini has a test switch on')
if 'Looked up' in open(os.path.join(stage, 'README.md'), encoding='utf-8').read(): bad.append('README is a development note')
if bad:
    print('REFUSED:', *bad, sep='\n  '); sys.exit(1)

if os.path.exists(zpath): os.remove(zpath)
with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
    for dp, _, fs in os.walk(stage):
        for f in sorted(fs):
            full = os.path.join(dp, f)
            arc = os.path.relpath(full, stage).replace(os.sep, '/')
            z.write(full, arc, zipfile.ZIP_STORED if f.lower().endswith(('.dll', '.exe')) else zipfile.ZIP_DEFLATED)
with zipfile.ZipFile(zpath) as z:
    assert z.testzip() is None
    names = z.namelist()
    assert not any('\\' in n for n in names), 'backslash in an entry name'
for n in names: print('  ', n)
print(f'{zpath}: {len(names)} files, {os.path.getsize(zpath) / 1e6:.1f} MB, sha256 {h(zpath)}')
