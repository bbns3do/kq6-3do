/* SCI1.1 bytecode virtual machine with a flat 64K heap, like the original. */
#include <string.h>
#include <stdio.h>
#ifndef TDO
#include <stdlib.h>
#endif
#include <setjmp.h>
#include "vm.h"

u8 *g_heap;
Selectors S;
int g_vmTrace;
unsigned long g_statOps, g_statSends, g_statPropScan, g_statMethScan;
int g_restarting;
int g_gameRestarting;

#define HEAP_START 0x0400
#define HEAP_END   0xFFF0
#define STACK_SIZE 0x1400

/* ======================= heap allocator ======================= */
/* block: [u16 size incl. 4-byte header][u16 used] data... */

static void heap_reset(void)
{
    memset(g_heap, 0, 0x10000);
    HW(HEAP_START, HEAP_END - HEAP_START);
    HW(HEAP_START + 2, 0);
}

u16 heap_alloc(u16 size)
{
    u16 p = HEAP_START, need = (u16)(((size + 1) & ~1) + 4);
    if (size == 0) need = 6;
    while (p < HEAP_END) {
        u16 bs = HR(p), used = HR(p + 2);
        if (bs == 0) break;
        if (!used && bs >= need) {
            if (bs - need >= 8) {
                HW(p + need, bs - need);
                HW(p + need + 2, 0);
                HW(p, need);
            }
            HW(p + 2, 1);
            memset(g_heap + p + 4, 0, HR(p) - 4);
            return (u16)(p + 4);
        }
        p = (u16)(p + bs);
    }
    plat_log("heap_alloc(%u) failed: free %u largest %u\n", size, heap_free_total(), heap_largest());
    vm_backtrace();
    plat_fatal("out of heap");
    return 0;
}

void heap_free(u16 a)
{
    u16 p, prev = 0;
    if (a < HEAP_START + 4 || a >= HEAP_END) return;
    a = (u16)(a - 4);
    if (!HR(a + 2)) return;
    HW(a + 2, 0);
    /* coalesce whole heap */
    p = HEAP_START;
    while (p < HEAP_END) {
        u16 bs = HR(p);
        if (bs == 0) break;
        if (prev && !HR(prev + 2) && !HR(p + 2)) {
            HW(prev, HR(prev) + bs);
        } else prev = p;
        p = (u16)(p + bs);
        if (p < (u16)(prev)) break;
    }
}

u16 heap_free_total(void)
{
    u16 p = HEAP_START;
    u32 t = 0;
    while (p < HEAP_END) {
        u16 bs = HR(p);
        if (!bs) break;
        if (!HR(p + 2)) t += bs - 4;
        p = (u16)(p + bs);
    }
    return (u16)(t > 0xFFFF ? 0xFFFF : t);
}

u16 heap_largest(void)
{
    u16 p = HEAP_START, m = 0;
    while (p < HEAP_END) {
        u16 bs = HR(p);
        if (!bs) break;
        if (!HR(p + 2) && bs - 4 > m) m = (u16)(bs - 4);
        p = (u16)(p + bs);
    }
    return m;
}

/* ======================= selectors / classes ======================= */

static char **s_selNames;
static int s_selCount;
static u16 s_classScript[256];
static u16 s_classAddr[256];
static int s_classCount;
static u16 class_noload(int n) { return (n >= 0 && n < 256) ? s_classAddr[n] : 0; }

int vm_find_selector(const char *name)
{
    int i;
    for (i = 0; i < s_selCount; i++)
        if (s_selNames[i] && !strcmp(s_selNames[i], name)) return i;
    return -1;
}

const char *vm_selector_name(int sel)
{
    if (sel >= 0 && sel < s_selCount && s_selNames[sel]) return s_selNames[sel];
    return "?";
}

static void load_selectors(void)
{
    Res *r = res_get(RES_VOCAB, 997);
    int i;
    if (!r) plat_fatal("no selector vocab");
    s_selCount = LE16(r->data) + 1;
    s_selNames = (char **)plat_alloc(sizeof(char *) * s_selCount);
    for (i = 0; i < s_selCount; i++) {
        u16 off = LE16(r->data + 2 + i * 2);
        int len = LE16(r->data + off);
        s_selNames[i] = (char *)plat_alloc(len + 1);
        memcpy(s_selNames[i], r->data + off + 2, len);
        s_selNames[i][len] = 0;
    }
    r = res_get(RES_VOCAB, 996);
    if (!r) plat_fatal("no class vocab");
    s_classCount = r->size / 4;
    if (s_classCount > 256) s_classCount = 256;
    for (i = 0; i < s_classCount; i++) s_classScript[i] = LE16(r->data + i * 4 + 2);
}

#define SEL(f, n) S.f = vm_find_selector(n)
static void resolve_selectors(void)
{
    SEL(species, "species"); SEL(superClass, "superClass"); SEL(info, "-info-"); SEL(name, "name");
    SEL(x, "x"); SEL(y, "y"); SEL(z, "z"); SEL(view, "view"); SEL(loop, "loop"); SEL(cel, "cel");
    SEL(priority, "priority"); SEL(signal, "signal"); SEL(palette, "palette");
    SEL(nsTop, "nsTop"); SEL(nsLeft, "nsLeft"); SEL(nsBottom, "nsBottom"); SEL(nsRight, "nsRight");
    SEL(lsTop, "lsTop"); SEL(lsLeft, "lsLeft"); SEL(lsBottom, "lsBottom"); SEL(lsRight, "lsRight");
    SEL(brTop, "brTop"); SEL(brLeft, "brLeft"); SEL(brBottom, "brBottom"); SEL(brRight, "brRight");
    SEL(underBits, "underBits"); SEL(illegalBits, "illegalBits"); SEL(xStep, "xStep"); SEL(yStep, "yStep");
    SEL(heading, "heading"); SEL(cycleSpeed, "cycleSpeed"); SEL(moveSpeed, "moveSpeed");
    SEL(doit, "doit"); SEL(del, "delete"); SEL(dispose, "dispose"); SEL(init, "init"); SEL(play, "play"); SEL(replay, "replay"); SEL(restore, "restore");
    SEL(handleEvent, "handleEvent"); SEL(cue, "cue");
    SEL(type, "type"); SEL(message, "message"); SEL(modifiers, "modifiers"); SEL(claimed, "claimed");
    SEL(number, "number"); SEL(vol, "vol"); SEL(loopSel, "loop"); SEL(handle, "handle"); SEL(min, "min");
    SEL(sec, "sec"); SEL(frame, "frame"); SEL(dataInc, "dataInc"); SEL(nodePtr, "nodePtr"); SEL(flags, "flags");
    SEL(client, "client"); SEL(dx, "dx"); SEL(dy, "dy"); SEL(b_moveCnt, "b-moveCnt"); SEL(b_i1, "b-i1");
    SEL(b_i2, "b-i2"); SEL(b_di, "b-di"); SEL(b_xAxis, "b-xAxis"); SEL(b_incr, "b-incr");
    SEL(xLast, "xLast"); SEL(yLast, "yLast"); SEL(completed, "completed");
    SEL(mover, "mover"); SEL(looper, "looper"); SEL(cycler, "cycler"); SEL(text, "text"); SEL(font, "font");
    SEL(size, "size"); SEL(mode, "mode"); SEL(state, "state"); SEL(value, "value"); SEL(max, "max");
    SEL(cursor, "cursor"); SEL(key, "key"); SEL(top, "top"); SEL(left, "left"); SEL(bottom, "bottom");
    SEL(right, "right"); SEL(elements, "elements"); SEL(mark, "mark"); SEL(back, "back"); SEL(color, "color");
    SEL(style, "style"); SEL(moveDone, "moveDone"); SEL(motionCue, "motionCue"); SEL(points, "points");
    SEL(edgeHit, "edgeHit"); SEL(prevSignal, "prevSignal"); SEL(data, "data");
    SEL(curEvent, "curEvent"); SEL(lastEvent, "lastEvent");
    S.lsl = -1;
}

/* ======================= scripts ======================= */
/* SCI1.1: a script is a hunk resource (code, exports, property/method
   dictionaries) plus a heap resource (locals, objects, strings) that is
   copied into the 64K heap.  Object layout (word index from the 0x1234
   magic, which is the object's address):
     0 -objID- 1 -size- 2 -propDict- 3 -methDict- 4 -classScript-
     5 species(-script-) 6 superClass(-super-) 7 -info- 8 name ...
   At load: -propDict- := address of the object's class (classes: itself),
   -classScript- := script number, species/superClass := class addresses. */

#define O_SIZE   2
#define O_PDICT  4
#define O_MDICT  6
#define O_CSCR   8
#define O_SPECIES 10
#define O_SUPER  12
#define O_INFO   14
#define O_NAME   16

#define MAX_SCLS 32
typedef struct {
    int num;
    u8  *buf;           /* hunk image (code lives here) */
    u32 size;
    const u8 *heapRes;  /* original heap resource (for save baselines) */
    u8  *heapCopy;
    u16 heapLen;
    u16 hbase, hsize;   /* heap copy */
    u16 locals, nlocals;
    u16 nexports;
    int ncls;
    u16 clsAddr[MAX_SCLS], clsDict[MAX_SCLS];
    int active;
    int pendingDispose;
} Script;

#define MAX_SCRIPTS 64
static Script s_scripts[MAX_SCRIPTS];
static u16 s_cacheGen = 1;   /* bumped whenever scripts load/unload */

static Script *script_find(int num)
{
    int i;
    for (i = 0; i < MAX_SCRIPTS; i++)
        if (s_scripts[i].buf && s_scripts[i].num == num) return &s_scripts[i];
    return NULL;
}

/* script whose heap portion contains a */
static Script *script_by_addr(u16 a)
{
    int i;
    for (i = 0; i < MAX_SCRIPTS; i++) {
        Script *s = &s_scripts[i];
        if (s->buf && a >= s->hbase && a < (u16)(s->hbase + s->hsize)) return s;
    }
    return NULL;
}

static u16 export_off(Script *sc, int idx) { return LE16(sc->buf + 8 + idx * 2); }

/* apply load-time fixups to a script's heap copy in g_heap: relocations,
   object pointers.  load = 1 also registers classes and may load superclass
   scripts; load = 0 rebuilds a save's baseline and never loads anything */
static void fixup_heap(Script *slot, int load)
{
    const u8 *h = slot->heapCopy;
    u16 base = slot->hbase, r = LE16(h), n, k, p;
    u16 objs[128];
    int nobj = 0, i;
    u16 (*cls)(int) = load ? vm_class : class_noload;
    if (r + 2 <= slot->heapLen) {
        n = LE16(h + r);
        for (k = 0; k < n && r + 4 + k * 2 <= slot->heapLen; k++) {
            u16 at = (u16)(base + LE16(h + r + 2 + k * 2));
            HW(at, HR(at) + base);
        }
    }
    p = (u16)(4 + LE16(h + 2) * 2);
    while (p + 4 <= slot->heapLen && LE16(h + p) == 0x1234 && nobj < 128) {
        u16 nv = LE16(h + p + 2);
        objs[nobj++] = (u16)(base + p);
        if (!nv) break;
        p = (u16)(p + nv * 2);
    }
    slot->ncls = 0;
    for (i = 0; i < nobj; i++) {
        u16 o = objs[i];
        HW(o + O_CSCR, slot->num);
        if (HR(o + O_INFO) & 0x8000) {
            u16 cn = HR(o + O_SPECIES);
            if (slot->ncls < MAX_SCLS) {
                slot->clsAddr[slot->ncls] = o;
                slot->clsDict[slot->ncls] = HR(o + O_PDICT);
                slot->ncls++;
            } else plat_fatal("script %d: too many classes", slot->num);
            if (load && cn < 256) s_classAddr[cn] = o;
            HW(o + O_SPECIES, o);
            HW(o + O_PDICT, o);
        }
    }
    for (i = 0; i < nobj; i++) {
        u16 o = objs[i], su = HR(o + O_SUPER);
        u16 sa = su == 0xFFFF ? 0 : cls(su);
        HW(o + O_SUPER, sa);
        if (!(HR(o + O_INFO) & 0x8000)) {
            HW(o + O_SPECIES, 0);
            HW(o + O_PDICT, sa);
        }
    }
}

static void script_setup(Script *slot, int num, u16 hbase)
{
    Res *r = res_get(RES_SCRIPT, num), *hr;
    if (!r) { plat_log("script %d not found\n", num); vm_backtrace(); plat_fatal("missing script %d", num); }
    memset(slot, 0, sizeof(*slot));
    slot->num = num;
    slot->size = r->size;
    slot->buf = (u8 *)plat_alloc(r->size + 2);
    memcpy(slot->buf, r->data, r->size);
    slot->buf[r->size] = 0; slot->buf[r->size + 1] = 0;
    slot->nexports = LE16(slot->buf + 6);
    hr = res_get(RES_HEAP, num);
    if (!hr) plat_fatal("missing heap %d", num);
    slot->heapLen = (u16)hr->size;
    slot->heapCopy = (u8 *)plat_alloc(hr->size);
    memcpy(slot->heapCopy, hr->data, hr->size);
    slot->hsize = (u16)((hr->size + 1) & ~1);
    slot->hbase = hbase;
    slot->locals = (u16)(hbase + 4);
    slot->nlocals = LE16(slot->heapCopy + 2);
}

static Script *script_load(int num)
{
    Script *sc = script_find(num), *slot = NULL;
    Res *hr;
    int i;
    if (sc) return sc;
    for (i = 0; i < MAX_SCRIPTS; i++) if (!s_scripts[i].buf) { slot = &s_scripts[i]; break; }
    if (!slot) plat_fatal("too many scripts");
    hr = res_get(RES_HEAP, num);
    if (!hr) { plat_log("heap %d not found\n", num); vm_backtrace(); plat_fatal("missing heap %d", num); }
    {
        u16 hb = heap_alloc((u16)((hr->size + 1) & ~1));
        script_setup(slot, num, hb);
    }
    memcpy(g_heap + slot->hbase, slot->heapCopy, slot->heapLen);
    fixup_heap(slot, 1);
    s_cacheGen++;
    if (g_vmTrace) plat_log("loaded script %d: heap %04x+%u code %lu (free %u)\n", num, slot->hbase, slot->hsize, (unsigned long)slot->size, heap_free_total());
    return slot;
}

static void script_free(Script *sc)
{
    int i;
    s_cacheGen++;
    for (i = 0; i < s_classCount; i++)
        if (s_classAddr[i] >= sc->hbase && s_classAddr[i] < (u16)(sc->hbase + sc->hsize)) s_classAddr[i] = 0;
    if (sc->hbase) heap_free(sc->hbase);
    plat_free(sc->buf);
    plat_free(sc->heapCopy);
    memset(sc, 0, sizeof(*sc));
}

void vm_dispose_script(int num)
{
    Script *sc = script_find(num);
    if (!sc || num == 0) return;
    if (sc->active) { sc->pendingDispose = 1; return; }
    script_free(sc);
}

u16 vm_class(int n)
{
    if (n < 0 || n >= s_classCount) { plat_log("bad class %d\n", n); return 0; }
    if (!s_classAddr[n]) {
        script_load(s_classScript[n]);
        if (!s_classAddr[n]) { plat_log("class %d not in script %d\n", n, s_classScript[n]); vm_backtrace(); }
    }
    return s_classAddr[n];
}

/* object export -> heap address */
u16 vm_script_export(int num, int idx)
{
    Script *sc = script_load(num);
    u16 e;
    if (idx < 0 || idx >= sc->nexports) { plat_log("bad export %d.%d\n", num, idx); return 0; }
    e = export_off(sc, idx);
    return e ? (u16)(sc->hbase + e) : 0;
}

u16 vm_script_locals(int num, u16 *n)
{
    Script *s = script_find(num);
    if (n) *n = s ? s->nlocals : 0;
    return s ? s->locals : 0;
}

u16 vm_globals(void)
{
    Script *s = script_find(0);
    return s ? s->locals : 0;
}

/* ======================= objects ======================= */

int vm_is_object(u16 a)
{
    if (a < HEAP_START || a >= HEAP_END - 18 || (a & 1)) return 0;
    return HR(a) == 0x1234;
}

#define INFO_CLASS 0x8000
#define INFO_CLONE 0x0001

/* the property-name dictionary of obj's class (in its script's hunk) */
static const u8 *var_dict(u16 obj, u16 *nvars)
{
    u16 c = HR(obj + O_PDICT);
    Script *sc;
    int i;
    *nvars = HR(obj + O_SIZE);
    sc = script_by_addr(c);
    if (!sc) return NULL;
    for (i = 0; i < sc->ncls; i++)
        if (sc->clsAddr[i] == c) {
            u16 cn = HR(c + O_SIZE);
            if (cn < *nvars) *nvars = cn;
            return sc->buf + sc->clsDict[i];
        }
    return NULL;
}

/* property index cache: (class, selector) -> index */
#define PCACHE 4096
typedef struct { u16 cls, sel, gen; s16 idx; } PEnt;
static PEnt s_pcache[PCACHE];

int vm_prop_index(u16 obj, int sel)
{
    u16 n, c, i, h;
    const u8 *d;
    PEnt *e;
    if (!vm_is_object(obj)) return -1;
    c = HR(obj + O_PDICT);
    h = (u16)((c ^ (sel * 0x9E5)) & (PCACHE - 1));
    e = &s_pcache[h];
    if (e->cls == c && e->sel == (u16)sel && e->gen == s_cacheGen) {
        if (e->idx < (s16)HR(obj + O_SIZE)) return e->idx;
        return -1;
    }
    d = var_dict(obj, &n);
    if (!d) return -1;
    g_statPropScan += n;
    e->cls = c; e->sel = (u16)sel; e->gen = s_cacheGen; e->idx = -1;
    for (i = 0; i < n; i++) if (LE16(d + i * 2) == (u16)sel) { e->idx = (s16)i; return i; }
    return -1;
}

u16 vm_get_prop(u16 obj, int sel)
{
    int i = vm_prop_index(obj, sel);
    if (i < 0) return 0;
    return HR(obj + i * 2);
}

void vm_set_prop(u16 obj, int sel, u16 v)
{
    int i = vm_prop_index(obj, sel);
    if (i >= 0) HW(obj + i * 2, v);
}

/* returns code offset and owning script, or 0 */
static u16 method_lookup_slow(u16 obj, int sel, Script **psc)
{
    int guard = 0;
    while (obj && guard++ < 64) {
        Script *sc = script_find(HR(obj + O_CSCR));
        const u8 *mt;
        u16 cnt, i;
        if (!sc) return 0;
        mt = sc->buf + HR(obj + O_MDICT);
        cnt = LE16(mt);
        g_statMethScan += cnt;
        for (i = 0; i < cnt; i++)
            if (LE16(mt + 2 + i * 4) == (u16)sel) {
                *psc = sc;
                return LE16(mt + 4 + i * 4);
            }
        obj = HR(obj + O_SUPER);
        if (obj && !vm_is_object(obj)) break;
    }
    return 0;
}

/* method cache keyed by (object's script + method dictionary, its
   superclass, selector): clones share their parent's table */
#define MCACHE 512
typedef struct { u16 scr, md, super, sel, gen, off; Script *sc; } MEnt;
static MEnt s_mcache[MCACHE];

static u16 method_lookup(u16 obj, int sel, Script **psc)
{
    u16 scr = HR(obj + O_CSCR), md = HR(obj + O_MDICT), sup = HR(obj + O_SUPER), h, off;
    MEnt *e;
    h = (u16)(((md >> 1) ^ (scr * 31) ^ (sup * 7) ^ (sel * 0x9E5)) & (MCACHE - 1));
    e = &s_mcache[h];
    if (e->md == md && e->scr == scr && e->super == sup && e->sel == (u16)sel && e->gen == s_cacheGen) {
        *psc = e->sc;
        return e->off;
    }
    off = method_lookup_slow(obj, sel, psc);
    e->md = md; e->scr = scr; e->super = sup; e->sel = (u16)sel; e->gen = s_cacheGen;
    e->off = off; e->sc = off ? *psc : NULL;
    return off;
}

int vm_responds(u16 obj, int sel)
{
    Script *sc;
    if (!vm_is_object(obj)) return 0;
    return vm_prop_index(obj, sel) >= 0 || method_lookup(obj, sel, &sc) != 0;
}

const char *vm_obj_name(u16 obj)
{
    static char buf[16];
    u16 n;
    if (!vm_is_object(obj)) { sprintf(buf, "<%04x>", obj); return buf; }
    n = HR(obj + O_NAME);
    if (n && n >= HEAP_START) return HSTR(n);
    sprintf(buf, "obj%04x", obj);
    return buf;
}

u16 vm_clone(u16 obj)
{
    u16 nv, c;
    if (!vm_is_object(obj)) return 0;
    nv = HR(obj + O_SIZE);
    c = heap_alloc((u16)(nv * 2));
    memcpy(g_heap + c, g_heap + obj, nv * 2);
    if (HR(obj + O_INFO) & INFO_CLASS) HW(c + O_SUPER, obj);
    HW(c + O_SPECIES, c);
    HW(c + O_INFO, (HR(c + O_INFO) & ~INFO_CLASS) | INFO_CLONE);
    return c;
}

void vm_dispose_clone(u16 obj)
{
    if (!vm_is_object(obj)) return;
    if (!(HR(obj + O_INFO) & INFO_CLONE)) return;
    HW(obj, 0);
    heap_free(obj);
}

int vm_obj_nvars(u16 obj) { return vm_is_object(obj) ? HR(obj + O_SIZE) : 0; }

/* ======================= interpreter ======================= */

static u16 s_sp, s_stackBase;
static u16 s_acc, s_prev;
static int s_rest;
static jmp_buf s_restartJmp;

typedef struct { Script *sc; u16 self; int sel; const u8 *pc; } BT;
static BT s_bt[256];
static int s_btn;
static int s_curSel = -1;

void vm_backtrace(void)
{
    int i;
    plat_log("--- backtrace (depth %d) acc=%04x sp=%04x ---\n", s_btn, s_acc, s_sp);
    for (i = s_btn - 1; i >= 0 && i >= s_btn - 14; i--) {
        Script *sc = s_bt[i].sc;
        plat_log("  %s::%s  script %d +%04x\n", vm_obj_name(s_bt[i].self),
                 vm_selector_name(s_bt[i].sel), sc ? sc->num : -1,
                 sc ? (unsigned)(s_bt[i].pc - sc->buf) : 0);
    }
}

#define PUSH(v) do { HW(s_sp, (v)); s_sp += 2; } while (0)
#define POP()   (s_sp -= 2, HR(s_sp))

static u16 run(Script *sc, u16 off, u16 self, u16 params);


#ifndef TDO
static void watch_write(u16 obj, u16 off, u16 val)
{
    static int on = -1;
    u16 ego;
    if (on < 0) on = getenv("EGOWATCH") != NULL;
    if (!on) return;
    ego = HR(vm_globals());
    if (obj != ego || !vm_is_object(ego)) return;
    if (off == (u16)(vm_prop_index(ego, S.x) * 2) || off == (u16)(vm_prop_index(ego, S.y) * 2)) {
        fprintf(stderr, "EGOWRITE %s=%d (was %d) tick %lu\n", off == (u16)(vm_prop_index(ego, S.x) * 2) ? "x" : "y",
                (s16)val, (s16)HR(obj + off), (unsigned long)plat_ticks());
        vm_backtrace();
    }
}
#define WATCH(o, off, v) watch_write((o), (u16)(off), (u16)(v))
#else
#define WATCH(o, off, v)
#endif

/* ---- control panel sliders (Slider::select, script 934) ----
   While a slider is dragged the pointer stays on it; when the drag ends,
   pointer speed and volume are written to a small settings file. */
static int s_selSelect = -2, s_selYStep, s_selSLeft, s_selSRight, s_selMinY, s_selMaxY;
#define PREFS_FILE "KQ6PREFS"
static int s_prefPtr = -1, s_prefVol = -1;      /* last saved */

static int slider_prop(u16 obj, int sel)
{
    int ix = sel >= 0 ? vm_prop_index(obj, sel) : -1;
    return ix >= 0 ? (s16)HR(obj + ix * 2) : 0;
}

static void slider_begin(u16 obj)
{
    int ox = g_curPort ? g_curPort->left : 0, oy = g_curPort ? g_curPort->top : 0;
    int x = (slider_prop(obj, s_selSLeft) + slider_prop(obj, s_selSRight)) / 2;
    /* the thumb moves while the pointer is more than yStep beyond its top,
       so allow just past each end to reach the end values */
    int slack = slider_prop(obj, s_selYStep) + 1;
    plat_lock_pointer(x + ox, slider_prop(obj, s_selMinY) + oy - slack, slider_prop(obj, s_selMaxY) + oy + slack);
}

static void prefs_save(void)
{
    u8 b[6];
    b[0] = 'K'; b[1] = '6'; b[2] = 'P'; b[3] = 1;
    b[4] = (u8)plat_pointer_speed(0, 0); b[5] = (u8)snd_master();
    if (b[4] == s_prefPtr && b[5] == s_prefVol) return;
    if (plat_save_file(PREFS_FILE, b, 6)) { s_prefPtr = b[4]; s_prefVol = b[5]; }
}

static void prefs_load(void)
{
    u32 len = 0;
    u8 *b = plat_load_file(PREFS_FILE, &len);
    if (!b) return;
    if (len >= 6 && b[0] == 'K' && b[1] == '6' && b[2] == 'P' && b[3] == 1) {
        plat_pointer_speed(1, b[4]);
        snd_set_master(b[5]);
        s_prefPtr = b[4]; s_prefVol = b[5];
    }
    plat_free(b);
}

static void slider_end(void)
{
    plat_lock_pointer(-1, 0, 0);
    prefs_save();
}

static void do_send(u16 lookup, u16 self, u16 block, int words)
{
    u16 p = block, end = (u16)(block + words * 2);
    while (p < end) {
        int sel = HR(p);
        u16 argc = HR(p + 2);
        int idx;
        if (!vm_is_object(self)) {
            plat_log("send %s to non-object %04x\n", vm_selector_name(sel), self);
            vm_backtrace();
            s_acc = 0;
            p = (u16)(p + (argc + 2) * 2);
            continue;
        }
        g_statSends++;
#ifdef AUTOTEST
        { static int csSel = -2; extern u32 g_stLog[8]; extern int g_stN;
          if (csSel == -2) csSel = vm_find_selector("changeState");
          if (sel == csSel && argc) { g_stLog[g_stN & 7] = (plat_ticks() / 6) << 8 | (HR(p + 4) & 0xFF); g_stN++; } }
#endif
#ifndef TDO
        { extern u32 host_now(void); static int st = -1; if (st < 0) st = getenv("SENDTRACE") != NULL;
          if (st && (!getenv("SENDGREP") || strstr(vm_selector_name(sel), getenv("SENDGREP")))) { if (argc) plat_log("[%lu] send %s::%s(%d: %04x %04x)\n", (unsigned long)host_now(), vm_obj_name(self), vm_selector_name(sel), argc, HR(p + 4), argc > 1 ? HR(p + 6) : 0);
                    else plat_log("send %s::%s()\n", vm_obj_name(self), vm_selector_name(sel)); } }
#endif
        if (sel == MEMMGR_SEL && self == HR(vm_globals() + 2) && argc == 0) {   /* (theGame setPri:) from the control panel's MEMORY button */
            plat_memory_manager();
            kernel_full_redraw();
            p = (u16)(p + 4);
            continue;
        }
        if (sel == PTR_SPEED_SEL) {     /* control panel pointer-speed slider */
            s_acc = (u16)plat_pointer_speed(argc != 0, argc ? (s16)HR(p + 4) : 0);
            p = (u16)(p + (argc + 2) * 2);
            continue;
        }
        idx = vm_prop_index(self, sel);
        if (idx >= 0) {
            if (argc == 0) s_acc = HR(self + idx * 2);
            else { WATCH(self, idx * 2, HR(p + 4)); HW(self + idx * 2, HR(p + 4)); }
        } else {
            Script *msc = NULL;
            u16 m = method_lookup(lookup, sel, &msc);
            if (m) {
                int saveSel = s_curSel;
                s_curSel = sel;
                if (msc && msc->num == 934 && sel == s_selSelect) {
                    slider_begin(self);             /* control panel slider drag */
                    s_acc = run(msc, m, self, (u16)(p + 2));
                    slider_end();
                } else
                s_acc = run(msc, m, self, (u16)(p + 2));
                s_curSel = saveSel;
            } else {
                plat_log("%s does not respond to %s\n", vm_obj_name(self), vm_selector_name(sel));
                vm_backtrace();
            }
        }
        p = (u16)(p + (argc + 2) * 2);
    }
}


u16 vm_invoke(u16 obj, int sel, int argc, const u16 *args)
{
    u16 block = s_sp, saveAcc = s_acc;
    int i, saveRest = s_rest;
    u16 r;
    s_rest = 0;
    PUSH((u16)sel);
    PUSH((u16)argc);
    for (i = 0; i < argc; i++) PUSH(args[i]);
    do_send(obj, obj, block, argc + 2);
    s_sp = block;
    r = s_acc;
    s_acc = saveAcc;
    s_rest = saveRest;
    return r;
}

u16 vm_send0(u16 obj, int sel) { return vm_invoke(obj, sel, 0, NULL); }

/* call a script's exported procedure from C (like callb/calle) */
u16 vm_call_export(int scr, int idx, int argc, const u16 *args)
{
    u16 base = s_sp, saveAcc = s_acc, r;
    int i, saveRest = s_rest;
    Script *tsc = script_load(scr);
    if (idx >= tsc->nexports || !export_off(tsc, idx)) return 0;
    s_rest = 0;
    PUSH((u16)argc);
    for (i = 0; i < argc; i++) PUSH(args[i]);
    r = run(tsc, export_off(tsc, idx), 0, base);
    s_sp = base;
    s_acc = saveAcc;
    s_rest = saveRest;
    return r;
}
u16 vm_send1(u16 obj, int sel, u16 a) { return vm_invoke(obj, sel, 1, &a); }

static u16 call_kernel(int k, u16 base)
{
    u16 argv[64];
    int argc = HR(base), i;
    if (argc > 63) argc = 63;
    for (i = 0; i < argc; i++) argv[i] = HR(base + 2 + i * 2);
    return kernel_call(k, argc, argv);
}

#define RB()  (*pc++)
#define RW()  (pc += 2, (u16)(pc[-2] | (pc[-1] << 8)))
#define RV()  (bw ? (u16)RB() : RW())
#define RSV() (bw ? (u16)(s16)(s8)RB() : RW())

static u16 run(Script *sc, u16 off, u16 self, u16 params)
{
    const u8 *pc = sc->buf + off;
    u16 locals = sc->locals, globals = vm_globals(), temps = s_sp;
    u16 sp0 = s_sp;
    int depth;
    sc->active++;
#ifndef TDO
    { static char *top; static long maxd; char here; if (!top) top = &here;
      if (top - &here > maxd) { maxd = top - &here; if (getenv("STACKLOG")) fprintf(stderr, "stack %ld depth %d\n", maxd, s_btn); } }
#endif
    if (s_btn >= 256) { vm_backtrace(); plat_fatal("VM call depth overflow"); }
    depth = s_btn;
    s_bt[s_btn].sc = sc; s_bt[s_btn].self = self; s_bt[s_btn].sel = s_curSel; s_bt[s_btn].pc = pc;
    s_btn++;
    if (s_sp >= s_stackBase + STACK_SIZE - 64) { vm_backtrace(); plat_fatal("SCI stack overflow"); }

    for (;;) {
        u8 op = *pc++;
        int bw = op & 1;
        u16 a, b, t;
        if (!(++g_statOps & 1023)) plat_audio_poll();
        s_bt[depth].pc = pc - 1;
        if (g_vmTrace > 1) plat_log("  [%d:%04x] op %02x acc=%04x sp=%04x\n", sc->num, (unsigned)(pc - 1 - sc->buf), op >> 1, s_acc, s_sp);
        switch (op >> 1) {
        case 0x00: s_acc = (u16)~s_acc; break;
        case 0x01: s_acc = (u16)(POP() + s_acc); break;
        case 0x02: t = POP(); s_acc = (u16)(t - s_acc); break;
        case 0x03: t = POP(); s_acc = (u16)((s16)t * (s16)s_acc); break;
        case 0x04: { /* explicit sign extension: Norcroft turns (u16)((s16)a/(s16)b) into an UNSIGNED divide */
            int na, nb;
            t = POP();
            na = (int)(t ^ 0x8000) - 0x8000; nb = (int)(s_acc ^ 0x8000) - 0x8000;
            s_acc = nb ? (u16)(na / nb) : 0;
            break;
        }
        case 0x05: {
            s16 v = (s16)POP(), m = (s16)s_acc, r;
            if (m < 0) m = (s16)-m;
            if (m == 0) { s_acc = 0; break; }
            r = (s16)(v % m);
            if (r < 0) r = (s16)(r + m);
            s_acc = (u16)r;
            break;
        }
        case 0x06: t = POP(); s_acc = (u16)(t >> s_acc); break;
        case 0x07: t = POP(); s_acc = (u16)(t << s_acc); break;
        case 0x08: s_acc = (u16)(POP() ^ s_acc); break;
        case 0x09: s_acc = (u16)(POP() & s_acc); break;
        case 0x0a: s_acc = (u16)(POP() | s_acc); break;
        case 0x0b: s_acc = (u16)(-(s16)s_acc); break;
        case 0x0c: s_acc = (u16)(s_acc == 0); break;
        case 0x0d: s_prev = s_acc; s_acc = (u16)(POP() == s_prev); break;
        case 0x0e: s_prev = s_acc; s_acc = (u16)(POP() != s_prev); break;
        case 0x0f: s_prev = s_acc; s_acc = (u16)((s16)POP() > (s16)s_prev); break;
        case 0x10: s_prev = s_acc; s_acc = (u16)((s16)POP() >= (s16)s_prev); break;
        case 0x11: s_prev = s_acc; s_acc = (u16)((s16)POP() < (s16)s_prev); break;
        case 0x12: s_prev = s_acc; s_acc = (u16)((s16)POP() <= (s16)s_prev); break;
        case 0x13: s_prev = s_acc; s_acc = (u16)(POP() > s_prev); break;
        case 0x14: s_prev = s_acc; s_acc = (u16)(POP() >= s_prev); break;
        case 0x15: s_prev = s_acc; s_acc = (u16)(POP() < s_prev); break;
        case 0x16: s_prev = s_acc; s_acc = (u16)(POP() <= s_prev); break;
        case 0x17: a = RSV(); if (s_acc) pc += (s16)a; break;
        case 0x18: a = RSV(); if (!s_acc) pc += (s16)a; break;
        case 0x19: a = RSV(); pc += (s16)a; break;
        case 0x1a: s_acc = RSV(); break;
        case 0x1b: PUSH(s_acc); break;
        case 0x1c: a = RSV(); PUSH(a); break;
        case 0x1d: s_sp -= 2; break;
        case 0x1e: t = HR(s_sp - 2); PUSH(t); break;
        case 0x1f:
            a = RV();
            temps = s_sp;
            memset(g_heap + s_sp, 0, a * 2);
            s_sp = (u16)(s_sp + a * 2);
            break;
        case 0x20: { /* call */
            u16 base;
            int words;
            a = RSV(); b = RB();
            words = b / 2 + s_rest;
            base = (u16)(s_sp - (words + 1) * 2);
            HW(base, HR(base) + s_rest);
            s_rest = 0;
            s_acc = run(sc, (u16)((pc - sc->buf) + (s16)a), self, base);
            s_sp = base;
            break;
        }
        case 0x21: { /* callk */
            u16 base;
            int words;
            a = RV(); b = RB();
            words = b / 2 + s_rest;
            base = (u16)(s_sp - (words + 1) * 2);
            HW(base, HR(base) + s_rest);
            s_rest = 0;
            s_acc = call_kernel(a, base);
            s_sp = base;
            break;
        }
        case 0x22: case 0x23: { /* callb, calle */
            u16 base;
            int words, scr = 0;
            Script *tsc;
            if ((op >> 1) == 0x23) scr = RV();
            a = RV(); b = RB();
            words = b / 2 + s_rest;
            base = (u16)(s_sp - (words + 1) * 2);
            HW(base, HR(base) + s_rest);
            s_rest = 0;
            tsc = script_load(scr);
            if (a >= tsc->nexports || !export_off(tsc, a)) { vm_backtrace(); plat_fatal("bad export call %d.%d", scr, a); }
            s_acc = run(tsc, export_off(tsc, a), self, base);
            s_sp = base;
            break;
        }
        case 0x24: /* ret */
            s_btn = depth;
            sc->active--;
            if (sc->pendingDispose && sc->active == 0) script_free(sc);
            s_sp = sp0;
            return s_acc;
        case 0x25: { /* send */
            u16 base, obj = s_acc;
            int words;
            b = RB();
            words = b / 2 + s_rest;
            base = (u16)(s_sp - words * 2);
            if (s_rest) HW(base + 2, HR(base + 2) + s_rest);
            s_rest = 0;
            do_send(obj, obj, base, words);
            s_sp = base;
            break;
        }
        case 0x28: a = RV(); s_acc = vm_class(a); break;
        case 0x2a: { /* self */
            u16 base;
            int words;
            b = RB();
            words = b / 2 + s_rest;
            base = (u16)(s_sp - words * 2);
            if (s_rest) HW(base + 2, HR(base + 2) + s_rest);
            s_rest = 0;
            do_send(self, self, base, words);
            s_sp = base;
            break;
        }
        case 0x2b: { /* super */
            u16 base, cls;
            int words;
            a = RV(); b = RB();
            cls = vm_class(a);
            words = b / 2 + s_rest;
            base = (u16)(s_sp - words * 2);
            if (s_rest) HW(base + 2, HR(base + 2) + s_rest);
            s_rest = 0;
            do_send(cls, self, base, words);
            s_sp = base;
            break;
        }
        case 0x2c: { /* &rest */
            int i, argc = HR(params);
            a = RV();
            s_rest = argc - a + 1;
            if (s_rest < 0) s_rest = 0;
            for (i = a; i <= argc; i++) PUSH(HR(params + i * 2));
            break;
        }
        case 0x2d: { /* lea */
            int vt, vi;
            a = RV(); b = RV();
            vt = (a >> 1) & 3; vi = b;
            if (a & 0x10) vi += (s16)s_acc;
            switch (vt) {
            case 0: s_acc = (u16)(globals + vi * 2); break;
            case 1: s_acc = (u16)(locals + vi * 2); break;
            case 2: s_acc = (u16)(temps + vi * 2); break;
            default: s_acc = (u16)(params + vi * 2); break;
            }
            break;
        }
        case 0x2e: s_acc = self; break;
        case 0x30: PUSH(s_prev); break;
        case 0x31: a = RV(); s_acc = HR(self + a); break;
        case 0x32: a = RV(); WATCH(self, a, s_acc); HW(self + a, s_acc); break;
        case 0x33: a = RV(); PUSH(HR(self + a)); break;
        case 0x34: a = RV(); { u16 pv = POP(); WATCH(self, a, pv); HW(self + a, pv); } break;
        case 0x35: a = RV(); HW(self + a, HR(self + a) + 1); s_acc = HR(self + a); break;
        case 0x36: a = RV(); HW(self + a, HR(self + a) - 1); s_acc = HR(self + a); break;
        case 0x37: a = RV(); HW(self + a, HR(self + a) + 1); PUSH(HR(self + a)); break;
        case 0x38: a = RV(); HW(self + a, HR(self + a) - 1); PUSH(HR(self + a)); break;
        case 0x39: a = RV(); s_acc = (u16)(sc->hbase + a); break;
        case 0x3a: a = RV(); PUSH((u16)(sc->hbase + a)); break;
        case 0x3b: PUSH(0); break;
        case 0x3c: PUSH(1); break;
        case 0x3d: PUSH(2); break;
        case 0x3e: PUSH(self); break;
        default:
            if (op >= 0x80) {
                int o = op >> 1, vt = o & 3, idx, stack = o & 4, indexed = o & 8, kind = (o >> 4) & 3;
                u16 base, addr, v;
                a = RV();
                idx = a;
                switch (vt) {
                case 0: base = globals; break;
                case 1: base = locals; break;
                case 2: base = temps; break;
                default: base = params; break;
                }
                if (kind == 1) { /* store */
                    if (indexed) {
                        idx += (s16)s_acc;
                        addr = (u16)(base + idx * 2);
                        if (stack) HW(addr, POP());
                        else { s_acc = POP(); HW(addr, s_acc); }
                    } else {
                        addr = (u16)(base + idx * 2);
                        if (stack) HW(addr, POP());
                        else HW(addr, s_acc);
                    }
                    break;
                }
                if (indexed) idx += (s16)s_acc;
                addr = (u16)(base + idx * 2);
                v = HR(addr);
                if (kind == 2) { v++; HW(addr, v); }
                else if (kind == 3) { v--; HW(addr, v); }
                if (stack) PUSH(v); else s_acc = v;
                break;
            }
            plat_log("bad opcode %02x at %d:%04x\n", op, sc->num, (unsigned)(pc - 1 - sc->buf));
            vm_backtrace();
            plat_fatal("bad opcode");
        }
    }
}


/* ======================= save / restore ======================= */
/* A snapshot is the script table plus the heap, stored as the XOR of the
   heap against a baseline built from each loaded script's original heap
   blocks (reproducible from the resources).  Most of the result is zero, so
   a zero-run code shrinks it to a few KB. */

#define SNAP_MAGIC 0x4B36   /* "K6" */
#define SNAP_VER   1

/* zero-run coding: 0x00-0x7F n+1 literal bytes follow; 0x80-0xFE n-0x7F
   zeros; 0xFF lo hi: that many zeros */
u32 zrle_encode(const u8 *in, u32 n, u8 *out, u32 max)
{
    u32 i = 0, o = 0;
    while (i < n) {
        u32 z = 0;
        while (i + z < n && !in[i + z]) z++;
        if (z >= 3 || (z && i + z == n)) {
            i += z;
            while (z) {
                if (z > 127) {
                    u32 c = z > 0xFFFF ? 0xFFFF : z;
                    if (o + 3 > max) return 0;
                    out[o++] = 0xFF; out[o++] = (u8)c; out[o++] = (u8)(c >> 8);
                    z -= c;
                } else {
                    if (o + 1 > max) return 0;
                    out[o++] = (u8)(0x7F + z);
                    z = 0;
                }
            }
        } else {
            u32 s = i, len;
            /* literal run until 3 zeros in a row or 128 bytes */
            while (i < n && i - s < 128) {
                if (!in[i] && i + 2 < n && !in[i + 1] && !in[i + 2]) break;
                i++;
            }
            len = i - s;
            if (o + 1 + len > max) return 0;
            out[o++] = (u8)(len - 1);
            memcpy(out + o, in + s, len); o += len;
        }
    }
    return o;
}

u32 zrle_decode(const u8 *in, u32 n, u8 *out, u32 max)
{
    u32 i = 0, o = 0;
    while (i < n) {
        u8 c = in[i++];
        if (c < 0x80) {
            u32 len = (u32)c + 1;
            if (i + len > n || o + len > max) return 0;
            memcpy(out + o, in + i, len); i += len; o += len;
        } else {
            u32 z = c == 0xFF ? (i + 2 <= n ? (u32)(in[i] | (in[i + 1] << 8)) : 0) : (u32)(c - 0x7F);
            if (c == 0xFF) i += 2;
            if (o + z > max) return 0;
            memset(out + o, 0, z); o += z;
        }
    }
    return o;
}

static void build_baseline(u8 *base)
{
    int i;
    u8 *real = g_heap;
    memset(base, 0, 0x10000);
    for (i = 0; i < MAX_SCRIPTS; i++) {
        Script *sc = &s_scripts[i];
        if (!sc->buf) continue;
        memcpy(base + sc->hbase, sc->heapCopy, sc->heapLen);
    }
    g_heap = base;
    for (i = 0; i < MAX_SCRIPTS; i++)
        if (s_scripts[i].buf) fixup_heap(&s_scripts[i], 0);
    g_heap = real;
}

/* header: magic u16, ver u16, stackBase u16, nslots u16, then per slot
   idx u16, num u16, hbase u16; then u32 codedLen and the coded heap XOR */
/* the cel decode scratch (64KB, static) is only used while drawing, never
   during a save or restore, so the baseline shares it instead of taking
   another 64KB of heap */
static u8 *base_buf(void) { return gfx_cel_scratch(); }
#define plat_free_base(b) ((void)(b))

u32 vm_snapshot(u8 *out, u32 max)
{
    u8 *base = base_buf();
    u32 o = 8, n, i;
    int k, ns = 0;
    for (k = 0; k < MAX_SCRIPTS; k++) {
        Script *sc = &s_scripts[k];
        if (!sc->buf) continue;
        if (o + 6 > max) { plat_free_base(base); return 0; }
        out[o] = (u8)k; out[o + 1] = 0;
        out[o + 2] = (u8)sc->num; out[o + 3] = (u8)(sc->num >> 8);
        out[o + 4] = (u8)sc->hbase; out[o + 5] = (u8)(sc->hbase >> 8);
        o += 6; ns++;
    }
    out[0] = (u8)SNAP_MAGIC; out[1] = (u8)(SNAP_MAGIC >> 8);
    out[2] = SNAP_VER; out[3] = 0;
    out[4] = (u8)s_stackBase; out[5] = (u8)(s_stackBase >> 8);
    out[6] = (u8)ns; out[7] = 0;
    build_baseline(base);
    for (i = 0; i < 0x10000; i++) base[i] ^= g_heap[i];
    /* the VM stack is not part of the state (replay starts afresh), and
       neither is whatever is left in free blocks */
    memset(base + s_stackBase, 0, STACK_SIZE);
    {
        u16 p = HEAP_START;
        while (p < HEAP_END) {
            u16 bs = HR(p);
            if (bs < 4) break;
            if (!HR(p + 2)) memset(base + p + 4, 0, bs - 4);
            p = (u16)(p + bs);
        }
    }
#ifdef SNAPDEBUG
    { FILE *f = fopen("/tmp/snapxor.bin", "wb"); if (f) { fwrite(base, 1, 0x10000, f); fclose(f); }
      f = fopen("/tmp/snapheap.bin", "wb"); if (f) { fwrite(g_heap, 1, 0x10000, f); fclose(f); } }
#endif
    if (o + 4 > max) { plat_free_base(base); return 0; }
    n = zrle_encode(base, 0x10000, out + o + 4, max - o - 4);
    plat_free_base(base);
    if (!n) return 0;
    out[o] = (u8)n; out[o + 1] = (u8)(n >> 8); out[o + 2] = (u8)(n >> 16); out[o + 3] = (u8)(n >> 24);
    return o + 4 + n;
}

int vm_snapshot_valid(const u8 *d, u32 len)
{
    return len >= 12 && LE16(d) == SNAP_MAGIC && LE16(d + 2) == SNAP_VER;
}

/* load a script's code into slot idx with its heap copy at hbase, without
   touching the heap (whose contents come from the snapshot) */
static void script_attach(int idx, int num, u16 hbase)
{
    Script *slot = &s_scripts[idx];
    const u8 *h;
    u16 p;
    script_setup(slot, num, hbase);
    h = slot->heapCopy;
    p = (u16)(4 + LE16(h + 2) * 2);
    while (p + 16 <= slot->heapLen && LE16(h + p) == 0x1234) {
        u16 nv = LE16(h + p + 2);
        if (LE16(h + p + O_INFO) & 0x8000) {
            u16 cn = LE16(h + p + O_SPECIES);
            if (cn < 256) s_classAddr[cn] = (u16)(hbase + p);
        }
        if (!nv) break;
        p = (u16)(p + nv * 2);
    }
}

void vm_restore_snapshot(const u8 *d, u32 len)
{
    u8 *base;
    u32 o = 8, n, i;
    int k, ns = LE16(d + 6);
    for (k = 0; k < MAX_SCRIPTS; k++) if (s_scripts[k].buf) script_free(&s_scripts[k]);
    memset(s_scripts, 0, sizeof(s_scripts));
    memset(s_classAddr, 0, sizeof(s_classAddr));
    s_stackBase = LE16(d + 4);
    for (k = 0; k < ns; k++, o += 6)
        script_attach(LE16(d + o), LE16(d + o + 2), LE16(d + o + 4));
    n = (u32)d[o] | ((u32)d[o + 1] << 8) | ((u32)d[o + 2] << 16) | ((u32)d[o + 3] << 24);
    o += 4;
    base = base_buf();
    build_baseline(base);
    if (o + n > len || zrle_decode(d + o, n, g_heap, 0x10000) != 0x10000)
        plat_fatal("restore: corrupt save");
    for (i = 0; i < 0x10000; i++) g_heap[i] ^= base[i];
    plat_free_base(base);
    s_cacheGen++;
    longjmp(s_restartJmp, 2);
}

/* ======================= init / run ======================= */

static u8 s_heapMem[0x10000 + 4];

void vm_request_restart(void)
{
    g_gameRestarting = 1;
    longjmp(s_restartJmp, 1);
}

void vm_init(void)
{
    g_heap = s_heapMem;
    load_selectors();
    resolve_selectors();
    res_pin_menu();
    s_selSelect = vm_find_selector("select");
    s_selSLeft = vm_find_selector("sLeft");
    s_selYStep = vm_find_selector("yStep");
    s_selSRight = vm_find_selector("sRight");
    s_selMinY = vm_find_selector("minY");
    s_selMaxY = vm_find_selector("maxY");
    prefs_load();
}

void vm_run_game(void)
{
    u16 game;
    int i;
    int how = setjmp(s_restartJmp);
    if (how == 2) {
        /* a saved game has just been loaded: resume in theGame::replay */
        s_btn = 0; s_rest = 0; s_acc = 0;
        s_sp = s_stackBase;
        g_gameRestarting = 0;
        game = vm_script_export(0, 0);
        kernel_after_restore();
        plat_log("restored game, heap free %u\n", heap_free_total());
        vm_send0(game, S.replay);
        return;
    }
    if (how) {
        plat_log("restarting game\n");
    }
    /* fresh heap */
    for (i = 0; i < MAX_SCRIPTS; i++) if (s_scripts[i].buf) script_free(&s_scripts[i]);
    memset(s_scripts, 0, sizeof(s_scripts));
    memset(s_classAddr, 0, sizeof(s_classAddr));
    heap_reset();
    s_stackBase = heap_alloc(STACK_SIZE);
    s_sp = s_stackBase;
    s_btn = 0; s_rest = 0; s_acc = 0;
    kernel_init();
    script_load(0);
    game = vm_script_export(0, 0);
    plat_log("game object %s at %04x, heap free %u\n", vm_obj_name(game), game, heap_free_total());
    vm_send0(game, S.play);
}
