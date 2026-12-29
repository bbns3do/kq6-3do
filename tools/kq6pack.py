"""Flatten KQ6 CD resources into one directory of "<num>.<EXT>" files for the
3DO port (2-byte patch header kept so the engine's loader is unchanged).
Views, pics and palettes are converted to the port's formats (convgfx.py).
usage: kq6pack.py <KQ6 game dir> <out dir>"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sci11res as R, convgfx as G, viewlabel

EXT = {0:'V56',1:'P56',2:'SCR',3:'TEX',4:'SND',6:'VOC',7:'FON',9:'PAT',11:'PAL',15:'MSG',16:'MAP',17:'HEP'}

def main(src, dst):
    os.makedirs(dst, exist_ok=True)
    res = R.load_all(src)
    n = tot = 0
    for (t, num), d in sorted(res.items()):
        if t not in EXT: continue
        if t == 16 and num == 65535: continue        # sfx map: handled by the audio packer
        if t == 0:
            d = G.convert_view(d)
            if num == 947: d = viewlabel.relabel(d)   # DETAIL -> CURSOR
        elif t == 1: d = G.convert_pic(d)
        elif t == 11: d = G.palette_to_sci1(d)
        with open(os.path.join(dst, '%d.%s' % (num, EXT[t])), 'wb') as f:
            f.write(bytes([0x80 | t, 0]) + d)
        n += 1; tot += len(d) + 2
    # the game checks for this file to turn on CD speech
    with open(os.path.join(dst, 'KQ6CD'), 'wb') as f: f.write(b'KQ6CD')
    print(n, 'files', tot, 'bytes')

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
