/* ShowMovie for the KQ6 CD's SEQ cutscenes (the opening, the ending...).
   tools/seqconv.py turns each SEQ into "seq/<NAME>.SQ3": "SQ3\0", u16
   frames, u16 y0, u16 rows, u16 0, 768-byte palette, u32 offsets[frames+1],
   then per frame a type byte and data covering only the letterbox band
   (rows y0..y0+rows-1):
     0  LZ4 block of the whole band
     1  changes from the previous frame as u16 ops: n = skip n pixels,
        0x8000|n = n literal pixels follow
   Frames stream from disc with the next read in flight while the current
   one is decoded and shown; they are paced every `delay` ticks and a click
   skips the movie. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "vm.h"
#ifdef TDO
extern volatile int g_act;
#define MACT(v) g_act = (v)
#else
#define MACT(v)
#endif

#define ARG(i) ((i) < argc ? argv[i] : 0)
#define RD16(p) ((u32)(p)[0] | ((u32)(p)[1] << 8))
#define RD32(p) ((u32)(p)[0] | ((u32)(p)[1] << 8) | ((u32)(p)[2] << 16) | ((u32)(p)[3] << 24))

u8 *gfx_scratch(void);
void copy32(void *d, const void *s, u32 n);      /* a 320x200 buffer that is free outside compose */
void snd_tick(void);
extern int g_fullDirty;
extern Rect g_dirty[];
extern int g_nDirty;

static int lz4_dec(const u8 *ip, int n, u8 *dst, int cap)
{
    const u8 *iend = ip + n;
    u8 *op = dst, *oend = dst + cap;
    while (ip < iend) {
        u32 tok = *ip++, lit = tok >> 4, ml, off;
        const u8 *m;
        if (lit == 15) { u32 b; do { b = *ip++; lit += b; } while (b == 255 && ip < iend); }
        if (op + lit > oend || ip + lit > iend) return -1;
        if (lit < 16) { u32 q = lit; while (q--) *op++ = *ip++; }
        else { memcpy(op, ip, lit); op += lit; ip += lit; }
        if (ip >= iend) break;
        off = (u32)ip[0] | ((u32)ip[1] << 8); ip += 2;
        ml = tok & 15;
        if (ml == 15) { u32 b; do { b = *ip++; ml += b; } while (b == 255 && ip < iend); }
        ml += 4;
        m = op - off;
        if (m < dst || op + ml > oend) return -1;
        if (ml < 16 || off < 4) {
            if (off == 1 && ml >= 16) { memset(op, *m, ml); op += ml; }
            else { while (ml >= 4) { op[0] = m[0]; op[1] = m[1]; op[2] = m[2]; op[3] = m[3]; op += 4; m += 4; ml -= 4; }
                   while (ml--) *op++ = *m++; }
        } else { memcpy(op, m, ml); op += ml; }
    }
    return (int)(op - dst);
}

/* apply a delta frame; returns the changed span [*lo, *hi) or -1 if bad */
static int delta_apply(const u8 *ip, u32 n, u8 *dst, u32 cap, u32 *lo, u32 *hi)
{
    const u8 *iend = ip + n;
    u32 pos = 0, first = cap, last = 0;
    while (ip + 2 <= iend) {
        u32 op = RD16(ip);
        ip += 2;
        if (op & 0x8000) {
            op &= 0x7FFF;
            if (pos + op > cap || ip + op > iend) return -1;
            if (pos < first) first = pos;
            memcpy(dst + pos, ip, op);
            ip += op; pos += op;
            last = pos;
        } else
            pos += op;
    }
    *lo = first; *hi = last;
    return 0;
}

u32 g_mvRd, g_mvDec, g_mvPres, g_mvN, g_mvLate;
u32 g_mvHist[4]; int g_mvHn;
static int s_why;

u16 k_ShowMovie(int argc, u16 *argv)
{
    char name[40], base[16];
    const char *s;
    u8 hdr[12], pal[768], *offs = NULL, *buf[2] = { NULL, NULL }, *scr, *band, *data;
    u32 n, i, maxsz = 0, next, y0, rows, cap, t0;
    int delay, k, cur = 0, nbuf, shown = 0;
    MACT(240);
    if (argc < 1 || ARG(0) < 0x400) return 0;
    s = HSTR(ARG(0));
    for (k = 0; s[k] && s[k] != '.' && k < 12; k++) base[k] = s[k];
    base[k] = 0;
    sprintf(name, "seq/%s.SQ3", base);
    delay = argc > 1 && (s16)ARG(1) > 0 ? (s16)ARG(1) : 10;
    if (!plat_read_part(name, 0, 12, hdr) || memcmp(hdr, "SQ3", 3)) { plat_log("ShowMovie: no %s\n", name); return 0; }
#ifndef TDO
    plat_log("movie %s at tick %lu\n", name, (unsigned long)plat_ticks());
#endif
    MACT(241);
    n = RD16(hdr + 4); y0 = RD16(hdr + 6); rows = RD16(hdr + 8);
    if (y0 + rows > SCREEN_H || !n) return 0;
    cap = rows * SCREEN_W;
    if (!plat_read_part(name, 12, 768, pal)) return 0;
    g_allocTop = 2;   /* short-lived: the window/movie region */
    offs = (u8 *)plat_try_alloc((n + 1) * 4);
    if (!offs || !plat_read_part(name, 12 + 768, (n + 1) * 4, offs)) goto out;
    for (i = 0; i < n; i++) {
        u32 sz = RD32(offs + (i + 1) * 4) - RD32(offs + i * 4);
        if (sz > maxsz) maxsz = sz;
    }
    MACT(242);
    /* two buffers let the next frame load while this one is shown */
    buf[0] = (u8 *)plat_try_alloc(maxsz + 2 * PLAT_AREAD_SLACK);
    if (!buf[0]) goto out;
    buf[1] = (u8 *)plat_try_alloc(maxsz + 2 * PLAT_AREAD_SLACK);
    g_allocTop = 0;
    nbuf = buf[1] ? 2 : 1;
    if (!plat_aread_open(name)) goto out;
    scr = gfx_scratch();
    band = scr + y0 * SCREEN_W;
    /* each SEQ's first frame is the whole screen, black around the band */
    memset(scr, 0, SCREEN_W * SCREEN_H);
    plat_fade(100);
    g_mvRd = g_mvDec = g_mvPres = g_mvN = g_mvLate = 0;
    if (!plat_aread_start(RD32(offs), RD32(offs + 4) - RD32(offs), buf[0])) goto out;
    next = plat_ticks();
    for (i = 0; i < n; i++) {
        u32 sz = RD32(offs + (i + 1) * 4) - RD32(offs + i * 4), lo = 0, hi = cap;
        PlatEvent ev;
        int skip = 0, first = i == 0;
        MACT(243);
        t0 = plat_ms();
        data = plat_aread_wait();
        g_mvRd += plat_ms() - t0;
        if (!data) { s_why = 1; break; }
        /* with a second buffer the next read runs during decode and display,
           with one it waits until this frame has been decoded */
        if (nbuf == 2 && i + 1 < n)
            plat_aread_start(RD32(offs + (i + 1) * 4), RD32(offs + (i + 2) * 4) - RD32(offs + (i + 1) * 4), buf[cur ^ 1]);
        t0 = plat_ms();
        MACT(244);
        if (data[0] == 0) {
            if (lz4_dec(data + 1, (int)sz - 1, band, (int)cap) != (int)cap) { s_why = 2; break; }
        } else if (data[0] == 1) {
            if (delta_apply(data + 1, sz - 1, band, cap, &lo, &hi) < 0) { s_why = 3; break; }
        } else if (data[0] == 2 && sz >= cap + 1) {
            const u8 *px = data + 1 + (sz - 1 - cap);
            if (((u32)px & 3) == 0) copy32(band, px, cap);
            else memcpy(band, px, cap);
        } else { s_why = 4; break; }
        if (nbuf == 1 && i + 1 < n)
            plat_aread_start(RD32(offs + (i + 1) * 4), RD32(offs + (i + 2) * 4) - RD32(offs + (i + 1) * 4), buf[0]);
        g_mvDec += plat_ms() - t0; g_mvN++;
        if ((s32)(plat_ticks() - next) > 0) g_mvLate++;
        /* wait for the frame's time, keeping the sound going */
        while ((s32)(plat_ticks() - next) < 0) {
            snd_tick();
            while (plat_poll(&ev)) if (ev.type & 1) { skip = 1; s_why = 5 + ev.type * 10; }
            if (skip) break;
            plat_sleep_ticks(1);
        }
        if (skip) break;
        MACT(245);
        t0 = plat_ms();
        if (first) plat_force_full();
        else if (hi > lo) {
            /* only the rows that changed (even-aligned line pairs) */
            u32 top = (y0 + lo / SCREEN_W) & ~1u, bot = (y0 + (hi - 1) / SCREEN_W + 2) & ~1u;
            if (bot > SCREEN_H) bot = SCREEN_H;
            g_dirty[0].left = 0; g_dirty[0].right = SCREEN_W;
            g_dirty[0].top = (s16)top; g_dirty[0].bottom = (s16)bot;
            g_nDirty = 1;
        } else g_nDirty = 0;
        plat_present(scr, pal);
        shown = 1;
        g_nDirty = 0;
        g_mvPres += plat_ms() - t0;
        MACT(246);
        next += (u32)delay;
        cur ^= 1;
        if (nbuf == 1) cur = 0;
        snd_tick();
        while (plat_poll(&ev)) if (ev.type & 1) { skip = 1; s_why = 6 + ev.type * 10; }
        if (skip) break;
    }
out:
    g_allocTop = 0;
    MACT(247);
    g_mvHist[g_mvHn++ & 3] = (u32)s_why << 16 | g_mvN; s_why = 0;
    plat_aread_close();
    if (buf[1]) plat_free(buf[1]);
    if (buf[0]) plat_free(buf[0]);
    if (offs) plat_free(offs);
    /* as SCI does after a SEQ (kernelSyncWithFramebuffer and
       kernelSyncScreenPalette): what is on screen becomes the game's visual
       screen, and the movie's palette its palette, so the last frame stays up
       until the scripts draw over it */
    if (shown
#ifndef TDO
        && !getenv("OLDEND")
#endif
        ) {
        /* no redraw here: the game's own figures (the queen's view after
           FS2Z) must not pop up over the last frame before the scripts
           hide them; the next Animate redraws everything */
        memcpy(g_visual, scr, SCREEN_W * SCREEN_H);
        memcpy(g_frame, scr, SCREEN_W * SCREEN_H);
        memcpy(g_palette, pal, 255 * 3);   /* the SEQ palettes set colors 0-254 */
        plat_present(g_frame, pal);        /* same picture; the display now points at g_frame */
        g_fullDirty = 1;
    } else {
        plat_force_full();
        g_fullDirty = 1;
        gfx_present();
    }
#ifndef TDO
    if (getenv("MOVIEDUMP")) {   /* last movie frame and the game screen after it */
        static int seqn; char fn[128]; FILE *f; int q, w;
        for (w = 0; w < 2; w++) {
            const u8 *src = w ? g_frame : g_visual, *pp = w ? g_palette : pal;
            sprintf(fn, "%s/%02d_%s_%s.ppm", getenv("MOVIEDUMP"), seqn, base, w ? "game" : "movie");
            if ((f = fopen(fn, "wb")) != NULL) {
                fprintf(f, "P6 320 200 255\n");
                for (q = 0; q < 64000; q++) fwrite(pp + src[q] * 3, 1, 3, f);
                fclose(f);
            }
        }
        seqn++;
    }
#endif
    return 0;
}
