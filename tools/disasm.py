"""Quick SCI1.1 disassembler for debugging: disasm.py <data dir> <script> [object]"""
import sys, struct, os
D = sys.argv[1]
def rd(n, e):
    b = open(os.path.join(D, '%d.%s' % (n, e)), 'rb').read(); return b[2:]
w = lambda b, o: struct.unpack_from('<H', b, o)[0]
voc = rd(997, 'VOC'); cnt = w(voc, 0) + 1
SEL = []
for i in range(cnt):
    o = w(voc, 2 + i * 2); l = w(voc, o); SEL.append(voc[o + 2:o + 2 + l].decode('latin1'))
KN = {}
ksrc = open(os.path.join(os.path.dirname(__file__), '..', 'src', 'kernel.c')).read()
import re
for m in re.finditer(r'\{(\d+), k_\w+, "(\w+)"\}', ksrc): KN[int(m.group(1))] = m.group(2)
OPS = ['bnot','add','sub','mul','div','mod','shr','shl','xor','and','or','neg','not','eq?','ne?','gt?','ge?','lt?','le?','ugt?','uge?','ult?','ule?','bt','bnt','jmp','ldi','push','pushi','toss','dup','link','call','callk','callb','calle','ret','send','?','?','class','?','self','super','&rest','lea','selfID','?','pprev','pToa','aTop','pTos','sTop','ipToa','dpToa','ipTos','dpTos','lofsa','lofss','push0','push1','push2','pushSelf','?']
ARGS = {0x17:'s',0x18:'s',0x19:'s',0x1a:'s',0x1c:'s',0x1f:'u',0x20:'sb',0x21:'ub',0x22:'ub',0x23:'uub',0x25:'b',0x28:'u',0x2a:'b',0x2b:'ub',0x2c:'u',0x2d:'uu',0x31:'u',0x32:'u',0x33:'u',0x34:'u',0x35:'u',0x36:'u',0x37:'u',0x38:'u',0x39:'u',0x3a:'u'}
def disasm(n, start, end, heap):
    s = rd(n, 'SCR'); p = start
    while p < end:
        op = s[p]; o = op >> 1; bw = op & 1; q = p + 1; args = []
        if op >= 0x80:
            kinds = ['ld','st','+','-']; vt = ['G','L','T','P'][o & 3]
            a = s[q] if bw else w(s, q); q += 1 if bw else 2
            name = ('%s%s%s%s' % (kinds[(o >> 4) & 3], vt, 'i' if o & 8 else '', 's' if o & 4 else 'a'))
            print('  %04x: %s %d' % (p, name, a)); p = q; continue
        for k in ARGS.get(o, ''):
            if k == 'b': args.append(s[q]); q += 1
            elif k in 'us':
                if bw: v = s[q]; q += 1; v = v - 256 if (k == 's' and v > 127) else v
                else: v = w(s, q); q += 2; v = v - 65536 if (k == 's' and v > 32767) else v
                args.append(v)
        extra = ''
        if o == 0x21: extra = KN.get(args[0], '?')
        if o in (0x1c, 0x1a) and 0 <= args[0] < len(SEL): extra = '; ' + SEL[args[0]]
        if o in (0x17, 0x18, 0x19, 0x20): extra = '-> %04x' % (q + args[0])
        if o == 0x39 or o == 0x3a:
            st = heap[args[0]:heap.find(b'\0', args[0])] if args[0] < len(heap) else b''
            extra = repr(st[:40]) if st and all(32 <= c < 127 for c in st[:5]) else ''
        print('  %04x: %s %s %s' % (p, OPS[o], ' '.join(str(a) for a in args), extra))
        p = q
        if o == 0x24 and p >= end: break
n = int(sys.argv[2]); s = rd(n, 'SCR'); h = rd(n, 'HEP')
nl = w(h, 2); p = 4 + nl * 2
objs = []
while w(h, p) == 0x1234:
    nv = w(h, p + 2); md = w(h, p + 6); nameoff = w(h, p + 16)
    name = h[nameoff:h.find(b'\0', nameoff)].decode('latin1')
    objs.append((name, md)); p += nv * 2
# collect all method/proc entry points to bound disassembly
entries = set()
for name, md in objs:
    for i in range(w(s, md)): entries.add(w(s, md + 4 + i * 4))
for i in range(w(s, 6)): entries.add(w(s, 8 + i * 2))
entries.add(len(s)); entries = sorted(entries)
want = sys.argv[3] if len(sys.argv) > 3 else None
for name, md in objs:
    if want and name != want: continue
    for i in range(w(s, md)):
        sel = w(s, md + 2 + i * 4); off = w(s, md + 4 + i * 4)
        end = min(e for e in entries if e > off)
        print('%s::%s @%04x' % (name, SEL[sel] if sel < len(SEL) else sel, off))
        try: disasm(n, off, end, h)
        except IndexError: print('  <truncated>')
if want == 'procs':
    for i in range(w(s, 6)):
        off = w(s, 8 + i * 2)
        if off < len(s) and off not in [x for x in []]:
            print('export %d @%04x' % (i, off))
