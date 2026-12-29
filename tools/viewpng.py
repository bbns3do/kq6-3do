import sys, struct
from PIL import Image
sys.path.insert(0, 'tools')
d = open('data/%s.V56' % sys.argv[1], 'rb').read()[2:]
pal = open('data/999.PAL', 'rb').read()[2:]
P = []
for i in range(256): P += list(pal[260 + i * 4 + 1:260 + i * 4 + 4])
po = struct.unpack_from('<I', d, 4)[0]
if po:
    for i in range(256):
        if d[po + 260 + i * 4]: P[i*3:i*3+3] = d[po + 260 + i * 4 + 1:po + 264 + i * 4]
nl = d[0]; imgs = []
for l in range(nl):
    m, nc, _, to = struct.unpack_from('<BBHI', d, 8 + l * 8)
    for c in range(min(nc, 4)):
        w, h, dx, dy, key, _, _, ro = struct.unpack_from('<HHhhBBHI', d, to + c * 16)
        out = bytearray([key]) * (w * h); i = 0; p = ro
        while i < w * h:
            b = d[p]; p += 1; run = b & 63; k = b & 0xC0
            if k == 0x40: run += 64; k = 0
            if k == 0: out[i:i + run] = d[p:p + run]; p += run
            elif k == 0x80: out[i:i + run] = bytes([d[p]]) * run; p += 1
            i += run
        im = Image.frombytes('P', (w, h), bytes(out)); im.putpalette(P); imgs.append(im.convert('RGB'))
W = sum(i.width for i in imgs) + 4 * len(imgs); H = max(i.height for i in imgs)
S = Image.new('RGB', (W, H), (255, 0, 255)); x = 0
for i in imgs: S.paste(i, (x, 0)); x += i.width + 4
S = S.resize((S.width * 2, S.height * 2)); S.save('/tmp/view%s.png' % sys.argv[1]); print(nl, [(i.width, i.height) for i in imgs[:6]])
