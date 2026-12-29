"""Convert SCI1.1 views / pics / palettes into the port's runtime formats.

Palette (runtime): SCI1 layout, 260 header bytes + 256 x (used,r,g,b).
View (runtime, "V11"):
  0  u8 nloops   1 u8 flags (1 = not scalable)  2 u16 0  4 u32 palette offset (0 = none)
  8  per loop 8 bytes: u8 mirror, u8 ncels, u16 0, u32 cel table offset
  cel 16 bytes: u16 w, u16 h, s16 dx, s16 dy, u8 clearKey, u8 0, u16 0, u32 rle offset
  rle: single-stream SCI1 VGA RLE (00-3F/40-7F literal, 80 fill, C0 skip)
Pic (runtime): SCI1 VGA opcodes; FE 02 palette, FE 05 x y u32 len cel (as FE 01
  but 32-bit length), the original vector data, FE 04 bands.
"""
import struct

def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def s16(b, o): return struct.unpack_from('<h', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]

def palette_to_sci1(d):
    out = bytearray(260 + 1024)
    if (d[0] == 0 and d[1] == 1) or (d[0] == 0 and d[1] == 0 and u16(d, 29) == 0):
        out[260:] = d[260:260 + 1024]
        return bytes(out)
    fmt = d[32]; start = d[25]; count = u16(d, 29); p = 37
    for c in range(start, min(256, start + count)):
        if fmt == 0: used = d[p]; p += 1
        else: used = 1
        out[260 + c * 4: 264 + c * 4] = bytes([used, d[p], d[p + 1], d[p + 2]]); p += 3
    return bytes(out)

def unpack_cel(d, w, h, rle, lit, key):
    n = w * h
    if not rle:
        return bytes(d[lit:lit + n])
    out = bytearray([key]) * n
    i = 0
    while i < n:
        b = d[rle]; rle += 1
        run = b & 0x3F; k = b & 0xC0
        if k == 0x40: run += 64; k = 0
        if k == 0:
            out[i:i + run] = d[lit:lit + run]; lit += run
        elif k == 0x80:
            out[i:i + run] = bytes([d[lit]]) * run; lit += 1
        i += run
    return bytes(out[:n])

def rle_encode(pix, key):
    out = bytearray(); i = 0; n = len(pix)
    while i < n:
        c = pix[i]; j = i + 1
        while j < n and pix[j] == c and j - i < 63: j += 1
        run = j - i
        if c == key:
            out.append(0xC0 | run); i = j; continue
        if run >= 3:
            out += bytes([0x80 | run, c]); i = j; continue
        # literal run until a skip or a fill of >= 3
        s = i
        while i < n and i - s < 127:
            c = pix[i]
            if c == key: break
            j = i + 1
            while j < n and pix[j] == c and j - i < 3: j += 1
            if j - i >= 3: break
            i += 1
        L = i - s
        if L <= 63: out.append(L)
        else: out.append(0x40 | (L - 64))
        out += pix[s:i]
    return bytes(out)

def convert_view(d):
    hs = u16(d, 0) + 2
    nl = d[2]
    flags = 1 if d[5] & 1 else 0   # informational
    pal = u32(d, 8)
    lsz, csz = d[12], d[13]
    loops = []
    for l in range(nl):
        ld = hs + l * lsz
        seek = d[ld]
        mirror = 0
        if seek != 255:
            mirror = 1; ld = hs + seek * lsz
        nc = d[ld + 2]
        cd = u32(d, ld + 12)
        cels = []
        for c in range(nc):
            e = cd + c * csz
            w, h = u16(d, e), u16(d, e + 2)
            dx, dy = s16(d, e + 4), s16(d, e + 6)
            key = d[e + 8]
            rle, lit = u32(d, e + 24), u32(d, e + 28)
            cels.append((w, h, dx, dy, key, (cd, c, rle, lit)))
        loops.append((mirror, cels, seek if mirror else l))
    # encode each distinct cel once
    out = bytearray(8 + 8 * nl)
    celcache = {}
    loopTab = {}
    for li, (mirror, cels, src) in enumerate(loops):
        if src in loopTab:
            to = loopTab[src]
        else:
            to = len(out)
            out += bytes(16 * len(cels))
            for ci, (w, h, dx, dy, key, ident) in enumerate(cels):
                if ident not in celcache:
                    pix = unpack_cel(d, w, h, ident[2], ident[3], key)
                    celcache[ident] = len(out)
                    out += rle_encode(pix, key)
                    while len(out) & 3: out.append(0)
                struct.pack_into('<HHhhBBHI', out, to + ci * 16, w, h, dx, dy, key, 0, 0, celcache[ident])
            loopTab[src] = to
        struct.pack_into('<BBHI', out, 8 + li * 8, mirror, len(cels), 0, to)
    po = 0
    if pal:
        po = len(out); out += palette_to_sci1(d[pal:])
    struct.pack_into('<BBHI', out, 0, nl, flags, 0, po)
    return bytes(out)

def convert_pic(d):
    nb = d[3]; has_cel = d[4]
    vec = u32(d, 16); palp = u32(d, 28); celh = u32(d, 32)
    out = bytearray()
    if has_cel:
        out += b'\xFE\x02' + palette_to_sci1(d[palp:])
        w, h = u16(d, celh), u16(d, celh + 2)
        dx, dy = s16(d, celh + 4), s16(d, celh + 6)
        key = d[celh + 8]
        rle, lit = u32(d, celh + 24), u32(d, celh + 28)
        pix = unpack_cel(d, w, h, rle, lit, key)
        cel = struct.pack('<HHbBBB', w, h, 0, 0, key, 0) + rle_encode(pix, key)
        x, y = dx, dy
        out += b'\xFE\x05' + bytes([((x >> 4) & 0xF0) | ((y >> 8) & 0x0F), x & 0xFF, y & 0xFF]) + struct.pack('<I', len(cel)) + cel
    v = bytes(d[vec:])
    if v.endswith(b'\xFF'): v = v[:-1]
    out += v
    bands = bytes(min(255, u16(d, 40 + i * 2)) for i in range(14))
    out += b'\xFE\x04' + bands + b'\xFF'
    return bytes(out)
