/* Resource manager: loads flattened patch files "<num>.<EXT>" with an LRU cache. */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "sci.h"

static const char *s_ext[RES_NTYPES] = {
    "V56", "P56", "SCR", "TEX", "SND", "MEM", "VOC", "FON", "CUR", "PAT", "BIT", "PAL",
    "CDA", "AUD", "SYN", "MSG", "MAP", "HEP"
};

#define CACHE_SLOTS 160
typedef struct {
    int type, num;
    Res res;
    u32 stamp;
    int valid;
    int pinned;        /* kept resident: never evicted (see res_pin_menu) */
} Slot;

static Slot s_cache[CACHE_SLOTS];
static u32 s_stamp;
static Slot *s_last;
static u32 s_bytes;
#ifndef RES_BUDGET
#define RES_BUDGET (900UL * 1024UL)
#endif

/* negative cache for missing files */
static u8 s_missing[RES_NTYPES][128];

/* set around allocations to say where they belong: 1 resource cache,
   2 windows / movies / help (see plat_alloc and src/arena.c) */
int g_allocTop;

u32 res_cache_bytes(void) { return s_bytes; }
static u32 s_loads;
u32 res_load_count(void) { return s_loads; }

void res_init(void)
{
    memset(s_cache, 0, sizeof(s_cache));
    memset(s_missing, 0, sizeof(s_missing));
    s_bytes = 0;
}

static void slot_free(Slot *s)
{
    s->pinned = 0;
    if (s->valid) {
        s_bytes -= s->res.size;
        plat_free(s->res.raw);
        s->valid = 0;
    }
}

static void evict_for(u32 need)
{
    while (s_bytes + need > RES_BUDGET) {
        int i, best = -1;
        u32 bs = 0xFFFFFFFFUL;
        for (i = 0; i < CACHE_SLOTS; i++) {
            if (s_cache[i].valid && !s_cache[i].pinned && s_cache[i].stamp < bs) {
                bs = s_cache[i].stamp; best = i;
            }
        }
        if (best < 0) break;
        slot_free(&s_cache[best]);
    }
}

/* free the least recently used resource to make room for a non-resource
   allocation; keeps the two newest (callers copy from a just-fetched one).
   Returns 0 when nothing more can go. */
int res_evict_lru(void)
{
    int i, best = -1, n = 0;
    u32 bs = 0xFFFFFFFFUL, top1 = 0, top2 = 0;
    for (i = 0; i < CACHE_SLOTS; i++)
        if (s_cache[i].valid && !s_cache[i].pinned) {
            u32 st = s_cache[i].stamp;
            n++;
            if (st > top1) { top2 = top1; top1 = st; } else if (st > top2) top2 = st;
        }
    if (n <= 2) return 0;
    for (i = 0; i < CACHE_SLOTS; i++)
        if (s_cache[i].valid && !s_cache[i].pinned && s_cache[i].stamp < bs && s_cache[i].stamp != top1 && s_cache[i].stamp != top2) {
            bs = s_cache[i].stamp; best = i;
        }
    if (best < 0) return 0;
    slot_free(&s_cache[best]);
    return 1;
}

static int is_missing(int type, int num)
{
    if (num < 0 || num >= 1024) return 0;
    return (s_missing[type][num >> 3] >> (num & 7)) & 1;
}
static void set_missing(int type, int num)
{
    if (num < 0 || num >= 1024) return;
    s_missing[type][num >> 3] |= (u8)(1 << (num & 7));
}

/* Console-version script patches (file offsets, verified against the
   original bytes before applying). */
typedef struct { int num; u32 off; int len; u8 from[12], to[12]; } ScrPatch;
static const ScrPatch s_patches[] = {
    /* save dialog (990, SRDialog::init): the name box gets a fresh
       "Save N - Place" instead of the newest save's name, since there is
       no keyboard (callk StrCpy -> callk SaveDefaultName) */
    { 990, 0x146 + 2, 3, { 0x43, 0x47, 0x04 }, { 0x43, 0x91, 0x04 } },
    /* speed test (99, startGame::doit): the 3DO times as a slow PC, which
       picks the text-only intro and low detail; always rate it fast
       (howFast = 2) so the full animated opening and detail 3 are used */
    { 99, 0x21b + 2, 2, { 0x31, 0x04 }, { 0x31, 0x00 } },
    /* crying babies (481, cryMusic::check): every tick while they cry the
       script calls (DoAudio 4) as if it were a test, but 4 is PAUSE, so the
       next line of speech is paused the moment it starts and never ends:
       Alexander's "they're crying" line locks the game (ScummVM bug #4955).
       Ask "CD audio?" (10, always 0, no side effect) instead, so the check
       never fires: here the cry loops by itself and speech does not cut
       it, so it never needs restarting (a true answer would restart it
       every tick and make it stutter) */
    /* control panel (903, kq6Controls::init): the detail slider becomes a
       pointer-speed slider (the 3DO has no use for detail settings):
       (theGame detailLevel) -> the VM's pointer-speed pseudo selector,
       range 0..3 -> 0..PTR_SPEED_MAX.  View 947's label says CURSOR. */
    /* control panel: QUIT (no use on a 3DO) becomes MEMORY, the save-memory
       manager: iconQuit's (theGame quitGame:) -> (theGame MEMMGR_SEL:),
       which the VM hands to plat_memory_manager.  View 947 loop 5 relabelled. */
    { 903, 0x1be + 2, 2, { 0x39, 0x64 }, { 0x39, MEMMGR_SEL } },
    { 903, 0x1e8 + 2, 3, { 0x38, 0x34, 0x01 }, { 0x38, PTR_SPEED_SEL & 0xFF, PTR_SPEED_SEL >> 8 } },
    { 903, 0x1ef + 2, 2, { 0x39, 0x03 }, { 0x39, PTR_SPEED_MAX } },
    /* Sing-Sing flying off (210, giveItemToBirdScr state 8): its music
       (212, on globalSound4) was played with whatever loop value that
       sound object had last (often -1), so when the Cassima scene does not
       follow (ring not yet shown to Jollo) the music looped forever.  Play
       it once (loop: 1); the scene's path replaces (hold: 10), which this
       player has no hold points for, with (loop: -1) so the music carries
       on under the scene as before.  The "stop the bird song if still
       playing" test becomes a plain stop to make room. */
    { 210, 0x12f3 + 2, 12, { 0x38, 0xac, 0x00, 0x76, 0x81, 0x67, 0x4a, 0x04, 0x36, 0x35, 0xff, 0x1c }, { 0x38, 0xae, 0x00, 0x76, 0x81, 0x67, 0x4a, 0x04, 0x39, 0x28, 0x78, 0x38 } },
    { 210, 0x12ff + 2, 12, { 0x31, 0x08, 0x38, 0xae, 0x00, 0x76, 0x81, 0x67, 0x4a, 0x04, 0x39, 0x28 }, { 0xd4, 0x00, 0x39, 0x03, 0x78, 0x78, 0x39, 0x27, 0x76, 0x81, 0x69, 0x4a } },
    { 210, 0x130b + 2, 11, { 0x78, 0x38, 0xd4, 0x00, 0x39, 0x27, 0x76, 0x81, 0x69, 0x4a, 0x0a }, { 0x10, 0x33, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } },
    { 210, 0x1322 + 2, 10, { 0x38, 0xb0, 0x00, 0x78, 0x39, 0x0a, 0x81, 0x69, 0x4a, 0x06 }, { 0x39, 0x03, 0x78, 0x38, 0xff, 0xff, 0x81, 0x69, 0x4a, 0x06 } },
    { 481, 0x7d6 + 2, 6, { 0x78, 0x39, 0x04, 0x43, 0x75, 0x02 }, { 0x78, 0x39, 0x0a, 0x43, 0x75, 0x02 } },
};

static void apply_patches(int type, int num, u8 *buf, u32 len)
{
    unsigned i;
#ifndef TDO
    if (getenv("NOPATCH")) return;
#endif
    if (type != RES_SCRIPT) return;
    for (i = 0; i < sizeof(s_patches) / sizeof(s_patches[0]); i++) {
        const ScrPatch *p = &s_patches[i];
        if (p->num == num && p->off + p->len <= len && !memcmp(buf + p->off, p->from, p->len)) {
            memcpy(buf + p->off, p->to, p->len);
#ifndef TDO
            if (getenv("PATCHLOG")) fprintf(stderr, "PATCH %d @%lx\n", num, (unsigned long)p->off);
#endif
        }
    }
}

void (*g_beforeDiscLoad)(void);   /* set by the kernel: show a finished frame first */

Res *res_get(int type, int num)
{
    int i, free_i = -1;
    char name[32];
    u8 *buf;
    u32 len, hdr;
    Slot *s;

    if (type < 0 || type >= RES_NTYPES) return NULL;
    if (s_last && s_last->valid && s_last->type == type && s_last->num == num) return &s_last->res;
    {
        static short s_hidx[256];
        int h = (num * 7 + type) & 255;
        s = &s_cache[s_hidx[h]];
        if (s->valid && s->type == type && s->num == num) { s->stamp = ++s_stamp; s_last = s; return &s->res; }
        for (i = 0; i < CACHE_SLOTS; i++)
            if (s_cache[i].valid && s_cache[i].type == type && s_cache[i].num == num) { s_hidx[h] = (short)i; break; }
    }
    for (i = 0; i < CACHE_SLOTS; i++) {
        if (s_cache[i].valid) {
            if (s_cache[i].type == type && s_cache[i].num == num) {
                s_cache[i].stamp = ++s_stamp;
                s_last = &s_cache[i];
                return &s_cache[i].res;
            }
        } else if (free_i < 0) free_i = i;
    }
    if (is_missing(type, num)) return NULL;
    sprintf(name, "%d.%s", num, s_ext[type]);
    s_loads++;
#ifndef TDO
    if (getenv("RESLOG")) fprintf(stderr, "RESLOAD t%lu %s\n", (unsigned long)plat_ticks(), name);
#endif
    if (g_beforeDiscLoad) g_beforeDiscLoad();
    plat_audio_service();               /* keep streamed music fed across a run of loads */
    g_allocTop = 1;                     /* cached resources go in the cache region */
    buf = plat_load_file(name, &len);
    g_allocTop = 0;
    plat_audio_service();
    if (!buf) { set_missing(type, num); return NULL; }
    if (len < 2) { plat_free(buf); set_missing(type, num); return NULL; }
    apply_patches(type, num, buf, len);
    hdr = 2 + buf[1];
    if (hdr > len) hdr = 2;
    evict_for(len);
    if (free_i < 0) {
        /* evict LRU slot */
        u32 bs = 0xFFFFFFFFUL;
        for (i = 0; i < CACHE_SLOTS; i++)
            if (!s_cache[i].pinned && s_cache[i].stamp < bs) { bs = s_cache[i].stamp; free_i = i; }
        slot_free(&s_cache[free_i]);
    }
    s = &s_cache[free_i];
    s->type = type; s->num = num;
    s->res.raw = buf;
    s->res.data = buf + hdr;
    s->res.size = len - hdr;
    s->stamp = ++s_stamp;
    s->valid = 1;
    s_bytes += s->res.size;
    s_last = s;
    return &s->res;
}

int res_exists(int type, int num)
{
    return res_get(type, num) != NULL;
}

void res_unload(int type, int num)
{
    int i;
    for (i = 0; i < CACHE_SLOTS; i++)
        if (s_cache[i].valid && !s_cache[i].pinned && s_cache[i].type == type && s_cache[i].num == num)
            slot_free(&s_cache[i]);
}

/* Keep the icon bar, control panel and save/restore dialog resident.  Opening
   the menu otherwise reads ~15 files from the CD in a row, which blocks the
   game for a second or more; streamed music runs out of queued sound in under
   a second (5 x 8KB at 44KB/s), so the music cut out every time.  ~33KB. */
static void res_pin(int type, int num)
{
    int i;
    if (!res_get(type, num)) return;
    for (i = 0; i < CACHE_SLOTS; i++)
        if (s_cache[i].valid && s_cache[i].type == type && s_cache[i].num == num) s_cache[i].pinned = 1;
}

void res_pin_menu(void)
{
    static const short scripts[] = { 903, 978, 934, 990, 0 };
    static const short views[] = { 999, 980, 947, 930, 0 };
    int k;
    for (k = 0; scripts[k]; k++) { res_pin(RES_SCRIPT, scripts[k]); res_pin(RES_HEAP, scripts[k]); }
    for (k = 0; views[k]; k++) res_pin(RES_VIEW, views[k]);
    res_pin(RES_FONT, 0);
    res_pin(RES_FONT, 4);
    res_pin(RES_MESSAGE, 990);
}

void res_flush(void)
{
    int i;
    for (i = 0; i < CACHE_SLOTS; i++) slot_free(&s_cache[i]);
}
