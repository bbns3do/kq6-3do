/* 3DO (Portfolio 2.5) platform layer for the KQ6 SCI engine.
   - 320x200 8bpp frame -> 16bpp line-pair framebuffer (320x240, centered)
   - control pad drives a mouse cursor
   - data from $boot/kq6data, writable files to /NVRAM */
#include "types.h"
#include "graphics.h"
#include "displayutils.h"
#include "event.h"
#include "controlpad.h"
#include "timerutils.h"
#include "time.h"
#include "mem.h"
#include "io.h"
#include "filefunctions.h"
#include "filesystem.h"
#include "directory.h"
#include "directoryfunctions.h"
#include "kernel.h"
#include "task.h"
#include "semaphore.h"
#include "stdio.h"
#include "string.h"
#include "stdarg.h"
#include "../src/sci.h"
static Arena s_cacheArena, s_bigArena;
u32 g_kc[4];      /* test barcode: GetEvent, Wait, kernel calls, presents */
static u32 s_resvUses, s_resvLast;   /* test barcode: how often / for what the reserve was needed */
static u32 s_allocBytes;             /* bytes held through plat_alloc */

#define NUM_SCREENS 2
#define Y_OFFSET 20

static ScreenContext s_sc;
static Item s_vblIO, s_timerIO;
static int s_screen;
static u32 s_pal16[256];
static u32 s_palHi[256], s_palLo[256];   /* s_pal16 << 16, s_pal16 */

/* one line pair -> framebuffer words; n a multiple of 4, a/b word aligned.
   Word loads (big-endian) instead of byte loads: the conversion of a whole
   screen (every palette change) is the costliest thing we do. */
static void conv_row(u32 *d, const u8 *a, const u8 *b, int n)
{
    const u32 *wa = (const u32 *)a, *wb = (const u32 *)b;
    const u32 *hi = s_palHi, *lo = s_palLo;
    for (; n > 0; n -= 4) {
        u32 p = *wa++, q = *wb++;
        d[0] = hi[p >> 24] | lo[q >> 24];
        d[1] = hi[(p >> 16) & 255] | lo[(q >> 16) & 255];
        d[2] = hi[(p >> 8) & 255] | lo[(q >> 8) & 255];
        d[3] = hi[p & 255] | lo[q & 255];
        d += 4;
    }
}
static u32 s_lastPadTick;
static u32 s_buttons;
static volatile int s_modal;            /* save-memory manager has the pad */
static volatile u32 s_modalPressed;
static int s_mx = 160, s_my = 100;
static int s_cursorSpeed;
/* pointer speed setting (control panel): movement scale in 1/8 pixels,
   level 3 = the original speed */
static int s_ptrLevel = PTR_SPEED_DEFAULT, s_fracX, s_fracY;
static const u8 s_ptrScale[PTR_SPEED_MAX + 1] = { 3, 4, 6, 8, 11, 14, 18 };
static volatile int s_lockX = -1, s_lockY0, s_lockY1;
static void lock_clamp(void)
{
    if (s_lockX < 0) return;
    s_mx = s_lockX; s_fracX = 0;
    if (s_my < s_lockY0) { s_my = s_lockY0; s_fracY = 0; }
    if (s_my > s_lockY1) { s_my = s_lockY1; s_fracY = 0; }
}
void plat_lock_pointer(int x, int y0, int y1)
{
    s_lockY0 = y0; s_lockY1 = y1; s_lockX = x;
    lock_clamp();
}
int plat_pointer_speed(int set, int v)
{
    if (set) {
        if (v < 0) v = 0;
        if (v > PTR_SPEED_MAX) v = PTR_SPEED_MAX;
        s_ptrLevel = v;
    }
    return s_ptrLevel;
}
static u32 s_nPresent, s_nPoll;
u32 g_prof[4];
volatile int g_act = 255;
volatile u32 g_vblTicks;   /* counted by the input thread, one per vblank */
volatile u32 g_beat, g_dbgv;          /* what the main task is doing (sampled by the input thread) */
u32 g_actHist[256], g_actTop[8];
u32 g_inMs;
static u32 s_memMin, s_memLarge;
u32 plat_ms(void) { TimeVal tv; SampleSystemTimeTV(&tv); return (u32)tv.tv_sec * 1000 + (u32)tv.tv_usec / 1000; }

#define QN 16
static PlatEvent s_q[QN];
static int s_qn;

static void push_ev(int type, int msg, int mod)
{
    if (s_qn >= QN) return;
    s_q[s_qn].type = type; s_q[s_qn].message = msg; s_q[s_qn].modifiers = mod;
    s_q[s_qn].x = s_mx; s_q[s_qn].y = s_my;
    s_qn++;
}

/* Input thread: reads the pad and moves/redraws the cursor every video frame,
   independent of how long the game loop takes.  s_lock guards the
   framebuffer, the cursor state and the event queue. */
static Item s_lock = -1;
static int s_threaded;
static void lock(void)   { if (s_lock >= 0) LockSemaphore(s_lock, SEM_WAIT); }
static void unlock(void) { if (s_lock >= 0) UnlockSemaphore(s_lock); }
static void poll_pad(void);
static void input_thread(void)
{
    Item vbl;
    InitControlPad(1);
    vbl = CreateVBLIOReq();
    s_threaded = 1;
    for (;;) {
#ifdef PLAT_DEBUG
        static u32 acc, cnt; u32 ta;
#endif
        WaitVBL(vbl, 1);
        g_vblTicks++;
#ifdef AUTOTEST
        {   static u32 n; int i, k, best;
            g_actHist[g_act & 255]++;
            {   /* live activity bar in the top border: length = g_act */
                u32 *fb = (u32 *)s_sc.sc_Bitmaps[0]->bm_Buffer; int x, a = g_act >= 1000 ? (g_act - 1000) % 300 : g_act & 255;
                for (x = 0; x < 300; x++) fb[x] = x < a ? (g_act >= 1000 ? 0x7C007C00 : 0x7FFF7FFF) : (x % 10 == 0 ? 0x001F001F : 0);
                { extern u32 g_svcLast; extern u32 audio_queued(void); u32 q = audio_queued(), gap = (plat_ms() - g_svcLast) / 8;
                  for (x = 0; x < 300; x++) { fb[320 + x] = x < (int)gap ? 0x7C007C00 : 0;
                      fb[640 + x] = x < (int)((q & 15) * 20) ? 0x03E003E0 : 0; fb[960 + x] = x < (int)(((q >> 4) & 15) * 20) ? 0x001F001F : 0;
                      fb[1280 + x] = x < (int)(((q >> 8) & 15) * 20) ? 0x7FE07FE0 : 0; } }
            }
            if (++n == 120) {
                for (k = 0; k < 4; k++) {
                    best = 0;
                    for (i = 1; i < 256; i++) if (g_actHist[i] > g_actHist[best]) best = i;
                    g_actTop[k] = ((u32)best << 16) | g_actHist[best];
                    g_actHist[best] = 0;
                }
                for (i = 0; i < 256; i++) g_actHist[i] = 0;
                n = 0;
            }
        }
#endif
        lock();
#ifdef PLAT_DEBUG
        ta = plat_ms();
#endif
        poll_pad();
#ifdef PLAT_DEBUG
        acc += plat_ms() - ta;
        if (++cnt == 60) { g_inMs = acc; acc = 0; cnt = 0; }
#endif
        unlock();
    }
}
static void start_input_thread(void)
{
#ifdef NO_INPUT_THREAD
    InitControlPad(1); return;
#endif
    s_lock = CreateSemaphore("kq6fb", 0);
    if (s_lock < 0 ||
        CreateThread("kq6input", (uint8)(CURRENTTASK->t.n_Priority + 1), input_thread, 8192) < 0) {
        InitControlPad(1);     /* fall back to polling from the game loop */
        s_lock = -1;
    }
}

static void clear_screens(void)
{
    int i;
    Item vio = CreateVRAMIOReq();
    for (i = 0; i < NUM_SCREENS; i++)
        SetVRAMPages(vio, s_sc.sc_Bitmaps[i]->bm_Buffer, 0, s_sc.sc_nFrameBufferPages, 0xFFFFFFFF);
    DeleteIOReq(vio);
}

void plat_init(void)
{
    int i;
    OpenGraphicsFolio();
    if (CreateBasicDisplay(&s_sc, DI_TYPE_DEFAULT, NUM_SCREENS) < 0) {
        printf("KQ6: display init failed\n");
        return;
    }
    for (i = 0; i < s_sc.sc_NumScreens; i++) {
        DisableHAVG(s_sc.sc_Screens[i]);
        DisableVAVG(s_sc.sc_Screens[i]);
    }
    clear_screens();
    DisplayScreen(s_sc.sc_Screens[0], 0);
    s_vblIO = CreateVBLIOReq();
    s_timerIO = GetTimerIOReq();
    start_input_thread();
}

void plat_shutdown(void)
{
    KillControlPad();
}

static u8 s_prev[SCREEN_W * SCREEN_H];
static u32 s_prevPalW[192];
#define s_prevPal ((u8 *)s_prevPalW)
static int s_presented;
static int s_shakeX, s_shakeY, s_forceFull;
static const u8 *s_lastFrame;
static u8 s_cur[32 * 32];
static int s_cw, s_ch, s_chx, s_chy, s_ckey = -1, s_cvis;
static int s_cdrawX = -1000, s_cdrawY = -1000, s_cdrawW, s_cdrawH, s_cdrawn;

#define FB16(x, y) (((u16 *)s_sc.sc_Bitmaps[0]->bm_Buffer)[(((y) + Y_OFFSET) >> 1) * 640 + (x) * 2 + (((y) + Y_OFFSET) & 1)])

/* Software cursor, never erased as a separate step: every update rewrites the
   affected rows (background then cursor) one row at a time, so there is no
   moment where a whole cursor-sized area shows without the cursor. */

/* draw cursor pixels for screen rows [y0,y1) at the current drawn position */
static void cursor_rows(int y0, int y1)
{
    int x, y;
    if (!s_cdrawn) return;
    if (y0 < s_cdrawY) y0 = s_cdrawY;
    if (y1 > s_cdrawY + s_ch) y1 = s_cdrawY + s_ch;
    for (y = y0; y < y1; y++) {
        const u8 *row;
        if (y < 0 || y >= SCREEN_H) continue;
        row = s_cur + (y - s_cdrawY) * s_cw;
        for (x = 0; x < s_cw; x++) {
            int gx = s_cdrawX + x;
            u8 c = row[x];
            if (gx < 0 || gx >= SCREEN_W || c == s_ckey) continue;
            FB16(gx, y) = (u16)s_pal16[c];
        }
    }
}

/* Convert a row pair (screen rows y, y+1, columns x0..x0+n) with the cursor
   already in it, so the framebuffer never holds those rows without the
   cursor, not even for a moment.  (A real 3DO shows the framebuffer while it
   is being written; writing the background and then the cursor made the
   cursor flicker whenever the screen was redrawn under it, e.g. while a room
   loads.) */
static u32 s_rowTmp[SCREEN_W];
static void conv_rows_cur(u32 *d, const u8 *a, const u8 *b, int n, int x0, int y)
{
    int cx0, cx1, x, r;
    if (!s_cdrawn || y + 2 <= s_cdrawY || y >= s_cdrawY + s_ch || x0 + n <= s_cdrawX || x0 >= s_cdrawX + s_cw) {
        conv_row(d, a, b, n);
        return;
    }
    conv_row(s_rowTmp, a, b, n);
    cx0 = s_cdrawX > x0 ? s_cdrawX : x0;
    cx1 = s_cdrawX + s_cw < x0 + n ? s_cdrawX + s_cw : x0 + n;
    for (r = 0; r < 2; r++) {
        int yy = y + r;
        const u8 *row;
        if (yy < s_cdrawY || yy >= s_cdrawY + s_ch) continue;
        row = s_cur + (yy - s_cdrawY) * s_cw;
        for (x = cx0; x < cx1; x++) {
            u8 c = row[x - s_cdrawX];
            if (c == s_ckey) continue;
            if (r == 0) s_rowTmp[x - x0] = (s_rowTmp[x - x0] & 0xFFFF) | ((u32)s_pal16[c] << 16);
            else s_rowTmp[x - x0] = (s_rowTmp[x - x0] & 0xFFFF0000UL) | (u32)s_pal16[c];
        }
    }
    copy32(d, s_rowTmp, (u32)n * 4);
}

/* move / reshape / show / hide: rewrite the union of old and new rects row by row */
static void cursor_update(void)
{
    int ox0 = 0, oy0 = 0, ox1 = 0, oy1 = 0, nx0, ny0, nx1, ny1, x0, y0, x1, y1, x, y;
    int had = s_cdrawn, want = s_cvis && s_cw > 0 && s_presented;
    if (had) { ox0 = s_cdrawX; oy0 = s_cdrawY; ox1 = ox0 + s_cdrawW; oy1 = oy0 + s_cdrawH; }
    nx0 = s_mx - s_chx; ny0 = s_my - s_chy; nx1 = nx0 + s_cw; ny1 = ny0 + s_ch;
    if (!had && !want) return;
    if (had && want) {
        x0 = ox0 < nx0 ? ox0 : nx0; y0 = oy0 < ny0 ? oy0 : ny0;
        x1 = ox1 > nx1 ? ox1 : nx1; y1 = oy1 > ny1 ? oy1 : ny1;
    } else if (had) { x0 = ox0; y0 = oy0; x1 = ox1; y1 = oy1; }
    else { x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCREEN_W) x1 = SCREEN_W;
    if (y1 > SCREEN_H) y1 = SCREEN_H;
    s_cdrawn = want;
    s_cdrawX = nx0; s_cdrawY = ny0; s_cdrawW = s_cw; s_cdrawH = s_ch;
    for (y = y0; y < y1; y++) {   /* each pixel written once, already final */
        const u8 *bg = s_prev + y * SCREEN_W;
        const u8 *cr = (want && y >= ny0 && y < ny1) ? s_cur + (y - ny0) * s_cw : NULL;
        for (x = x0; x < x1; x++) {
            u8 c = bg[x];
            if (cr && x >= nx0 && x < nx1 && cr[x - nx0] != s_ckey) c = cr[x - nx0];
            FB16(x, y) = (u16)s_pal16[c];
        }
    }
}

void plat_set_cursor(const u8 *bits, int w, int h, int hx, int hy, int key, int visible)
{
    if (w > 32) w = 32;
    if (h > 32) h = 32;
    /* keep the old shape's footprint so cursor_update clears it */
    lock();
    memcpy(s_cur, bits, w * h);
    s_cw = w; s_ch = h; s_chx = hx; s_chy = hy; s_ckey = key; s_cvis = visible;
    cursor_update();
    unlock();
}

void plat_warp_mouse(int x, int y)
{
    lock();
    s_mx = x; s_my = y;
    cursor_update();
    unlock();
}

/* Palette cycling (the swamp's water, waterfalls...) changes a few colours
   every cycle; re-converting the whole screen for that was most of a frame.
   Instead keep, for every 4x2-pixel group, whether it uses one of the
   colours that changed, and re-convert only those groups. */
u32 g_lastNchg, g_nFullPal, g_nPalPart;
static u8 s_cycMem[256];               /* colours changed by the last small palette update */
static u8 s_grpBits[(SCREEN_H / 2) * (SCREEN_W / 4) / 8];
static int s_grpValid;                 /* s_grpBits matches the frame for s_cycMem */
static void grp_scan(const u8 *frame, int y0, int y1, int x0, int x1)
{
    int y, x;
    for (y = y0 & ~1; y < y1; y += 2) {
        const u8 *a = frame + y * SCREEN_W, *b = a + SCREEN_W;
        int u = (y / 2) * (SCREEN_W / 4);
        for (x = x0 & ~3; x < x1; x += 4) {
            int k = u + x / 4;
            if (s_cycMem[a[x]] | s_cycMem[a[x + 1]] | s_cycMem[a[x + 2]] | s_cycMem[a[x + 3]] |
                s_cycMem[b[x]] | s_cycMem[b[x + 1]] | s_cycMem[b[x + 2]] | s_cycMem[b[x + 3]])
                s_grpBits[k >> 3] |= (u8)(1 << (k & 7));
            else s_grpBits[k >> 3] &= (u8)~(1 << (k & 7));
        }
    }
}

static void present_impl(const u8 *frame, const u8 *pal)
{
    u32 *fb, t0 = plat_ms();
    int i, x, y, full = 0, palPart = 0;
    g_lastNchg = 0;
    if (!s_presented || !eq32(pal, s_prevPal, 768)) {
        u8 chg[256];
        int nchg = 0;
        for (i = 0; i < 256; i++) {
            u32 r = pal[i * 3] >> 3, g = pal[i * 3 + 1] >> 3, b = pal[i * 3 + 2] >> 3;
            chg[i] = (u8)(pal[i * 3] != s_prevPal[i * 3] || pal[i * 3 + 1] != s_prevPal[i * 3 + 1] || pal[i * 3 + 2] != s_prevPal[i * 3 + 2]);
            nchg += chg[i];
            s_pal16[i] = (r << 10) | (g << 5) | b;
            s_palHi[i] = s_pal16[i] << 16; s_palLo[i] = s_pal16[i];
        }
        memcpy(s_prevPal, pal, 768);
        { extern u32 g_lastNchg, g_nFullPal; g_lastNchg = (u32)nchg; if (nchg > 64) g_nFullPal++; }
        if (s_presented && nchg <= 64 && !s_shakeX && !s_shakeY) {
            palPart = 1;
            if (memcmp(chg, s_cycMem, 256)) { memcpy(s_cycMem, chg, 256); s_grpValid = 0; }
        } else full = 1;
    }
    fb = (u32 *)s_sc.sc_Bitmaps[0]->bm_Buffer;
    s_lastFrame = frame;
    if (s_forceFull) { full = 1; s_forceFull = 0; }
    if (full) { palPart = 0; s_grpValid = 0; }
#ifdef PLAT_DEBUG
    {
        u32 t = plat_ticks() % 320;
        s_nPresent++;
        { MemInfo mi; u32 fr; AvailMem(&mi, MEMTYPE_ANY); fr = mi.minfo_SysFree + mi.minfo_TaskFree;
          if (!s_memMin || fr < s_memMin) s_memMin = fr;
          fr = mi.minfo_SysLargest > mi.minfo_TaskLargest ? mi.minfo_SysLargest : mi.minfo_TaskLargest;
          if (!s_memLarge || fr < s_memLarge) s_memLarge = fr; }
        for (x = 0; x < 320; x++) { fb[8320 + x] = x < (int)(s_memMin / 4096) ? 0x03E003E0 : 0; fb[8960 + x] = x < (int)(s_memLarge / 4096) ? 0x03E003E0 : 0; }
        if (!(s_nPresent & 7)) for (x = 0; x < 320; x++) {
            fb[x] = x < (int)t ? 0x7FFF7FFF : 0;
            fb[640 + x] = (s_buttons >> (31 - x / 10)) & 1 ? 0x03E003E0 : 0x00100010;
            fb[1280 + x] = x < (int)(s_nPresent % 320) ? 0x7C007C00 : 0;
            fb[1920 + x] = x < (int)(s_nPoll % 320) ? 0x001F001F : 0;
            fb[2560 + x] = x < (int)g_prof[0] ? 0x7FE07FE0 : 0;
            fb[3200 + x] = x < (int)g_prof[1] ? 0x03FF03FF : 0;
            fb[3840 + x] = x < (int)g_prof[2] ? 0x7C1F7C1F : 0;
            fb[4480 + x] = x < (int)g_prof[3] ? 0x7FFF7FFF : 0;
            { extern u32 g_adbg[4]; int q; for (q = 0; q < 4; q++) fb[5120 + q * 640 + x] = x < (int)g_adbg[q] * 10 ? 0x7C007C00 : 0; fb[7680 + x] = x < (int)g_inMs ? 0x7C007C00 : 0; }
        }
    }
    t0 = plat_ms();
#endif
#ifdef AUTOTEST
    {   /* memory barcode in the bottom border (rows 230-231), for the test
           tools: 32 cells of 8 pixels, white = 1, LSB first:
           bits 0-9 largest free block KB, 10-20 free KB, 21 reserve held, 22-31 room */
        extern int g_curRoom; MemInfo mi; u32 lg, fr, v; int bit, xx;
        AvailMem(&mi, MEMTYPE_ANY);
        lg = (mi.minfo_SysLargest > mi.minfo_TaskLargest ? mi.minfo_SysLargest : mi.minfo_TaskLargest) >> 10;
        fr = (mi.minfo_SysFree + mi.minfo_TaskFree) >> 10;
        if (lg > 1023) lg = 1023;
        if (fr > 2047) fr = 2047;
        v = lg | (fr << 10) | ((s_cacheArena.size && s_bigArena.size) ? 1UL << 21 : 0UL) | (((u32)g_curRoom & 1023) << 22);
        {   /* test: this frame's dirty area (pixels / 16, bits 0-15) and rectangle count (16-23), full redraw (24) */
            extern SciRect g_dirty[]; extern int g_nDirty; int k; u32 area = 0;
            for (k = 0; k < g_nDirty; k++) area += (u32)(g_dirty[k].right - g_dirty[k].left) * (u32)(g_dirty[k].bottom - g_dirty[k].top);
            v = ((area >> 4) & 0xFFFF) | ((u32)(g_nDirty & 63) << 16) | (full ? 1UL << 22 : 0UL) | (palPart ? 1UL << 23 : 0UL) | ((g_lastNchg & 255) << 24); }
        for (bit = 0; bit < 32; bit++)
            for (xx = 0; xx < 8; xx++)
                fb[115 * 320 + bit * 8 + xx + 32] = (v >> bit) & 1 ? 0x7FFF7FFF : 0;
        {   /* rows 234-235: bits 0-10 KB held in the heap, 11-20 largest free KB in the
               window/movie region, 21-31 failed requests */
            u32 ab = s_allocBytes >> 10, bb = arena_largest_free(&s_bigArena) >> 10;
            if (ab > 2047) ab = 2047;
            if (bb > 1023) bb = 1023;
            v = ab | (bb << 11) | ((s_resvUses & 2047) << 21); }
        { extern u32 g_stLog[8]; extern int g_stN; v = g_stN ? g_stLog[(g_stN - 1) & 7] : 0; v = (v & 0xFFFFFF) | ((u32)(g_stN & 255) << 24); }   /* test: last changeState (tick/6 << 8 | state), count */
#ifndef PRESCHECK
        for (bit = 0; bit < 32; bit++)
            for (xx = 0; xx < 8; xx++)
                fb[117 * 320 + bit * 8 + xx + 32] = (v >> bit) & 1 ? 0x7FFF7FFF : 0;
#endif
        {   /* rows 238-239: longest gap between music refills in the last second
               (ms, bits 0-15) and longest present (ms, bits 16-31) */
            /* per second: GetEvent calls (bits 0-7), Wait calls (8-15),
               all kernel calls / 16 (16-23), presents (24-31) */
            static u32 last[4], rate[4], t0;
            int q;
            g_kc[3]++;
            if (plat_ticks() - t0 >= 60) { for (q = 0; q < 4; q++) { rate[q] = g_kc[q] - last[q]; last[q] = g_kc[q]; } t0 = plat_ticks(); }
            v = (rate[0] > 255 ? 255 : rate[0]) | ((rate[1] > 255 ? 255 : rate[1]) << 8) | (((rate[2] >> 4) > 255 ? 255 : (rate[2] >> 4)) << 16) | ((rate[3] > 255 ? 255 : rate[3]) << 24);
            {   /* most common main-thread activities over the last 2 s: code, samples */
                extern u32 g_actTop[8]; int bt;
                v = ((g_actTop[0] >> 16) & 255) | ((g_actTop[0] & 255) << 8) | (((g_actTop[1] >> 16) & 255) << 16) | ((g_actTop[1] & 255) << 24);
                for (bt = 0; bt < 32; bt++) for (xx = 0; xx < 8; xx++)
                    fb[113 * 320 + bt * 8 + xx + 32] = (v >> bt) & 1 ? 0x7FFF7FFF : 0;
                v = (rate[0] > 255 ? 255 : rate[0]) | ((rate[1] > 255 ? 255 : rate[1]) << 8) | (((rate[2] >> 4) > 255 ? 255 : (rate[2] >> 4)) << 16) | ((rate[3] > 255 ? 255 : rate[3]) << 24);
            } }
        for (bit = 0; bit < 32; bit++)
            for (xx = 0; xx < 8; xx++)
                fb[119 * 320 + bit * 8 + xx + 32] = (v >> bit) & 1 ? 0x7FFF7FFF : 0;
    }
#endif
    fb += (Y_OFFSET / 2) * 320;
    /* line-pair format: each 32-bit word holds (x, even y) in the high half
       and (x, odd y) in the low half; only changed line pairs are converted */
    if (full && (s_shakeX || s_shakeY)) {
        /* shaken: whole picture offset (dy even, dx>=0), exposed edge black */
        int py = s_shakeY >> 1;
        for (y = 0; y < py; y++) memset(fb + y * 320, 0, 320 * 4);
        for (y = 0; y + s_shakeY < SCREEN_H; y += 2) {
            const u8 *a = frame + y * SCREEN_W;
            const u8 *b = a + SCREEN_W;
            u32 *d = fb + (y / 2 + py) * 320;
            for (x = 0; x < s_shakeX; x++) d[x] = 0;
            d += s_shakeX;
            for (x = 0; x + s_shakeX < SCREEN_W; x++)
                d[x] = (s_pal16[a[x]] << 16) | s_pal16[b[x]];
        }
    } else if (full) {
        for (y = 0; y < SCREEN_H; y += 2, fb += 320) {
            const u8 *a = frame + y * SCREEN_W;
            const u8 *b = a + SCREEN_W;
            conv_rows_cur(fb, a, b, SCREEN_W, 0, y);
        }
        copy32(s_prev, frame, sizeof(s_prev));
    } else {
        /* convert only the dirty rectangles (even-aligned rows, 8-aligned columns) */
        extern SciRect g_dirty[];
        extern int g_nDirty;
        int k;
        for (k = 0; k < g_nDirty; k++) {
            SciRect *r = &g_dirty[k];
            for (y = r->top; y < r->bottom; y += 2) {
                const u8 *a = frame + y * SCREEN_W + r->left;
                const u8 *b = a + SCREEN_W;
                conv_rows_cur(fb + (y / 2) * 320 + r->left, a, b, r->right - r->left, r->left, y);
                memcpy(s_prev + y * SCREEN_W + r->left, frame + y * SCREEN_W + r->left, r->right - r->left);
                memcpy(s_prev + (y + 1) * SCREEN_W + r->left, frame + (y + 1) * SCREEN_W + r->left, r->right - r->left);
            }
            if (s_grpValid) grp_scan(frame, r->top, r->bottom, r->left, r->right);
        }
        if (palPart) {   /* re-convert just the groups using a changed colour */
            int lp;
            if (!s_grpValid) { grp_scan(frame, 0, SCREEN_H, 0, SCREEN_W); s_grpValid = 1; }
            for (lp = 0; lp < SCREEN_H / 2; lp++) {
                const u8 *gb = s_grpBits + lp * (SCREEN_W / 4) / 8;
                const u8 *a = frame + lp * 2 * SCREEN_W, *b = a + SCREEN_W;
                u32 *d = fb + lp * 320;
                int any = 0, j;
                for (j = 0; j < SCREEN_W / 32; j++) {
                    int m = gb[j], q;
                    if (!m) continue;
                    for (q = 0; q < 8; q++) if (m & (1 << q)) { int xx = (j * 8 + q) * 4; conv_rows_cur(d + xx, a + xx, b + xx, 4, xx, lp * 2); any = 1; }
                }
                (void)any;
            }
        }
    }
#ifdef PRESCHECK
    {   /* test: the screen must match a full conversion (cursor rows aside) */
        static u32 bad, checks, pp;
        u32 *f0 = (u32 *)s_sc.sc_Bitmaps[0]->bm_Buffer + (Y_OFFSET / 2) * 320;
        int lp;
        if (palPart) pp++;
        if (palPart && !(pp & 15) && !s_shakeX && !s_shakeY) {   /* rarely: a full check would slow the game enough to drop the detail level */
            for (lp = 0; lp < SCREEN_H / 2; lp++) {
                const u8 *a = frame + lp * 2 * SCREEN_W, *b = a + SCREEN_W;
                if (s_cdrawn && lp * 2 + 1 >= s_cdrawY - 1 && lp * 2 <= s_cdrawY + 24) continue;
                for (x = 0; x < SCREEN_W; x++) if (f0[lp * 320 + x] != (s_palHi[a[x]] | s_palLo[b[x]])) bad++;
            }
            checks++;
        }
        {   u32 v = (bad > 0xFF ? 0xFF : bad) | ((pp & 0xFF) << 8) | ((g_lastNchg & 0x1FF) << 16) | ((g_nFullPal & 0x7F) << 25); int bit, xx;
            u32 *fbb = (u32 *)s_sc.sc_Bitmaps[0]->bm_Buffer;
            for (bit = 0; bit < 32; bit++) for (xx = 0; xx < 8; xx++) fbb[117 * 320 + bit * 8 + xx + 32] = (v >> bit) & 1 ? 0x7FFF7FFF : 0; }
    }
#endif
    if (!s_presented) { s_presented = 1; cursor_update(); }
    else if (s_cdrawn && (s_mx - s_chx != s_cdrawX || s_my - s_chy != s_cdrawY)) cursor_update();
    g_prof[2] = plat_ms() - t0;
}

u32 g_presMax;   /* test barcode: longest present (ms) */
void plat_present(const u8 *frame, const u8 *pal)
{
    int sa = g_act;
    g_act = 201;
    {   u32 t0 = plat_ms();
        lock();
        present_impl(frame, pal);
        if (plat_ms() - t0 > g_presMax) g_presMax = plat_ms() - t0; }
    unlock();
    g_act = sa;
}

/* word copies for the framebuffer shifts (library memmove is slow here) */
static void shift_fwd(u32 *d, const u32 *s, int n)
{
    while (n >= 8) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3]; d[4] = s[4]; d[5] = s[5]; d[6] = s[6]; d[7] = s[7]; d += 8; s += 8; n -= 8; }
    while (n-- > 0) *d++ = *s++;
}
static void shift_back(u32 *d, const u32 *s, int n)
{
    d += n; s += n;
    while (n >= 8) { d -= 8; s -= 8; d[7] = s[7]; d[6] = s[6]; d[5] = s[5]; d[4] = s[4]; d[3] = s[3]; d[2] = s[2]; d[1] = s[1]; d[0] = s[0]; n -= 8; }
    while (n-- > 0) *--d = *--s;
}

/* shake by moving what's already in the framebuffer (dy even, dx >= 0):
   re-converting the whole frame for every step made the shake crawl */
void plat_force_full(void) { s_forceFull = 1; }

void plat_fade(int pct)
{
    static int cur = 100;
    u32 e[32];
    int i, k;
    if (pct == cur) return;
    cur = pct;
    for (i = 0; i < 32; i++) {
        u32 v = (u32)(i * 255 / 31) * (u32)pct / 100;
        e[i] = MakeCLUTColorEntry(i, v, v, v);
    }
    for (k = 0; k < s_sc.sc_NumScreens; k++) SetScreenColors(s_sc.sc_Screens[k], e, 32);
}

void plat_shake(int dx, int dy)
{
    u32 *fb;
    int py, r, x;
#ifdef AUTOTEST
    printf("shake %d,%d at %lu\n", dx, dy, (unsigned long)plat_ticks());
#endif
    if (!s_presented || !s_lastFrame) return;
    dy &= ~1;
    lock();
    fb = (u32 *)s_sc.sc_Bitmaps[0]->bm_Buffer + (Y_OFFSET / 2) * 320;
    if (dx || dy) {
        if (s_shakeX || s_shakeY) { unlock(); return; }
        py = dy >> 1;
        for (r = SCREEN_H / 2 - 1; r >= 0; r--) {
            u32 *d = fb + r * 320;
            if (r >= py) {
                const u32 *src = fb + (r - py) * 320;
                if (dx || py) shift_back(d + dx, src, 320 - dx);
                for (x = 0; x < dx; x++) d[x] = 0;
            } else memset(d, 0, 320 * 4);
        }
        s_shakeX = dx; s_shakeY = dy;
    } else if (s_shakeX || s_shakeY) {
        int sx = s_shakeX;
        py = s_shakeY >> 1;
        for (r = 0; r < SCREEN_H / 2; r++) {
            u32 *d = fb + r * 320;
            if (r + py < SCREEN_H / 2) {
                const u32 *src = fb + (r + py) * 320;
                shift_fwd(d, src + sx, 320 - sx);
                if (sx) conv_row(d + 320 - sx, s_lastFrame + r * 2 * SCREEN_W + 320 - sx,
                                 s_lastFrame + (r * 2 + 1) * SCREEN_W + 320 - sx, sx);
            } else {
                conv_row(d, s_lastFrame + r * 2 * SCREEN_W, s_lastFrame + (r * 2 + 1) * SCREEN_W, SCREEN_W);
            }
        }
        s_shakeX = s_shakeY = 0;
        cursor_rows(0, SCREEN_H);
    }
    unlock();
}

/* SCROLLRIGHT/LEFT/UP/DOWN picture styles: slide the old screen out and the
   new one in, moving what is already in the framebuffer and converting only
   the newly exposed strip each step */
void plat_transition(int style, const u8 *frame, const u8 *pal)
{
    u32 *fb;
    int i, r, step, off, prev = 0, steps;
    if (!s_presented) return;
    lock();
    for (i = 0; i < 256; i++) {
        u32 cr = pal[i * 3] >> 3, cg = pal[i * 3 + 1] >> 3, cb = pal[i * 3 + 2] >> 3;
        s_pal16[i] = (cr << 10) | (cg << 5) | cb;
        s_palHi[i] = s_pal16[i] << 16; s_palLo[i] = s_pal16[i];
    }
    memcpy(s_prevPal, pal, 768);
    fb = (u32 *)s_sc.sc_Bitmaps[0]->bm_Buffer + (Y_OFFSET / 2) * 320;
    steps = (style == 11 || style == 12) ? 32 : 16;
    for (step = 1; step <= steps; step++) {
        int d;
        if (style == 11 || style == 12) {
            off = step * 320 / steps; off &= ~3; if (step == steps) off = 320;
            d = off - prev;
            if (d <= 0) continue;
            for (r = 0; r < SCREEN_H / 2; r++) {
                u32 *row = fb + r * 320;
                const u8 *a = frame + r * 2 * SCREEN_W, *b = a + SCREEN_W;
                if (style == 12) {          /* SCROLLLEFT: new picture enters from the right */
                    shift_fwd(row, row + d, 320 - d);
                    conv_row(row + 320 - d, a + prev, b + prev, d);
                } else {                    /* SCROLLRIGHT: new picture enters from the left */
                    shift_back(row + d, row, 320 - d);
                    conv_row(row, a + 320 - off, b + 320 - off, d);
                }
            }
        } else {
            off = step * (SCREEN_H / 2) / steps; if (step == steps) off = SCREEN_H / 2;
            d = off - prev;                 /* in line pairs */
            if (d <= 0) continue;
            if (style == 13) {              /* SCROLLUP: new picture enters from the bottom */
                shift_fwd(fb, fb + d * 320, (SCREEN_H / 2 - d) * 320);
                for (r = 0; r < d; r++) {
                    const u8 *a = frame + (prev + r) * 2 * SCREEN_W;
                    conv_row(fb + (SCREEN_H / 2 - d + r) * 320, a, a + SCREEN_W, SCREEN_W);
                }
            } else {                        /* SCROLLDOWN: new picture enters from the top */
                shift_back(fb + d * 320, fb, (SCREEN_H / 2 - d) * 320);
                for (r = 0; r < d; r++) {
                    const u8 *a = frame + (SCREEN_H / 2 - off + r) * 2 * SCREEN_W;
                    conv_row(fb + r * 320, a, a + SCREEN_W, SCREEN_W);
                }
            }
        }
        prev = off;
        unlock();
        WaitVBL(s_vblIO, 1);
        lock();
    }
    s_forceFull = 1;
    unlock();
}

/* cheap clock: SampleSystemTimeTV is a kernel SWI, no timer-device I/O */
static u32 s_t0sec;
u32 plat_ticks(void)
{
    TimeVal tv;
    SampleSystemTimeTV(&tv);
    if (!s_t0sec) s_t0sec = (u32)tv.tv_sec;
    return ((u32)tv.tv_sec - s_t0sec) * 60 + (u32)tv.tv_usec * 3 / 50000;
}

/* Refill streamed music if 4 or more vblanks have passed since the last
   poll: called from long-running loops (kernel calls, picture drawing, flood
   fills) so no single slow operation lets the queued music run dry. */
#ifdef AUTOTEST
volatile int g_atMusic;   /* test command "music N": loop song N on stream 2 */
#endif
void plat_audio_poll(void)
{
    static u32 s_last;
#ifdef AUTOTEST
    if (g_atMusic) { int n = g_atMusic; g_atMusic = 0; plat_music_play(2, n, 0, 127, 1); }
#endif
    if (g_vblTicks - s_last >= 4) { s_last = g_vblTicks; plat_audio_service(); }
}

void plat_sleep_ticks(int n)
{
    int sa = g_act;
    if (n < 1) n = 1;
    g_act = 220;
    WaitVBL(s_vblIO, n);
    g_act = sa;
}

#ifdef AUTOTEST
int g_atRoom, g_atScript, g_atScriptArg, g_atHandsOn;
/* test-only: replay "<tick> move|down|up|key <a> [<b>]" lines from $boot/autotest.txt */
typedef struct { u32 t; int cmd, a, b; char nm[20]; } ATCmd;
static ATCmd s_at[1200];
static int s_atn = -1, s_ati;
int g_atIdx;
static u32 s_at0;
static void at_load(void)
{
    u32 len, i = 0;
    u8 *f = NULL;
    FILE *fp = fopen("$boot/autotest.txt", "r");
    s_atn = 0;
    if (!fp) return;
    fseek(fp, 0, 2); len = (u32)ftell(fp); fseek(fp, 0, 0);
    f = (u8 *)plat_alloc(len + 1);
    fread(f, 1, (s32)len, fp); fclose(fp); f[len] = 0;
    while (i < len && s_atn < (int)(sizeof(s_at) / sizeof(s_at[0]))) {
        u32 t = 0; int a = 0, b = 0, cmd = 0, neg;
        char w[8]; int k = 0;
        while (i < len && (f[i] == ' ' || f[i] == '\n' || f[i] == '\r')) i++;
        if (i >= len) break;
        while (i < len && f[i] >= '0' && f[i] <= '9') t = t * 10 + (f[i++] - '0');
        while (i < len && f[i] == ' ') i++;
        while (i < len && f[i] > ' ' && k < 7) w[k++] = (char)f[i++];
        w[k] = 0;
        while (i < len && f[i] == ' ') i++;
        neg = 0; while (i < len && f[i] >= '0' && f[i] <= '9') a = a * 10 + (f[i++] - '0');
        while (i < len && f[i] == ' ') i++;
        while (i < len && f[i] >= '0' && f[i] <= '9') b = b * 10 + (f[i++] - '0');
        {   /* "verb V name": object name */
            int q = 0;
            while (i < len && f[i] == ' ') i++;
            while (i < len && f[i] > ' ' && q < 19) s_at[s_atn].nm[q++] = f[i++];
            s_at[s_atn].nm[q] = 0;
        }
        while (i < len && f[i] != '\n') i++;
        (void)neg;
        if (!strcmp(w, "move")) cmd = 1; else if (!strcmp(w, "down")) cmd = 2;
        else if (!strcmp(w, "up")) cmd = 3; else if (!strcmp(w, "key")) cmd = 4;
        else if (!strcmp(w, "room")) cmd = 5; else if (!strcmp(w, "wroom")) cmd = 6;
        else if (!strcmp(w, "ifroom")) cmd = 7; else if (!strcmp(w, "rclick")) cmd = 8;
        else if (!strcmp(w, "newroom")) cmd = 9; else if (!strcmp(w, "verb")) cmd = 10;
        else if (!strcmp(w, "egopos")) cmd = 11; else if (!strcmp(w, "help")) cmd = 12;
        else if (!strcmp(w, "script")) cmd = 13; else if (!strcmp(w, "padroom")) cmd = 14;
        else if (!strcmp(w, "memhog")) cmd = 15; else if (!strcmp(w, "handson")) cmd = 16;
        else if (!strcmp(w, "gsave")) cmd = 17; else if (!strcmp(w, "grestore")) cmd = 18; else if (!strcmp(w, "music")) cmd = 19; else if (!strcmp(w, "rscript")) cmd = 20; else if (!strcmp(w, "walk")) cmd = 21; else if (!strcmp(w, "callex")) cmd = 22; else if (!strcmp(w, "oinit")) cmd = 23; else continue;
        s_at[s_atn].t = t; s_at[s_atn].cmd = cmd; s_at[s_atn].a = a; s_at[s_atn].b = b; s_atn++;
    }
    s_at0 = plat_ticks(); g_atIdx = s_atn;
}
static void at_run(void)
{
    u32 now;
    if (s_atn < 0) at_load();
    now = plat_ticks() - s_at0;
#ifdef MEMHOG
    { static int done; if (!done && now > 2200 && (done = 1)) {   /* fragment memory: fill with 12KB blocks, free every other one */
        static void *hog[512]; int k, nh = 0;
        while (nh < 512 && (hog[nh] = AllocMem(12288, MEMTYPE_ANY)) != NULL) nh++;
        for (k = 0; k < nh; k += 2) FreeMem(hog[k], 12288);
        printf("memhog: %d blocks, freed %d\n", nh, (nh + 1) / 2);
    }}
#endif
#ifdef FATALTEST
    if (now > 2000) plat_fatal("out of memory (%lu)", 65536UL);
#endif
    while (s_ati < s_atn && s_at[s_ati].t <= now) {
        ATCmd *c = &s_at[s_ati];
        if (c->cmd == 14) {     /* padroom: room index = how long C is held (20 ticks per step) */
            static const short rooms[] = { 200,205,210,220,230,240,250,260,270,280,290,300,320,340,350,370,380,390,400,
                405,406,407,408,409,410,411,415,420,425,430,440,450,460,470,480,490,500,510,520,540,550,560,580,600,605,
                630,640,650,660,670,680,690,710,720,730,740,750,770,780,781,790,800,810,820,840,850,860,870,880 };
            static u32 down; int idx;
            if (s_buttons & ControlC) { if (!down) down = plat_ticks(); s_at0 = plat_ticks() - c->t; break; }
            if (!down) { s_at0 = plat_ticks() - c->t; break; }
            idx = (int)((plat_ticks() - down) / 20);
            down = 0;
            if (idx >= (int)(sizeof(rooms) / sizeof(rooms[0]))) idx = (int)(sizeof(rooms) / sizeof(rooms[0])) - 1;
            { extern int g_atRoom; g_atRoom = rooms[idx]; }
            s_at0 = plat_ticks() - c->t;
            s_ati++; g_atIdx = s_ati * 100 + s_atn;
            continue;
        }
        if (c->cmd == 15) {     /* memhog: fragment memory into 12KB holes */
            static void *hog[512]; int k, nh = 0;
            while (nh < 512 && (hog[nh] = AllocMem(12288, MEMTYPE_ANY)) != NULL) nh++;
            for (k = 0; k < nh; k += 2) FreeMem(hog[k], 12288);
        }
        if (c->cmd == 6) {      /* wait for a room, then restart the clock at this line's time */
            extern int g_curRoom;
            if (g_curRoom != c->a) { s_at0 = plat_ticks() - c->t; break; }
            printf("autotest: room %d reached\n", c->a);
        }
        s_ati++; g_atIdx = s_ati * 100 + s_atn;
        if (c->cmd == 7) {      /* skip the next line unless in this room */
            extern int g_curRoom;
            if (g_curRoom != c->a && s_ati < s_atn) s_ati++;
            continue;
        }
        if (c->cmd == 1 || c->cmd == 2 || c->cmd == 3 || c->cmd == 8) { s_mx = c->a; s_my = c->b; lock_clamp(); cursor_update(); }
        if (c->cmd == 8) { push_ev(1, 0, 3); push_ev(2, 0, 3); }
        if (c->cmd == 9) { extern int g_atRoom; g_atRoom = c->a; }   /* same as room */
        if (c->cmd == 12) { extern volatile int g_helpToggle; g_helpToggle = 1; }
        if (c->cmd == 16) { extern int g_atHandsOn; g_atHandsOn = 1; }
        if (c->cmd == 17) { extern int g_atHandsOn; g_atHandsOn = 2; }   /* (theGame save:) */
        if (c->cmd == 19) g_atMusic = c->a;
        if (c->cmd == 23) { extern char g_atInitObj[20]; strcpy(g_atInitObj, c->nm); }   /* (obj init:) by name; the name follows two numbers */
        if (c->cmd == 22) { extern int g_atCallS, g_atCallE, g_atCallA; { const char *q = c->nm; int v = 0; while (*q >= '0' && *q <= '9') v = v * 10 + (*q++ - '0'); g_atCallA = v; } g_atCallE = c->b; g_atCallS = c->a; }   /* call script a export b with arg c */
        if (c->cmd == 21) { extern int g_atWalkX, g_atWalkY; g_atWalkY = c->b; g_atWalkX = c->a + 1; }   /* (ego setMotion: PolyPath a b) */
        if (c->cmd == 20) { extern int g_atRScript, g_atRScriptE; g_atRScriptE = c->b; g_atRScript = c->a; }   /* (curRoom setScript: (ScriptID a b)) */   /* started on the main thread (plat_audio_poll) */
        if (c->cmd == 18) { extern int g_atHandsOn; g_atHandsOn = 3; }   /* (theGame restore:) */
        if (c->cmd == 13) { extern int g_atScript, g_atScriptArg; g_atScriptArg = c->b; g_atScript = c->a; }
        if (c->cmd == 11) { extern int g_atEgoX, g_atEgoY; g_atEgoX = c->a; g_atEgoY = c->b; }
        if (c->cmd == 10) { extern int g_atVerb; extern char g_atVerbObj[20]; g_atVerb = c->a; strcpy(g_atVerbObj, c->nm); }
        if (c->cmd == 2) push_ev(1, 0, 0);
        if (c->cmd == 3) push_ev(2, 0, 0);
        if (c->cmd == 4) push_ev(4, c->a, 0);
        if (c->cmd == 5) { extern int g_atRoom; g_atRoom = c->a; }
    }
}
#endif

static void poll_pad(void)
{
    u32 now = plat_ticks(), b = 0, pressed, dt;
    int step;
#ifdef AUTOTEST
    at_run();
#endif
    if (now == s_lastPadTick) return;
    dt = now - s_lastPadTick;
    if (dt > 6) dt = 6;
    s_lastPadTick = now;
    s_nPoll++;
    /* A and B continuous so drags see the button held until it is really released */
#ifdef PADTEST
    DoControlPad(1, &b, 0xFFFFFFFF);
    { extern volatile u32 g_padRaw, g_padSeen; g_padRaw = b; g_padSeen |= b; }
#else
    DoControlPad(1, &b, ControlUp | ControlDown | ControlLeft | ControlRight | ControlA | ControlB | ControlLeftShift | ControlRightShift
#ifdef AUTOTEST
                 | ControlC
#endif
                 );
#endif
    pressed = b & ~s_buttons;
    if (s_modal) { s_modalPressed |= pressed; s_buttons = b; return; }
    if (b & (ControlUp | ControlDown | ControlLeft | ControlRight)) {
        s_cursorSpeed += (int)dt;
        if (s_cursorSpeed > 12) s_cursorSpeed = 12;
    } else s_cursorSpeed = 0;
    step = (1 + s_cursorSpeed / 3) * (int)dt;
    if (b & ControlRightShift) step *= 3;          /* R held: fast pointer */
    step *= s_ptrScale[s_ptrLevel];     /* now in 1/8 pixels */
    if (b & (ControlLeft | ControlRight)) {
        s_fracX += (b & ControlLeft) ? -step : step;
        s_mx += s_fracX / 8; s_fracX %= 8;
    } else s_fracX = 0;
    if (b & (ControlUp | ControlDown)) {
        s_fracY += (b & ControlUp) ? -step : step;
        s_my += s_fracY / 8; s_fracY %= 8;
    } else s_fracY = 0;
    if (s_mx < 0) s_mx = 0;
    if (s_mx > SCREEN_W - 1) s_mx = SCREEN_W - 1;
    if (s_my < 0) s_my = 0;
    if (s_my > SCREEN_H - 1) s_my = SCREEN_H - 1;
    lock_clamp();
    if (s_mx - s_chx != s_cdrawX || s_my - s_chy != s_cdrawY) cursor_update();
    /* A = left click, B = right click (cycle cursor) */
    if (pressed & ControlA) push_ev(1, 0, 0);
    if ((s_buttons & ControlA) && !(b & ControlA)) push_ev(2, 0, 0);
    if (pressed & ControlB) push_ev(1, 0, 3);
    if ((s_buttons & ControlB) && !(b & ControlB)) push_ev(2, 0, 3);
    if (pressed & ControlC) push_ev(4, 27, 0);       /* ESC: icon bar */
    if (pressed & ControlStart) push_ev(4, 13, 0);   /* ENTER */
    if (pressed & ControlX) push_ev(4, 9, 0);        /* TAB: inventory */
    /* L: guidebook help on/off */
    if (pressed & ControlLeftShift) {
        extern volatile int g_helpToggle;
        g_helpToggle = 1;
    }
    s_buttons = b;
}

int plat_poll(PlatEvent *ev)
{
    int got = 0;
    lock();
    if (!s_threaded) poll_pad();
    if (s_qn > 0) {
        *ev = s_q[0];
        memmove(s_q, s_q + 1, sizeof(PlatEvent) * (s_qn - 1));
        s_qn--;
        got = 1;
    }
    unlock();
    return got;
}

void plat_mouse(int *x, int *y)
{
    lock();
    if (!s_threaded) poll_pad();
    *x = s_mx; *y = s_my;
    unlock();
}

void plat_mem_tidy(void)   /* new room: hand fully free pages back to the system */
{
    ScavengeMem();
}

static int s_tryAlloc;
void *plat_try_alloc(u32 size)
{
    void *r;
    s_tryAlloc = 1;
    r = plat_alloc(size);
    s_tryAlloc = 0;
    return r;
}

/* Memory layout.  Two regions are claimed at startup while memory is still
   in one piece (see src/arena.c): one for the resource cache, one for big
   short-lived blocks (dialog windows, movie buffers, the help screen).  The
   normal heap keeps scripts and small data.  A request goes to its own place
   first; if that is full it tries the others (dropping cached resources
   where that makes room) before giving up. */
#define CACHE_ARENA (RES_BUDGET + 24UL * 1024UL)
#define BIG_ARENA   (160UL * 1024UL)   /* the save dialog: window + 3 saved planes ~150KB */

static void mem_arenas_init(void)
{
    static const u32 big[] = { BIG_ARENA, 128UL * 1024UL, 96UL * 1024UL, 72UL * 1024UL, 0 };
    void *m;
    int k;
    m = AllocMem((s32)CACHE_ARENA, MEMTYPE_ANY);
    arena_init(&s_cacheArena, m, m ? CACHE_ARENA : 0);
    for (k = 0; big[k]; k++)
        if ((m = AllocMem((s32)big[k], MEMTYPE_ANY)) != NULL) { arena_init(&s_bigArena, m, big[k]); break; }
}

static void *sys_alloc(u32 size)
{
    u8 *q = (u8 *)AllocMem((s32)(size ? size : 1) + 4, MEMTYPE_ANY);
    if (!q) { ScavengeMem(); q = (u8 *)AllocMem((s32)(size ? size : 1) + 4, MEMTYPE_ANY); }
    if (!q) return NULL;
    *(u32 *)q = size;
    s_allocBytes += size;
    return q + 4;
}

/* in the cache region, dropping cached resources until it fits */
static void *cache_alloc(u32 size)
{
    void *p = arena_alloc(&s_cacheArena, size);
    int n = 0;
    while (!p && s_cacheArena.size && res_evict_lru()) {
        p = arena_alloc(&s_cacheArena, size);
        if (!(++n & 7)) plat_audio_service();   /* keep the music fed on a long search */
    }
    return p;
}

void *plat_alloc(u32 size)
{
    void *p;
    switch (g_allocTop) {
    case 1:     /* resource cache */
        p = cache_alloc(size);
        if (!p) p = sys_alloc(size);
        if (!p) p = arena_alloc(&s_bigArena, size);
        break;
    case 2:     /* window, movie, help */
        p = arena_alloc(&s_bigArena, size);
        if (!p) p = sys_alloc(size);
        if (!p) p = cache_alloc(size);
        break;
    default:    /* everything else */
        p = sys_alloc(size);
        if (!p) p = arena_alloc(&s_bigArena, size);
        if (!p) p = cache_alloc(size);
        break;
    }
    if (!p) { s_resvUses++; s_resvLast = size; }   /* test barcode: failed requests */
#ifdef AUTOTEST
    if (!p) printf("alloc %lu (kind %d) FAILED\n", (unsigned long)size, g_allocTop);
#endif
    if (!p && s_tryAlloc) return NULL;
    if (!p) plat_fatal("out of memory (%lu)", (unsigned long)size);
    return p;
}

void plat_free(void *p)
{
    u8 *q;
    u32 n;
    if (!p) return;
    if (arena_owns(&s_cacheArena, p)) { arena_free(&s_cacheArena, p); return; }
    if (arena_owns(&s_bigArena, p)) { arena_free(&s_bigArena, p); return; }
    q = (u8 *)p - 4;
    n = *(u32 *)q;
    s_allocBytes -= n;
    FreeMem(q, (s32)(n ? n : 1) + 4);
}

static u8 *load_path(const char *path, u32 *len)
{
    FILE *f = fopen(path, "r");
    s32 n;
    u8 *buf;
    if (!f) return NULL;
    fseek(f, 0, 2);
    n = ftell(f);
    fseek(f, 0, 0);
    if (n < 0) { fclose(f); return NULL; }
    buf = (u8 *)plat_alloc((u32)n);
    if (fread(buf, 1, n, f) != n) { fclose(f); plat_free(buf); return NULL; }
    fclose(f);
    *len = (u32)n;
    return buf;
}

u8 *plat_load_file(const char *name, u32 *len)
{
    char path[64];
    u8 *b;
    b = pak_load(name, len);           /* resources: never in NVRAM */
    if (b) return b;
    sprintf(path, "/NVRAM/%s", name);
    b = load_path(path, len);
    if (b) return b;
    sprintf(path, "$boot/kq6data/%s", name);
    return load_path(path, len);
}

/* NVRAM writes go through the file folio (stdio cannot create files there):
   create the file, allocate blocks, set its length, write whole blocks. */
int plat_save_file(const char *name, const u8 *data, u32 len)
{
    char path[64];
    Item file, io;
    IOInfo info;
    FileStatus st;
    u32 bs, nb, total;
    u8 *buf;
    Err r;
    sprintf(path, "/NVRAM/%s", name);
    DeleteFile(path);
    if (!len) return 1;
    if (CreateFile(path) < 0) return 0;
    file = OpenDiskFile(path);
    if (file < 0) { DeleteFile(path); return 0; }
    io = CreateIOReq(NULL, 0, file, 0);
    if (io < 0) { CloseDiskFile(file); DeleteFile(path); return 0; }
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_STATUS;
    info.ioi_Recv.iob_Buffer = &st;
    info.ioi_Recv.iob_Len = sizeof(st);
    r = DoIO(io, &info);
    bs = st.fs.ds_DeviceBlockSize;
    if (r < 0 || !bs) goto fail;
    nb = (len + bs - 1) / bs;
    memset(&info, 0, sizeof(info));
    info.ioi_Command = FILECMD_ALLOCBLOCKS;
    info.ioi_Offset = (s32)nb;
    if (DoIO(io, &info) < 0) goto fail;            /* NVRAM full */
    memset(&info, 0, sizeof(info));
    info.ioi_Command = FILECMD_SETEOF;
    info.ioi_Offset = (s32)len;
    if (DoIO(io, &info) < 0) goto fail;
    total = nb * bs;
    buf = (u8 *)AllocMem((s32)total, MEMTYPE_DMA | MEMTYPE_FILL);
    if (!buf) goto fail;
    memcpy(buf, data, len);
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_WRITE;
    info.ioi_Send.iob_Buffer = buf;
    info.ioi_Send.iob_Len = (s32)total;
    info.ioi_Offset = 0;
    r = DoIO(io, &info);
    FreeMem(buf, (s32)total);
    if (r < 0) goto fail;
    DeleteIOReq(io);
    CloseDiskFile(file);
    return 1;
fail:
    DeleteIOReq(io);
    CloseDiskFile(file);
    DeleteFile(path);
    return 0;
}

/* Disc reads go straight to the file folio with whole-block CMD_READs:
   stdio fread splits a request into many small synchronous reads, each
   paying the drive's latency (a 20 KB movie frame took ~0.8 s).  A few
   files stay open (RES.PAK, the current speech module, a movie). */
u32 g_ioN, g_ioBytes, g_ioMs;
#define RP_SLOTS 3
typedef struct { char name[24]; Item file, io; u32 bs, use; } RPFile;
static RPFile s_rp[RP_SLOTS];
static u32 s_rpClock;
static u32 s_bounce[2048 / 4];

static RPFile *rp_open(const char *name)
{
    int i, best = 0;
    char path[64];
    RPFile *r;
    IOInfo info;
    FileStatus st;
    for (i = 0; i < RP_SLOTS; i++)
        if (s_rp[i].io > 0 && !strcmp(s_rp[i].name, name)) { s_rp[i].use = ++s_rpClock; return &s_rp[i]; }
    for (i = 1; i < RP_SLOTS; i++) if (s_rp[i].use < s_rp[best].use) best = i;
    r = &s_rp[best];
    if (r->io > 0) { DeleteIOReq(r->io); CloseDiskFile(r->file); }
    r->io = 0; r->file = 0; r->name[0] = 0;
    sprintf(path, "$boot/kq6data/%s", name);
    r->file = OpenDiskFile(path);
    if (r->file < 0) { r->file = 0; return NULL; }
    r->io = CreateIOReq(NULL, 0, r->file, 0);
    if (r->io < 0) { CloseDiskFile(r->file); r->io = 0; r->file = 0; return NULL; }
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_STATUS;
    info.ioi_Recv.iob_Buffer = &st;
    info.ioi_Recv.iob_Len = sizeof(st);
    r->bs = (DoIO(r->io, &info) >= 0 && st.fs.ds_DeviceBlockSize) ? st.fs.ds_DeviceBlockSize : 2048;
    if (r->bs > sizeof(s_bounce)) r->bs = 2048;
    strncpy(r->name, name, sizeof(r->name) - 1);
    r->name[sizeof(r->name) - 1] = 0;
    r->use = ++s_rpClock;
    return r;
}

static int rp_blocks(RPFile *r, u32 blk, u32 nbytes, void *dst)
{
    IOInfo info;
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_READ;
    /* in pieces of at most 32KB, refilling music between them: a long
       blocking read would hold the drive while the music's reads wait */
    while (nbytes) {
        u32 n = nbytes > 32768 ? 32768 : nbytes;
        info.ioi_Offset = (s32)blk;
        info.ioi_Recv.iob_Buffer = dst;
        info.ioi_Recv.iob_Len = (s32)n;
        if (DoIO(r->io, &info) < 0) return 0;
        dst = (u8 *)dst + n; blk += n / r->bs; nbytes -= n;
        if (nbytes) plat_audio_poll();
    }
    return 1;
}

/* copy [off, off+len) of the file where it lies inside block-aligned bounce reads */
static int rp_bounced(RPFile *r, u32 off, u32 len, u8 *buf)
{
    while (len) {
        u32 blk = off / r->bs, in = off - blk * r->bs, n = r->bs - in;
        if (n > len) n = len;
        if (!rp_blocks(r, blk, r->bs, s_bounce)) return 0;
        memcpy(buf, (u8 *)s_bounce + in, n);
        buf += n; off += n; len -= n;
    }
    return 1;
}

int plat_read_part(const char *name, u32 off, u32 len, u8 *buf)
{
    RPFile *r;
    u32 t0 = plat_ms(), end = off + len, b0, b1;
    int ok = 0, sa = g_act;
    g_act = 202;
    r = rp_open(name);
    if (!r) { g_act = sa; return 0; }
    b0 = (off + r->bs - 1) / r->bs * r->bs;
    b1 = end / r->bs * r->bs;
    if (b1 > b0 && ((u32)buf & 3) == 0) {
        /* the whole blocks in one request, read to the start of buf and
           slid into place; then the partial blocks at each end */
        u32 head = b0 - off;
        ok = rp_blocks(r, b0 / r->bs, b1 - b0, buf);
        if (ok && head) memmove(buf + head, buf, b1 - b0);
        if (ok && head) ok = rp_bounced(r, off, head, buf);
        if (ok && end > b1) ok = rp_bounced(r, b1, end - b1, buf + (b1 - off));
    } else
        ok = rp_bounced(r, off, len, buf);
    g_ioN++; g_ioBytes += len; g_ioMs += plat_ms() - t0;
    g_act = sa;
    return ok;
}

static Item s_arFile, s_arIO;
static u32 s_arBs, s_arIn;
static u8 *s_arBuf;
static int s_arPending;
int plat_aread_open(const char *name)
{
    char path[64];
    IOInfo info;
    FileStatus st;
    plat_aread_close();
    sprintf(path, "$boot/kq6data/%s", name);
    s_arFile = OpenDiskFile(path);
    if (s_arFile < 0) { s_arFile = 0; return 0; }
    s_arIO = CreateIOReq(NULL, 0, s_arFile, 0);
    if (s_arIO < 0) { CloseDiskFile(s_arFile); s_arFile = s_arIO = 0; return 0; }
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_STATUS;
    info.ioi_Recv.iob_Buffer = &st;
    info.ioi_Recv.iob_Len = sizeof(st);
    s_arBs = (DoIO(s_arIO, &info) >= 0 && st.fs.ds_DeviceBlockSize) ? st.fs.ds_DeviceBlockSize : 2048;
    if (s_arBs > PLAT_AREAD_SLACK) { plat_aread_close(); return 0; }
    return 1;
}
int plat_aread_start(u32 off, u32 len, u8 *buf)
{
    IOInfo info;
    u32 a0, a1;
    if (!s_arIO || s_arPending) return 0;
    a0 = off / s_arBs * s_arBs;
    a1 = (off + len + s_arBs - 1) / s_arBs * s_arBs;
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_READ;
    info.ioi_Offset = (s32)(a0 / s_arBs);
    info.ioi_Recv.iob_Buffer = buf;
    info.ioi_Recv.iob_Len = (s32)(a1 - a0);
    s_arIn = off - a0; s_arBuf = buf;
    if (SendIO(s_arIO, &info) < 0) return 0;
    s_arPending = 1;
    return 1;
}
u8 *plat_aread_wait(void)
{
    int sa = g_act;
    Err r;
    if (!s_arPending) return NULL;
    g_act = 203;
    r = WaitIO(s_arIO);
    g_act = sa;
    s_arPending = 0;
    return r < 0 ? NULL : s_arBuf + s_arIn;
}
void plat_aread_close(void)
{
    if (s_arPending) { AbortIO(s_arIO); WaitIO(s_arIO); s_arPending = 0; }
    if (s_arIO > 0) DeleteIOReq(s_arIO);
    if (s_arFile > 0) CloseDiskFile(s_arFile);
    s_arIO = s_arFile = 0;
}

void plat_delete_file(const char *name)
{
    char path[64];
    sprintf(path, "/NVRAM/%s", name);
    DeleteFile(path);
}

void plat_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

void plat_fatal(const char *fmt, ...)
{
    va_list ap;
    static int s_inFatal;
    static char msg[160];
    va_start(ap, fmt);
    vsprintf(msg, fmt, ap);
    va_end(ap);
    printf("KQ6 FATAL: %s\n", msg);
    if (!s_inFatal && g_menuPort) {
        /* show it: a silent freeze looks like a soft lock */
        extern int g_fullDirty;
        Rect r;
        s_inFatal = 1;
        g_castCount = 0;      /* show it without loading anything else */
        g_curPort = g_menuPort;
        r.left = 0; r.top = 0; r.right = 320; r.bottom = 24;
        port_fill_rect(r, 1, 0, 0, 0);
        r.left = 4; r.top = 2; r.right = 316;
        port_draw_text("KQ6 error - please report:", r, 0, 0, 255, 0, 0);
        r.top = 12;
        port_draw_text(msg, r, 0, 0, 255, 0, 0);
        g_fullDirty = 1;
        gfx_present();
    }
    for (;;) WaitVBL(s_vblIO, 60);
}

/* ---- entry ---- */
#include "../src/vm.h"

/* The title banner (kq6data/banner.img: 320x240 frame-buffer words, made by
   tools/mkbanner.py --raw). The system's own BannerScreen is plain black, so
   the boot goes black, then this fades the banner in, keeps it up while the
   game loads (at least BANNER_MIN ticks) and fades it out. */
#define BANNER_FADE 40     /* ticks for each fade */
#define BANNER_MIN 150     /* shortest time fully shown */
static void banner_fade(int from, int to)
{
    int t;
    for (t = 0; t <= BANNER_FADE; t++) {
        plat_fade(from + (to - from) * t / BANNER_FADE);
        plat_sleep_ticks(1);
    }
}
static int banner_in(void)
{
    u8 *fb = (u8 *)s_sc.sc_Bitmaps[0]->bm_Buffer;
    plat_fade(0);
    if (!plat_read_part("banner.img", 0, 320 * 240 * 2, fb)) { plat_fade(100); return 0; }
    banner_fade(0, 100);
    return 1;
}
static void banner_out(u32 shownAt)
{
    while (plat_ticks() - shownAt < BANNER_MIN) plat_sleep_ticks(1);
    banner_fade(100, 0);
    clear_screens();
    plat_fade(100);
}

/* small 3x5 font (drawn 2x) for the pad test and the save-memory manager */
static const u8 s_ptFont[][5] = {
    {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},{7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7},
    {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6},{7,4,6,4,7},{7,4,6,4,4},{3,4,5,5,3},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,2},
    {5,5,6,5,5},{4,4,4,4,7},{5,7,7,5,5},{6,5,5,5,5},{2,5,5,5,2},{6,5,6,4,4},{2,5,5,6,3},{6,5,6,5,5},{3,4,2,1,6},{7,2,2,2,2},
    {5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},{5,5,2,2,2},{7,1,2,4,7},{0,0,0,0,2},{0,2,0,2,0},
    {0,0,7,0,0},{0,0,0,0,7},{7,1,2,0,2},{1,1,2,4,4},{2,2,2,0,2},{0,7,0,7,0},{0,2,7,2,0},{1,2,2,2,1},{4,2,2,2,4},
};
static const char s_ptExtra[] = "-_?/!=+()";
static void pt_px(int x, int y, u16 c) { if (x >= 0 && x < 320 && y >= 0 && y < 200) FB16(x, y) = c; }
static void pt_box(int x0, int y0, int x1, int y1, u16 c)
{   /* the framebuffer holds line pairs: a row's pixels are every other u16 */
    int y;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > 320) x1 = 320;
    if (y1 > 200) y1 = 200;
    for (y = y0; y < y1; y++) {
        u16 *r = &FB16(x0, y);
        int n = x1 - x0;
        while (n-- > 0) { *r = c; r += 2; }
    }
}
static void pt_text(int x, int y, const char *t, u16 c)
{
    for (; *t; t++, x += 8) {
        const u8 *g = NULL; int r, k;
        if (*t >= '0' && *t <= '9') g = s_ptFont[*t - '0'];
        else if (*t >= 'A' && *t <= 'Z') g = s_ptFont[10 + *t - 'A'];
        else if (*t >= 'a' && *t <= 'z') g = s_ptFont[10 + *t - 'a'];
        else if (*t == '.') g = s_ptFont[36]; else if (*t == ':') g = s_ptFont[37];
        else if (*t != ' ') { const char *e = strchr(s_ptExtra, *t); g = s_ptFont[38 + (e ? (int)(e - s_ptExtra) : 2)]; }
        if (g && x >= 0 && x + 6 <= 320 && y >= 0 && y + 10 <= 200)
            for (r = 0; r < 5; r++) {
                u16 *a = &FB16(x, y + r * 2), *b = &FB16(x, y + r * 2 + 1);   /* the dot's two rows */
                for (k = 0; k < 3; k++) if (g[r] & (4 >> k)) { a[k * 4] = a[k * 4 + 2] = c; b[k * 4] = b[k * 4 + 2] = c; }
            }
    }
}
static void pt_hex(int x, int y, u32 v, u16 c)
{
    char h[9]; int i;
    for (i = 0; i < 8; i++) h[i] = "0123456789ABCDEF"[(v >> (28 - i * 4)) & 15];
    h[8] = 0; pt_text(x, y, h, c);
}

/* ---- save-memory manager: the control panel's MEMORY button ----
   Lists every file in the 3DO's NVRAM (any game's saves), shows the free
   space, and deletes the chosen file after a confirmation.  Runs inside the
   VM call; the input thread hands it the pad instead of moving the cursor. */
#define MM_MAX 48
typedef struct { char name[34]; u32 bytes, blocks; } MmFile;
static MmFile s_mm[MM_MAX];
static int s_mmN;
static u32 s_mmFree, s_mmSize, s_mmBlk;

static void mm_scan(void)
{
    Directory *dir;
    DirectoryEntry de;
    Item f;
    s_mmN = 0; s_mmFree = 0; s_mmSize = 0; s_mmBlk = 1;
    dir = OpenDirectoryPath("/NVRAM");
    if (dir) {
        while (s_mmN < MM_MAX && ReadDirectory(dir, &de) >= 0) {
            MmFile *m = &s_mm[s_mmN++];
            strncpy(m->name, de.de_FileName, 33); m->name[33] = 0;
            m->bytes = de.de_ByteCount;
            m->blocks = de.de_BlockCount * (de.de_BlockSize ? de.de_BlockSize : 1);
        }
        CloseDirectory(dir);
    }
    f = OpenDiskFile("/NVRAM");
    if (f >= 0) {
        Item io = CreateIOReq(NULL, 0, f, 0);
        if (io >= 0) {
            FileSystemStat fs;
            IOInfo info;
            memset(&fs, 0, sizeof(fs));
            memset(&info, 0, sizeof(info));
            info.ioi_Command = FILECMD_FSSTAT;
            info.ioi_Recv.iob_Buffer = &fs;
            info.ioi_Recv.iob_Len = sizeof(fs);
            if (DoIO(io, &info) >= 0 && FSSTAT_ISSET(fs.fst_BitMap, FSSTAT_FREE)) {
                s_mmBlk = fs.fst_BlockSize ? fs.fst_BlockSize : 1;
                s_mmFree = fs.fst_Free * s_mmBlk;
                if (FSSTAT_ISSET(fs.fst_BitMap, FSSTAT_SIZE)) s_mmSize = fs.fst_Size * s_mmBlk;
            }
            DeleteIOReq(io);
        }
        CloseDiskFile(f);
    }
    if (!s_mmSize) {   /* no FSSTAT: estimate from the 32 KB NVRAM */
        int i; u32 used = 0;
        for (i = 0; i < s_mmN; i++) used += s_mm[i].blocks;
        s_mmSize = 32768;
        s_mmFree = used < s_mmSize ? s_mmSize - used : 0;
    }
}

static void pt_num(int x, int y, u32 v, u16 c)
{
    char b[12]; int i = 11;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v && i > 0);
    pt_text(x, y, b + i, c);
}

#define MM_ROWS 12
#define MM_BG     0x0008
#define MM_WHITE  0x7FFF
#define MM_GREY   0x4210
#define MM_YELLOW 0x7FE0
#define MM_HIL    0x1084
#define MM_RED    0x7C63
/* one list row; drawn on its own so moving the highlight redraws two rows */
static void mm_row(int i, int top, int sel, int confirm)
{
    int y = 26 + i * 12, k = top + i;
    pt_box(6, y - 1, 314, y + 11, k == sel && k < s_mmN ? (confirm ? 0x3000 : MM_HIL) : MM_BG);
    if (k < s_mmN) {
        pt_text(10, y, s_mm[k].name, MM_WHITE);
        pt_num(262, y, s_mm[k].bytes, MM_GREY);
    }
    if (i == 0 && top > 0) pt_text(300, y, "+", MM_GREY);
    if (i == MM_ROWS - 1 && top + MM_ROWS < s_mmN) pt_text(300, y, "+", MM_GREY);
}

static void mm_status(int confirm, const char *msg)
{
    pt_box(0, 177, 320, 200, MM_BG);
    if (confirm) { pt_text(10, 180, "DELETE THIS FILE?", MM_RED); pt_text(178, 180, "A YES   B NO", MM_WHITE); }
    else if (msg) pt_text(10, 180, msg, MM_YELLOW);
    else { pt_text(10, 180, "A DELETE", MM_WHITE); pt_text(110, 180, "B OR P BACK TO GAME", MM_WHITE); }
}

static void mm_draw(int sel, int top, int confirm, const char *msg)
{
    int i;
    pt_box(0, 0, 320, 200, MM_BG);
    pt_text(10, 6, "SAVE MEMORY", MM_YELLOW);
    pt_text(110, 6, "FREE", MM_WHITE); pt_num(150, 6, s_mmFree, MM_WHITE);
    pt_text(214, 6, "OF", MM_GREY); pt_num(238, 6, s_mmSize, MM_GREY);
    pt_box(10, 20, 310, 21, MM_GREY);
    if (!s_mmN) pt_text(10, 30, "NO FILES", MM_GREY);
    for (i = 0; i < MM_ROWS && top + i < s_mmN; i++) mm_row(i, top, sel, confirm);
    pt_box(10, 174, 310, 175, MM_GREY);
    mm_status(confirm, msg);
}

void plat_memory_manager(void)
{
    int sel = 0, top = 0, confirm = 0, cvis;
    int full = 1;                 /* redraw everything */
    const char *msg = NULL;
    lock();
    cvis = s_cvis; s_cvis = 0; cursor_update();
    s_modalPressed = 0; s_modal = 1;
    unlock();
#ifdef AUTOTEST
    {   static int made; int i; char n[16]; u8 b[300];   /* test: something to scroll through */
        if (!made) { made = 1; memset(b, 0, sizeof(b)); for (i = 0; i < 16; i++) { sprintf(n, "TESTFILE.%02d", i); plat_save_file(n, b, 100 + i * 10); } } }
#endif
    mm_scan();
    for (;;) {
        u32 p, t0;
        int oldSel = sel, oldTop = top, oldConfirm = confirm;
        const char *oldMsg = msg;
        if (full) { mm_draw(sel, top, confirm, msg); full = 0; }
        plat_sleep_ticks(1);
        plat_audio_service();
        lock(); p = s_modalPressed; s_modalPressed = 0; unlock();
        if (!p) continue;
        msg = NULL;
        if (confirm) {
            if (p & ControlA) {
                char path[48];
                sprintf(path, "/NVRAM/%s", s_mm[sel].name);
                msg = DeleteFile(path) >= 0 ? "DELETED" : "COULD NOT DELETE";
                mm_scan();
                if (sel >= s_mmN) sel = s_mmN - 1;
                if (sel < 0) sel = 0;
                if (top > sel) top = sel;
                confirm = 0;
                full = 1;
            } else if (p & (ControlB | ControlStart | ControlX)) confirm = 0;
        } else {
            if (p & ControlUp) sel--;
            if (p & ControlDown) sel++;
            if (sel >= s_mmN) sel = s_mmN - 1;
            if (sel < 0) sel = 0;
            if (sel < top) top = sel;
            if (sel >= top + MM_ROWS) top = sel - MM_ROWS + 1;
            if ((p & ControlA) && s_mmN) confirm = 1;
            if (p & (ControlB | ControlStart | ControlX)) break;
        }
        if (full) continue;
        t0 = plat_ms();
        if (top != oldTop) {            /* scrolled: all rows */
            int i;
            for (i = 0; i < MM_ROWS; i++) mm_row(i, top, sel, confirm);
        } else {
            if (oldSel != sel || oldConfirm != confirm) mm_row(oldSel - top, top, sel, confirm);
            if (sel != oldSel) mm_row(sel - top, top, sel, confirm);
        }
        if (confirm != oldConfirm || msg != oldMsg) mm_status(confirm, msg);
#ifdef AUTOTEST
        pt_box(280, 186, 320, 198, MM_BG); pt_num(282, 188, plat_ms() - t0, MM_RED);   /* redraw time, ms */
#endif
    }
    lock();
    s_modal = 0;
    s_cvis = cvis;
    s_forceFull = 1;
    unlock();
}
#ifdef PADTEST
/* Diagnostic build: shows what the controller reports, button by button. */
volatile u32 g_padRaw, g_padSeen;
static void pad_test(void)
{
    static const char *names[] = { "DOWN", "UP", "RIGHT", "LEFT", "A", "B", "C", "P START", "X STOP", "R SHOULDER", "L SHOULDER" };
    const u16 white = 0x7FFF, grey = 0x294A, green = 0x03E0, yellow = 0x7FE0, black = 0;
    pt_box(0, 0, 320, 200, black);
    pt_text(16, 6, "PAD TEST: PRESS EACH BUTTON", yellow);
    pt_text(16, 172, "NOW", white);
    pt_text(16, 186, "SEEN", white);
    for (;;) {
        u32 raw = g_padRaw, seen = g_padSeen; int i;
        pt_box(56, 172, 130, 196, black);
        for (i = 0; i < 11; i++) {
            u32 m = 0x80000000u >> i; int y = 24 + i * 13;
            pt_box(16, y, 26, y + 10, (raw & m) ? green : grey);
            pt_text(34, y, names[i], (seen & m) ? white : grey);
            if (seen & m) pt_text(200, y, "OK", green);
        }
        pt_hex(56, 172, raw, white);
        pt_hex(56, 186, seen, white);
        plat_sleep_ticks(3);
    }
}
#endif

int main(int argc, char **argv)
{
    int banner;
    u32 shownAt;
    (void)argc; (void)argv;
    plat_init();
#ifdef PADTEST
    pad_test();
#endif
    plat_audio_init();
    banner = banner_in();
    shownAt = plat_ticks();
    mem_arenas_init();
    res_init();
    gfx_init();
    vm_init();
    if (banner) banner_out(shownAt);
    vm_run_game();
    plat_shutdown();
    return 0;
}
