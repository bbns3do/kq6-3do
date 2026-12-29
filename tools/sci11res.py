"""SCI1.1 resource access for KQ6 CD: maps, volumes, DCL decompression."""
import struct, os

TYPES = {0:'view',1:'pic',2:'script',3:'text',4:'sound',5:'memory',6:'vocab',7:'font',
         8:'cursor',9:'patch',10:'bitmap',11:'palette',12:'cdaudio',13:'audio',14:'sync',
         15:'message',16:'map',17:'heap',18:'audio36',19:'sync36'}

# ---- PKWare DCL explode (after zlib contrib/blast.c) ----
_LITLEN = [11,124,8,7,28,7,188,13,76,4,10,8,12,10,12,10,8,23,8,9,7,6,7,8,7,6,55,8,23,24,12,11,7,9,11,12,6,7,22,5,7,24,6,11,9,6,7,22,7,11,38,7,9,8,25,11,8,11,9,12,8,12,5,38,5,38,5,11,7,5,6,21,6,10,53,8,7,24,10,27,44,253,253,253,252,252,252,13,12,45,12,45,12,61,12,45,44,173]
_LENLEN = [2,35,36,53,38,23]
_DISTLEN = [2,20,53,230,247,151,248]
_BASE = [3,2,4,5,6,7,8,9,10,12,16,24,40,72,136,264]
_EXTRA = [0,0,0,0,0,0,0,0,1,2,3,4,5,6,7,8]

def _construct(rep):
    lengths = []
    for b in rep:
        lengths += [b & 15] * ((b >> 4) + 1)
    # canonical decode table: dict (len, code) -> symbol with blast's inverted bits
    count = [0] * 14
    for l in lengths: count[l] += 1
    offs = [0] * 14
    for l in range(1, 13): offs[l + 1] = offs[l] + count[l]
    sym = [0] * len(lengths)
    for s, l in enumerate(lengths):
        if l: sym[offs[l]] = s; offs[l] += 1
    table = {}
    code = first = index = 0
    for l in range(1, 14):
        c = count[l]
        for k in range(c):
            table[(l, first + k)] = sym[index + k]
        index += c; first = (first + c) << 1
    return table

_LIT = _construct(_LITLEN); _LEN = _construct(_LENLEN); _DIST = _construct(_DISTLEN)

def dcl_explode(src, outlen):
    pos = 0; bitbuf = 0; bitcnt = 0
    n = len(src)
    def need(k):
        nonlocal pos, bitbuf, bitcnt
        while bitcnt < k:
            bitbuf |= (src[pos] if pos < n else 0) << bitcnt; pos += 1; bitcnt += 8
    def bits(k):
        nonlocal bitbuf, bitcnt
        need(k); v = bitbuf & ((1 << k) - 1); bitbuf >>= k; bitcnt -= k; return v
    def decode(t):
        code = 0
        for l in range(1, 14):
            code |= bits(1) ^ 1
            s = t.get((l, code))
            if s is not None: return s
            code <<= 1
        raise ValueError('bad code')
    lit = bits(8); dict_ = bits(8)
    if lit > 1 or dict_ < 4 or dict_ > 6: raise ValueError('bad dcl header')
    out = bytearray()
    while len(out) < outlen:
        if bits(1):
            s = decode(_LEN)
            ln = _BASE[s] + bits(_EXTRA[s])
            if ln == 519: break
            sh = 2 if ln == 2 else dict_
            dist = (decode(_DIST) << sh) + bits(sh) + 1
            st = len(out) - dist
            for i in range(ln): out.append(out[st + i])
        else:
            out.append(decode(_LIT) if lit else bits(8))
    return bytes(out)

def read_map(path):
    d = open(path, 'rb').read()
    hdr = []; i = 0
    while d[i] != 0xFF:
        hdr.append((d[i] & 0x7F, struct.unpack_from('<H', d, i + 1)[0])); i += 3
    hdr.append((None, struct.unpack_from('<H', d, i + 1)[0]))
    ents = []
    for (t, o), (_, o2) in zip(hdr, hdr[1:]):
        for p in range(o, o2, 5):
            num = struct.unpack_from('<H', d, p)[0]
            off = (d[p + 2] | d[p + 3] << 8 | d[p + 4] << 16) << 1
            ents.append((t, num, off))
    return ents

def read_res(vol, off):
    t, num, packed, unpacked, method = struct.unpack_from('<BHHHH', vol, off)
    data = vol[off + 9: off + 9 + packed]
    if method == 0: out = bytes(data[:unpacked])
    elif method in (18, 19, 20): out = dcl_explode(data, unpacked)
    else: raise ValueError('compression %d' % method)
    if len(out) != unpacked: raise ValueError('size mismatch %d/%d' % (len(out), unpacked))
    return t & 0x7F, num, out

def load_all(gamedir):
    res = {}
    for mapf, volf in (('RESOURCE.MAP', 'RESOURCE.000'), ('MESSAGE.MAP', 'RESOURCE.MSG')):
        vol = open(os.path.join(gamedir, volf), 'rb').read()
        for t, num, off in read_map(os.path.join(gamedir, mapf)):
            rt, rn, data = read_res(vol, off)
            assert rt == t and rn == num, (t, num, rt, rn)
            res[(t, num)] = data
    # loose patch files in the game dir override
    ext = {'SCR':2,'HEP':17,'MAP':16,'V56':0,'P56':1,'TEX':3,'SND':4,'VOC':6,'FON':7,'PAT':9,'PAL':11,'MSG':15}
    for f in os.listdir(gamedir):
        b, _, e = f.upper().rpartition('.')
        if e in ext and b.isdigit():
            d = open(os.path.join(gamedir, f), 'rb').read()
            hs = 2 + d[1] if d[0] & 0x80 else 0
            res[(ext[e], int(b))] = d[hs:] if d[0] & 0x7F == ext[e] else d[2:]
    return res

def parse_sfx_map(d):
    """map 65535 (patch-file body): u16 num, u24 delta-offset; returns {num: offset}"""
    out = {}; off = 0
    for p in range(0, len(d) - 4, 5):
        n = struct.unpack_from('<H', d, p)[0]
        if n == 0xFFFF: break
        off += d[p + 2] | d[p + 3] << 8 | d[p + 4] << 16
        out[n] = off
    return out

def parse_audio36_map(d):
    """room audio map: u32 base, then entries (noun,verb,cond,seq|flags) u24 delta [u16 sync] [u16 rave]."""
    off = struct.unpack_from('<I', d, 0)[0]; p = 4; out = []
    while p + 4 <= len(d):
        if d[p:p+4] == b'\xff\xff\xff\xff': break
        noun, verb, cond, seq = d[p], d[p+1], d[p+2], d[p+3]; p += 4
        off += d[p] | d[p+1] << 8 | d[p+2] << 16; p += 3
        sync = rave = 0
        if seq & 0x80: sync = struct.unpack_from('<H', d, p)[0]; p += 2
        if seq & 0x40: rave = struct.unpack_from('<H', d, p)[0]; p += 2
        out.append(((noun, verb, cond, seq & 0x3F), off, sync, rave))
    return out

def sol_header(b, off):
    """returns (rate, flags, size, hdrlen) for a SOL audio resource at off"""
    if b[off] & 0x7F != 13 and b[off] != 0x8D: return None
    hl = b[off + 1]
    if b[off + 2:off + 5] != b'SOL': return None
    rate, flags = struct.unpack_from('<HB', b, off + 6)
    size = struct.unpack_from('<I', b, off + 9)[0]
    return rate, flags, size, 2 + hl
