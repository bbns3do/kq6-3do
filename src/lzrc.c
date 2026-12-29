/* lzrc: small LZ77 + adaptive binary range coder for save games.

   Save games are a heap snapshot XORed with a fresh heap: mostly zeros,
   plus SCI list nodes and objects, which repeat with small distances.  The
   3DO keeps saves in 32 KB of NVRAM, so they are packed with an LZMA-style
   coder (literals, matches, and a "same distance as last time" match, all
   coded bit by bit with adaptive probabilities).  About half the size of
   the zero-run coding it replaces.

   Encoder memory: a 4 KB window of hash chains (~16 KB), freed afterwards.
   Format: u32 unpacked length (LE), then the range-coded stream. */
#include <string.h>
#ifndef SCI_H
#include "sci.h"
#endif
#include "lzrc.h"

#define PB      11              /* probability precision */
#define PONE    (1 << PB)
#define MOVE    5
#define TOP     (1UL << 24)
#define WIN     4096            /* match window */
#define MINM    2
#define MAXM    (MINM + 255)
#define HBITS   12

typedef struct {
    u16 isMatch[4], isRep[2];
    u16 lit[1][0x300];
    u16 lenLow[2][8], lenMid[2][8], lenHigh[256], lenChoice[2];
    u16 slot[4][64];
    u16 dist[16][32];
} Model;

static void model_init(Model *m)
{
    u16 *p = (u16 *)m;
    u32 n = sizeof(Model) / 2;
    while (n--) *p++ = PONE / 2;
}

/* ---- range encoder ---- */
typedef struct { u32 low_lo, range; u8 low_hi; u8 cache; u32 cacheSize; u8 *out; u32 o, max; int err; } Enc;

static void shift_low(Enc *e)
{
    if (e->low_lo < 0xFF000000UL || e->low_hi) {
        u8 carry = e->low_hi;
        u8 c = e->cache;
        do {
            if (e->o < e->max) e->out[e->o++] = (u8)(c + carry); else e->err = 1;
            c = 0xFF;
        } while (--e->cacheSize);
        e->cache = (u8)(e->low_lo >> 24);
    }
    e->cacheSize++;
    e->low_lo <<= 8;
    e->low_hi = 0;
}

static void enc_bit(Enc *e, u16 *p, int bit)
{
    u32 bound = (e->range >> PB) * *p;
    if (!bit) { e->range = bound; *p = (u16)(*p + ((PONE - *p) >> MOVE)); }
    else {
        u32 old = e->low_lo;
        e->low_lo += bound;
        if (e->low_lo < old) e->low_hi = 1;
        e->range -= bound; *p = (u16)(*p - (*p >> MOVE));
    }
    while (e->range < TOP) { e->range <<= 8; shift_low(e); }
}

static void enc_direct(Enc *e, u32 v, int n)
{
    while (n--) {
        e->range >>= 1;
        if ((v >> n) & 1) {
            u32 old = e->low_lo;
            e->low_lo += e->range;
            if (e->low_lo < old) e->low_hi = 1;
        }
        while (e->range < TOP) { e->range <<= 8; shift_low(e); }
    }
}

static void enc_tree(Enc *e, u16 *probs, int bits, u32 v)
{
    u32 m = 1;
    while (bits--) { int b = (int)((v >> bits) & 1); enc_bit(e, &probs[m], b); m = (m << 1) | (u32)b; }
}

/* ---- range decoder ---- */
typedef struct { u32 range, code; const u8 *in; u32 i, n; } Dec;

static u8 dec_byte(Dec *d) { return d->i < d->n ? d->in[d->i++] : 0; }

static int dec_bit(Dec *d, u16 *p)
{
    u32 bound = (d->range >> PB) * *p;
    int bit;
    if (d->code < bound) { d->range = bound; *p = (u16)(*p + ((PONE - *p) >> MOVE)); bit = 0; }
    else { d->code -= bound; d->range -= bound; *p = (u16)(*p - (*p >> MOVE)); bit = 1; }
    while (d->range < TOP) { d->range <<= 8; d->code = (d->code << 8) | dec_byte(d); }
    return bit;
}

static u32 dec_direct(Dec *d, int n)
{
    u32 v = 0;
    while (n--) {
        d->range >>= 1;
        if (d->code >= d->range) { d->code -= d->range; v = (v << 1) | 1; } else v <<= 1;
        while (d->range < TOP) { d->range <<= 8; d->code = (d->code << 8) | dec_byte(d); }
    }
    return v;
}

static u32 dec_tree(Dec *d, u16 *probs, int bits)
{
    u32 m = 1;
    int k;
    for (k = 0; k < bits; k++) m = (m << 1) | (u32)dec_bit(d, &probs[m]);
    return m - (1UL << bits);
}

/* ---- shared coding of lengths and distances ---- */
static void enc_len(Enc *e, Model *m, u32 len, int st)
{
    len -= MINM;
    if (len < 8) { enc_bit(e, &m->lenChoice[0], 0); enc_tree(e, m->lenLow[st], 3, len); }
    else if (len < 16) { enc_bit(e, &m->lenChoice[0], 1); enc_bit(e, &m->lenChoice[1], 0); enc_tree(e, m->lenMid[st], 3, len - 8); }
    else { enc_bit(e, &m->lenChoice[0], 1); enc_bit(e, &m->lenChoice[1], 1); enc_tree(e, m->lenHigh, 8, len - 16); }
}

static u32 dec_len(Dec *d, Model *m, int st)
{
    if (!dec_bit(d, &m->lenChoice[0])) return MINM + dec_tree(d, m->lenLow[st], 3);
    if (!dec_bit(d, &m->lenChoice[1])) return MINM + 8 + dec_tree(d, m->lenMid[st], 3);
    return MINM + 16 + dec_tree(d, m->lenHigh, 8);
}

static int top_bit(u32 v) { int n = 0; while (v >> 1) { v >>= 1; n++; } return n; }

/* distance 1..WIN: slot = 2*log2 + next bit (as LZMA), the rest direct/modelled */
static void enc_dist(Enc *e, Model *m, u32 dist, u32 len)
{
    u32 v = dist - 1, slot;
    int lc = len - MINM < 3 ? (int)(len - MINM) : 3;
    if (v < 4) slot = v;
    else { int t = top_bit(v); slot = (u32)(t * 2) + ((v >> (t - 1)) & 1); }
    enc_tree(e, m->slot[lc], 6, slot);
    if (slot >= 4) {
        int nb = (int)(slot >> 1) - 1;
        u32 base = (2 | (slot & 1)) << nb, rest = v - base;
        if (slot < 14) {   /* modelled low bits */
            u16 *pr = m->dist[slot];
            u32 mm = 1; int k;
            for (k = 0; k < nb; k++) { int b = (int)((rest >> k) & 1); enc_bit(e, &pr[mm], b); mm = (mm << 1) | (u32)b; }
        } else enc_direct(e, rest, nb);
    }
}

static u32 dec_dist(Dec *d, Model *m, u32 len)
{
    int lc = len - MINM < 3 ? (int)(len - MINM) : 3;
    u32 slot = dec_tree(d, m->slot[lc], 6);
    if (slot < 4) return slot + 1;
    {
        int nb = (int)(slot >> 1) - 1, k;
        u32 base = (2 | (slot & 1)) << nb, rest = 0;
        if (slot < 14) {
            u16 *pr = m->dist[slot];
            u32 mm = 1;
            for (k = 0; k < nb; k++) { int b = dec_bit(d, &pr[mm]); mm = (mm << 1) | (u32)b; rest |= (u32)b << k; }
        } else rest = dec_direct(d, nb);
        return base + rest + 1;
    }
}

static void enc_lit(Enc *e, Model *m, u8 prev, u8 c)
{
    enc_tree(e, m->lit[0], 8, c);
}

static u8 dec_lit(Dec *d, Model *m, u8 prev)
{
    return (u8)dec_tree(d, m->lit[0], 8);
}

/* ---- compress ---- */
static u32 hash3(const u8 *p)
{
    u32 v = ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2];
    v = (u32)(v * 2654435761UL) & 0xFFFFFFFFUL;
    return v >> (32 - HBITS);
}

u32 lzrc_pack(const u8 *in, u32 n, u8 *out, u32 max)
{
    Model *m;
    u16 *head, *chain;
    Enc e;
    u32 i = 0, rep = 1;
    int st = 0;                  /* 0 after a literal, 1 after a match */
    if (max < 8) return 0;
    m = (Model *)plat_alloc(sizeof(Model));
    head = (u16 *)plat_alloc((1 << HBITS) * 2);
    chain = (u16 *)plat_alloc(WIN * 2);
    if (!m || !head || !chain) { if (m) plat_free(m); if (head) plat_free(head); if (chain) plat_free(chain); return 0; }
    model_init(m);
    memset(head, 0xFF, (1 << HBITS) * 2);
    out[0] = (u8)n; out[1] = (u8)(n >> 8); out[2] = (u8)(n >> 16); out[3] = (u8)(n >> 24);
    memset(&e, 0, sizeof(e));
    e.range = 0xFFFFFFFFUL; e.cacheSize = 1; e.out = out; e.o = 4; e.max = max;
    while (i < n) {
        u32 bestLen = 0, bestDist = 0, repLen = 0, lim = n - i > MAXM ? MAXM : n - i;
        int ctx = st * 2 + (int)(i & 1);
        /* the last distance again */
        if (i >= rep) { while (repLen < lim && in[i + repLen] == in[i + repLen - rep]) repLen++; }
        if (i + 2 < n) {
            u32 h = hash3(in + i);
            u16 c = head[h];
            int tries = 32;
            while (c != 0xFFFF && tries--) {
                u32 pos = (i & ~(u32)(WIN - 1)) | c;
                u32 l = 0;
                if (pos >= i) { if (pos < WIN) break; pos -= WIN; }
                if (i - pos > WIN - 1) break;
                while (l < lim && in[pos + l] == in[i + l]) l++;
                if (l > bestLen) { bestLen = l; bestDist = i - pos; if (l == lim) break; }
                {
                    u16 nx = chain[pos & (WIN - 1)];
                    if (nx == 0xFFFF) break;
                    c = nx;
                }
            }
        }
        if (repLen >= MINM && repLen + 1 >= bestLen) {
            enc_bit(&e, &m->isMatch[ctx], 1);
            enc_bit(&e, &m->isRep[st], 1);
            enc_len(&e, m, repLen, 1);
            bestLen = repLen;
            st = 1;
        } else if (bestLen >= 3 || (bestLen == 2 && bestDist <= 64)) {
            enc_bit(&e, &m->isMatch[ctx], 1);
            enc_bit(&e, &m->isRep[st], 0);
            enc_len(&e, m, bestLen, 0);
            enc_dist(&e, m, bestDist, bestLen);
            rep = bestDist;
            st = 1;
        } else {
            enc_bit(&e, &m->isMatch[ctx], 0);
            enc_lit(&e, m, i ? in[i - 1] : 0, in[i]);
            bestLen = 1;
            st = 0;
        }
        /* index the positions passed */
        {
            u32 k;
            for (k = 0; k < bestLen; k++, i++) {
                if (i + 2 < n) {
                    u32 h = hash3(in + i);
                    chain[i & (WIN - 1)] = head[h];
                    head[h] = (u16)(i & (WIN - 1));
                }
            }
        }
        if (e.err) break;
    }
    { int k; for (k = 0; k < 5; k++) shift_low(&e); }
    plat_free(m); plat_free(head); plat_free(chain);
    return e.err ? 0 : e.o;
}

/* ---- decompress: returns the unpacked length, 0 on error ---- */
u32 lzrc_unpack(const u8 *in, u32 n, u8 *out, u32 max)
{
    Model *m;
    Dec d;
    u32 len, o = 0, rep = 1;
    int st = 0, k;
    if (n < 9) return 0;
    len = in[0] | ((u32)in[1] << 8) | ((u32)in[2] << 16) | ((u32)in[3] << 24);
    if (len > max) return 0;
    m = (Model *)plat_alloc(sizeof(Model));
    if (!m) return 0;
    model_init(m);
    d.in = in; d.n = n; d.i = 5; d.range = 0xFFFFFFFFUL; d.code = 0;
    for (k = 0; k < 4; k++) d.code = (d.code << 8) | dec_byte(&d);
    while (o < len) {
        int ctx = st * 2 + (int)(o & 1);
        if (!dec_bit(&d, &m->isMatch[ctx])) {
            out[o] = dec_lit(&d, m, o ? out[o - 1] : 0);
            o++; st = 0;
        } else {
            u32 l, dist;
            if (dec_bit(&d, &m->isRep[st])) { l = dec_len(&d, m, 1); dist = rep; }
            else { l = dec_len(&d, m, 0); dist = dec_dist(&d, m, l); rep = dist; }
            if (dist > o || o + l > len) { plat_free(m); return 0; }
            while (l--) { out[o] = out[o - dist]; o++; }
            st = 1;
        }
        if (d.i > n + 4) { plat_free(m); return 0; }
    }
    plat_free(m);
    return len;
}
