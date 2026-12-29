"""Convert KQ6 CD SEQ movies to the port's "SQ1" format: whole-screen
skip/copy deltas between consecutive 320x200 frames, which are much smaller
than SEQ's full frames and cheap to apply on the 3DO.

SQ1: "SQ1\\0", u16 frames, u16 0, 768-byte RGB palette, u32 offsets[frames+1]
     (from file start), then per frame a token stream over the 64000-pixel
     screen: u16 LE t; t & 0x8000: copy (t & 0x7FFF) literal bytes that follow,
     else skip t pixels.  All little-endian.
usage: seqconv.py <in.SEQ> <out.SQ1> [png-of-frame-N]"""
import struct, sys, os

W, H = 320, 200

def seq_frames(d):
    n = struct.unpack_from('<H', d, 0)[0]
    pc = struct.unpack_from('<I', d, 2)[0]
    pal = d[6:6 + pc]
    fmt, start, count = pal[32], pal[25], struct.unpack_from('<H', pal, 29)[0]
    rgb = bytearray(768); po = 37
    for c in range(start, min(256, start + count)):
        if fmt == 0: po += 1
        rgb[c * 3:c * 3 + 3] = pal[po:po + 3]; po += 3
    scr = bytearray(W * H)
    p = 6 + pc
    for i in range(n):
        w, h, left, top, key, ty = struct.unpack_from('<hhhhBB', d, p)
        fsize = struct.unpack_from('<H', d, p + 12)[0]
        rsize = struct.unpack_from('<H', d, p + 16)[0]
        off = struct.unpack_from('<I', d, p + 24)[0]
        if ty == 0:
            for y in range(h):
                o = (top + y) * W + left
                scr[o:o + w] = d[off + y * w: off + y * w + w]
            p = off + w * h
        else:
            buf = d[off:off + fsize]
            rle, lit = buf[:rsize], buf[rsize:]
            base = top * W
            row, col, lp, rp = 0, left, 0, 0
            def put(nb):
                nonlocal lp
                o = base + row * W + col
                scr[o:o + nb] = lit[lp:lp + nb]
            while rp < len(rle):
                op = rle[rp]; rp += 1
                if op & 0xC0 == 0xC0:
                    op &= 0x3F
                    if op == 0: row += 1; col = left
                    else: col += op
                elif op & 0x80:
                    op &= 0x3F
                    if op == 0:
                        rem = w - (col - left); put(rem); lp += rem; row += 1; col = left
                    else:
                        put(op); col += op; lp += op
                else:
                    cnt = ((op & 7) << 8) | rle[rp]; rp += 1
                    k = op >> 3
                    if k == 2: col += cnt
                    elif k == 3: put(cnt); col += cnt; lp += cnt
                    elif k == 6:
                        if cnt == 0: cnt = h - row
                        for _ in range(cnt):
                            o = base + row * W + left; scr[o:o + w] = lit[lp:lp + w]; lp += w; row += 1
                    elif k == 7:
                        if cnt == 0: cnt = h - row
                        row += cnt
                    else: raise ValueError('op %d' % k)
            p = off + fsize
        yield bytes(rgb), bytes(scr)

def delta(prev, cur):
    out = bytearray(); i = 0; n = len(cur)
    while i < n:
        j = i
        while j < n and cur[j] == prev[j] and j - i < 0x7FFF: j += 1
        if j > i: out += struct.pack('<H', j - i); i = j; continue
        # literal run; end it at a stretch of >= 4 unchanged pixels
        j = i; same = 0
        while j < n and j - i < 0x7FFF:
            if cur[j] == prev[j]:
                same += 1
                if same >= 4: j -= 3; break
            else: same = 0
            j += 1
        j = min(j, n)
        out += struct.pack('<H', 0x8000 | (j - i)) + cur[i:j]; i = j
    return bytes(out)

RAWFRAC = float(os.environ.get('RAWFRAC', '0.55'))

def main():
    """SQ3: "SQ3\0", u16 frames, u16 y0, u16 rows, u16 0, 768-byte palette,
    u32 offsets[frames+1], then per frame a type byte and its data, covering
    only rows y0..y0+rows-1 (the movies are letterboxed):
      0 = LZ4 block of the whole band
      2 = the band uncompressed, after 0-3 pad bytes that word-align it in the file
      1 = changes from the previous frame: u16 ops, n = skip n pixels,
          0x8000|n = n literal pixels follow (whichever of the two is smaller)"""
    import lz4.block as L
    d = open(sys.argv[1], 'rb').read()
    frames = list(seq_frames(d))
    pal = frames[0][0]
    y0, y1 = 200, 0
    for _, s in frames:
        for y in range(200):
            if any(s[y * 320:(y + 1) * 320]): y0 = min(y0, y); y1 = max(y1, y)
    y0 &= ~1; y1 = (y1 + 2) & ~1                     # even band for the line-pair framebuffer
    rows = y1 - y0
    blobs = []; prev = None; band_of = []
    for _, s in frames:
        band = s[y0 * 320:y1 * 320]
        band_of.append(band)
        full = b'\0' + L.compress(band, mode='high_compression', compression=12, store_size=False)
        # LZ4 costs the 3DO's cacheless ARM ~140 ms a frame on busy images:
        # send those raw (one word copy) unless LZ4 saves a lot of disc reading
        if len(full) > RAWFRAC * len(band): full = None
        if prev is not None:
            dl = b'\1' + delta(prev, band)
            if full is None or len(dl) < len(full): full = dl
        blobs.append(full); prev = band
    n = len(blobs)
    hdr = b'SQ3\0' + struct.pack('<HHHH', n, y0, rows, 0) + pal
    o = len(hdr) + 4 * (n + 1); offs = []
    for i, b in enumerate(blobs):
        if b is None:       # raw: pad after the type byte so the pixels are word aligned
            b = blobs[i] = b'\2' + bytes((4 - (o + 1) % 4) % 4) + band_of[i]
        offs.append(o); o += len(b)
    offs.append(o)
    with open(sys.argv[2], 'wb') as f:
        f.write(hdr + struct.pack('<%dI' % (n + 1), *offs) + b''.join(blobs))
    print(sys.argv[1], n, 'frames', 'band', y0, rows, len(d), '->', o, 'max', max(len(b) for b in blobs))

main()
