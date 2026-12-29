/* SCI1.1 kernel calls: Message, DoAudio,
   DoSync, TextColors/TextFonts, PalVary, MergePoly. */
#include <string.h>
#include <stdio.h>
#include "vm.h"

#define ARG(i) ((i) < argc ? argv[i] : 0)

/* ======================= Message ======================= */

typedef struct { u8 noun, verb, cond, seq; } Tuple;
#define MSG_STACK 10
typedef struct { int module; int n; Tuple t[MSG_STACK]; } CursorStack;

static CursorStack s_cur, s_saved[4];
static int s_nsaved;
static int s_lastModule;
static Tuple s_last;

typedef struct { const char *str; int talker; Tuple ref; } MsgRec;

static int find_record(int module, const Tuple *t, MsgRec *rec)
{
    Res *r = res_get(RES_MESSAGE, module);
    const u8 *d, *p;
    u16 n, i;
    if (!r || r->size < 10) return 0;
    d = r->data;
    n = LE16(d + 8);
    p = d + 10;
    for (i = 0; i < n; i++, p += 11) {
        if (p + 11 > d + r->size) break;
        if (p[0] == t->noun && p[1] == t->verb && p[2] == t->cond && p[3] == t->seq) {
            u16 so = LE16(p + 5);
            rec->talker = p[4];
            rec->str = so < r->size ? (const char *)d + so : "";
            rec->ref.noun = p[7]; rec->ref.verb = p[8]; rec->ref.cond = p[9]; rec->ref.seq = 1;
            return 1;
        }
    }
    return 0;
}

static int get_record(CursorStack *st, int recurse, MsgRec *rec)
{
    for (;;) {
        Tuple *t = &st->t[st->n - 1];
        if (!find_record(st->module, t, rec)) {
            if (recurse && st->n > 1) { st->n--; continue; }
            return 0;
        }
        if (recurse && (rec->ref.noun || rec->ref.verb || rec->ref.cond)) {
            t->seq++;
            if (st->n < MSG_STACK) st->t[st->n++] = rec->ref;
            continue;
        }
        return 1;
    }
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* escapes (\xx hex, \c literal) and stage directions "(LOUDLY)" dropped */
static int process_string(const char *s, char *out, int max)
{
    int o = 0, i = 0, len = (int)strlen(s);
    while (i < len && o < max - 1) {
        if (s[i] == '\\' && i + 2 < len + 1) {
            int h1 = i + 1 < len ? hexval((u8)s[i + 1]) : -1, h2 = i + 2 < len ? hexval((u8)s[i + 2]) : -1;
            if (h1 >= 0 && h2 >= 0) { out[o++] = (char)(h1 * 16 + h2); i += 3; continue; }
            if (i + 1 < len) { out[o++] = s[i + 1]; i += 2; continue; }
        }
        if (s[i] == '(') {
            int j, stage = 0;
            for (j = i + 1; j < len; j++) {
                if (s[j] == ')') { stage = 1; break; }
                if ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= '0' && s[j] <= '9')) break;
            }
            if (stage) {
                i = j + 1;
                while (i < len && (s[i] == '\n' || s[i] == '\r' || s[i] == ' ')) i++;
                continue;
            }
        }
        out[o++] = s[i++];
    }
    out[o] = 0;
    return o;
}

static void cursor_init(CursorStack *st, int module, const Tuple *t)
{
    st->module = module;
    st->n = 1;
    st->t[0] = *t;
}

static u16 next_message(u16 buf)
{
    MsgRec rec;
    if (buf) {
        if (get_record(&s_cur, 1, &rec)) {
            char tmp[1024];
            process_string(rec.str, tmp, sizeof(tmp));
            strcpy(HSTR(buf), tmp);
            s_last = s_cur.t[s_cur.n - 1];
            s_lastModule = s_cur.module;
            s_cur.t[s_cur.n - 1].seq++;
            return (u16)rec.talker;
        } else {
            Tuple *t = &s_cur.t[s_cur.n - 1];
            sprintf(HSTR(buf), "Msg %d: %d %d %d %d not found", s_cur.module, t->noun, t->verb, t->cond, t->seq);
            return 0;
        }
    } else {
        CursorStack st = s_cur;
        if (get_record(&st, 1, &rec)) return (u16)rec.talker;
        return 0;
    }
}

#ifdef TDO
extern u32 g_vdbg[8];
#endif
u16 k_Message(int argc, u16 *argv)
{
    int func = ARG(0), module = argc >= 2 ? ARG(1) : 0;
    Tuple t;
    MsgRec rec;
    CursorStack st;
#ifdef TDO
    g_vdbg[5] += 0x1000;
#endif
    t.noun = (u8)ARG(2); t.verb = (u8)ARG(3); t.cond = (u8)ARG(4); t.seq = (u8)ARG(5);
    switch (func) {
    case 0: /* GET */
        cursor_init(&s_cur, module, &t);
        return next_message(argc == 7 ? ARG(6) : 0);
    case 1: /* NEXT */
        return next_message(argc == 2 ? ARG(1) : 0);
    case 2: /* SIZE */
        cursor_init(&st, module, &t);
        if (get_record(&st, 1, &rec)) {
            char tmp[1024];
            return (u16)(process_string(rec.str, tmp, sizeof(tmp)) + 1);
        }
        return 0;
    case 3: case 4: case 5: /* REFCOND / REFVERB / REFNOUN */
        cursor_init(&st, module, &t);
        if (get_record(&st, 0, &rec))
            return func == 3 ? rec.ref.cond : func == 4 ? rec.ref.verb : rec.ref.noun;
        return 0xFFFF;
    case 6: /* PUSH */
        if (s_nsaved < 4) s_saved[s_nsaved++] = s_cur;
        return 0;
    case 7: /* POP */
        if (s_nsaved > 0) s_cur = s_saved[--s_nsaved];
        return 0;
    case 8: /* LASTMESSAGE */
        if (argc > 1 && ARG(1) >= 0x400) {
            u16 b = ARG(1);
            HW(b, s_lastModule); HW(b + 2, s_last.noun); HW(b + 4, s_last.verb);
            HW(b + 6, s_last.cond); HW(b + 8, s_last.seq);
        }
        return 0;
    }
    return 0;
}

/* ======================= TextColors / TextFonts ======================= */
/* tables for the |c<n>| and |f<n>| codes inside text */
int g_textColors[16], g_textColorCount;
int g_textFonts[16], g_textFontCount;

u16 k_TextColors(int argc, u16 *argv)
{
    int i;
    g_textColorCount = argc > 16 ? 16 : argc;
    for (i = 0; i < g_textColorCount; i++) g_textColors[i] = argv[i] & 0xFF;
    return 0;
}

u16 k_TextFonts(int argc, u16 *argv)
{
    int i;
    g_textFontCount = argc > 16 ? 16 : argc;
    for (i = 0; i < g_textFontCount; i++) g_textFonts[i] = argv[i];
    return 0;
}

/* ======================= PalVary ======================= */
/* gradual fade from the current palette to a target palette resource */
static int s_pvTarget = -1, s_pvTicks, s_pvStep, s_pvStepStop, s_pvDir, s_pvPaused;
static u8 s_pvFrom[768], s_pvTo[768];
static u32 s_pvLast;

static void palvary_apply(void)
{
    int i;
    for (i = 0; i < 768; i++)
        g_palette[i] = (u8)(s_pvFrom[i] + ((int)s_pvTo[i] - (int)s_pvFrom[i]) * s_pvStep / 64);
    gfx_mark(0, 0, SCREEN_W, SCREEN_H);
}

/* called from Animate / Wait */
void palvary_tick(void)
{
    u32 now;
    if (s_pvTarget < 0 || s_pvPaused) return;
    now = plat_ticks();
    if (s_pvTicks <= 0) { s_pvStep = s_pvStepStop; palvary_apply(); return; }
    while (now - s_pvLast >= (u32)s_pvTicks) {
        s_pvLast += (u32)s_pvTicks;
        if (s_pvStep == s_pvStepStop) break;
        s_pvStep += s_pvDir;
        if ((s_pvDir > 0 && s_pvStep > s_pvStepStop) || (s_pvDir < 0 && s_pvStep < s_pvStepStop)) s_pvStep = s_pvStepStop;
        palvary_apply();
    }
}

static void load_target(int pal)
{
    Res *r = res_get(RES_PALETTE, pal);
    int i;
    memcpy(s_pvTo, g_palette, 768);
    if (!r || r->size < 260 + 1024) return;
    for (i = 0; i < 256; i++)
        if (r->data[260 + i * 4]) memcpy(s_pvTo + i * 3, r->data + 260 + i * 4 + 1, 3);
}

u16 k_PalVary(int argc, u16 *argv)
{
    switch (ARG(0)) {
    case 0: { /* init pal ticks [stepStop [direction]] */
        int stop = argc > 3 ? (s16)ARG(3) : 64;
        memcpy(s_pvFrom, g_palette, 768);
        s_pvTarget = ARG(1);
        load_target(s_pvTarget);
        s_pvTicks = argc > 2 ? (s16)ARG(2) : 0;
        s_pvStepStop = stop;
        s_pvDir = argc > 4 ? (s16)ARG(4) : 1;
        s_pvStep = 0;
        s_pvPaused = 0;
        s_pvLast = plat_ticks();
        if (s_pvTicks <= 0) { s_pvStep = stop; palvary_apply(); }
        return 1;
    }
    case 1: { /* reverse [ticks [stepStop [dir]]] */
        int stop = argc > 2 ? (s16)ARG(2) : 0;
        if (s_pvTarget < 0) return 0xFFFF;
        if (argc > 1) s_pvTicks = (s16)ARG(1);
        s_pvStepStop = stop;
        s_pvDir = s_pvStep > stop ? -1 : 1;
        s_pvLast = plat_ticks();
        if (s_pvTicks <= 0) { s_pvStep = stop; palvary_apply(); }
        return (u16)s_pvStep;
    }
    case 2: /* get current step */
        return s_pvTarget < 0 ? 0 : (u16)s_pvStep;
    case 3: /* deinit */
        s_pvTarget = -1;
        return 0;
    case 4: /* change target */
        if (s_pvTarget >= 0) { s_pvTarget = ARG(1); load_target(s_pvTarget); palvary_apply(); }
        return (u16)s_pvStep;
    case 5: /* change ticks */
        s_pvTicks = (s16)ARG(1);
        return 0;
    case 6: /* pause / resume */
        s_pvPaused = ARG(1) != 0;
        return 0;
    }
    return 0;
}

/* ======================= MergePoly ======================= */
/* (MergePoly polygon polygonList): SSCI merges the intersecting polygons
   for the path finder; returning the polygon unchanged keeps it usable */
u16 k_MergePoly(int argc, u16 *argv)
{
    return ARG(0);
}
