"""Assemble the disc data directory: RES.PAK (resources + .AUD clips),
MUSIC.PAK (all songs as mono, see tools/muspack.c), spk/*.SPK.   usage: mkdisc.py <data> <audio> <music> <out>"""
import os, sys, struct, shutil
data, audio, music, out = sys.argv[1:5]
os.makedirs(os.path.join(out, 'spk'), exist_ok=True)
files = {}
for d, exts in ((data, None), (audio, ('AUD',))):
    for f in os.listdir(d):
        e = f.rpartition('.')[2]
        if exts and e not in exts: continue
        if e in ('raw', 'SPK', 'MUS', 'log'): continue
        if f.startswith('.'): continue
        assert len(f) <= 12, f
        files[f] = os.path.join(d, f)
names = sorted(files, key=lambda s: s.encode())
hdr = b'PAK1' + struct.pack('<I', len(names))
off = len(hdr) + 20 * len(names)
idx = bytearray(); blobs = []
for n in names:
    b = open(files[n], 'rb').read()
    idx += n.encode().ljust(12, b'\0') + struct.pack('<II', off, len(b))
    blobs.append(b); off += len(b)
    while off & 3: blobs.append(b'\0'); off += 1
with open(os.path.join(out, 'RES.PAK'), 'wb') as f:
    f.write(hdr + idx)
    for b in blobs: f.write(b)
def link(a, b):
    if os.path.exists(b): os.remove(b)
    try: os.link(a, b)
    except OSError: shutil.copyfile(a, b)
for f in os.listdir(audio):
    if f.endswith('.SPK'): link(os.path.join(audio, f), os.path.join(out, 'spk', f))
seqdir = os.path.join(os.path.dirname(music.rstrip('/')) or '.', 'seq')
if os.path.isdir(seqdir):
    os.makedirs(os.path.join(out, 'seq'), exist_ok=True)
    for f in os.listdir(seqdir):
        if f.endswith('.SQ3'): link(os.path.join(seqdir, f), os.path.join(out, 'seq', f))
here = os.path.dirname(os.path.abspath(__file__))
mp = os.path.join(here, '..', 'build', 'muspack')
if not os.path.exists(mp):
    import subprocess
    subprocess.check_call(['gcc', '-O2', '-o', mp, os.path.join(here, 'muspack.c'), '-lm'])
import subprocess
subprocess.check_call([mp, music, os.path.join(out, 'MUSIC.PAK')])
if os.path.isdir(os.path.join(out, 'mus')): shutil.rmtree(os.path.join(out, 'mus'))
print(len(names), 'resources in RES.PAK,', off, 'bytes')
