"""Relabel control panel parts of view 947 for the 3DO:
 - the DETAIL slider becomes CURSOR (pointer speed, see src/res.c);
 - the QUIT button becomes MEMORY (the save-memory manager).

Relabel the control panel's DETAIL slider as CURSOR (it becomes the 3DO
pointer-speed slider, see the 903 patches in src/res.c).

The new label is assembled from letters of the panel's own labels (SCORE,
VOLUME, SPEED in view 947), so it matches them exactly.  Works on a
converted view (convgfx.py format).

    python3 tools/viewlabel.py data/947.V56      # patch in place (idempotent)
"""
import struct, sys

INK, SHADOW, BG, HILITE = 16, 17, 19, 22
PRI = {INK: 4, SHADOW: 3, HILITE: 2, BG: 1}


def _cel(d, l, c):
    _, nc, _, to = struct.unpack_from('<BBHI', d, 8 + l * 8)
    w, h, dx, dy, key, _, _, ro = struct.unpack_from('<HHhhBBHI', d, to + c * 16)
    out = bytearray([key]) * (w * h); i = 0; p = ro
    while i < w * h:
        b = d[p]; p += 1; run = b & 63; k = b & 0xC0
        if k == 0x40: run += 64; k = 0
        if k == 0: out[i:i + run] = d[p:p + run]; p += run
        elif k == 0x80: out[i:i + run] = bytes([d[p]]) * run; p += 1
        i += run
    return w, h, out


def _letter(d, l, c, n):
    """columns (border, ink..., shadow) of the n-th letter of a label cel"""
    w, h, o = _cel(d, l, c)
    ink = [any(o[y * w + x] == INK for y in range(h)) for x in range(w)]
    runs = []; x = 0
    while x < w:
        if ink[x]:
            s = x
            while x < w and ink[x]: x += 1
            runs.append((s, x))
        else: x += 1
    s, e = runs[n]
    return [[o[y * w + x] for y in range(h)] for x in range(s - 1, e + 1)]


def _word(d, spec):
    cols = []
    for l, c, n in spec:
        g = _letter(d, l, c, n)
        if cols:   # neighbouring letters share a column
            a = cols.pop()
            g[0] = [p if PRI.get(p, 0) >= PRI.get(q, 0) else q for p, q in zip(a, g[0])]
        cols += g
    cols[-1] = [BG if v == HILITE else v for v in cols[-1]]
    return cols


SCORE, VOLUME, SPEED = (10, 0), (0, 3), (0, 2)
CURSOR = [SCORE + (1,), VOLUME + (3,), SCORE + (3,), SPEED + (0,), SCORE + (2,), SCORE + (3,)]


def relabel(d):
    """d: converted view 947 without the 2-byte resource header"""
    d = bytearray(d)
    _, _, _, to = struct.unpack_from('<BBHI', d, 8)          # loop 0
    e = to + 4 * 16                                           # cel 4 = DETAIL
    w, h, dx, dy, key, a, b, ro = struct.unpack_from('<HHhhBBHI', d, e)
    if w != 32:                                               # CURSOR already done
        return _quit_to_memory(d)
    cols = _word(d, CURSOR)
    W = len(cols)
    pix = bytes(cols[x][y] for y in range(h) for x in range(W))
    rle = bytearray(); i = 0
    while i < len(pix):                                       # literal runs
        n = min(63, len(pix) - i); rle.append(n); rle += pix[i:i + n]; i += n
    # append the cel data after the palette; the palette offset is unchanged
    while len(d) & 3: d.append(0)
    newro = len(d); d += rle
    struct.pack_into('<HHhhBBHI', d, e, W, h, W // 2, dy, key, a, b, newro)
    return _quit_to_memory(d)


QUIT_INK = 0   # filled in on first use


def _quit_to_memory(d):
    d = bytearray(d)
    m = _btn_mask(bytes(d), 5)
    # QUIT's ink starts at column 14; MEMORY's (centred, wider) further left
    first = min(i % 50 for i, v in enumerate(m) if v)
    if first == 14:
        relabel_button(d, 5, "MEMORY")
    return bytes(d)


# ---- buttons (loops 2-9: 50x15, cel 0 up, cel 1 pressed) ----
# The button lettering is a 5x7 font with 1-pixel strokes, embossed.  New
# labels are drawn from that font; the emboss is copied from the existing
# buttons: each pixel takes the colour that the same neighbourhood of ink
# has on the panel's own buttons.
from collections import Counter, defaultdict

BTN_FONT = {
    'M': ["#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#"],
    'E': ["####", "#...", "#...", "###.", "#...", "#...", "####"],
    'O': [".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."],
    'R': ["####.", "#...#", "#...#", "####.", "#...#", "#...#", "#...#"],
    'Y': ["#...#", "#...#", "#...#", ".###.", "..#..", "..#..", "..#.."],
}


def _cel_px(d, l, c):
    return _cel(d, l, c)


def _btn_mask(d, l):
    w, h, o = _cel(d, l, 0)
    return [1 if v == INK and 3 <= i // w < 12 and 3 <= i % w < 47 else 0 for i, v in enumerate(o)]


def _key(m, w, h, x, y, s):
    k = 0
    for dx, dy in ((-1, -1), (0, -1), (1, -1), (-1, 0), (0, 0), (1, 0), (-1, 1), (0, 1), (1, 1), (-2, 0), (0, -2), (2, 0), (0, 2)):
        xx, yy = x + dx - s, y + dy - s
        k = k * 2 + (1 if 0 <= xx < w and 0 <= yy < h and m[yy * w + xx] else 0)
    return k


def _learn(d):
    tabs = [defaultdict(Counter), defaultdict(Counter)]
    for l in range(2, 10):
        m = _btn_mask(d, l)
        for c in (0, 1):
            w, h, o = _cel(d, l, c)
            for y in range(3, 13):
                for x in range(3, 48):
                    tabs[c][_key(m, w, h, x, y, c)][o[y * w + x]] += 1
    return [{k: v.most_common(1)[0][0] for k, v in t.items()} for t in tabs]


def _blank(d, l, c):
    """the button with its lettering painted over by the plain face"""
    w, h, o = _cel(d, l, c)
    o = bytearray(o)
    for y in range(3, 13):
        face = o[y * w + 5]
        for x in range(6, 45): o[y * w + x] = face
    return w, h, o


def _word_mask(text, w, h):
    cols = []
    for i, ch in enumerate(text):
        g = BTN_FONT[ch]
        if i: cols += [[0] * 7, [0] * 7]
        for x in range(len(g[0])): cols.append([1 if g[y][x] == '#' else 0 for y in range(7)])
    m = [0] * (w * h)
    x0 = 3 + (44 - len(cols) + 1) // 2
    for x, col in enumerate(cols):
        for y in range(7): m[(4 + y) * w + x0 + x] = col[y]
    return m


def _replace_cel(d, l, c, w, h, pix):
    _, _, _, to = struct.unpack_from('<BBHI', d, 8 + l * 8)
    e = to + c * 16
    ow, oh, dx, dy, key, a, b, ro = struct.unpack_from('<HHhhBBHI', d, e)
    rle = bytearray(); i = 0
    while i < len(pix):
        n = min(63, len(pix) - i); rle.append(n); rle += pix[i:i + n]; i += n
    while len(d) & 3: d.append(0)
    newro = len(d); d += rle
    struct.pack_into('<HHhhBBHI', d, e, w, h, dx, dy, key, a, b, newro)


def _learn_pressed(d):
    """pressed colour from the up-state colours around the pixel up-left of it"""
    t = defaultdict(Counter)
    for l in range(2, 10):
        w, h, n = _cel(d, l, 0)
        _, _, p = _cel(d, l, 1)
        for y in range(4, 13):
            for x in range(4, 47):
                t[_nkey(n, w, x - 1, y - 1)][p[y * w + x]] += 1
    return {k: v.most_common(1)[0][0] for k, v in t.items()}


def _nkey(n, w, x, y):
    return tuple(n[(y + j) * w + x + i] for j in (-1, 0, 1) for i in (-1, 0, 1))


def relabel_button(d, loop, text):
    """d: bytearray of the converted view (no resource header)"""
    src = bytes(d)
    tabs = _learn(src)
    ptab = _learn_pressed(src)
    w, h, base = _blank(src, loop, 0)
    m = _word_mask(text, w, h)
    up = bytearray(base)
    for y in range(3, 13):
        for x in range(3, 48):
            if m[y * w + x]:
                up[y * w + x] = INK
                continue
            k = _key(m, w, h, x, y, 0)
            if k not in tabs[0]:   # unseen neighbourhood: the closest one seen (no stroke here)
                k = min((t for t in tabs[0] if (t >> 8) & 1 == 0), key=lambda t: (bin(t ^ k).count('1'), t))
            up[y * w + x] = tabs[0][k]
    _, _, pbase = _blank(src, loop, 1)
    down = bytearray(pbase)
    for y in range(4, 13):
        for x in range(4, 47):
            k = _nkey(up, w, x - 1, y - 1)
            if k not in ptab:
                k = max(ptab, key=lambda t: (sum(a == b for a, b in zip(t, k)), t))
            down[y * w + x] = ptab[k]
    _replace_cel(d, loop, 0, w, h, bytes(up))
    _replace_cel(d, loop, 1, w, h, bytes(down))

if __name__ == '__main__':
    f = sys.argv[1]
    raw = open(f, 'rb').read()
    out = raw[:2] + relabel(raw[2:])
    open(f, 'wb').write(out)
    print('%s: %s' % (f, 'relabelled' if out != raw else 'unchanged'))
