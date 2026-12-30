#!/usr/bin/env python3
"""pack.py : makes card/ with the test core thinkelastic.quakeos30 = the os30 Quake prototype on the released 1.2.0 core.
Everything has its own name; saves and settings belong to the core (0x86). Files: Quake 1.1.3 and Quake II 1.2.0 as released."""
import json, os, shutil, zipfile
os.chdir(os.path.dirname(os.path.abspath(__file__))); N = 'thinkelastic.quakeos30'
q, q2 = zipfile.ZipFile('src/quake-v1.1.3.zip'), zipfile.ZipFile('src/quake2-v1.2.0.zip'); shutil.rmtree('card', ignore_errors=True)
def w(p, b): p = 'card/' + p; os.makedirs(os.path.dirname(p), exist_ok=True); open(p, 'wb').write(b)
J = lambda o: json.dumps(o, indent=2).encode()
C, C2, A = 'Cores/ThinkElastic.quake/', 'Cores/thinkelastic.quake2/', 'Assets/quake/common/'
for f in ('audio', 'input', 'interact', 'variants', 'video'): w(f'Cores/{N}/{f}.json', q2.read(C2 + f + '.json'))
for f in ('os30.rbf_r', 'loader.bin'): w(f'Cores/{N}/{f}', q2.read(C2 + f))
w(f'Cores/{N}/icon.bin', q.read(C + 'icon.bin'))
c = json.loads(q2.read(C2 + 'core.json')); m = c['core']['metadata']
m.update(platform_ids=['quake'], shortname='quakeos30', description='Quake on os30 (test, not everything is drawn yet)', version='0.0.1', date_release='2026-12-30'); w(f'Cores/{N}/core.json', J(c))
d = json.loads(q.read(C + 'data.json')); k = 0
for s in d['data']['data_slots']:
    if s['id'] == 2: del s['address']; s['deferload'] = True	# as on the other os30 cores
    if s.get('nonvolatile'): assert int(str(s['parameters']), 0) == 0x84, s; s['parameters'] = '0x86'; k += 1
assert k == 11, k; w(f'Cores/{N}/data.json', J(d))
for size, mode in (('640x480', 1), ('320x240', 0)):
    j = json.loads(q.read('Assets/quake/ThinkElastic.quake/Quake.json')); names = {1: 'os-quakeos30.bin', 2: f'quakeos30-{size[:3]}.ini', 3: 'quakeos30.elf'}
    for s in j['instance']['data_slots']: s['filename'] = names.get(s['id'], s['filename'])
    w(f'Assets/quake/{N}/Quake {size}.json', J(j))
    b = q.read(A + 'quake.ini').decode(); assert 'ELF=quake.elf' in b and '\nARGS=\n' in b.replace('\r', '')
    w(A + names[2], b.replace('ELF=quake.elf', 'ELF=quakeos30.elf').replace('ARGS=', f'ARGS=-of_mode {mode}').encode())
assert q.read(A + 'os.bin') == q2.read('Assets/quake2/common/os.bin'); w(A + 'os-quakeos30.bin', q.read(A + 'os.bin'))
w(A + 'quakeos30.elf', open('quakeos30.elf', 'rb').read())
