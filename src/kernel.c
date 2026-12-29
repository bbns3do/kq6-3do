/* SCI kernel functions. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "vm.h"
int g_curRoom;
#if defined(TDO) && defined(AUTOTEST)
#include "mem.h"
#endif

static int iabs(int v) { return v < 0 ? -v : v; }

#define ARG(i) ((i) < argc ? argv[i] : 0)
#define SARG(i) ((s16)ARG(i))
#define NEED_HEAP_PTR(a) ((a) >= 0x400)

static u32 s_lastWait;
int g_kernelTrace;
int g_quitRequested;
static int s_frameDirty;

/* ======================= helpers ======================= */

const char *kernel_text(int module, int idx)
{
    Res *r = res_get(RES_TEXT, module);
    u32 p = 0;
    if (!r) return "";
    while (idx > 0 && p < r->size) {
        while (p < r->size && r->data[p]) p++;
        p++;
        idx--;
    }
    if (p >= r->size) return "";
    return (const char *)r->data + p;
}

/* copy of a heap string or text resource into a C buffer */
static const char *arg_text(int argc, u16 *argv, int *consumed)
{
    static char buf[2048];
    u16 a = ARG(0);
    if (a >= 0x400) { *consumed = 1; return HSTR(a); }
    *consumed = 2;
    strncpy(buf, kernel_text(a, ARG(1)), sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    return buf;
}

/* A palette cycle (Palette 6) alone is shown by the next Animate instead of
   at once: rooms cycle their colours in doit, after Animate, so presenting
   it at GetEvent drew every frame twice (the swamp's water, every cycle).
   It is still shown at GetEvent/Wait if no Animate came for over a cycle. */
static int s_palPend;
static u32 s_lastAnimCycle;
extern u32 g_cycleNo;
/* a pending palette cycle waits for Animate only while Animate is running
   every cycle (Animate and Wait each count a cycle) */
#define FRAME_PENDING() (s_frameDirty || (s_palPend && g_cycleNo - s_lastAnimCycle > 2))

static int s_picShown = 1;   /* the current picture has been shown by a normal present */
static void present(void)
{
    gfx_present();
    s_frameDirty = 0;
    s_palPend = 0;
    s_picShown = 1;
}

/* A resource about to come off the disc: show what the game has finished
   drawing first.  On a real 3DO a room change can spend seconds loading
   before the next GetEvent, and the last frame of the old room (e.g. the
   captain's sword fully sheathed, room 210) was never shown.  Not while
   Animate is drawing, so a half-drawn frame is never shown, and not in a
   room whose picture has not been shown yet: a new room's first frames can
   come before all of its actors exist (Alexander missing after the magic
   map), so those wait for the game's own GetEvent. */
long g_lastCheck = -1;
void kernel_full_redraw(void) { present(); }   /* after the save-memory manager drew over the screen */
static int s_inAnimate, s_animShown;   /* s_animShown: the pending frame is a finished Animate frame */
extern void (*g_beforeDiscLoad)(void);
static void before_disc_load(void)
{
    if (!s_inAnimate && s_animShown && s_frameDirty && s_picShown) {
#ifndef TDO
        if (getenv("LOADPRESENT")) fprintf(stderr, "[%lu] present before disc load\n", (unsigned long)plat_ticks());
#endif
        present();
    }
}

/* ======================= resources / objects ======================= */

static u16 k_Load(int argc, u16 *argv)
{
    int type = ARG(0) & 0x7F, num = ARG(1);
    if (type == RES_SCRIPT) return num;
    if (type < RES_NTYPES) res_get(type, num);
    return num;
}

static u16 k_UnLoad(int argc, u16 *argv)
{
    int type = ARG(0) & 0x7F;
    if (type == RES_MEMORY) port_free_bits(ARG(1));
    return 0;
}

static u16 k_ScriptID(int argc, u16 *argv)
{
    int idx = argc > 1 ? ARG(1) : 0;
    return vm_script_export(ARG(0), idx);
}

static u16 k_DisposeScript(int argc, u16 *argv)
{
    vm_dispose_script(ARG(0));
    return argc > 1 ? ARG(1) : 0;
}

static u16 k_Clone(int argc, u16 *argv) { return vm_clone(ARG(0)); }
static u16 k_DisposeClone(int argc, u16 *argv) { vm_dispose_clone(ARG(0)); return 0; }
static u16 k_IsObject(int argc, u16 *argv) { return (u16)vm_is_object(ARG(0)); }
static u16 k_RespondsTo(int argc, u16 *argv) { return (u16)vm_responds(ARG(0), ARG(1)); }

/* ======================= pictures / views ======================= */

static u16 k_DrawPic(int argc, u16 *argv)
{
    int clear = 1;
    s_animShown = 0;   /* a new picture is not shown until the room is drawn */
    s_picShown = 0;
    if (argc >= 3) clear = ARG(2) != 0;
    if (argc >= 4 && ARG(3) != 0xFFFF && ARG(3)) { /* palette number for EGA - ignore */ }
    gfx_draw_pic(ARG(0), clear, argc >= 2 && (ARG(1) & 0x4000) != 0);
    g_picStyle = argc >= 2 ? (ARG(1) & 0xFF) : -1;
    if (clear) { extern void cast_groups_clear(void); cast_groups_clear(); }   /* the old room's actors go with its picture */
    if (g_kernelTrace) { long k, sum = 0; for (k = 0; k < 64000; k++) sum += g_visual[k] != 0; plat_log("  pic drawn, nonblack=%ld\n", sum); }
    return 0;
}

static u16 k_Show(int argc, u16 *argv) { (void)argc; (void)argv; return 0; }

/* ShakeScreen times [dir]: dir bit 0 = down/up, bit 1 = right/left */
static u16 k_ShakeScreen(int argc, u16 *argv)
{
    int n = argc > 0 ? SARG(0) : 1, dir = argc > 1 ? ARG(1) : 1, i;
    if (!dir) dir = 1;
    present();
    for (i = 0; i < n && i < 32; i++) {
        plat_shake(dir & 2 ? 8 : 0, dir & 1 ? 10 : 0);
        plat_sleep_ticks(3); snd_tick();
        plat_shake(0, 0);
        plat_sleep_ticks(3); snd_tick();
    }
    return 0;
}

static u16 k_PicNotValid(int argc, u16 *argv)
{
    int old = g_picNotValid;
    if (argc) g_picNotValid = ARG(0);
    return (u16)old;
}

/* SCI1.1 scaling: scaleSignal bit 0 = draw scaled by scaleX/scaleY,
   bit 1 = global scaling (scale from y, maxScale and the room's vanishingY) */
static int s_selScaleSignal = -2, s_selScaleX, s_selScaleY, s_selMaxScale, s_selVanishingY;
static void scale_selectors(void)
{
    if (s_selScaleSignal != -2) return;
    s_selScaleSignal = vm_find_selector("scaleSignal");
    s_selScaleX = vm_find_selector("scaleX");
    s_selScaleY = vm_find_selector("scaleY");
    s_selMaxScale = vm_find_selector("maxScale");
    s_selVanishingY = vm_find_selector("vanishingY");
}

/* returns 1 and the scale if obj is drawn scaled */
static int obj_scale(u16 obj, int *sx, int *sy, int apply)
{
    u16 sig;
    scale_selectors();
    *sx = *sy = 128;
    if (s_selScaleSignal < 0 || vm_prop_index(obj, s_selScaleSignal) < 0) return 0;
    sig = vm_get_prop(obj, s_selScaleSignal);
    if (!(sig & 1)) return 0;
    if ((sig & 2) && apply) {
        CelInfo ci;
        u16 room = HR(vm_globals() + 2 * 2);
        int maxScale = (s16)vm_get_prop(obj, s_selMaxScale), vy = vm_is_object(room) ? (s16)vm_get_prop(room, s_selVanishingY) : 0;
        if (view_get_cel(vm_get_prop(obj, S.view), (s16)vm_get_prop(obj, S.loop), (s16)vm_get_prop(obj, S.cel), &ci) && ci.height) {
            int maxH = (maxScale * ci.height) >> 7;
            int fpy = (g_picPort->rect.bottom - vy), fey = (s16)vm_get_prop(obj, S.y) - vy, s;
            if (!fey) fey = 1;
            if (fpy) {
                s = (maxH * fey) / fpy;
                s = (s * 128) / ci.height;
                vm_set_prop(obj, s_selScaleX, (u16)s);
                vm_set_prop(obj, s_selScaleY, (u16)s);
            }
        }
    }
    *sx = (s16)vm_get_prop(obj, s_selScaleX);
    *sy = (s16)vm_get_prop(obj, s_selScaleY);
    if (*sx <= 0) *sx = 1;
    if (*sy <= 0) *sy = 1;
    return *sx != 128 || *sy != 128;
}

static void cel_rect_s(u16 obj, Rect *r, int scaled)
{
    CelInfo ci;
    int x = (s16)vm_get_prop(obj, S.x), y = (s16)vm_get_prop(obj, S.y), sx, sy;
    int z = S.z >= 0 && vm_prop_index(obj, S.z) >= 0 ? (s16)vm_get_prop(obj, S.z) : 0;
    if (!view_get_cel(vm_get_prop(obj, S.view), (s16)vm_get_prop(obj, S.loop), (s16)vm_get_prop(obj, S.cel), &ci)) {
        r->left = r->right = (s16)x; r->top = r->bottom = (s16)y;
        return;
    }
    if (scaled && obj_scale(obj, &sx, &sy, 0)) {
        int dx = (ci.dx * sx) / 128, dy = (ci.dy * sy) / 128, w = (ci.width * sx) >> 7, h = (ci.height * sy) >> 7;
        if (w > SCREEN_W) w = SCREEN_W;
        if (h > 255) h = 255;
        r->left = (s16)(x + dx - (w >> 1));
        r->right = (s16)(r->left + w);
        r->bottom = (s16)(y + dy - z + 1);
        r->top = (s16)(r->bottom - h);
        return;
    }
    r->left = (s16)(x + ci.dx - (ci.width >> 1));
    r->right = (s16)(r->left + ci.width);
    r->bottom = (s16)(y + ci.dy - z + 1);
    r->top = (s16)(r->bottom - ci.height);
}

static void cel_rect(u16 obj, Rect *r) { cel_rect_s(obj, r, 1); }

static void set_now_seen(u16 obj)
{
    Rect r;
    if (vm_prop_index(obj, S.nsTop) < 0) return;
    cel_rect(obj, &r);
    vm_set_prop(obj, S.nsLeft, r.left);
    vm_set_prop(obj, S.nsRight, r.right);
    vm_set_prop(obj, S.nsTop, r.top);
    vm_set_prop(obj, S.nsBottom, r.bottom);
}

static u16 k_SetNowSeen(int argc, u16 *argv) { set_now_seen(ARG(0)); return 0; }

static u16 k_NumLoops(int argc, u16 *argv) { return (u16)view_num_loops(vm_get_prop(ARG(0), S.view)); }
static u16 k_NumCels(int argc, u16 *argv)
{
    return (u16)view_num_cels(vm_get_prop(ARG(0), S.view), (s16)vm_get_prop(ARG(0), S.loop));
}
static u16 k_CelWide(int argc, u16 *argv)
{
    CelInfo ci;
    if (!view_get_cel(ARG(0), SARG(1), SARG(2), &ci)) return 0;
    return (u16)ci.width;
}
static u16 k_CelHigh(int argc, u16 *argv)
{
    CelInfo ci;
    if (!view_get_cel(ARG(0), SARG(1), SARG(2), &ci)) return 0;
    return (u16)ci.height;
}

u32 g_tourMark; int g_tourMarked;

static u16 k_DrawCel(int argc, u16 *argv)
{
    port_draw_cel(ARG(0), SARG(1), SARG(2), SARG(3), SARG(4), argc > 5 ? SARG(5) : -1);
    s_frameDirty = 1;
    return 0;
}

static void add_to_pic_one(int view, int loop, int cel, int x, int y, int z, int pri, int ignoreAct, int ctl)
{
    CelInfo ci;
    Rect c, r;
    int gx, gy;
    if (!view_get_cel(view, loop, cel, &ci)) return;
    if (pri == -1 || pri == 0xFFFF) pri = gfx_coord_to_pri(y);
    r.left = (s16)(x + ci.dx - (ci.width >> 1));
    r.right = (s16)(r.left + ci.width);
    r.bottom = (s16)(y + ci.dy - z + 1);
    r.top = (s16)(r.bottom - ci.height);
    c.left = (s16)(g_picPort->left + g_picPort->rect.left);
    c.top = (s16)(g_picPort->top + g_picPort->rect.top);
    c.right = (s16)(g_picPort->left + g_picPort->rect.right);
    c.bottom = (s16)(g_picPort->top + g_picPort->rect.bottom);
    gx = r.left + g_picPort->left; gy = r.top + g_picPort->top;
    gfx_mark(gx, gy, gx + ci.width, r.bottom + g_picPort->top);
    view_apply_palette(view);
    view_draw_cel(view, loop, cel, gx, gy, pri, g_visual, g_priority, &c, NULL);
    if (!ignoreAct) {
        int t = gfx_pri_to_coord(pri) - 1, xx, yy;
        if (t < r.top) t = r.top;
        if (t > r.bottom - 1) t = r.bottom - 1;
        for (yy = t; yy < r.bottom; yy++) {
            int sy = yy + g_picPort->top;
            if (sy < c.top || sy >= c.bottom) continue;
            for (xx = r.left; xx < r.right; xx++) {
                int sx = xx + g_picPort->left;
                if (sx < c.left || sx >= c.right) continue;
                g_control[sy * SCREEN_W + sx] = (u8)ctl;
            }
        }
    }
}

/* list helpers: list = {first,last}; node = {prev,next,key,value} */
#define L_FIRST(l) HR(l)
#define L_LAST(l)  HR((l) + 2)
#define N_PREV(n)  HR(n)
#define N_NEXT(n)  HR((n) + 2)
#define N_KEY(n)   HR((n) + 4)
#define N_VAL(n)   HR((n) + 6)

static u16 k_AddToPic(int argc, u16 *argv)
{
    if (argc == 1) {
        u16 l = ARG(0), n;
        if (!l) return 0;
        for (n = L_FIRST(l); n; n = N_NEXT(n)) {
            u16 o = N_VAL(n), sig;
            int pri;
            if (!vm_is_object(o)) continue;
            sig = vm_get_prop(o, S.signal);
            pri = (s16)vm_get_prop(o, S.priority);
            if (!(sig & 0x10)) pri = -1;
            add_to_pic_one(vm_get_prop(o, S.view), (s16)vm_get_prop(o, S.loop), (s16)vm_get_prop(o, S.cel),
                           (s16)vm_get_prop(o, S.x), (s16)vm_get_prop(o, S.y),
                           vm_prop_index(o, S.z) >= 0 ? (s16)vm_get_prop(o, S.z) : 0,
                           pri, (sig & 0x4000) != 0, 15);
        }
    } else if (argc >= 7) {
        int ctl = SARG(6);
        add_to_pic_one(ARG(0), SARG(1), SARG(2), SARG(3), SARG(4), 0, SARG(5), ctl == -1, ctl);
    }
    s_frameDirty = 1;
    return 0;
}

/* ---- Animate ---- */
typedef struct { u16 obj; s16 y; int order; } SortEnt;

#ifdef TDO
extern u32 g_prof[4];
u32 plat_ms(void);
#endif
#ifdef AUTOTEST
char g_atInitObj[20];
int g_atRScript, g_atRScriptE, g_atWalkX, g_atWalkY, g_atCallS, g_atCallE, g_atCallA;
int g_atVerb; char g_atVerbObj[20]; int g_atEgoX, g_atEgoY;
u32 g_stLog[8]; int g_stN;
static void hud_draw(void)
{
#ifdef NOHUD
    {   /* fps * 10 as the blue bar in the top border */
        extern volatile u32 g_dbgv; static u32 t0, nc; nc++;
#ifndef SYNCDBG
        if (plat_ticks() - t0 >= 120) { g_dbgv = nc * 5; nc = 0; t0 = plat_ticks(); }
#endif
        return;
    }
#endif
    { extern volatile int g_act; g_act = 217; }
    {   extern u32 g_vdbg[8]; char b[320]; Rect r; Port *sv = g_curPort;
        static u32 t0, nc, fps; nc++; if (plat_ticks() - t0 >= 60) { fps = nc; nc = 0; t0 = plat_ticks(); } else return;
        { extern u32 g_actTop[8]; char *e;
          sprintf(b, "%lu:%lu %lu:%lu %lu:%lu ", (unsigned long)(g_actTop[0] >> 16), (unsigned long)(g_actTop[0] & 0xFFFF),
                  (unsigned long)(g_actTop[1] >> 16), (unsigned long)(g_actTop[1] & 0xFFFF), (unsigned long)(g_actTop[2] >> 16), (unsigned long)(g_actTop[2] & 0xFFFF));
          e = b + strlen(b);
          sprintf(e, "f%lu c%lu k%lu p%lu a%lu", (unsigned long)fps, (unsigned long)g_prof[0], (unsigned long)g_prof[1], (unsigned long)g_prof[2], (unsigned long)g_prof[3]);
#ifdef TDO
          { MemInfo mi; e = b + strlen(b); AvailMem(&mi, MEMTYPE_ANY);
            sprintf(e, " L%lu F%lu", (unsigned long)((mi.minfo_SysLargest > mi.minfo_TaskLargest ? mi.minfo_SysLargest : mi.minfo_TaskLargest) >> 10),
                    (unsigned long)((mi.minfo_SysFree + mi.minfo_TaskFree) >> 10));
            { extern u32 g_musUnderruns, g_adbg[4]; extern u32 audio_state_word(void); e = b + strlen(b); sprintf(e, " U%lu D%lu Q%lx", (unsigned long)g_musUnderruns, (unsigned long)g_adbg[1], (unsigned long)audio_state_word());
              { extern u32 g_rdMax, g_rdSum, g_rdN; e = b + strlen(b); sprintf(e, " T%lu/%lu", (unsigned long)(g_rdN ? g_rdSum / g_rdN : 0), (unsigned long)g_rdMax); { extern long g_lastSave, g_lastCheck; e = b + strlen(b); sprintf(e, " SV%ld/%ld", g_lastSave, g_lastCheck); } g_rdMax = g_rdSum = g_rdN = 0; } }
            { extern int g_curRoom; extern u32 g_mvRd, g_mvDec, g_mvPres, g_mvN, g_mvLate; e = b + strlen(b);
              if (g_mvN) sprintf(e, " R%d M%lu %lu/%lu/%lu L%lu", g_curRoom, (unsigned long)g_mvN, (unsigned long)(g_mvRd / g_mvN), (unsigned long)(g_mvDec / g_mvN), (unsigned long)(g_mvPres / g_mvN), (unsigned long)g_mvLate);
              else sprintf(e, " R%d", g_curRoom);
              { extern u32 g_ioN, g_ioBytes; extern int g_castCount; extern CastDraw g_cast[]; static u32 lastN, lastB; int q;
                extern u32 g_cmp[6];
                e = b + strlen(b); sprintf(e, " io%lu/%luk", (unsigned long)(g_ioN - lastN), (unsigned long)((g_ioBytes - lastB) >> 10)); lastN = g_ioN; lastB = g_ioBytes;
                e = b + strlen(b); sprintf(e, " C%lu/%lu/%lu/%lu A%luk W%lu", (unsigned long)g_cmp[0], (unsigned long)g_cmp[1], (unsigned long)g_cmp[2], (unsigned long)g_cmp[3], (unsigned long)(g_cmp[4] >> 10), (unsigned long)g_cmp[5]);
                memset(g_cmp, 0, sizeof(g_cmp));
                { extern u32 g_mvHist[4]; extern int g_mvHn; int z; for (z = 1; z <= 4 && z <= g_mvHn; z++) { u32 v = g_mvHist[(g_mvHn - z) & 3]; e = b + strlen(b); sprintf(e, " m%lu:%lu", (unsigned long)(v & 0xFFFF), (unsigned long)(v >> 16)); } }
                { int z; for (z = 1; z <= 4 && z <= g_stN; z++) { u32 v = g_stLog[(g_stN - z) & 7]; e = b + strlen(b); sprintf(e, " S%lx@%lu", (unsigned long)(v & 0xFF), (unsigned long)(v >> 8)); } }
                for (q = 0; q < g_castCount && q < 3; q++) { e = b + strlen(b); sprintf(e, " v%d.%d.%d", g_cast[q].view, g_cast[q].loop, g_cast[q].cel); } } } }
#endif
        }
        if (0) { extern u32 g_ioN, g_ioBytes, g_ioMs; extern unsigned long g_statOps;
          static u32 ioN, ioB, ioMs, ops; static u32 last;
          if (plat_ticks() - last >= 60) { last = plat_ticks(); ioN = g_ioN; ioB = g_ioBytes; ioMs = g_ioMs; g_ioN = g_ioBytes = g_ioMs = 0; }
          ops = (u32)g_statOps;
          sprintf(b, "f%lu c%lu k%lu p%lu a%lu io%lu/%luk/%lums op%lu", (unsigned long)fps, (unsigned long)g_prof[0], (unsigned long)g_prof[1],
                  (unsigned long)g_prof[2], (unsigned long)g_prof[3], (unsigned long)ioN, (unsigned long)(ioB >> 10), (unsigned long)ioMs, (unsigned long)ops); }
        g_curPort = g_menuPort; r.top = 0; r.left = 0; r.bottom = 20; r.right = 320;
        port_fill_rect(r, 1, 0, 0, 0); port_draw_text(b, r, 0, 0, 255, 0, 0); g_curPort = sv; gfx_mark(0, 0, 320, 20); }
    present();
}
#endif

/* SCI draws each Animate'd list onto the screen and leaves it there, so a
   second list (an Inset's cast, animated right after the room's) shows on top
   of the first.  Each list keeps its own drawn set here; the screen's cast is
   them all, in the order the lists first appeared. */
#define NGRP 3
#define GRPMAX 64
static CastDraw s_grp[NGRP][GRPMAX];
static u16 s_grpList[NGRP];
static int s_grpN[NGRP], s_ngrp;
static void cast_rebuild(void)
{
    int g, i;
    g_castCount = 0;
    for (g = 0; g < s_ngrp; g++)
        for (i = 0; i < s_grpN[g] && g_castCount < 128; i++) g_cast[g_castCount++] = s_grp[g][i];
}
void cast_groups_clear(void) { s_ngrp = 0; g_castCount = 0; }
static void cast_group_drop(u16 list)
{
    int g;
    for (g = 0; g < s_ngrp; g++)
        if (s_grpList[g] == list) {
            for (; g + 1 < s_ngrp; g++) {
                s_grpList[g] = s_grpList[g + 1]; s_grpN[g] = s_grpN[g + 1];
                memcpy(s_grp[g], s_grp[g + 1], sizeof(s_grp[g]));
            }
            s_ngrp--;
            cast_rebuild();
            return;
        }
}

u32 g_cycleNo;   /* game cycles (Animate / Wait calls) */
static u16 animate_body(int argc, u16 *argv);
static u16 k_Animate(int argc, u16 *argv)
{
    u16 r;
    g_beforeDiscLoad = before_disc_load;
    s_inAnimate = 1;
    r = animate_body(argc, argv);
    s_inAnimate = 0;
    s_animShown = 1;
    return r;
}
static u16 animate_body(int argc, u16 *argv)
{
    int grp;
#ifdef TDO
    static u32 lastEnd;
    u32 tA = plat_ms();
#endif
    u16 list = ARG(0), n, next;
    int cycle = argc > 1 && ARG(1);
    static SortEnt ents[128];
    static u16 dels[128];
    int ne = 0, nd = 0, i, j;

    g_cycleNo++;
    s_lastAnimCycle = g_cycleNo;
    if (g_freezeAnimate) return 0;   /* startup restore dialog is up */
#ifndef TDO
    if (getenv("EGOTRACE")) {
        static int lx = -999, ly = -999;
        u16 e = HR(vm_globals());
        if (vm_is_object(e)) {
            int x = (s16)vm_get_prop(e, S.x), y = (s16)vm_get_prop(e, S.y);
            if (x != lx || y != ly) { fprintf(stderr, "EGO %lu %d,%d view %d loop %d cel %d ssig %x sx %d sy %d\n", (unsigned long)plat_ticks(), x, y, vm_get_prop(e, S.view), vm_get_prop(e, S.loop), vm_get_prop(e, S.cel), vm_get_prop(e, vm_find_selector("scaleSignal")), vm_get_prop(e, vm_find_selector("scaleX")), vm_get_prop(e, vm_find_selector("scaleY"))); lx = x; ly = y; }
        }
    }
#endif
    if (!list) {
        /* (Animate 0) during a room change only forgets the last cast: in SCI
           the old screen, actors included, stays up until the new room is
           shown, so leave the drawn cast alone (DrawPic drops it) */
        return 0;
    }
#ifdef TDO
    { extern volatile int g_act; g_act = 210; }
#endif
    if (cycle) {
        for (n = L_FIRST(list); n; n = next) {
            u16 o = N_VAL(n);
            next = N_NEXT(n);
            if (vm_is_object(o) && !(vm_get_prop(o, S.signal) & 0x100)) vm_send0(o, S.doit);
            /* list may have changed: if node got freed, restart safety */
            if (!list || !vm_is_object(o)) break;
        }
    }
#ifdef TDO
    { extern volatile int g_act; g_act = 211; }
#endif
    for (n = L_FIRST(list); n && ne < 128; n = N_NEXT(n)) {
        u16 o = N_VAL(n), sig;
        int view, loop, cel, nl, nc;
        if (!vm_is_object(o)) continue;
        sig = vm_get_prop(o, S.signal);
        view = vm_get_prop(o, S.view);
        loop = (s16)vm_get_prop(o, S.loop);
        cel = (s16)vm_get_prop(o, S.cel);
        nl = view_num_loops(view);
        if (nl > 0) {
            if (loop >= nl || loop < 0) { loop = nl - 1; vm_set_prop(o, S.loop, (u16)loop); }
            nc = view_num_cels(view, loop);
            if (cel >= nc || cel < 0) { cel = nc > 0 ? nc - 1 : 0; vm_set_prop(o, S.cel, (u16)cel); }
        }
        if (!(sig & 0x10)) vm_set_prop(o, S.priority, (u16)gfx_coord_to_pri((s16)vm_get_prop(o, S.y)));
#ifdef TDO
        { extern volatile int g_act; g_act = 214; }
#endif
        { int sx, sy; obj_scale(o, &sx, &sy, 1); }
#ifdef TDO
        { extern volatile int g_act; g_act = 215; }
#endif
        set_now_seen(o);
#ifdef TDO
        { extern volatile int g_act; g_act = 211; }
#endif
        ents[ne].obj = o; ents[ne].y = (s16)vm_get_prop(o, S.y); ents[ne].order = ne;
        ne++;
    }
#ifdef TDO
    { extern volatile int g_act; g_act = 212; }
#endif
    /* sort by priority then y (stable) */
    for (i = 1; i < ne; i++) {
        SortEnt t = ents[i];
        int tp = (s16)vm_get_prop(t.obj, S.priority);
        j = i - 1;
        while (j >= 0) {
            int jp = (s16)vm_get_prop(ents[j].obj, S.priority);
            if (jp > tp || (jp == tp && ents[j].y > t.y)) { ents[j + 1] = ents[j]; j--; }
            else break;
        }
        ents[j + 1] = t;
    }
#ifdef TDO
    { extern volatile int g_act; g_act = 213; }
#endif
    for (grp = 0; grp < s_ngrp; grp++) if (s_grpList[grp] == list) break;
    if (grp == s_ngrp) {
        if (s_ngrp < NGRP) s_ngrp++;
        else grp = NGRP - 1;            /* out of slots: reuse the last */
        s_grpList[grp] = list;
    }
    s_grpN[grp] = 0;
    for (i = 0; i < ne; i++) {
        u16 o = ents[i].obj, sig = vm_get_prop(o, S.signal);
        int view = vm_get_prop(o, S.view), loop = (s16)vm_get_prop(o, S.loop), cel = (s16)vm_get_prop(o, S.cel);
        int pri = (s16)vm_get_prop(o, S.priority);
        if (sig & 0x20) {
#ifndef TDO
            if (getenv("ADDLOG")) fprintf(stderr, "viewAdded %s v%d sig %04x\n", vm_obj_name(o), view, sig);
#endif
            /* viewAdded: draw into the background */
            add_to_pic_one(view, loop, cel, (s16)vm_get_prop(o, S.x), (s16)vm_get_prop(o, S.y),
                           vm_prop_index(o, S.z) >= 0 ? (s16)vm_get_prop(o, S.z) : 0,
                           pri, (sig & 0x4000) != 0, 15);
            sig &= ~(0x0001 | 0x0002 | 0x0004 | 0x0040);
        } else if (sig & 0x08) {
            sig |= 0x80;
        } else {
            sig &= ~0x80;
            if (s_grpN[grp] < GRPMAX) {
                CastDraw *c = &s_grp[grp][s_grpN[grp]++];
                memset(c, 0, sizeof(*c));
                c->view = view; c->loop = loop; c->cel = cel;
                c->pri = pri & 0xFF;
                { int sx, sy; obj_scale(o, &sx, &sy, 0); c->sx = (s16)sx; c->sy = (s16)sy; }
                c->x = (s16)(vm_get_prop(o, S.nsLeft) + g_picPort->left);
                c->y = (s16)(vm_get_prop(o, S.nsTop) + g_picPort->top);
            }
        }
        if (sig & 0x0001) sig = (u16)((sig & ~0x0001) | 0x0004);
        if (sig & 0x0002) sig &= ~(0x0002 | 0x0004);
        sig &= ~0x0040;
        vm_set_prop(o, S.signal, sig);
        if (vm_prop_index(o, S.lsTop) >= 0) {
            vm_set_prop(o, S.lsTop, vm_get_prop(o, S.nsTop));
            vm_set_prop(o, S.lsLeft, vm_get_prop(o, S.nsLeft));
            vm_set_prop(o, S.lsBottom, vm_get_prop(o, S.nsBottom));
            vm_set_prop(o, S.lsRight, vm_get_prop(o, S.nsRight));
        }
        if (sig & 0x8000) dels[nd++] = o;
    }
    cast_rebuild();
#ifdef TDO
    { extern volatile int g_act; g_act = 216; }
#endif
    g_picNotValid = 0;
    {
        extern unsigned long g_statOps, g_statSends, g_statPropScan, g_statMethScan;
        static int n;
        if (g_kernelTrace && ++n % 50 == 0) plat_log("cycle stats/50: ops %lu sends %lu propscan %lu methscan %lu\n", g_statOps, g_statSends, g_statPropScan, g_statMethScan);
        if (n % 50 == 0) g_statOps = g_statSends = g_statPropScan = g_statMethScan = 0;
    }
    if (g_kernelTrace) { long k, sum = 0; for (k = 0; k < 64000; k++) sum += g_visual[k] != 0; plat_log("  animate bg nonblack=%ld cast=%d\n", sum, g_castCount); }
#ifdef AUTOTEST
    hud_draw();
#endif
#ifdef TDO
    { extern volatile int g_act; g_act = 218; }
#endif
    present();
    for (i = 0; i < nd; i++)
        if (vm_is_object(dels[i])) vm_send0(dels[i], S.del);
#ifdef TDO
    g_prof[0] = plat_ms() - lastEnd; g_prof[3] = plat_ms() - tA; lastEnd = plat_ms();
#endif
    return 0;
}

/* ======================= windows / text ======================= */

static u16 k_NewWindow(int argc, u16 *argv)
{
    Rect r, r2;
    /* SCI1.1: (NewWindow t l b r  st sl sb sr  title style [pri fore back]) */
    int extra = argc >= 10 ? 4 : 0;
    const char *title = NULL;
    u16 t;
    int style, pri, fg, bg;
    r.top = SARG(0); r.left = SARG(1); r.bottom = SARG(2); r.right = SARG(3);
    t = ARG(4 + extra);
    if (t >= 0x400) title = HSTR(t);
    style = ARG(5 + extra);
    pri = argc > 6 + extra ? SARG(6 + extra) : -1;
    fg = argc > 7 + extra ? ARG(7 + extra) : 0;
    bg = argc > 8 + extra ? ARG(8 + extra) : 255;
    s_frameDirty = 1;
    {
        int id;
        if (extra) {
            r2.top = SARG(4); r2.left = SARG(5); r2.bottom = SARG(6); r2.right = SARG(7);
            if (r2.bottom > r2.top && r2.right > r2.left) g_winRestoreRect = &r2;
        }
        id = port_new_window(r, title, style, pri, fg & 0xFF, bg & 0xFF);
        g_winRestoreRect = NULL;
#ifndef TDO
        if (getenv("WINLOG")) fprintf(stderr, "NewWindow %d,%d-%d,%d style %x pri %d argc %d -> %d\n", r.left, r.top, r.right, r.bottom, style, pri, argc, id);
#endif
        if (id) g_curPort = port_get(id);
        return (u16)id;
    }
}

static u16 k_GetPort(int argc, u16 *argv) { (void)argc; (void)argv; return (u16)g_curPort->id; }

static u16 k_SetPort(int argc, u16 *argv)
{
    if (argc >= 6) {
        g_picPort->rect.top = SARG(0); g_picPort->rect.left = SARG(1);
        g_picPort->rect.bottom = SARG(2); g_picPort->rect.right = SARG(3);
        g_picPort->top = SARG(4); g_picPort->left = SARG(5);
        if (argc >= 7) gfx_set_bands(14, 42, 200);
        return 0;
    }
    if (argc >= 1) {
        Port *p;
        if (ARG(0) == 0) p = g_wmgrPort;
        else if (ARG(0) == 0xFFFF) p = g_menuPort;
        else p = port_get(ARG(0));
        if (p) g_curPort = p;
    }
    return 0;
}

static u16 k_DisposeWindow(int argc, u16 *argv)
{
    port_dispose_window(ARG(0));
    if (g_curPort == NULL || !g_curPort->inUse) g_curPort = g_picPort;
    s_frameDirty = 1;
    present();
    return 0;
}

static u16 k_TextSize(int argc, u16 *argv)
{
    u16 dst = ARG(0), txt = ARG(1);
    int font = argc > 2 ? SARG(2) : g_curPort->font, maxw = argc > 3 ? SARG(3) : 0, w = 0, h;
    const char *s;
    if (font == -1) font = g_curPort->font;
    if (txt < 0x400) s = "";
    else s = HSTR(txt);
    HW(dst, 0); HW(dst + 2, 0); HW(dst + 4, 0); HW(dst + 6, 0);
    if (!*s) return 0;
    h = text_size(font, s, maxw, &w);
    HW(dst + 4, h);
    HW(dst + 6, w);
    return 0;
}

/* No manual on the 3DO: the airport ATM (room 258) asks for the
   "Destination Code from your AeroDork Airline Travel Brochure".  Put the
   brochure's code for the selected flight right in the prompt.
   Room 258 locals: 4..7 cpCode[], 16 theBar. */
static void manual_code_hint(char *buf, int size)
{
    static const u16 codes[] = {
        16053, 12415, 34023, 36528, 63639, 14065, 59592, 55788,
        43895, 58188, 23802, 62165, 49702, 63305, 26084, 43051,
        18734, 56308, 40162, 36998, 37687, 31525, 62572, 29519,
        58212, 46710, 12320, 40616, 57664, 37669, 40088, 45095 };
    u16 loc, n, bar, code;
    unsigned i;
    if (strncmp(buf, "Please enter the five", 21)) return;
    loc = vm_script_locals(258, &n);
    if (!loc || n < 17) return;
    bar = HR(loc + 16 * 2);
    if (bar > 3) return;
    code = HR(loc + (4 + bar) * 2);
    for (i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
        if (codes[i] == code) break;
    if (i == sizeof(codes) / sizeof(codes[0])) return;   /* not what we expect: leave it */
    sprintf(buf, "Please enter the five-digit Destination Code from your AeroDork Airline Travel Brochure:\n\n%u", (unsigned)code);
    (void)size;
}

static u16 k_Display(int argc, u16 *argv)
{
    int used, i, align = 0, fg = -1, bg = -1, font = g_curPort->font, width = 0;
    int saveUnder = 0, show = 1, greyed = 0, h, w;
    const char *s = arg_text(argc, argv, &used);
    Rect r;
    u16 result = 0;
    char buf[2048];
    strncpy(buf, s, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
    manual_code_hint(buf, sizeof(buf));
    i = used;
    while (i < argc) {
        switch (argv[i++]) {
        case 100: g_curPort->penX = SARG(i); g_curPort->penY = SARG(i + 1); i += 2; break;
        case 101: align = SARG(i); i++; break;
        case 102: fg = ARG(i); i++; break;
        case 103: bg = ARG(i); i++; break;
        case 104: greyed = ARG(i) != 0; i++; break;
        case 105: font = SARG(i); i++; break;
        case 106: width = SARG(i); i++; break;
        case 107: saveUnder = 1; break;
        case 108:
            port_restore_bits(ARG(i));
            s_frameDirty = 1;
            present();
            return 0;
        case 121: show = 0; break;
        default: break;
        }
    }
    if (font == -1) font = g_curPort->font;
    h = text_size(font, buf, width, &w);
    r.top = g_curPort->penY; r.left = g_curPort->penX;
    r.bottom = (s16)(r.top + h); r.right = (s16)(r.left + w);
    if (r.right + g_curPort->left > SCREEN_W) { int d = SCREEN_W - (r.right + g_curPort->left); r.left += d; r.right += d; }
    if (r.bottom + g_curPort->top > SCREEN_H) { int d = SCREEN_H - (r.bottom + g_curPort->top); r.top += d; r.bottom += d; }
    if (saveUnder) result = (u16)port_save_bits(r, 1);
    if (bg != -1) port_fill_rect(r, 1, bg & 0xFF, 0, 0);
    g_curPort->greyed = greyed;
    port_draw_text(buf, r, align, font, fg == -1 ? 0 : (fg & 0xFF), 0, 0);
    g_curPort->greyed = 0;
    s_frameDirty = 1;
    if (show && !g_picNotValid) present();
    return result;
}

/* ---- dialog controls ---- */
static void obj_rect(u16 o, Rect *r)
{
    r->top = (s16)vm_get_prop(o, S.nsTop); r->left = (s16)vm_get_prop(o, S.nsLeft);
    r->bottom = (s16)vm_get_prop(o, S.nsBottom); r->right = (s16)vm_get_prop(o, S.nsRight);
}

static void draw_control(u16 o, int hilite)
{
    int type = vm_get_prop(o, S.type), state = vm_get_prop(o, S.state);
    Rect r;
    u16 t = vm_get_prop(o, S.text);
    int font = (s16)vm_get_prop(o, S.font);
    const char *txt = t >= 0x400 ? HSTR(t) : "";
    obj_rect(o, &r);
    if (font == -1) font = g_curPort->font;
    switch (type) {
    case 1: { /* button */
        Rect g = r;
        g.top--; g.left--; g.bottom++; g.right++;
        port_fill_rect(g, 1, g_curPort->bg, 0, 0);
        port_frame_rect(g, g_curPort->fg);
        g_curPort->greyed = !(state & 1);
        port_draw_text(txt, r, 1, font, g_curPort->fg, 0, 0);
        g_curPort->greyed = 0;
        break;
    }
    case 2: { /* text */
        Rect g = r;
        int mode = (s16)vm_get_prop(o, S.mode);
        g.top--; g.left--; g.bottom++; g.right++;
        port_fill_rect(g, 1, g_curPort->bg, 0, 0);
        port_draw_text(txt, r, mode, font, g_curPort->fg, 0, 0);
        break;
    }
    case 3: { /* edit */
        Rect g = r;
        g.top--; g.left--; g.bottom++; g.right++;
        port_fill_rect(g, 1, g_curPort->bg, 0, 0);
        port_frame_rect(g, g_curPort->fg);
        port_draw_text(txt, r, 0, font, g_curPort->fg, 0, 0);
        break;
    }
    case 4: /* icon */
        port_draw_cel(vm_get_prop(o, S.view), (s16)vm_get_prop(o, S.loop), (s16)vm_get_prop(o, S.cel),
                      r.left, r.top, -1);
        break;
    case 6: { /* selector list (as SCI's drawListControl) */
        static int topSel = -2;
        int maxChars = (s16)vm_get_prop(o, S.x), count = 0, upper = 0, cur = -1, i, fh, lastY;
        u16 top, cp;
        Rect w;
        char line[64];
        if (topSel == -2) topSel = vm_find_selector("topString");
        if (maxChars <= 0 || maxChars > 63) maxChars = 36;
        top = topSel >= 0 ? vm_get_prop(o, topSel) : t;
        cp = vm_get_prop(o, S.cursor);
        if (t >= 0x400) while (count < 64 && HSTR(t + count * maxChars)[0]) count++;
        if (t >= 0x400 && top >= t) upper = (top - t) / maxChars;
        if (t >= 0x400 && cp >= t) cur = (cp - t) / maxChars;
        port_frame_rect(r, g_curPort->fg);
        w = r; w.top++; w.left++; w.bottom--; w.right--;
        w.top++;
        port_draw_text("\x18", w, 1, 0, g_curPort->fg, 0, 0);
        w.top = (s16)(w.bottom - 10);
        port_draw_text("\x19", w, 1, 0, g_curPort->fg, 0, 0);
        w.top = (s16)(r.top + 9);
        w.bottom = (s16)(w.bottom - 10);
        port_frame_rect(w, g_curPort->fg);
        w.top++; w.left++; w.bottom--; w.right--;
        port_fill_rect(w, 1, g_curPort->bg, 0, 0);
        fh = font_height(font);
        lastY = r.bottom - fh;
        w.bottom = (s16)(w.top + fh);
        for (i = upper; i < count; i++) {
            if (w.top > lastY) break;
            strncpy(line, HSTR(t + i * maxChars), maxChars);
            line[maxChars] = 0;
            port_draw_text(line, w, 0, font, g_curPort->fg, 0, 0);
            if (i == cur) port_invert_rect(w);
            w.top = (s16)(w.top + fh); w.bottom = (s16)(w.bottom + fh);
        }
        break;
    }
    default: {
        Rect g = r;
        port_fill_rect(g, 1, g_curPort->bg, 0, 0);
        port_draw_text(txt, r, 0, font, g_curPort->fg, 0, 0);
        break;
    }
    }
    if (hilite && type != 6) {
        Rect g = r;
        port_frame_rect(g, g_curPort->fg);
    }
    s_frameDirty = 1;
}

static u16 k_DrawControl(int argc, u16 *argv) { draw_control(ARG(0), 0); present(); return 0; }
static u16 k_HiliteControl(int argc, u16 *argv) { draw_control(ARG(0), 1); present(); return 0; }
static u16 k_EditControl(int argc, u16 *argv)
{
    u16 o = ARG(0), ev = ARG(1);
    if (vm_is_object(o) && vm_get_prop(o, S.type) == 3 && vm_is_object(ev) && vm_get_prop(ev, S.type) == 4) {
        u16 t = vm_get_prop(o, S.text);
        int key = vm_get_prop(ev, S.message), max = vm_get_prop(o, S.max), len;
        if (t >= 0x400) {
            len = strlen(HSTR(t));
            if (key == 8 && len > 0) HSTR(t)[len - 1] = 0;
            else if (key >= 32 && key < 127 && len < max - 1) { HSTR(t)[len] = (char)key; HSTR(t)[len + 1] = 0; }
            if (key != 13 && key != 27) vm_set_prop(ev, S.claimed, 1);
        }
        draw_control(o, 0);
        present();
    }
    return 0;
}

/* ======================= events ======================= */

int g_freezeAnimate;
static PlatEvent s_evq[32];
static int s_evn;
void kernel_flush_events(void) { PlatEvent e; s_evn = 0; while (plat_poll(&e)) ; }

static u16 k_GetEvent(int argc, u16 *argv)
{
    int mask = ARG(0), peek = (mask & 0x8000) != 0, i, got = -1;
    u16 obj = ARG(1);
    PlatEvent e;
    int mx, my;
    {   /* guidebook help (L+R on the 3DO) */
        extern void help_update(void);
        extern int g_helpOn, g_helpDirty;
        static int was;
        help_update();
        if (g_helpOn != was || g_helpDirty) s_frameDirty = 1;
        was = g_helpOn;
    }
    snd_tick();
#ifndef TDO
    if (getenv("GECOUNT")) { static u32 t0, n; n++; if (plat_ticks() - t0 >= 30) { fprintf(stderr, "[getevent %lu] %lu calls in %lu ticks\n", (unsigned long)plat_ticks(), (unsigned long)n, (unsigned long)(plat_ticks() - t0)); n = 0; t0 = plat_ticks(); } }
#endif
    { extern int g_curRoom; int r = HR(vm_globals() + 11 * 2);
      if (r != g_curRoom) {
#ifndef TDO
          if (getenv("ROOMTRACE")) fprintf(stderr, "room %d at tick %lu\n", r, (unsigned long)plat_ticks());
#endif
          g_curRoom = r;
          plat_mem_tidy(); } }
#if defined(TDO) && defined(AUTOTEST)
    { extern int g_atEgoX, g_atEgoY;   /* autotest: put ego at x,y */
      if (g_atEgoX) { u16 av[2]; av[0] = (u16)g_atEgoX; av[1] = (u16)g_atEgoY; g_atEgoX = 0;
        vm_invoke(HR(vm_globals()), vm_find_selector("posn"), 2, av); } }
    { extern int g_atVerb; extern char g_atVerbObj[20];   /* autotest: object doVerb: V, as a click with that cursor */
      if (g_atVerb) { u32 a; int v = g_atVerb; g_atVerb = 0;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), g_atVerbObj)) { vm_send1((u16)a, vm_find_selector("doVerb"), (u16)v); break; } } }
#ifdef AUTOTEST
    { static int st; extern long g_lastSave; extern long g_lastCheck;   /* autotest: save straight away in the second room, then check it */
      if (!st && (s16)HR(vm_globals() + 11 * 2) == 210) { u16 a[3] = { 0, 97, 0 }; extern u16 k_SaveGame(int, u16 *); extern u16 k_CheckSaveGame(int, u16 *); st = 1; k_SaveGame(2, a); g_lastCheck = k_CheckSaveGame(2, a); } }
#endif
    { extern int g_atRoom; if (g_atRoom) { int r = g_atRoom; g_atRoom = 0; vm_send1(vm_script_export(0, 0), vm_find_selector("newRoom"), (u16)r); } }
    { extern int g_atHandsOn;   /* autotest: (theGame handsOn:) after jumping out of a cutscene */
      if (g_atHandsOn) { int w = g_atHandsOn, q, open = 0; g_atHandsOn = 0;
        for (q = 0; q < MAX_PORTS; q++) if (g_ports[q].inUse && g_ports[q].isWindow) open = 1;
        if (w == 1 || !open)   /* never stack a save dialog on an open window */
            vm_invoke(HR(vm_globals() + 1 * 2), vm_find_selector(w == 2 ? "save" : w == 3 ? "restore" : "handsOn"), 0, NULL); } }
    { extern char g_atInitObj[20];   /* autotest: (obj init:) by name */
      if (g_atInitObj[0]) { u32 a; for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), g_atInitObj)) { vm_invoke((u16)a, vm_find_selector("init"), 0, NULL); break; }
        g_atInitObj[0] = 0; } }
    { extern int g_atCallS, g_atCallE, g_atCallA;   /* autotest: call an exported procedure */
      if (g_atCallS) { u16 a = (u16)g_atCallA; int sn = g_atCallS; g_atCallS = 0; vm_call_export(sn, g_atCallE, 1, &a); } }
    { extern int g_atWalkX, g_atWalkY;   /* autotest: (ego setMotion: PolyPath x y), as a walk click */
      if (g_atWalkX) { u32 a; u16 pp = 0, args[3]; args[1] = (u16)(g_atWalkX - 1); args[2] = (u16)g_atWalkY; g_atWalkX = 0;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), "PolyPath")) { pp = (u16)a; break; }
        if (pp) { args[0] = pp; vm_invoke(HR(vm_globals() + 0 * 2), vm_find_selector("setMotion"), 3, args); } } }
    { extern int g_atRScript, g_atRScriptE;   /* autotest: (curRoom setScript: (ScriptID N E)) */
      if (g_atRScript) { u16 o = vm_script_export(g_atRScript, g_atRScriptE), rm = HR(vm_globals() + 2 * 2); g_atRScript = 0;
        if (o) vm_invoke(rm, vm_find_selector("setScript"), 1, &o); } }
    { extern int g_atScript, g_atScriptArg;   /* autotest: (ScriptID N 0) init: [arg] */
      if (g_atScript) { u16 o = vm_script_export(g_atScript, 0), ia = (u16)g_atScriptArg; g_atScript = 0;
        if (o) vm_invoke(o, vm_find_selector("init"), ia ? 1 : 0, &ia); } }
#endif
#ifndef TDO
    { static int cdone; if (!cdone && getenv("CALLEXPORT")) { long t; int sn, ex, ar; if (sscanf(getenv("CALLEXPORT"), "%ld %d.%d %d", &t, &sn, &ex, &ar) == 4 && plat_ticks() >= (u32)t) { u16 a = (u16)ar; cdone = 1;   /* host test: call a script's exported procedure */
        fprintf(stderr, "CALLEXPORT %d.%d(%d)\n", sn, ex, ar); vm_call_export(sn, ex, 1, &a); } } }
    { static int once; if (!once && getenv("SETGLOBAL")) { int g, v; long at = 0;   /* g=v[@tick] */
        const char *sg = getenv("SETGLOBAL"), *at_s = strchr(sg, '@');   /* g=v[,g=v...][@tick] */
        if (at_s) at = atol(at_s + 1);
        if (plat_ticks() >= (u32)at) { once = 1;
            while (sscanf(sg, "%d=%d", &g, &v) == 2) { fprintf(stderr, "SETGLOBAL %d: %d -> %d\n", g, (s16)HR(vm_globals() + g * 2), v); HW(vm_globals() + g * 2, v); sg = strchr(sg, ','); if (!sg) break; sg++; } } } }
    {   /* MSGTEST=file: "tick module noun verb cond seq" lines, each said through the messager */
        static FILE *mf; static int inited; static long nt = -1; static int mm, mn, mv, mc, ms;
        if (!inited) { inited = 1; if (getenv("MSGTEST")) mf = fopen(getenv("MSGTEST"), "r"); }
        if (mf && nt < 0) { if (fscanf(mf, "%ld %d %d %d %d %d", &nt, &mm, &mn, &mv, &mc, &ms) != 6) { fclose(mf); mf = NULL; } }
        if (nt >= 0 && plat_ticks() >= (u32)nt) {
            if (mm == 0) {   /* "tick 0 room 0 0 0": change room (lets loaded talker scripts go) */
                fprintf(stderr, "MSGTEST room %d at %lu\n", mn, (unsigned long)plat_ticks());
                nt = -1;
                vm_send1(vm_script_export(0, 0), vm_find_selector("newRoom"), (u16)mn);
            } else {
            u16 av[6]; av[0] = (u16)mn; av[1] = (u16)mv; av[2] = (u16)mc; av[3] = (u16)ms; av[4] = 0; av[5] = (u16)mm;
            fprintf(stderr, "MSGTEST say %d %d %d %d %d at %lu\n", mm, mn, mv, mc, ms, (unsigned long)plat_ticks());
            nt = -1;
            vm_invoke(HR(vm_globals() + 91 * 2), vm_find_selector("say"), 6, av);
            }
        }
    }
    { static int odone; static long ot = -1; static char on[64], os[64]; if (ot < 0) { ot = 0; on[0] = os[0] = 0; if (getenv("OBJTEST")) sscanf(getenv("OBJTEST"), "%ld %63s %63s", &ot, on, os); }
      if (!odone && ot && plat_ticks() >= (u32)ot) { u32 a; u16 o = 0, sc = 0; odone = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a)) {
            if (getenv("OBJFIND") && strstr(vm_obj_name((u16)a), getenv("OBJFIND"))) fprintf(stderr, "OBJ %04x %s\n", (unsigned)a, vm_obj_name((u16)a));
            if (!strcmp(vm_obj_name((u16)a), on)) o = (u16)a; if (os[0] && !strcmp(vm_obj_name((u16)a), os)) sc = (u16)a; }
        if (on[0] == '!') { u16 vb = (u16)atoi(os); o = 0; for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), on + 1)) o = (u16)a;
            fprintf(stderr, "OBJTEST doVerb %s=%04x %d\n", on + 1, o, vb); if (o) vm_invoke(o, vm_find_selector("doVerb"), 1, &vb); }
        else if (on[0] == '@') { int sn = 0, ex = 0; u16 rm = HR(vm_globals() + 2 * 2); sscanf(os, "%d.%d", &sn, &ex); sc = vm_script_export(sn, ex);
            if (sc) { fprintf(stderr, "OBJTEST room setScript %s\n", vm_obj_name(sc)); vm_invoke(rm, vm_find_selector("setScript"), 1, &sc); } }
        else if (on[0] == '#') { u16 ia = (u16)atoi(os); o = vm_script_export(atoi(on + 1), 0); if (o) vm_invoke(o, vm_find_selector("init"), os[0] ? 1 : 0, &ia); }
        else if (o) { vm_invoke(o, vm_find_selector("init"), 0, NULL); if (sc) vm_invoke(o, vm_find_selector("setScript"), 1, &sc); }
        fprintf(stderr, "OBJTEST %s=%04x %s=%04x\n", on, o, os, sc); } }
    { static int odone; static long ot = -1; static char on[64], os[64]; if (ot < 0) { ot = 0; on[0] = os[0] = 0; if (getenv("OBJTEST3")) sscanf(getenv("OBJTEST3"), "%ld %63s %63s", &ot, on, os); }
      if (!odone && ot && plat_ticks() >= (u32)ot) { u32 a; u16 o = 0, sc = 0; odone = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a)) {
            if (getenv("OBJFIND") && strstr(vm_obj_name((u16)a), getenv("OBJFIND"))) fprintf(stderr, "OBJ %04x %s\n", (unsigned)a, vm_obj_name((u16)a));
            if (!strcmp(vm_obj_name((u16)a), on)) o = (u16)a; if (os[0] && !strcmp(vm_obj_name((u16)a), os)) sc = (u16)a; }
        if (on[0] == '!') { u16 vb = (u16)atoi(os); o = 0; for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), on + 1)) o = (u16)a;
            fprintf(stderr, "OBJTEST doVerb %s=%04x %d\n", on + 1, o, vb); if (o) vm_invoke(o, vm_find_selector("doVerb"), 1, &vb); }
        else if (on[0] == '@') { int sn = 0, ex = 0; u16 rm = HR(vm_globals() + 2 * 2); sscanf(os, "%d.%d", &sn, &ex); sc = vm_script_export(sn, ex);
            if (sc) { fprintf(stderr, "OBJTEST room setScript %s\n", vm_obj_name(sc)); vm_invoke(rm, vm_find_selector("setScript"), 1, &sc); } }
        else if (on[0] == '#') { u16 ia = (u16)atoi(os); o = vm_script_export(atoi(on + 1), 0); if (o) vm_invoke(o, vm_find_selector("init"), os[0] ? 1 : 0, &ia); }
        else if (o) { vm_invoke(o, vm_find_selector("init"), 0, NULL); if (sc) vm_invoke(o, vm_find_selector("setScript"), 1, &sc); }
        fprintf(stderr, "OBJTEST3 %s=%04x %s=%04x\n", on, o, os, sc); } }
    { static int odone; static long ot = -1; static char on[64], os[64]; if (ot < 0) { ot = 0; on[0] = os[0] = 0; if (getenv("OBJTEST2")) sscanf(getenv("OBJTEST2"), "%ld %63s %63s", &ot, on, os); }
      if (!odone && ot && plat_ticks() >= (u32)ot) { u32 a; u16 o = 0, sc = 0; odone = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a)) {
            if (getenv("OBJFIND") && strstr(vm_obj_name((u16)a), getenv("OBJFIND"))) fprintf(stderr, "OBJ %04x %s\n", (unsigned)a, vm_obj_name((u16)a));
            if (!strcmp(vm_obj_name((u16)a), on)) o = (u16)a; if (os[0] && !strcmp(vm_obj_name((u16)a), os)) sc = (u16)a; }
        if (on[0] == '!') { u16 vb = (u16)atoi(os); o = 0; for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), on + 1)) o = (u16)a;
            fprintf(stderr, "OBJTEST doVerb %s=%04x %d\n", on + 1, o, vb); if (o) vm_invoke(o, vm_find_selector("doVerb"), 1, &vb); }
        else if (on[0] == '@') { int sn = 0, ex = 0; u16 rm = HR(vm_globals() + 2 * 2); sscanf(os, "%d.%d", &sn, &ex); sc = vm_script_export(sn, ex);
            if (sc) { fprintf(stderr, "OBJTEST room setScript %s\n", vm_obj_name(sc)); vm_invoke(rm, vm_find_selector("setScript"), 1, &sc); } }
        else if (on[0] == '#') { u16 ia = (u16)atoi(os); o = vm_script_export(atoi(on + 1), 0); if (o) vm_invoke(o, vm_find_selector("init"), os[0] ? 1 : 0, &ia); }
        else if (o) { vm_invoke(o, vm_find_selector("init"), 0, NULL); if (sc) vm_invoke(o, vm_find_selector("setScript"), 1, &sc); }
        fprintf(stderr, "OBJTEST2 %s=%04x %s=%04x\n", on, o, os, sc); } }
    { static int pp; if (!pp && getenv("OBJPROPS")) { long t; char nm[200]; if (sscanf(getenv("OBJPROPS"), "%ld %199s", &t, nm) == 2 && plat_ticks() >= (u32)t) { u32 a; pp = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a)) { char key[70]; sprintf(key, ",%s,", vm_obj_name((u16)a)); { char all[210]; sprintf(all, ",%s,", nm); if (!strstr(all, key)) continue; }
            { static const char *ps[] = { "x", "y", "z", "view", "loop", "cel", "nsLeft", "nsTop", "mouth", "eyes", "bust", "priority", "signal", "mouthOffsetX", "mouthOffsetY", "textX", "textY", "client", NULL }; int i;
              fprintf(stderr, "PROPS %04x %s:", (unsigned)a, vm_obj_name((u16)a));
              for (i = 0; ps[i]; i++) { int sl = vm_find_selector(ps[i]); if (sl >= 0 && vm_prop_index((u16)a, sl) >= 0) fprintf(stderr, " %s=%d", ps[i], (s16)vm_get_prop((u16)a, sl)); }
              fprintf(stderr, "\n"); } } } } }
    {   /* TOUR="tick=room,tick=room,...": newRoom at each tick; MEMREPORT prints memory at each */
        static const char *tp; static int tinit; static long tt; static int tr;
        extern long host_mem_used(void); extern u32 res_cache_bytes(void);
        if (!tinit) { tinit = 1; tp = getenv("TOUR"); if (tp && sscanf(tp, "%ld=%d", &tt, &tr) != 2) tp = NULL; }
        { extern u32 res_load_count(void); extern u32 g_tourMark; extern int g_tourMarked;   /* loads in the last 200 ticks of a stay */
          if (tp && !g_tourMarked && plat_ticks() + 200 >= (u32)tt) { g_tourMarked = 1; g_tourMark = res_load_count(); } }
        if (tp && plat_ticks() >= (u32)tt) {
            { extern u32 res_load_count(void); extern u32 g_tourMark; extern int g_tourMarked;
            fprintf(stderr, "TOUR t%lu leaving room %d: used %ld cache %lu other %ld settledloads %lu\n", (unsigned long)plat_ticks(), (s16)HR(vm_globals() + 11 * 2),
                    host_mem_used(), (unsigned long)res_cache_bytes(), host_mem_used() - (long)res_cache_bytes(), (unsigned long)(g_tourMarked ? res_load_count() - g_tourMark : 0));
              g_tourMarked = 0; }
            { int go = tr; tp = strchr(tp, ','); if (tp) { tp++; if (sscanf(tp, "%ld=%d", &tt, &tr) != 2) tp = NULL; }
              vm_send1(vm_script_export(0, 0), vm_find_selector("newRoom"), (u16)go); }
        } }
    { static int md; if (!md && getenv("MEMDUMP") && plat_ticks() >= (u32)atol(getenv("MEMDUMP"))) { extern void host_mem_dump(void); md = 1; host_mem_dump(); } }
    { static int pdn; if (!pdn && getenv("PALDUMP") && plat_ticks() >= (u32)atol(getenv("PALDUMP"))) { FILE *f = fopen("/tmp/paldump.bin", "wb"); pdn = 1;   /* host test: the system palette */
        if (f) { extern u8 g_palette[]; fwrite(g_palette, 1, 768, f); fclose(f); } } }
    { static int vdone; if (!vdone && getenv("PLANEDUMP") && plat_ticks() >= 4990) { FILE *f = fopen(getenv("PLANEDUMP"), "wb"); vdone = 1;   /* host test: the three picture planes */
        if (f) { fwrite(g_visual, 1, 64000, f); fwrite(g_priority, 1, 64000, f); fwrite(g_control, 1, 64000, f); fclose(f); } } }
    { static int pdone; if (!pdone && getenv("PRIDUMP")) { long t; int x0, y0, x1, y1, x, y; if (sscanf(getenv("PRIDUMP"), "%ld %d %d %d %d", &t, &x0, &y0, &x1, &y1) == 5 && plat_ticks() >= (u32)t) { pdone = 1;
        for (y = 0; y < 200; y += 5) fprintf(stderr, "band y%d=%d ", y, gfx_coord_to_pri(y)); fprintf(stderr, "\n");
        for (y = y0; y < y1; y++) { fprintf(stderr, "PRI %3d ", y); for (x = x0; x < x1; x++) fprintf(stderr, "%x", g_priority[y * SCREEN_W + x]); fprintf(stderr, "\n"); } } } }
    { static int idone; if (!idone && getenv("INSETTEST") && plat_ticks() > 4600) { u32 a; idone = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), getenv("INSETTEST"))) {
            u16 av[2]; av[0] = (u16)a; av[1] = HR(vm_globals() + 2 * 2); vm_invoke(av[1], vm_find_selector("setInset"), 2, av); break; } } }
    { static int tdone; if (!tdone && getenv("TILEDUMP") && plat_ticks() > 4500) { u32 a; int tc = vm_find_selector("tileCheck"); tdone = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && vm_prop_index((u16)a, tc) >= 0)
            fprintf(stderr, "TILE %s check %d x %d y %d ns %d,%d-%d,%d\n", vm_obj_name((u16)a), (s16)vm_get_prop((u16)a, tc), (s16)vm_get_prop((u16)a, S.x), (s16)vm_get_prop((u16)a, S.y),
                    (s16)vm_get_prop((u16)a, S.nsLeft), (s16)vm_get_prop((u16)a, S.nsTop), (s16)vm_get_prop((u16)a, S.nsRight), (s16)vm_get_prop((u16)a, S.nsBottom)); } }
    { static int ldone; if (!ldone && getenv("LOCALDUMP") && plat_ticks() > 4500) { int sn = atoi(getenv("LOCALDUMP")), q; u16 nl, base;
        ldone = 1; base = vm_script_locals(sn, &nl);
        fprintf(stderr, "LOCALS %d n=%d:", sn, nl);
        for (q = 0; q < nl; q++) fprintf(stderr, " %d", (s16)HR(base + q * 2));
        fprintf(stderr, "\n"); } }
    { static int dumped; if (!dumped && getenv("INVDUMP") && plat_ticks() > (u32)atol(getenv("INVDUMP"))) { u32 a; int os = vm_find_selector("owner"); dumped = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && vm_prop_index((u16)a, os) >= 0)
            fprintf(stderr, "inv %04lx %s owner %d\n", (unsigned long)a, vm_obj_name((u16)a), (s16)vm_get_prop((u16)a, os));
        { u16 inv = HR(vm_globals() + 9 * 2), l = vm_get_prop(inv, S.elements), n; int idx = 0;
          for (n = l ? L_FIRST(l) : 0; n; n = N_NEXT(n), idx++) fprintf(stderr, "item %d %s\n", idx, vm_obj_name(N_VAL(n))); } } }
    { static int gd; if (!gd && getenv("GNAMES") && plat_ticks() > 3000) { int g; gd = 1; for (g = 15; g < 30; g++) { u16 v = HR(vm_globals() + g * 2); fprintf(stderr, "global %d = %04x %s\n", g, v, vm_is_object(v) ? vm_obj_name(v) : ""); } } }
    { static int hr; if (!hr && getenv("HOSTRESTORE") && plat_ticks() >= (u32)atol(getenv("HOSTRESTORE"))) { u16 a[3] = { 0, 99, 0 }; extern u16 k_RestoreGame(int, u16 *); hr = 1; k_RestoreGame(2, a); } }   /* host test: restore save 99 */
    { static int hs; if (!hs && getenv("HOSTSAVE") && plat_ticks() >= (u32)atol(getenv("HOSTSAVE"))) { u16 a[3] = { 0, 99, 0 }; extern u16 k_SaveGame(int, u16 *); hs = 1; k_SaveGame(2, a); } }   /* host test: save now */
    { static int cd; if (!cd && getenv("CHSTATE")) { long t; char nm[64]; int st; if (sscanf(getenv("CHSTATE"), "%ld %63s %d", &t, nm, &st) == 3 && plat_ticks() >= (u32)t) { u32 a; cd = 1;   /* host test: obj changeState: n */
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), nm)) { u16 v = (u16)st; fprintf(stderr, "CHSTATE %s %d\n", nm, st); vm_invoke((u16)a, vm_find_selector("changeState"), 1, &v); break; } } } }
    { static int given; if (!given && getenv("GIVE") && plat_ticks() > 2800) { u32 a; given = 1;
        for (a = 0x400; a < 0xFFE0; a += 2) if (vm_is_object((u16)a) && vm_prop_index((u16)a, vm_find_selector("owner")) >= 0 && strstr(getenv("GIVE"), vm_obj_name((u16)a)))
            vm_set_prop((u16)a, vm_find_selector("owner"), HR(vm_globals())); } }
    { static int done2; static long tt2 = -1, troom2; if (tt2 < 0) { tt2 = 0; if (getenv("TELEPORT2")) sscanf(getenv("TELEPORT2"), "%ld=%ld", &tt2, &troom2); }   /* host test: a second room change */
      if (!done2 && troom2 && plat_ticks() >= (u32)tt2) { done2 = 1; vm_send1(vm_script_export(0, 0), vm_find_selector("newRoom"), (u16)troom2); } }
    { static int done; static long tt = -1, troom; if (tt < 0) { tt = 0; if (getenv("TELEPORT")) sscanf(getenv("TELEPORT"), "%ld=%ld", &tt, &troom); }
      if (!done && troom && plat_ticks() >= (u32)tt) { done = 1; vm_send1(vm_script_export(0, 0), vm_find_selector("newRoom"), (u16)troom); } }
#endif
    plat_mouse(&mx, &my);
    g_cursorX = mx; g_cursorY = my;
    if (FRAME_PENDING()) present();
    while (s_evn < 32 && plat_poll(&e)) s_evq[s_evn++] = e;
    for (i = 0; i < s_evn; i++) if (s_evq[i].type & mask & 0x7FFF) { got = i; break; }
    if (got >= 0) {
        e = s_evq[got];
        if (!peek) { memmove(s_evq + got, s_evq + got + 1, sizeof(PlatEvent) * (s_evn - got - 1)); s_evn--; }
        vm_set_prop(obj, S.type, (u16)e.type);
        vm_set_prop(obj, S.message, (u16)e.message);
        vm_set_prop(obj, S.modifiers, (u16)e.modifiers);
        vm_set_prop(obj, S.x, (u16)e.x);
        vm_set_prop(obj, S.y, (u16)e.y);
        if (e.type & 3) { g_cursorX = e.x; g_cursorY = e.y; }
        return 1;
    }
#ifdef AUTOTEST
    hud_draw();
#endif
    vm_set_prop(obj, S.type, 0);
    vm_set_prop(obj, S.message, 0);
    vm_set_prop(obj, S.modifiers, 0);
    vm_set_prop(obj, S.x, (u16)g_cursorX);
    vm_set_prop(obj, S.y, (u16)g_cursorY);
    {
        static u32 lastIdle;
        u32 now = plat_ticks();
        if (now == lastIdle) plat_sleep_ticks(1);
        lastIdle = plat_ticks();
    }
    return 0;
}

static u16 k_GlobalToLocal(int argc, u16 *argv)
{
    u16 o = ARG(0);
    if (vm_is_object(o)) {
        vm_set_prop(o, S.x, (u16)((s16)vm_get_prop(o, S.x) - g_curPort->left));
        vm_set_prop(o, S.y, (u16)((s16)vm_get_prop(o, S.y) - g_curPort->top));
    }
    return 0;
}

static u16 k_LocalToGlobal(int argc, u16 *argv)
{
    u16 o = ARG(0);
    if (vm_is_object(o)) {
        vm_set_prop(o, S.x, (u16)((s16)vm_get_prop(o, S.x) + g_curPort->left));
        vm_set_prop(o, S.y, (u16)((s16)vm_get_prop(o, S.y) + g_curPort->top));
    }
    return 0;
}

static u16 k_MapKeyToDir(int argc, u16 *argv)
{
    u16 o = ARG(0);
    static const u16 keys[9] = { 0x4C00, 0x4800, 0x4900, 0x4D00, 0x5100, 0x5000, 0x4F00, 0x4B00, 0x4700 };
    int i;
    if (vm_get_prop(o, S.type) == 4) {
        u16 m = vm_get_prop(o, S.message);
        for (i = 0; i < 9; i++) if (keys[i] == m) {
            vm_set_prop(o, S.type, 0x40);
            vm_set_prop(o, S.message, (u16)i);
            break;
        }
    }
    return o;
}

static u16 k_Nop(int argc, u16 *argv) { (void)argc; (void)argv; return 0; }
static u16 k_One(int argc, u16 *argv) { (void)argc; (void)argv; return 1; }

/* SCI1.1: (SetCursor show|hide) (SetCursor x y) (SetCursor t l b r) = move
   zone, (SetCursor view loop cel [hotX hotY]) */
static u16 k_SetCursor(int argc, u16 *argv)
{
#ifndef TDO
    if (getenv("CURLOG")) { int q; fprintf(stderr, "[%lu] SetCursor", (unsigned long)plat_ticks()); for (q = 0; q < argc; q++) fprintf(stderr, " %d", SARG(q)); fprintf(stderr, "\n"); }
#endif
    switch (argc) {
    case 1:
        if (SARG(0) == 0) cursor_show(0);
        else if (SARG(0) > 0) cursor_show(1);
        break;
    case 2:
        g_cursorX = SARG(0); g_cursorY = SARG(1);
        plat_warp_mouse(g_cursorX, g_cursorY);
        break;
    case 3: case 5: case 9:
        cursor_set_view(ARG(0), SARG(1), SARG(2));
        if (argc >= 5) cursor_set_hotspot(SARG(3), SARG(4));
        break;
    default:
        break;
    }
    s_frameDirty = 1;
    return 0;
}

static u16 k_GameIsRestarting(int argc, u16 *argv)
{
    u16 r = (u16)g_gameRestarting;
    if (argc && ARG(0) == 0) g_gameRestarting = 0;
    return r;
}

static u16 k_RestartGame(int argc, u16 *argv) { (void)argc; (void)argv; vm_request_restart(); return 0; }

/* ======================= lists ======================= */

static u16 k_NewList(int argc, u16 *argv) { (void)argc; (void)argv; return heap_alloc(4); }

static u16 k_DisposeList(int argc, u16 *argv)
{
    u16 l = ARG(0), n, nx;
    if (!l) return 0;
    cast_group_drop(l);   /* an Inset's cast goes when its list does */
    for (n = L_FIRST(l); n; n = nx) { nx = N_NEXT(n); heap_free(n); }
    heap_free(l);
    return 0;
}

static u16 k_NewNode(int argc, u16 *argv)
{
    u16 n = heap_alloc(8);
    HW(n + 6, ARG(0));
    HW(n + 4, argc > 1 ? ARG(1) : ARG(0));
    return n;
}

static u16 k_FirstNode(int argc, u16 *argv) { return ARG(0) ? L_FIRST(ARG(0)) : 0; }
static u16 k_LastNode(int argc, u16 *argv) { return ARG(0) ? L_LAST(ARG(0)) : 0; }
static u16 k_EmptyList(int argc, u16 *argv) { return (u16)(!ARG(0) || L_FIRST(ARG(0)) == 0); }
static u16 k_NextNode(int argc, u16 *argv) { return ARG(0) ? N_NEXT(ARG(0)) : 0; }
static u16 k_PrevNode(int argc, u16 *argv) { return ARG(0) ? N_PREV(ARG(0)) : 0; }
static u16 k_NodeValue(int argc, u16 *argv) { return ARG(0) ? N_VAL(ARG(0)) : 0; }

static void list_add_after(u16 l, u16 after, u16 n)
{
    if (!after) {
        /* add to front */
        u16 f = L_FIRST(l);
        HW(n, 0); HW(n + 2, f);
        if (f) HW(f, n); else HW(l + 2, n);
        HW(l, n);
        return;
    }
    {
        u16 nx = N_NEXT(after);
        HW(n, after); HW(n + 2, nx);
        HW(after + 2, n);
        if (nx) HW(nx, n); else HW(l + 2, n);
    }
}

static u16 k_AddAfter(int argc, u16 *argv)
{
    list_add_after(ARG(0), ARG(1), ARG(2));
    if (argc > 3) HW(ARG(2) + 4, ARG(3));
    return ARG(2);
}
static u16 k_AddToFront(int argc, u16 *argv)
{
    list_add_after(ARG(0), 0, ARG(1));
    if (argc > 2) HW(ARG(1) + 4, ARG(2));
    return ARG(1);
}
static u16 k_AddToEnd(int argc, u16 *argv)
{
    list_add_after(ARG(0), L_LAST(ARG(0)), ARG(1));
    if (argc > 2) HW(ARG(1) + 4, ARG(2));
    return ARG(1);
}
static u16 k_FindKey(int argc, u16 *argv)
{
    u16 n;
    if (!ARG(0)) return 0;
    for (n = L_FIRST(ARG(0)); n; n = N_NEXT(n)) if (N_KEY(n) == ARG(1)) return n;
    return 0;
}
static u16 k_DeleteKey(int argc, u16 *argv)
{
    u16 l = ARG(0), n;
    if (!l) return 0;
    for (n = L_FIRST(l); n; n = N_NEXT(n)) {
        if (N_KEY(n) == ARG(1)) {
            u16 p = N_PREV(n), nx = N_NEXT(n);
            if (p) HW(p + 2, nx); else HW(l, nx);
            if (nx) HW(nx, p); else HW(l + 2, p);
            heap_free(n);
            return 1;
        }
    }
    return 0;
}

/* ======================= math ======================= */

static u32 s_rand = 12345;
static u16 k_Random(int argc, u16 *argv)
{
    s_rand = s_rand * 1103515245UL + 12345UL;
    if (argc >= 2) {
        int lo = SARG(0), hi = SARG(1), span = hi - lo + 1;
        if (span <= 0) return (u16)lo;
        return (u16)(lo + (int)((s_rand >> 8) % (u32)span));
    }
    if (argc == 1) { s_rand = ARG(0); return 0; }
    return (u16)(s_rand >> 8);
}

static u16 k_Abs(int argc, u16 *argv) { s16 v = SARG(0); return (u16)(v < 0 ? -v : v); }

static u32 isqrt(u32 v)
{
    u32 r = 0, b = 1UL << 30;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
        b >>= 2;
    }
    return r;
}

static u16 k_Sqrt(int argc, u16 *argv) { return (u16)isqrt((u32)(s32)SARG(0) < 0x80000000UL ? (u32)ARG(0) : 0); }

static int get_angle(int x1, int y1, int x2, int y2)
{
    int xRel = x2 - x1, yRel = y1 - y2, angle;
    if (y1 < y2) yRel = -yRel;
    if (x2 < x1) xRel = -xRel;
    if (yRel == 0 && xRel == 0) return 0;
    angle = 100 * xRel / (xRel + yRel);
    if (y1 < y2) angle = 200 - angle;
    if (x2 < x1) angle = 400 - angle;
    angle -= (angle + 9) / 10;
    return angle;
}

static u16 k_GetAngle(int argc, u16 *argv) { return (u16)get_angle(SARG(0), SARG(1), SARG(2), SARG(3)); }

/* sin table: sin(deg)*10000 for 0..90 */
static const s16 s_sin[91] = {
    0,175,349,523,698,872,1045,1219,1392,1564,1736,1908,2079,2250,2419,2588,2756,2924,3090,3256,
    3420,3584,3746,3907,4067,4226,4384,4540,4695,4848,5000,5150,5299,5446,5592,5736,5878,6018,6157,6293,
    6428,6561,6691,6820,6947,7071,7193,7314,7431,7547,7660,7771,7880,7986,8090,8192,8290,8387,8480,8572,
    8660,8746,8829,8910,8988,9063,9135,9205,9272,9336,9397,9455,9511,9563,9613,9659,9703,9744,9781,9816,
    9848,9877,9903,9925,9945,9962,9976,9986,9994,9998,10000 };

static int isin(int deg)
{
    deg %= 360; if (deg < 0) deg += 360;
    if (deg <= 90) return s_sin[deg];
    if (deg <= 180) return s_sin[180 - deg];
    if (deg <= 270) return -s_sin[deg - 180];
    return -s_sin[360 - deg];
}
static int icos(int deg) { return isin(deg + 90); }

static u16 k_GetDistance(int argc, u16 *argv)
{
    s32 xr = SARG(0) - SARG(2), yr = SARG(1) - SARG(3);
    if (argc > 4 && SARG(4)) {
        int c = icos(SARG(4));
        if (c) yr = yr * 10000L / c;
    }
    return (u16)isqrt((u32)(xr * xr + yr * yr));
}

static u16 k_SinMult(int argc, u16 *argv) { return (u16)(s16)((s32)SARG(1) * isin(SARG(0)) / 10000L); }
static u16 k_CosMult(int argc, u16 *argv) { return (u16)(s16)((s32)SARG(1) * icos(SARG(0)) / 10000L); }
static u16 k_SinDiv(int argc, u16 *argv) { int s = isin(SARG(0)); return s ? (u16)(s16)((s32)SARG(1) * 10000L / s) : 0; }
static u16 k_CosDiv(int argc, u16 *argv) { int c = icos(SARG(0)); return c ? (u16)(s16)((s32)SARG(1) * 10000L / c) : 0; }
static u16 k_ATan(int argc, u16 *argv) { return (u16)get_angle(SARG(0), SARG(1), SARG(2), SARG(3)); }

/* ======================= time ======================= */

static u16 k_Wait(int argc, u16 *argv)
{
    u32 now = plat_ticks(), target = s_lastWait + ARG(0);
    u16 elapsed;
#ifndef TDO
    if (getenv("WAITLOG")) fprintf(stderr, "[%lu] Wait %d\n", (unsigned long)plat_ticks(), argc ? (s16)ARG(0) : -99);
#endif
    g_cycleNo++;
    snd_tick();
    if (FRAME_PENDING()) present();
    /* sleep a tick at a time, refilling streamed music in between: menus
       call Wait with delays of a second or more, longer than the queued music */
    while (ARG(0) && now < target) { plat_sleep_ticks(1); snd_tick(); now = plat_ticks(); }
    elapsed = (u16)(now - s_lastWait);
    s_lastWait = now;
    return elapsed;
}

static u16 k_GetTime(int argc, u16 *argv)
{
    u32 t = plat_ticks();
    if (argc == 0) return (u16)t;
    switch (ARG(0)) {
    case 1: { u32 s = t / 60; int h = (int)((s / 3600) % 12), m = (int)((s / 60) % 60), sec = (int)(s % 60); return (u16)((h << 12) | (m << 6) | sec); }
    case 2: { u32 s = t / 60; int h = (int)((s / 3600) % 24), m = (int)((s / 60) % 60), sec = (int)(s % 60); return (u16)((h << 11) | (m << 5) | (sec >> 1)); }
    default: return (u16)((11 << 9) | (11 << 5) | 25);
    }
}

/* ======================= strings ======================= */

static u16 k_StrEnd(int argc, u16 *argv) { return (u16)(ARG(0) + strlen(HSTR(ARG(0)))); }
static u16 k_StrCat(int argc, u16 *argv) { strcat(HSTR(ARG(0)), HSTR(ARG(1))); return ARG(0); }
static u16 k_StrCmp(int argc, u16 *argv)
{
    int r;
    if (argc > 2) r = strncmp(HSTR(ARG(0)), HSTR(ARG(1)), ARG(2));
    else r = strcmp(HSTR(ARG(0)), HSTR(ARG(1)));
    return (u16)(r < 0 ? -1 : r > 0 ? 1 : 0);
}
static u16 k_StrLen(int argc, u16 *argv) { return ARG(0) >= 0x400 ? (u16)strlen(HSTR(ARG(0))) : 0; }
static u16 k_StrCpy(int argc, u16 *argv)
{
    u16 d = ARG(0), s = ARG(1);
    if (argc > 2) {
        s16 n = SARG(2);
        if (n >= 0) strncpy(HSTR(d), HSTR(s), n);
        else memmove(HSTR(d), HSTR(s), -n);
    } else memmove(HSTR(d), HSTR(s), strlen(HSTR(s)) + 1);
    return d;
}

static u16 k_Format(int argc, u16 *argv)
{
    u16 dst = ARG(0);
    int ai, used;
    const char *fmt;
    char out[1024], *o = out, fbuf[1024];
    u16 sub[64];
    int subc = argc - 1;
    if (subc > 63) subc = 63;
    memcpy(sub, argv + 1, subc * sizeof(u16));
    fmt = arg_text(subc, sub, &used);
    strncpy(fbuf, fmt, sizeof(fbuf) - 1); fbuf[sizeof(fbuf) - 1] = 0;
    fmt = fbuf;
    ai = 1 + used;
    while (*fmt && o < out + sizeof(out) - 64) {
        if (*fmt != '%') { *o++ = *fmt++; continue; }
        fmt++;
        {
            char spec[16];
            int sl = 0;
            spec[sl++] = '%';
            while ((*fmt == '-' || *fmt == '0' || (*fmt >= '1' && *fmt <= '9') || *fmt == '.') && sl < 12) spec[sl++] = *fmt++;
            if (!*fmt) break;
            spec[sl++] = *fmt; spec[sl] = 0;
            switch (*fmt) {
            case 'd': case 'i': sprintf(o, spec, (int)(s16)ARG(ai)); ai++; break;
            case 'u': spec[sl - 1] = 'u'; sprintf(o, spec, (unsigned)ARG(ai)); ai++; break;
            case 'x': case 'X': sprintf(o, spec, (unsigned)ARG(ai)); ai++; break;
            case 'c': sprintf(o, spec, (int)ARG(ai)); ai++; break;
            case 's': {
                u16 a = ARG(ai);
                const char *str;
                if (a >= 0x400) { str = HSTR(a); ai++; }
                else { str = kernel_text(a, ARG(ai + 1)); ai += 2; }
                sprintf(o, spec, str);
                break;
            }
            case '%': *o = '%'; o[1] = 0; break;
            default: o[0] = 0; break;
            }
            o += strlen(o);
            fmt++;
        }
    }
    *o = 0;
    strcpy(HSTR(dst), out);
    return dst;
}

static u16 k_GetFarText(int argc, u16 *argv)
{
    const char *s = kernel_text(ARG(0), ARG(1));
    if (ARG(2)) strcpy(HSTR(ARG(2)), s);
    return ARG(2);
}

static u16 k_ReadNumber(int argc, u16 *argv)
{
    const char *s = HSTR(ARG(0));
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '$') return (u16)strtol(s + 1, NULL, 16);
    return (u16)(s16)atoi(s);
}

static u16 k_StrAt(int argc, u16 *argv)
{
    u16 a = (u16)(ARG(0) + ARG(1));
    u16 old = g_heap[a];
    if (argc > 2) g_heap[a] = (u8)ARG(2);
    return old;
}

static u16 k_StrSplit(int argc, u16 *argv)
{
    const char *s = HSTR(ARG(1));
    char *d = HSTR(ARG(0));
    while (*s && *s != '#') *d++ = *s++;
    *d = 0;
    return ARG(0);
}

/* ======================= motion ======================= */

static u16 k_BaseSetter(int argc, u16 *argv)
{
    u16 o = ARG(0);
    Rect r;
    int y;
    if (vm_prop_index(o, S.brLeft) < 0) return 0;
    if (vm_get_prop(o, S.view) == 0xFFFF) return 0;
    cel_rect_s(o, &r, 0);
    y = (s16)vm_get_prop(o, S.y);
    r.bottom = (s16)(y + 1);
    r.top = (s16)(r.bottom - (s16)vm_get_prop(o, S.yStep));
    vm_set_prop(o, S.brLeft, r.left);
    vm_set_prop(o, S.brRight, r.right);
    vm_set_prop(o, S.brTop, r.top);
    vm_set_prop(o, S.brBottom, r.bottom);
    return 0;
}

static u16 k_DirLoop(int argc, u16 *argv)
{
    u16 o = ARG(0);
    int angle = SARG(1), use = -1;
    if (vm_get_prop(o, S.signal) & 0x800) return 0;
    if (angle > 315 || angle < 45) use = 3;
    else if (angle > 135 && angle < 225) use = 2;
    if (use == -1) use = angle >= 180 ? 1 : 0;
    else if (view_num_loops(vm_get_prop(o, S.view)) < 4) return 0;
    vm_set_prop(o, S.loop, (u16)use);
    return 0;
}

static int control_in_rect(int mask, Rect r)
{
    int x, y, res = 0;
    r.left += g_picPort->left; r.right += g_picPort->left;
    r.top += g_picPort->top; r.bottom += g_picPort->top;
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > SCREEN_W) r.right = SCREEN_W;
    if (r.bottom > SCREEN_H) r.bottom = SCREEN_H;
    for (y = r.top; y < r.bottom; y++)
        for (x = r.left; x < r.right; x++) {
            if (mask & 2) res |= 1 << g_priority[y * SCREEN_W + x];
            else res |= 1 << g_control[y * SCREEN_W + x];
        }
    return res;
}

static u16 k_CantBeHere(int argc, u16 *argv)
{
    u16 o = ARG(0), l = argc > 1 ? ARG(1) : 0, n;
    Rect r;
    u16 sig = vm_get_prop(o, S.signal);
    int res;
    r.top = (s16)vm_get_prop(o, S.brTop); r.left = (s16)vm_get_prop(o, S.brLeft);
    r.bottom = (s16)vm_get_prop(o, S.brBottom); r.right = (s16)vm_get_prop(o, S.brRight);
    res = control_in_rect(4, r) & vm_get_prop(o, S.illegalBits);
#ifndef TDO
    if (getenv("EGOTRACE") && o == HR(vm_globals()) && res)
        fprintf(stderr, "CBH control %04x rect %d,%d-%d,%d illegal %04x\n", res, r.left, r.top, r.right, r.bottom, vm_get_prop(o, S.illegalBits));
#endif
    if (res) return (u16)res;
    if ((sig & (0x4000 | 0x80)) == 0 && l) {
        for (n = L_FIRST(l); n; n = N_NEXT(n)) {
            u16 c = N_VAL(n), cs;
            Rect cr;
            if (c == o || !vm_is_object(c)) continue;
            cs = vm_get_prop(c, S.signal);
            if (cs & (0x4000 | 0x80 | 0x04)) continue;
            cr.top = (s16)vm_get_prop(c, S.brTop); cr.left = (s16)vm_get_prop(c, S.brLeft);
            cr.bottom = (s16)vm_get_prop(c, S.brBottom); cr.right = (s16)vm_get_prop(c, S.brRight);
            if (cr.right > r.left && cr.left < r.right && cr.bottom > r.top && cr.top < r.bottom) {
#ifndef TDO
                if (getenv("EGOTRACE") && o == HR(vm_globals()))
                    fprintf(stderr, "CBH actor %s rect %d,%d-%d,%d vs %d,%d-%d,%d sig %04x\n", vm_obj_name(c), r.left, r.top, r.right, r.bottom, cr.left, cr.top, cr.right, cr.bottom, cs);
#endif
                return c;
            }
        }
    }
    return 0;
}

static u16 k_OnControl(int argc, u16 *argv)
{
    Rect r;
    int base = 0, mask = 4;
    if (argc != 2 && argc != 4) { mask = ARG(0); base = 1; }
    r.left = SARG(base); r.top = SARG(base + 1);
    if (argc > 3) { r.right = SARG(base + 2); r.bottom = SARG(base + 3); }
    else { r.right = (s16)(r.left + 1); r.bottom = (s16)(r.top + 1); }
    return (u16)control_in_rect(mask, r);
}

static u16 k_InitBresen(int argc, u16 *argv)
{
    u16 m = ARG(0), c = vm_get_prop(m, S.client);
    int step = argc > 1 ? SARG(1) : 1;
    int mx = (s16)vm_get_prop(m, S.x), my = (s16)vm_get_prop(m, S.y);
    int xs = (s16)vm_get_prop(c, S.xStep) * step, ys = (s16)vm_get_prop(c, S.yStep) * step;
    int cstep = xs < ys ? ys * 2 : xs * 2;
    int dX = mx - (s16)vm_get_prop(c, S.x), dY = my - (s16)vm_get_prop(c, S.y);
    int mdx = 0, mdy = 0, i1 = 0, i2 = 0, di = 0, incr = 0, xAxis = 0;
    for (;;) {
        mdx = xs; mdy = ys; incr = 1;
        if (iabs(dX) >= iabs(dY)) {
            xAxis = 1;
            if (dX < 0) mdx = -mdx;
            mdy = dX ? mdx * dY / dX : 0;
            i1 = ((mdx * dY) - (mdy * dX)) * 2;
            if (dY < 0) { incr = -1; i1 = -i1; }
            i2 = i1 - (dX * 2);
            di = i1 - dX;
            if (dX < 0) { i1 = -i1; i2 = -i2; di = -di; }
        } else {
            xAxis = 0;
            if (dY < 0) mdy = -mdy;
            mdx = dY ? mdy * dX / dY : 0;
            i1 = ((mdy * dX) - (mdx * dY)) * 2;
            if (dX < 0) { incr = -1; i1 = -i1; }
            i2 = i1 - (dY * 2);
            di = i1 - dY;
            if (dY < 0) { i1 = -i1; i2 = -i2; di = -di; }
            break;
        }
        if (xs <= ys) break;
        if (!xs) break;
        if (ys >= iabs(mdy + incr)) break;
        cstep--;
        if (!cstep) break;
        xs--;
    }
    vm_set_prop(m, S.dx, (u16)mdx); vm_set_prop(m, S.dy, (u16)mdy);
    vm_set_prop(m, S.b_i1, (u16)i1); vm_set_prop(m, S.b_i2, (u16)i2);
    vm_set_prop(m, S.b_di, (u16)di); vm_set_prop(m, S.b_incr, (u16)incr);
    vm_set_prop(m, S.b_xAxis, (u16)xAxis);
    return 0;
}

static u16 k_DoBresen(int argc, u16 *argv)
{
    u16 m = ARG(0), c = vm_get_prop(m, S.client);
    int cx, cy, mx, my, xAxis, mdx, mdy, incr, i1, i2, di, oi1, oi2, odi, completed = 0, nv, i;
    u16 backup[128];
    vm_set_prop(c, S.signal, vm_get_prop(c, S.signal) & ~0x400);
    cx = (s16)vm_get_prop(c, S.x); cy = (s16)vm_get_prop(c, S.y);
    mx = (s16)vm_get_prop(m, S.x); my = (s16)vm_get_prop(m, S.y);
    xAxis = (s16)vm_get_prop(m, S.b_xAxis);
    mdx = (s16)vm_get_prop(m, S.dx); mdy = (s16)vm_get_prop(m, S.dy);
    incr = (s16)vm_get_prop(m, S.b_incr);
    i1 = oi1 = (s16)vm_get_prop(m, S.b_i1);
    i2 = oi2 = (s16)vm_get_prop(m, S.b_i2);
    di = odi = (s16)vm_get_prop(m, S.b_di);
    vm_set_prop(m, S.xLast, (u16)cx);
    vm_set_prop(m, S.yLast, (u16)cy);
    nv = vm_obj_nvars(c); if (nv > 128) nv = 128;
    for (i = 0; i < nv; i++) backup[i] = HR(c + i * 2);
    /* SCI1 VGA interpreters complete when the remaining distance is <= one step */
    if (xAxis) { if (iabs(mx - cx) <= iabs(mdx)) completed = 1; }
    else { if (iabs(my - cy) <= iabs(mdy)) completed = 1; }
    if (completed) { cx = mx; cy = my; }
    else {
        cx += mdx; cy += mdy;
        if (di < 0) di += i1;
        else { di += i2; if (xAxis == 0) cx += incr; else cy += incr; }
    }
    vm_set_prop(c, S.x, (u16)cx);
    vm_set_prop(c, S.y, (u16)cy);
    {
        int cbh = vm_find_selector("cantBeHere");
        u16 r = cbh >= 0 ? vm_send0(c, cbh) : 0;
        if (r) {
            for (i = 0; i < nv; i++) HW(c + i * 2, backup[i]);
            i1 = oi1; i2 = oi2; di = odi;
            vm_set_prop(c, S.signal, vm_get_prop(c, S.signal) | 0x400);
        }
    }
    vm_set_prop(m, S.b_i1, (u16)i1);
    vm_set_prop(m, S.b_i2, (u16)i2);
    vm_set_prop(m, S.b_di, (u16)di);
#ifndef TDO
    if (getenv("EGOTRACE") && c == HR(vm_globals()))
        fprintf(stderr, "BRES %s -> %d,%d target %d,%d d %d,%d now %d,%d blocked %d\n", vm_obj_name(m), cx, cy, mx, my, mdx, mdy,
                (s16)vm_get_prop(c, S.x), (s16)vm_get_prop(c, S.y), (vm_get_prop(c, S.signal) & 0x400) != 0);
#endif
    if (cx == mx && cy == my) vm_send0(m, S.moveDone);
    return (u16)completed;
}

static u16 k_SetJump(int argc, u16 *argv)
{
    u16 o = ARG(0);
    int dx = SARG(1), dy = SARG(2), gy = SARG(3), c, tmp, vx = 0, vy = 0, neg = dx < 0;
    dx = iabs(dx);
    if (dx == 0) c = 1;
    else if (dx + dy < 0) c = (2 * iabs(dy)) / dx;
    else { c = (dx * 3 / 2 - dy) / dx; if (c < 1) c = 1; }
    tmp = c * dx + dy;
    if (tmp > 0 && dx) vx = (int)(dx * isqrt((u32)(gy * 10000L / (2L * tmp))) / 100);
    if (neg) vx = -vx;
    if (dy < 0 && vx == 0) vy = (int)isqrt((u32)(gy * iabs(2 * dy))) + 1;
    else vy = c * vx;
    vy = -iabs(vy);
    vm_set_prop(o, S.xStep, (u16)vx);
    vm_set_prop(o, S.yStep, (u16)vy);
    return 0;
}

static u16 k_CoordPri(int argc, u16 *argv)
{
    if (argc < 2 || SARG(0) != 1) return (u16)gfx_coord_to_pri(SARG(0));
    return (u16)gfx_pri_to_coord(SARG(1));
}

u16 k_AvoidPath(int argc, u16 *argv);   /* avoidpath.c */

/* ======================= graph / palette ======================= */

static u16 k_Graph(int argc, u16 *argv)
{
    Rect r;
    switch (ARG(0)) {
    case 2: return 256;            /* GDetect */
    case 3: gfx_load_palette(ARG(1)); return 0;
    case 4: /* GDrawLine y1 x1 y2 x2 color [pri ctl] */
        port_draw_line(SARG(2), SARG(1), SARG(4), SARG(3),
                       1 | (argc > 6 && SARG(6) != -1 ? 2 : 0) | (argc > 7 && SARG(7) != -1 ? 4 : 0),
                       ARG(5) & 0xFF, SARG(6), SARG(7));
        s_frameDirty = 1;
        return 0;
    case 7: /* SaveBits */
        r.top = SARG(1); r.left = SARG(2); r.bottom = SARG(3); r.right = SARG(4);
        return (u16)port_save_bits(r, ARG(5));
    case 8: port_restore_bits(ARG(1)); s_frameDirty = 1; return 0;
    case 9: case 10: case 11: {
        int maps = 1, col, pri = 0, ctl = 0;
        r.top = SARG(1); r.left = SARG(2); r.bottom = SARG(3); r.right = SARG(4);
        if (r.top > r.bottom) { s16 t = r.top; r.top = r.bottom; r.bottom = t; }
        if (r.left > r.right) { s16 t = r.left; r.left = r.right; r.right = t; }
        if (ARG(0) == 9) col = g_curPort->bg;
        else if (ARG(0) == 10) col = g_curPort->fg;
        else { maps = ARG(5); col = ARG(6) & 0xFF; pri = SARG(7); ctl = SARG(8); }
        port_fill_rect(r, maps, col, pri, ctl);
        s_frameDirty = 1;
        return 0;
    }
    case 12: case 13: present(); return 0;
    case 14: gfx_set_bands(14, SARG(1), SARG(2)); return 0;
    default: return 0;
    }
}

static u8 s_palSave[4][768];
static u32 s_palCycle = 0xFFFFFFFF;
static u16 k_Palette(int argc, u16 *argv)
{
#ifndef TDO
    if (getenv("PALCALL") && ARG(0) == 6 && argc >= 3) { int c; fprintf(stderr, "  cols"); for (c = ARG(1); c < ARG(2) && c < 256; c++) fprintf(stderr, " %d:%02x%02x%02x", c, g_palette[c*3], g_palette[c*3+1], g_palette[c*3+2]); fprintf(stderr, "\n"); }
    if (getenv("PALCALL")) { int q; fprintf(stderr, "[%lu c%lu] Palette", (unsigned long)plat_ticks(), (unsigned long)g_cycleNo); for (q = 0; q < argc; q++) fprintf(stderr, " %d", (s16)ARG(q)); fprintf(stderr, "\n"); }
#endif
    int i;
    switch (ARG(0)) {
    case 1: gfx_load_palette(ARG(1)); s_frameDirty = 1; return 0;
    case 2: case 3: return 0;
    case 4: { /* intensity first last pct */
        int a = ARG(1), b = ARG(2), pct = ARG(3);
        for (i = a; i < b && i < 256; i++) g_palIntensity[i] = pct;
        /* only a fade done in a tight loop (fadeThePic: several steps
           within one game cycle) is put on screen step by step; a fade
           stepped once per cycle (logo, title, most rooms) is shown by the
           cycle's own Animate as before, at the game's own pace */
#ifndef TDO
        if (getenv("PALLOG")) fprintf(stderr, "PAL4 %lu %d %d %d %s\n", (unsigned long)plat_ticks(), a, b, pct, (argc < 5 || ARG(4) == 0) && s_palCycle == g_cycleNo ? "tight" : "cycle");
#endif
        if ((argc < 5 || ARG(4) == 0) && s_palCycle == g_cycleNo
#ifndef TDO
            && !getenv("PALDEFER")
#endif
#ifdef PALDEFER
            && 0
#endif
           ) {
            /* setPalette: SCI puts it on screen now.  KQ6's opening fades
               (fadeThePic) call this in a tight loop, so like ScummVM the
               steps keep to a 30 ms clock: wait when early; when a redraw
               has put us behind, skip drawing until caught up */
            static u32 due, lastDraw;
            u32 now = plat_ms();
#if defined(TDO) && defined(AUTOTEST) && defined(SYNCDBG)
            { extern volatile u32 g_beat; g_beat++; }
#endif
            if ((s32)(now - due) > 250 || (s32)(due - now) > 250) due = now;   /* a new fade */
            due += 30;
            while ((s32)(plat_ms() - due) < 0) { snd_tick(); plat_sleep_ticks(1); }
            now = plat_ms();
            if (pct <= 1 || pct >= 100 || ((s32)(now - due) < 30 && now - lastDraw >= 60)) {
                present();
                lastDraw = plat_ms();
            } else s_frameDirty = 1;
        } else
            s_frameDirty = 1;   /* shown by the next Animate / GetEvent / Wait */
        s_palCycle = g_cycleNo;
        return 0;
    }
    case 5: { /* match */
        int best = 0, bd = 0x7FFFFFFF;
        for (i = 0; i < 256; i++) {
            int dr = g_palette[i * 3] - ARG(1), dg = g_palette[i * 3 + 1] - ARG(2), db = g_palette[i * 3 + 2] - ARG(3);
            int d = dr * dr + dg * dg + db * db;
            if (d < bd) { bd = d; best = i; }
        }
        return (u16)best;
    }
    case 6: { /* cycle: (from to dir)... */
        /* Rooms cycle colours once per game cycle (the swamp's water, in
           doit), so the effect's speed followed the frame rate: tuned for
           the PCs of 1992, and a blur once the 3DO ran the swamp at full
           speed. Step each range at most once every PAL_CYCLE_TICKS ticks. */
#define PAL_CYCLE_TICKS 7
        static u8 lastFrom[8]; static u32 lastTick[8]; static int nLast;
        int k;
        u32 now = plat_ticks();
        for (k = 1; k + 2 < argc + 1 && k + 2 <= argc - 1 + 1; k += 3) {
            int from = ARG(k), to = ARG(k + 1), dir = SARG(k + 2), len = to - from, s, q;
            u8 tmp[3];
            if (len <= 1 || to > 256) continue;
            for (q = 0; q < nLast && lastFrom[q] != (u8)from; q++) ;
            if (q < nLast && now - lastTick[q] < PAL_CYCLE_TICKS) { if (k + 3 > argc - 1) break; continue; }
            if (q == nLast) { if (nLast < 8) nLast++; else q = 7; lastFrom[q] = (u8)from; }
            lastTick[q] = now;
            for (s = 0; s < (dir < 0 ? -dir : dir); s++) {
                if (dir > 0) {
                    memcpy(tmp, g_palette + (to - 1) * 3, 3);
                    memmove(g_palette + (from + 1) * 3, g_palette + from * 3, (len - 1) * 3);
                    memcpy(g_palette + from * 3, tmp, 3);
                } else {
                    memcpy(tmp, g_palette + from * 3, 3);
                    memmove(g_palette + from * 3, g_palette + (from + 1) * 3, (len - 1) * 3);
                    memcpy(g_palette + (to - 1) * 3, tmp, 3);
                }
            }
            if (k + 3 > argc - 1) break;
        }
        s_palPend = 1;
        return 0;
    }
    case 7: memcpy(s_palSave[0], g_palette, 768); return 1;
    case 8: memcpy(g_palette, s_palSave[0], 768); s_frameDirty = 1; return 0;
    }
    return 0;
}

/* ======================= memory ======================= */

static u16 k_Memory(int argc, u16 *argv)
{
    switch (ARG(0)) {
    case 1: case 2: return heap_alloc(ARG(1));
    case 3: heap_free(ARG(1)); return 0;
    case 4: memmove(g_heap + ARG(1), g_heap + ARG(2), ARG(3)); return ARG(1);
    case 5: return HR(ARG(1));
    case 6: HW(ARG(1), ARG(2)); return 0;
    }
    return 0;
}

static u16 k_MemoryInfo(int argc, u16 *argv)
{
    switch (ARG(0)) {
    /* scripts compare these as signed numbers: keep them below 0x8000 */
    case 0: { u16 v = heap_largest(); return v > 0x7FEA ? 0x7FEA : v; }
    case 1: { u16 v = heap_free_total(); return v > 0x7FEA ? 0x7FEA : v; }
    default: return 0x7FFF;
    }
}

static u8 s_memSeg[256];
static u16 k_MemorySegment(int argc, u16 *argv)
{
    if (ARG(0) == 0) {
        int n = ARG(2);
        if (n == 0) n = strlen(HSTR(ARG(1))) + 1;
        if (n > 256) n = 256;
        memcpy(s_memSeg, g_heap + ARG(1), n);
        return 0;
    }
    memcpy(g_heap + ARG(1), s_memSeg, 256);
    return ARG(1);
}

/* ======================= misc ======================= */

static u16 s_saveDirStr;
static u16 k_GetSaveDir(int argc, u16 *argv)
{
    (void)argc; (void)argv;
    if (!s_saveDirStr) { s_saveDirStr = heap_alloc(4); HSTR(s_saveDirStr)[0] = 0; }
    return s_saveDirStr;
}
static u16 k_GetCWD(int argc, u16 *argv) { if (ARG(0)) HSTR(ARG(0))[0] = 0; return ARG(0); }
static u16 k_DeviceInfo(int argc, u16 *argv)
{
    switch (ARG(0)) {
    case 0: case 1: if (ARG(2)) strcpy(HSTR(ARG(2)), "C:"); else if (ARG(1)) strcpy(HSTR(ARG(1)), "C:"); return ARG(1);
    case 2: return 1;
    case 3: return 0;
    case 6: return 0;
    case 7: if (ARG(1)) strcpy(HSTR(ARG(1)), "KQ6SG.DIR"); return ARG(1);
    case 8: if (ARG(1)) sprintf(HSTR(ARG(1)), "KQ6SG.%03d", ARG(3)); return ARG(1);
    }
    return 0;
}
u16 k_FileIO(int argc, u16 *argv);
u16 k_SaveGame(int argc, u16 *argv);
u16 k_RestoreGame(int argc, u16 *argv);
u16 k_GetSaveFiles(int argc, u16 *argv);
u16 k_CheckSaveGame(int argc, u16 *argv);
u16 k_SaveDefaultName(int argc, u16 *argv);
u16 k_HaveSaves(int argc, u16 *argv);

u16 k_DoAudio(int argc, u16 *argv);
u16 k_DoSync(int argc, u16 *argv);
u16 k_Message(int argc, u16 *argv);
static u16 k_Platform(int argc, u16 *argv)
{
    /* DOS: GetPlatform 1, op 5 -> 1, IsHiRes / Win3.11 -> 0 */
    if (argc == 0) return 0;
    switch (ARG(0)) {
    case 0: case 4: return 1;
    case 5: return 1;
    default: return 0;
    }
}
/* IsItSkip view loop cel y x: 1 if that pixel of the cel is transparent */
static u16 k_IsItSkip(int argc, u16 *argv)
{
    extern int view_pixel_clear(int view, int loop, int cel, int x, int y);
    if (argc < 5) return 0;
    return (u16)view_pixel_clear((s16)ARG(0), (s16)ARG(1), (s16)ARG(2), (s16)ARG(4), (s16)ARG(3));
}
static u16 k_ResCheck(int argc, u16 *argv)
{
    int type = ARG(0) & 0x7F;
    extern int speech_has(int module, int noun, int verb, int cond, int seq, int want_sync);
    if (type == 18 || type == 19) return (u16)speech_has(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), type == 19);
    if (type == RES_AUDIO || type == RES_SYNC) return 1;
    return (u16)(type < RES_NTYPES && res_exists(type, ARG(1)));
}
u16 k_MergePoly(int argc, u16 *argv);
u16 k_ShowMovie(int argc, u16 *argv);
u16 k_PalVary(int argc, u16 *argv);
u16 k_TextColors(int argc, u16 *argv);
u16 k_TextFonts(int argc, u16 *argv);

static u16 k_Sort(int argc, u16 *argv)
{
    /* (Sort sourceList destList code): copy source into dest sorted by (code doit: obj) */
    u16 src = ARG(0), dst = ARG(1), code = ARG(2), n;
    u16 objs[128];
    s16 keys[128];
    int cnt = 0, i, j;
    int doitSel = S.doit;
    if (!src || !dst) return 0;
    {
        u16 l = vm_send0(src, S.elements);
        for (n = l ? L_FIRST(l) : 0; n && cnt < 128; n = N_NEXT(n)) {
            objs[cnt] = N_VAL(n);
            keys[cnt] = (s16)vm_send1(code, doitSel, objs[cnt]);
            cnt++;
        }
    }
    for (i = 1; i < cnt; i++) {
        u16 o = objs[i]; s16 k = keys[i];
        j = i - 1;
        while (j >= 0 && keys[j] > k) { objs[j + 1] = objs[j]; keys[j + 1] = keys[j]; j--; }
        objs[j + 1] = o; keys[j + 1] = k;
    }
    {
        int addSel = vm_find_selector("add");
        for (i = 0; i < cnt; i++) vm_send1(dst, addSel, objs[i]);
    }
    return 0;
}

/* ======================= dispatch ======================= */

static const struct { int n; KernelFn fn; const char *name; } s_ktab[] = {
    {0, k_Load, "Load"}, {1, k_UnLoad, "UnLoad"}, {2, k_ScriptID, "ScriptID"}, {3, k_DisposeScript, "DisposeScript"},
    {4, k_Clone, "Clone"}, {5, k_DisposeClone, "DisposeClone"}, {6, k_IsObject, "IsObject"}, {7, k_RespondsTo, "RespondsTo"},
    {8, k_DrawPic, "DrawPic"}, {9, k_Show, "Show"}, {10, k_PicNotValid, "PicNotValid"},
    {11, k_Animate, "Animate"}, {12, k_SetNowSeen, "SetNowSeen"}, {13, k_NumLoops, "NumLoops"}, {14, k_NumCels, "NumCels"},
    {15, k_CelWide, "CelWide"}, {16, k_CelHigh, "CelHigh"}, {17, k_DrawCel, "DrawCel"}, {18, k_AddToPic, "AddToPic"},
    {19, k_NewWindow, "NewWindow"}, {20, k_GetPort, "GetPort"}, {21, k_SetPort, "SetPort"}, {22, k_DisposeWindow, "DisposeWindow"},
    {23, k_DrawControl, "DrawControl"}, {24, k_HiliteControl, "HiliteControl"}, {25, k_EditControl, "EditControl"},
    {26, k_TextSize, "TextSize"}, {27, k_Display, "Display"}, {28, k_GetEvent, "GetEvent"},
    {29, k_GlobalToLocal, "GlobalToLocal"}, {30, k_LocalToGlobal, "LocalToGlobal"}, {31, k_MapKeyToDir, "MapKeyToDir"},
    {32, k_Nop, "DrawMenuBar"}, {33, k_Nop, "MenuSelect"}, {34, k_Nop, "AddMenu"}, {35, k_Nop, "DrawStatus"},
    {36, k_Nop, "Parse"}, {37, k_Nop, "Said"}, {38, k_Nop, "Empty"}, {39, k_One, "HaveMouse"}, {40, k_SetCursor, "SetCursor"},
    {41, k_SaveGame, "SaveGame"}, {42, k_RestoreGame, "RestoreGame"}, {43, k_RestartGame, "RestartGame"}, {44, k_GameIsRestarting, "GameIsRestarting"},
    {45, k_DoSound, "DoSound"},
    {46, k_NewList, "NewList"}, {47, k_DisposeList, "DisposeList"}, {48, k_NewNode, "NewNode"}, {49, k_FirstNode, "FirstNode"},
    {50, k_LastNode, "LastNode"}, {51, k_EmptyList, "EmptyList"}, {52, k_NextNode, "NextNode"}, {53, k_PrevNode, "PrevNode"},
    {54, k_NodeValue, "NodeValue"}, {55, k_AddAfter, "AddAfter"}, {56, k_AddToFront, "AddToFront"}, {57, k_AddToEnd, "AddToEnd"},
    {58, k_FindKey, "FindKey"}, {59, k_DeleteKey, "DeleteKey"},
    {60, k_Random, "Random"}, {61, k_Abs, "Abs"}, {62, k_Sqrt, "Sqrt"}, {63, k_GetAngle, "GetAngle"}, {64, k_GetDistance, "GetDistance"},
    {65, k_Wait, "Wait"}, {66, k_GetTime, "GetTime"},
    {67, k_StrEnd, "StrEnd"}, {68, k_StrCat, "StrCat"}, {69, k_StrCmp, "StrCmp"}, {70, k_StrLen, "StrLen"}, {71, k_StrCpy, "StrCpy"},
    {72, k_Format, "Format"}, {73, k_GetFarText, "GetFarText"}, {74, k_ReadNumber, "ReadNumber"},
    {75, k_BaseSetter, "BaseSetter"}, {76, k_DirLoop, "DirLoop"}, {77, k_CantBeHere, "CantBeHere"}, {78, k_OnControl, "OnControl"},
    {79, k_InitBresen, "InitBresen"}, {80, k_DoBresen, "DoBresen"}, {81, k_Platform, "Platform"}, {82, k_SetJump, "SetJump"},
    {83, k_Nop, "SetDebug"}, {84, k_Nop, "InspectObj"}, {85, k_Nop, "ShowSends"}, {86, k_Nop, "ShowObjs"}, {87, k_Nop, "ShowFree"},
    {88, k_MemoryInfo, "MemoryInfo"}, {89, k_Nop, "StackUsage"}, {90, k_Nop, "Profiler"}, {91, k_Nop, "GetMenu"}, {92, k_Nop, "SetMenu"},
    {93, k_GetSaveFiles, "GetSaveFiles"}, {94, k_GetCWD, "GetCWD"}, {95, k_One, "CheckFreeSpace"}, {96, k_One, "ValidPath"},
    {97, k_CoordPri, "CoordPri"}, {98, k_StrAt, "StrAt"}, {99, k_DeviceInfo, "DeviceInfo"}, {100, k_GetSaveDir, "GetSaveDir"},
    {101, k_CheckSaveGame, "CheckSaveGame"}, {102, k_ShakeScreen, "ShakeScreen"}, {103, k_Nop, "FlushResources"},
    {104, k_SinMult, "SinMult"}, {105, k_CosMult, "CosMult"}, {106, k_SinDiv, "SinDiv"}, {107, k_CosDiv, "CosDiv"},
    {108, k_Graph, "Graph"}, {109, k_Nop, "Joystick"}, {110, k_Nop, "ShiftScreen"}, {111, k_Palette, "Palette"},
    {112, k_MemorySegment, "MemorySegment"}, {113, k_PalVary, "PalVary"}, {114, k_Memory, "Memory"}, {115, k_Nop, "ListOps"},
    {116, k_FileIO, "FileIO"}, {117, k_DoAudio, "DoAudio"}, {118, k_DoSync, "DoSync"}, {119, k_AvoidPath, "AvoidPath"},
    {120, k_Sort, "Sort"}, {121, k_ATan, "ATan"}, {122, k_Nop, "Lock"}, {123, k_StrSplit, "StrSplit"},
    {124, k_Message, "Message"}, {125, k_IsItSkip, "IsItSkip"}, {126, k_MergePoly, "MergePoly"}, {127, k_ResCheck, "ResCheck"},
    {128, k_Nop, "AssertPalette"}, {129, k_TextColors, "TextColors"}, {130, k_TextFonts, "TextFonts"},
    {131, k_Nop, "Record"}, {132, k_Nop, "PlayBack"}, {133, k_ShowMovie, "ShowMovie"}, {134, k_Nop, "SetVideoMode"},
    {135, k_Nop, "SetQuitStr"}, {136, k_Nop, "DbugStr"},
    {144, k_HaveSaves, "HaveSaves"}, {145, k_SaveDefaultName, "SaveDefaultName"}
};

#define KMAX 160
static KernelFn s_kfn[KMAX];
static const char *s_kname[KMAX];

void kernel_init(void)
{
    int i;
    for (i = 0; i < (int)(sizeof(s_ktab) / sizeof(s_ktab[0])); i++) {
        s_kfn[s_ktab[i].n] = s_ktab[i].fn;
        s_kname[s_ktab[i].n] = s_ktab[i].name;
    }
    s_lastWait = plat_ticks();
    snd_init();
}

const char *kernel_name(int n) { return (n >= 0 && n < KMAX && s_kname[n]) ? s_kname[n] : "?"; }

#ifdef TDO
extern volatile int g_act;
#define ACT(v) g_act = (v)
#else
#define ACT(v)
#endif
u16 kernel_call(int n, int argc, u16 *argv)
{
#ifdef TDO
    plat_audio_poll();   /* keep streamed music fed while scripts are busy */
#endif
    if (n < 0 || n >= KMAX || !s_kfn[n]) {
        plat_log("unimplemented kernel %d\n", n);
        vm_backtrace();
        return 0;
    }
    if (g_kernelTrace) {
        int i;
        u16 r;
        plat_log("k %s(", s_kname[n]);
        for (i = 0; i < argc && i < 10; i++) plat_log("%s%04x", i ? "," : "", argv[i]);
        plat_log(")");
        for (i = 0; i < argc && i < 10; i++)
            if (argv[i] >= 0x400 && argv[i] < 0xFFF0 && !vm_is_object(argv[i]) && g_heap[argv[i]] >= 32 && g_heap[argv[i]] < 127 && g_heap[argv[i] + 1] >= 32 && g_heap[argv[i] + 1] < 127)
                plat_log(" [%d]=\"%.40s\"", i, HSTR(argv[i]));
        r = s_kfn[n](argc, argv);
        plat_log(" -> %04x\n", r);
        return r;
    }
    {
        u16 r;
#if defined(TDO) && defined(AUTOTEST)
        { extern u32 g_kc[4]; g_kc[2]++; if (n == 28) g_kc[0]++; else if (n == 111 && argc && argv[0] == 6) g_kc[1]++;   /* test: palette cycles (Wait no longer counted) */ }
#endif
        ACT(n);
        r = s_kfn[n](argc, argv);
        ACT(255);
        return r;
    }
}
