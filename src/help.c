/* Guidebook help: the 3DO version has no printed "Guidebook to the Land of
   the Green Isles", which KQ6 needs in three places.  Pressing L (the left
   shoulder button; R speeds up the pointer) toggles an overlay that shows, from the game's own data, what the book
   would have told the player:

   - Cliffs of Logic (rooms 300, 320): on the open cliff puzzle, each correct
     glyph is numbered in the order to press it ('*' = any order, 'X' = a
     stone that drops you).
   - Catacombs tile floor (room 410): the safe tiles are numbered in order.
   - Catacombs maze (room 400): a map of the labyrinth with Alexander's
     position and the side rooms (X marks the deadly ones).

   The cliff and tile hints show by themselves whenever a puzzle is open
   (L hides them, and brings them back); elsewhere L toggles the maze
   map, or a note that there is no help here.

   help_update() runs from GetEvent and collects the marks; help_render()
   draws them over a copy of the frame just before it is shown. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "vm.h"

extern u8 g_palette[256 * 3];
extern int g_curRoom;
extern Port *g_picPort;

int g_helpOn;               /* the overlay is drawn */
int g_helpDirty;            /* what it shows changed: redraw the whole screen once */
volatile int g_helpToggle;  /* L button */
static int s_userOn, s_hideMarks;
static int s_tipShown;     /* the maze tip has been shown this session */
static u32 s_tipUntil;     /* ...and stays up until this tick */
static int s_tipPending;   /* waiting to be drawn the first time (the clock starts then) */
static u32 s_sig;

#define MAXMARK 40
typedef struct { s16 x, y; char txt[4]; u8 kind; } Mark;   /* kind 0 step, 1 any, 2 danger */
static Mark s_mark[MAXMARK];
static int s_nmark, s_map, s_mapCur, s_ctx, s_built;
static u32 s_lastBuild;

/* ---- maze data, from LBRoom (script 400) ---- */
static const u8 s_mzN[] = {19,22,35,38,51,67,85,87,97,99,101,103,113,115,117,146,149,161,163,165,168,177,179,184,193,197,200,209,213,216,226,228,230,243};
static const u8 s_mzW[] = {3,7,20,21,22,39,66,67,68,69,82,83,86,87,113,114,115,116,117,146,147,148,149,150,151,152,177,178,179,180,184,210,213,214,215,216,227,228};
static const u8 s_mzE[] = {2,6,19,20,21,38,65,66,67,68,81,82,85,86,112,113,114,115,116,145,146,147,148,149,150,151,176,177,178,179,183,209,212,213,214,215,226,227};
static const u8 s_mzS[] = {3,6,19,22,35,51,69,71,81,83,85,87,97,99,101,117,130,133,145,147,149,152,161,163,168,177,184,193,197,200,210,212,214,227};
/* side rooms: the cell they open from, a letter, deadly? */
static const struct { u8 cell; char c; u8 deadly; const char *what; } s_mzRoom[] = {
    {1, 'C', 0, "C coin"}, {7, 'X', 1, 0}, {20, 'X', 1, 0}, {51, 'S', 0, "S shield"}, {66, 'G', 0, "G genie"},
    {68, 'T', 0, "T tiles"}, {71, 'K', 0, "K skull"}, {117, 'D', 0, "D door"}, {152, 'X', 1, 0},
    {180, 'H', 0, "H hole"}, {181, 'P', 0, "P tapestry"}, {182, 'M', 1, "M minotaur"}};

static int in_list(const u8 *l, int n, int v) { int i; for (i = 0; i < n; i++) if (l[i] == v) return 1; return 0; }
#define INL(a, v) in_list(a, (int)sizeof(a), v)

static u16 find_obj(const char *name)
{
    u32 a;
    for (a = 0x400; a < 0xFFE0; a += 2)
        if (vm_is_object((u16)a) && !strcmp(vm_obj_name((u16)a), name)) return (u16)a;
    return 0;
}

static void add_mark(int x, int y, const char *t, int kind)
{
    Mark *m;
    if (s_nmark >= MAXMARK) return;
    m = &s_mark[s_nmark++];
    m->x = (s16)x; m->y = (s16)y; m->kind = (u8)kind;
    strncpy(m->txt, t, 3); m->txt[3] = 0;
#ifndef TDO
    if (getenv("HELPLOG")) fprintf(stderr, "MARK %s %d %d\n", m->txt, x, y);
#endif
}

static void build_cliff(void)
{
    static int sel[10] = { -2 };
    u16 room = HR(vm_globals() + 2 * 2), ins;
    int i, n, stride;
    u16 top, left, right, bot, val, kill;
    if (sel[0] == -2) {
        sel[0] = vm_find_selector("inset"); sel[1] = vm_find_selector("buttTop"); sel[2] = vm_find_selector("buttLeft");
        sel[3] = vm_find_selector("buttRight"); sel[4] = vm_find_selector("buttBottom"); sel[5] = vm_find_selector("buttVal");
        sel[6] = vm_find_selector("buttKill");
    }
    /* the open puzzle is a View in the cast (global 5) carrying the button tables */
    ins = 0;
    {
        u16 cast = HR(vm_globals() + 5 * 2), l, n;
        int el = vm_find_selector("elements");
        l = (vm_is_object(cast) && el >= 0) ? vm_get_prop(cast, el) : 0;
        for (n = l ? HR(l) : 0; n && !ins; n = HR(n + 2)) {
            u16 o = HR(n + 6);
            if (vm_is_object(o) && vm_prop_index(o, sel[5]) >= 0) ins = o;
        }
    }
    (void)room;
    if (!vm_is_object(ins) || vm_prop_index(ins, sel[5]) < 0) return;
    top = vm_get_prop(ins, sel[1]); left = vm_get_prop(ins, sel[2]); right = vm_get_prop(ins, sel[3]);
    bot = vm_get_prop(ins, sel[4]); val = vm_get_prop(ins, sel[5]); kill = vm_get_prop(ins, sel[6]);
    if (!top || !left || !val) return;
    /* the tables lie one after another: their spacing is the button count */
    stride = 0;
    {
        int d[3], k;
        d[0] = (int)left - (int)top; d[1] = (int)bot - (int)top; d[2] = (int)right - (int)top;
        for (k = 0; k < 3; k++) { int v = d[k] < 0 ? -d[k] : d[k]; if (v && (!stride || v < stride)) stride = v; }
    }
    n = stride / 2;
    if (n <= 0 || n > 32) n = 28;
    for (i = 0; i < n; i++) {
        s16 v = (s16)HR(val + i * 2), k = kill ? (s16)HR(kill + i * 2) : 0;
        int l = (s16)HR(left + i * 2), t = (s16)HR(top + i * 2), r = (s16)HR(right + i * 2), b = (s16)HR(bot + i * 2);
        int cx = (l + r) / 2 + g_picPort->left, cy = (t + b) / 2 + g_picPort->top;
        char s[4];
        if (k) add_mark(cx, cy, "X", 2);
        else if (v == -1) add_mark(cx, cy, "*", 1);
        else if (v > 0) { sprintf(s, "%d", v); add_mark(cx, cy, s, 0); }
    }
}

static void build_tiles(void)
{
    int tc = vm_find_selector("tileCheck");
    u32 a;
    if (tc < 0) return;
    for (a = 0x400; a < 0xFFE0; a += 2) {
        s16 v;
        if (!vm_is_object((u16)a) || vm_prop_index((u16)a, tc) < 0) continue;
        v = (s16)vm_get_prop((u16)a, tc);
        if (v > 0) {
            char s[4];
            sprintf(s, "%d", v - 1);   /* the path's tiles are 2..10: show them as steps 1..9 */
            add_mark((s16)vm_get_prop((u16)a, vm_find_selector("x")) + g_picPort->left,
                     (s16)vm_get_prop((u16)a, vm_find_selector("y")) + g_picPort->top - 4, s, 0);
        }
    }
}

static void build_maze(void)
{
    u16 lab = vm_script_export(30, 0);
    int lc = vm_find_selector("labCoords");
    s_map = 1;
    s_mapCur = (vm_is_object(lab) && lc >= 0 && vm_prop_index(lab, lc) >= 0) ? (s16)vm_get_prop(lab, lc) : -1;
}

#define TIP_UP() (s_tipPending || (s_tipUntil && (s32)(s_tipUntil - plat_ticks()) > 0))

void help_update(void)
{
    int on, i;
    u32 sig;
    if (g_helpToggle) {
        g_helpToggle = 0;
        s_tipUntil = 0; s_tipPending = 0; s_tipShown = 1;  /* they know the buttons: no tip */
        if (s_nmark && !s_map) s_hideMarks = !s_hideMarks;   /* on a puzzle: hide / show its hints */
        else s_userOn = !s_userOn;                         /* elsewhere: maze map or "no help" note */
        s_built = 0;
    }
    if (!(s_built && s_ctx == g_curRoom && plat_ticks() - s_lastBuild < 30)) {
        s_nmark = 0; s_map = 0; s_ctx = g_curRoom; s_built = 1; s_lastBuild = plat_ticks();
        if (g_curRoom == 300 || g_curRoom == 320) build_cliff();
        else if (g_curRoom == 410) build_tiles();
        else if (g_curRoom == 400 && s_userOn) build_maze();
    }
    /* nothing in the game says L shows a map: tell the player once, the
       first time they reach the catacombs maze */
    if (g_curRoom == 400 && !s_tipShown) { s_tipShown = 1; s_tipPending = 1; }
    if (g_curRoom != 400) { s_tipUntil = 0; s_tipPending = 0; }
    on = (s_nmark ? !s_hideMarks : s_userOn) || TIP_UP();
    sig = (u32)TIP_UP() * 104729u + (u32)on * 7919u + (u32)s_map * 31u + (u32)(s_mapCur + 1) * 131u + (u32)s_nmark;
    for (i = 0; i < s_nmark; i++)
        sig = sig * 33u + (u32)s_mark[i].x * 7u + (u32)s_mark[i].y + (u32)(u8)s_mark[i].txt[0] * 101u + s_mark[i].kind;
    if (sig != s_sig) { s_sig = sig; g_helpDirty = 1; }
    g_helpOn = on;
}

/* ---- drawing ---- */
static const u8 s_font[][5] = {   /* 3x5: rows top..bottom, bits 2..0 = left..right */
    {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},{7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7},
};
static const char *s_alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZ*+";
static const u8 s_afont[][5] = {
    {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6},{7,4,6,4,7},{7,4,6,4,4},{3,4,5,5,3},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,2},
    {5,5,6,5,5},{4,4,4,4,7},{5,7,7,5,5},{6,5,5,5,5},{2,5,5,5,2},{6,5,6,4,4},{2,5,5,6,3},{6,5,6,5,5},{3,4,2,1,6},{7,2,2,2,2},
    {5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},{5,5,2,2,2},{7,1,2,4,7},{0,5,2,5,0},{0,2,7,2,0},
};
static u8 s_white, s_black, s_yellow, s_red, s_grey, s_dark;

static u8 nearest(int r, int g, int b)
{
    int i, best = 0, bd = 1 << 30;
    for (i = 0; i < 256; i++) {
        int dr = g_palette[i * 3] - r, dg = g_palette[i * 3 + 1] - g, db = g_palette[i * 3 + 2] - b;
        int d = dr * dr + dg * dg + db * db;
        if (d < bd) { bd = d; best = i; }
    }
    return (u8)best;
}

static void px(u8 *f, int x, int y, u8 c) { if (x >= 0 && y >= 0 && x < SCREEN_W && y < SCREEN_H) f[y * SCREEN_W + x] = c; }
static void box(u8 *f, int x0, int y0, int x1, int y1, u8 c) { int x, y; for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) px(f, x, y, c); }

static void glyph(u8 *f, int x, int y, char ch, u8 c, int scale)
{
    const u8 *g = NULL;
    int r, k, sx, sy;
    if (ch >= '0' && ch <= '9') g = s_font[ch - '0'];
    else if (ch >= 'a' && ch <= 'z') g = s_afont[ch - 'a'];
    else { const char *p = strchr(s_alpha, ch); if (p && ch) g = s_afont[p - s_alpha]; }
    if (!g) return;
    for (r = 0; r < 5; r++) for (k = 0; k < 3; k++)
        if (g[r] & (4 >> k)) for (sy = 0; sy < scale; sy++) for (sx = 0; sx < scale; sx++) px(f, x + k * scale + sx, y + r * scale + sy, c);
}

static void text(u8 *f, int x, int y, const char *s, u8 c, int scale)
{
    for (; *s; s++, x += 4 * scale) if (*s != ' ') glyph(f, x, y, *s, c, scale);
}

static void draw_map(u8 *f)
{
    const int P = 9, X0 = 88, Y0 = 18;
    int cell, i;
    box(f, X0 - 6, Y0 - 6, X0 + 16 * P + 6, Y0 + 16 * P + 30, s_black);
    for (cell = 0; cell < 256; cell++) {
        int cx = X0 + (cell % 16) * P, cy = Y0 + (cell / 16) * P;
        int n = INL(s_mzN, cell), s = INL(s_mzS, cell), e = INL(s_mzE, cell), w = INL(s_mzW, cell);
        u8 c;
        if (!(n || s || e || w)) continue;
        c = cell == s_mapCur ? s_yellow : s_grey;
        box(f, cx + 2, cy + 2, cx + P - 1, cy + P - 1, c);
        if (n) box(f, cx + 4, cy, cx + P - 3, cy + 2, s_grey);
        if (s) box(f, cx + 4, cy + P - 1, cx + P - 3, cy + P + 1, s_grey);
        if (w) box(f, cx, cy + 4, cx + 2, cy + P - 3, s_grey);
        if (e) box(f, cx + P - 1, cy + 4, cx + P + 1, cy + P - 3, s_grey);
    }
    for (i = 0; i < (int)(sizeof(s_mzRoom) / sizeof(s_mzRoom[0])); i++) {
        int cell = s_mzRoom[i].cell, cx = X0 + (cell % 16) * P, cy = Y0 + (cell / 16) * P;
        char t[2]; t[0] = s_mzRoom[i].c; t[1] = 0;
        box(f, cx + 2, cy + 2, cx + P - 1, cy + P - 1, s_mzRoom[i].deadly ? s_red : s_dark);
        text(f, cx + 3, cy + 2, t, s_white, 1);
    }
    text(f, X0 - 2, Y0 + 16 * P + 2, "YOU=YELLOW X=DEATH M=MINOTAUR", s_white, 1);
    text(f, X0 - 2, Y0 + 16 * P + 9, "T TILES  S SHIELD  K SKULL  D DOOR", s_white, 1);
    text(f, X0 - 2, Y0 + 16 * P + 16, "H HOLE P TAPESTRY C COIN G GENIE", s_white, 1);
}

/* draw the help over f (a copy of the frame); returns 0 when nothing to show */
int help_render(u8 *f)
{
    int i;
    if (!g_helpOn) return 0;
    s_white = nearest(255, 255, 255); s_black = nearest(0, 0, 0); s_yellow = nearest(255, 255, 0);
    s_red = nearest(200, 0, 0); s_grey = nearest(150, 150, 150); s_dark = nearest(60, 60, 90);
    if (s_tipPending) { s_tipPending = 0; s_tipUntil = plat_ticks() + 420; }   /* 7 s from when it is first seen */
    if (TIP_UP() && !s_map) {
        box(f, 71, 23, 249, 65, s_white);
        box(f, 72, 24, 248, 64, s_black);
        text(f, 88, 30, "PRESS THE L BUTTON", s_yellow, 2);
        text(f, 80, 48, "TO SHOW THE MAZE MAP", s_yellow, 2);
    }
    if (s_map) { draw_map(f); return 1; }
    if (!s_nmark || s_hideMarks) {
        if (s_userOn) {
            box(f, 60, 4, 260, 16, s_black);
            text(f, 64, 6, "NO GUIDEBOOK HELP HERE", s_white, 2);
        }
        return 1;
    }
    for (i = 0; i < s_nmark; i++) {
        Mark *m = &s_mark[i];
        int w = (int)strlen(m->txt) * 8 + 2;
        u8 bg = m->kind == 2 ? s_red : m->kind == 1 ? s_dark : s_black;
        box(f, m->x - w / 2 - 1, m->y - 7, m->x + w / 2 + 1, m->y + 6, s_white);
        box(f, m->x - w / 2, m->y - 6, m->x + w / 2, m->y + 5, bg);
        text(f, m->x - w / 2 + 2, m->y - 5, m->txt, m->kind == 0 ? s_yellow : s_white, 2);
    }
    return 1;
}
