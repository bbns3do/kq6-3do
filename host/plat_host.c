#include <time.h>
/* Headless Linux host platform: virtual clock, scripted input, PPM frame dumps. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "../src/sci.h"

static const char *s_dataDir = "data";
static u32 s_ticks;
static int s_mouseX = 160, s_mouseY = 100;
static u8 s_lastFrame[SCREEN_W * SCREEN_H];
static u8 s_lastPal[768];
static int s_presents;
static int s_fade = 100;
int g_hostVerbose = 0;
const char *g_dumpDir = "frames";
int g_dumpEvery = 0;

/* scripted input: lines "<tick> click <x> <y>" | "<tick> rclick x y" | "<tick> key <code>" | "<tick> dump <name>" | "<tick> quit" */
typedef struct { u32 tick; char cmd[16]; int a, b; char name[64]; } InEv;
static InEv s_in[512];
static int s_inCount, s_inPos;
static PlatEvent s_queue[16];
static int s_qn;

void host_set_data_dir(const char *d) { s_dataDir = d; }

void host_load_input(const char *file)
{
    FILE *f = fopen(file, "r");
    char line[256];
    if (!f) return;
    while (fgets(line, sizeof(line), f) && s_inCount < 512) {
        InEv *e = &s_in[s_inCount];
        unsigned long t;
        memset(e, 0, sizeof(*e));
        if (line[0] == '#' || line[0] == '\n') continue;
        if (sscanf(line, "%lu %15s", &t, e->cmd) < 2) continue;
        e->tick = t;
        if (!strcmp(e->cmd, "dump")) sscanf(line, "%*lu %*s %63s", e->name);
        else sscanf(line, "%*lu %*s %d %d", &e->a, &e->b);
        s_inCount++;
    }
    fclose(f);
}

void plat_memory_manager(void)   /* host: just list the save folder */
{
    fprintf(stderr, "MEMMGR opened\n");
}
static int s_lockX = -1, s_lockY0, s_lockY1;
static void lock_clamp(void)
{
    if (s_lockX < 0) return;
    s_mouseX = s_lockX;
    if (s_mouseY < s_lockY0) s_mouseY = s_lockY0;
    if (s_mouseY > s_lockY1) s_mouseY = s_lockY1;
}
void plat_lock_pointer(int x, int y0, int y1)
{
    s_lockX = x; s_lockY0 = y0; s_lockY1 = y1;
    if (getenv("PTRLOG")) fprintf(stderr, "PTRLOCK %d %d..%d\n", x, y0, y1);
    lock_clamp();
}
static int s_ptrLevel = PTR_SPEED_DEFAULT;
int plat_pointer_speed(int set, int v)
{
    if (set) { if (v < 0) v = 0; if (v > PTR_SPEED_MAX) v = PTR_SPEED_MAX; s_ptrLevel = v;
               if (getenv("PTRLOG")) fprintf(stderr, "PTRSPEED %d\n", v); }
    return s_ptrLevel;
}
static u8 s_cur[32 * 32];
static int s_cw, s_ch, s_chx, s_chy, s_ckey, s_cvis;
void plat_set_cursor(const u8 *bits, int w, int h, int hx, int hy, int key, int visible)
{
    if (w > 32) w = 32;
    if (h > 32) h = 32;
    memcpy(s_cur, bits, w * h);
    s_cw = w; s_ch = h; s_chx = hx; s_chy = hy; s_ckey = key; s_cvis = visible;
}
void plat_warp_mouse(int x, int y) { s_mouseX = x; s_mouseY = y; }

void host_dump(const char *name)
{
    char path[256];
    FILE *f;
    int i;
    sprintf(path, "%s/%s.ppm", g_dumpDir, name);
    f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
        int px = i % SCREEN_W - (s_mouseX - s_chx), py = i / SCREEN_W - (s_mouseY - s_chy);
        u8 idx = s_lastFrame[i];
        const u8 *c;
        if (s_cvis && px >= 0 && py >= 0 && px < s_cw && py < s_ch && s_cur[py * s_cw + px] != s_ckey) idx = s_cur[py * s_cw + px];
        c = s_lastPal + idx * 3;
        fputc(c[0] * s_fade / 100, f); fputc(c[1] * s_fade / 100, f); fputc(c[2] * s_fade / 100, f);
    }
    fclose(f);
    fprintf(stderr, "[host] dumped %s at tick %lu\n", path, (unsigned long)s_ticks);
}

void plat_fade(int pct) { s_fade = pct; }
void plat_force_full(void) {}
void plat_init(void) {}
void plat_shutdown(void) {}

void plat_present(const u8 *frame, const u8 *pal)
{
    memcpy(s_lastFrame, frame, sizeof(s_lastFrame));
    memcpy(s_lastPal, pal, sizeof(s_lastPal));
    s_presents++;
    if (getenv("PRESENTLOG")) fprintf(stderr, "present %d tick %lu fade %d\n", s_presents, (unsigned long)s_ticks, s_fade);
    if (g_dumpEvery && (s_presents % g_dumpEvery) == 0 && (!getenv("DUMPFROM") || s_ticks >= (u32)atol(getenv("DUMPFROM")))) {
        char n[32];
        sprintf(n, "f%06d", s_presents);
        host_dump(n);
    }
}

void plat_transition(int style, const u8 *frame, const u8 *pal)
{
    (void)frame; (void)pal;
    if (getenv("SNDLOG")) fprintf(stderr, "[transition %d at %lu]\n", style, (unsigned long)s_ticks);
}

void plat_shake(int dx, int dy)
{
    if (getenv("SNDLOG")) fprintf(stderr, "[shake %d,%d at %lu]\n", dx, dy, (unsigned long)s_ticks);
}

static void process_input(void)
{
    while (s_inPos < s_inCount && s_in[s_inPos].tick <= s_ticks) {
        InEv *e = &s_in[s_inPos++];
        if (!strcmp(e->cmd, "help")) { extern volatile int g_helpToggle; g_helpToggle = 1; }
        if (!strcmp(e->cmd, "click") || !strcmp(e->cmd, "rclick")) {
            int mod = !strcmp(e->cmd, "rclick") ? 3 : 0;
            s_mouseX = e->a; s_mouseY = e->b; lock_clamp();
            if (s_qn < 14) {
                s_queue[s_qn].type = 1; s_queue[s_qn].message = 0; s_queue[s_qn].modifiers = mod;
                s_queue[s_qn].x = e->a; s_queue[s_qn].y = e->b; s_qn++;
                s_queue[s_qn].type = 2; s_queue[s_qn].message = 0; s_queue[s_qn].modifiers = mod;
                s_queue[s_qn].x = e->a; s_queue[s_qn].y = e->b; s_qn++;
            }
        } else if (!strcmp(e->cmd, "down") || !strcmp(e->cmd, "up")) {
            s_mouseX = e->a; s_mouseY = e->b; lock_clamp();
            if (s_qn < 16) {
                s_queue[s_qn].type = !strcmp(e->cmd, "down") ? 1 : 2; s_queue[s_qn].message = 0; s_queue[s_qn].modifiers = 0;
                s_queue[s_qn].x = e->a; s_queue[s_qn].y = e->b; s_qn++;
            }
        } else if (!strcmp(e->cmd, "move")) {
            s_mouseX = e->a; s_mouseY = e->b; lock_clamp();
        } else if (!strcmp(e->cmd, "key")) {
            if (s_qn < 16) {
                s_queue[s_qn].type = 4; s_queue[s_qn].message = e->a; s_queue[s_qn].modifiers = 0;
                s_queue[s_qn].x = s_mouseX; s_queue[s_qn].y = s_mouseY; s_qn++;
            }
        } else if (!strcmp(e->cmd, "dump")) {
            host_dump(e->name);
        } else if (!strcmp(e->cmd, "quit")) {
            { extern u8 *g_heap; FILE *hf; if (getenv("HEAPDUMP") && (hf = fopen(getenv("HEAPDUMP"), "wb"))) { fwrite(g_heap, 1, 0x10000, hf); fclose(hf); } }
            fprintf(stderr, "[host] quit at tick %lu\n", (unsigned long)s_ticks);
            exit(0);
        }
    }
}

int plat_poll(PlatEvent *ev)
{
    /* a modal dialog polls without ever waiting: let simulated time pass */
    static unsigned long lastTick, spins;
    if (s_ticks != lastTick) { lastTick = s_ticks; spins = 0; }
    else if (++spins > 200) { s_ticks++; spins = 0; }
    process_input();
    if (s_qn > 0) {
        *ev = s_queue[0];
        memmove(s_queue, s_queue + 1, sizeof(PlatEvent) * (s_qn - 1));
        s_qn--;
        return 1;
    }
    return 0;
}

void plat_mouse(int *x, int *y) { *x = s_mouseX; *y = s_mouseY; }
static void process_input(void);
u32 plat_ticks(void)
{
    /* busy-waits on the clock (dialogs do this) must see time pass */
    static unsigned long lastTick, reads;
    if (s_ticks != lastTick) { lastTick = s_ticks; reads = 0; }
    else if (++reads > 400) { s_ticks++; reads = 0; process_input(); }
    return s_ticks;
}
u32 host_now(void) { return s_ticks; }
void plat_sleep_ticks(int n)
{
    if (n < 1) n = 1;
    s_ticks += n;
    process_input();
}
/* optional memory limit (MEMLIMIT=bytes) to mimic the 3DO: allocations
   over the limit evict cached resources first, like plat_3do.c */
static long s_memUsed, s_memLimit = -1;

static void *halloc(u32 size, int try_)
{
    long *p;
    if (s_memLimit < 0) s_memLimit = getenv("MEMLIMIT") ? atol(getenv("MEMLIMIT")) : 0;
    if (s_memLimit) {
        while (s_memUsed + (long)size > s_memLimit) if (!res_evict_lru()) break;
        if (s_memUsed + (long)size > s_memLimit) {
            if (try_) return NULL;
            plat_fatal("oom %lu (used %ld)", (unsigned long)size, s_memUsed);
        }
    }
    p = (long *)malloc(size + 16);
    if (!p) plat_fatal("oom %lu", (unsigned long)size);
    p[0] = size; s_memUsed += size;
    if (getenv("MEMLOG") && size >= 4096) fprintf(stderr, "ALLOC %lu at t%lu (used %ld) %p\n", (unsigned long)size, (unsigned long)s_ticks, s_memUsed, (void *)(p + 2));
    { static long peak; if (s_memUsed > peak) { peak = s_memUsed; if (getenv("MEMPEAK")) fprintf(stderr, "peak %ld\n", peak); } }
    return p + 2;
}
long host_mem_used(void) { return s_memUsed; }
void plat_mem_tidy(void) {}
void *plat_try_alloc(u32 size) { return halloc(size, 1); }
void *plat_alloc(u32 size) { return halloc(size, 0); }
void plat_free(void *p) { long *q; if (!p) return; q = (long *)p - 2; s_memUsed -= q[0];
    if (getenv("MEMLOG") && q[0] >= 4096) fprintf(stderr, "FREE %ld at t%lu %p\n", q[0], (unsigned long)s_ticks, p);
    free(q); }
void host_mem_dump(void) { fprintf(stderr, "LIVE total %ld\n", s_memUsed); }

u8 *plat_load_file(const char *name, u32 *len)
{
    char path[512];
    FILE *f;
    long n;
    u8 *buf;
    sprintf(path, "save/%s", name);
    f = fopen(path, "rb");
    if (!f) { sprintf(path, "%s/%s", s_dataDir, name); f = fopen(path, "rb"); }
    if (!f) return pak_load(name, len);
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    buf = (u8 *)plat_alloc(n ? n : 1);
    if (fread(buf, 1, n, f) != (size_t)n) { fclose(f); plat_free(buf); return NULL; }
    fclose(f);
    *len = (u32)n;
    return buf;
}

int plat_save_file(const char *name, const u8 *data, u32 len)
{
    char path[512];
    FILE *f;
    if (getenv("SAVEFULL") && !strncmp(name, "KQ6SG.", 6)) return 0;   /* test: save memory full */
    sprintf(path, "save/%s", name);
    f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(data, 1, len, f);
    fclose(f);
    return 1;
}

void plat_delete_file(const char *name)
{
    char path[512];
    sprintf(path, "save/%s", name);
    remove(path);
}

void plat_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

void plat_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "FATAL: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    host_dump("fatal");
    exit(1);
}

/* ---- audio: logged only (for verifying the sound logic) ---- */
static int s_sndlog = -1;
static int sndlog(void) { if (s_sndlog < 0) s_sndlog = getenv("SNDLOG") != NULL; return s_sndlog; }
static int s_musNum[MUSIC_STREAMS] = { -1, -1, -1 };
void plat_audio_init(void) {}
void plat_audio_service(void) {}
int plat_sfx_play(int voice, const u8 *pcm, u32 len, int rate, int vol, int loop)
{
    (void)pcm;
    if (sndlog()) fprintf(stderr, "[snd %lu] sfx v%d len %lu rate %d vol %d loop %d\n", (unsigned long)s_ticks, voice, (unsigned long)len, rate, vol, loop);
    return 1;
}
void plat_sfx_stop(int voice) { if (sndlog()) fprintf(stderr, "[snd %lu] sfx stop v%d\n", (unsigned long)s_ticks, voice); }
void plat_sfx_volume(int voice, int vol) { (void)voice; (void)vol; }
int plat_music_play(int st, int num, u32 startTick, int vol, int loop)
{
    static u8 *idx; static u32 n;
    u32 i, found = 0;
    if (!idx) {   /* MUSIC.PAK index (see tools/muspack.c) */
        char path[512]; u8 h[16]; FILE *f;
        sprintf(path, "%s/MUSIC.PAK", s_dataDir);
        f = fopen(path, "rb");
        if (f && fread(h, 1, 16, f) == 16 && !memcmp(h, "MPK1", 4)) {
            n = ((u32)h[4] << 24) | ((u32)h[5] << 16) | ((u32)h[6] << 8) | h[7];
            idx = (u8 *)malloc(n * 32 + 1);
            if (fread(idx, 1, n * 32, f) != n * 32) n = 0;
        }
        if (f) fclose(f);
        if (!idx) { idx = (u8 *)malloc(1); n = 0; }
    }
    for (i = 0; i < n; i++) if ((int)(((u32)idx[i * 32 + 2] << 8) | idx[i * 32 + 3]) == num) found = 1;
    if (!found) { if (sndlog()) fprintf(stderr, "[snd %lu] music %d: no file\n", (unsigned long)s_ticks, num); return 0; }
    s_musNum[st] = num;
    if (sndlog()) fprintf(stderr, "[snd %lu] music s%d play %d at tick %lu vol %d loop %d\n", (unsigned long)s_ticks, st, num, (unsigned long)startTick, vol, loop);
    return 1;
}
void plat_music_stop(int st) { if (sndlog() && s_musNum[st] >= 0) fprintf(stderr, "[snd %lu] music s%d stop %d\n", (unsigned long)s_ticks, st, s_musNum[st]); s_musNum[st] = -1; }
void plat_music_volume(int st, int vol) { (void)st; (void)vol; }
void plat_music_pause(int st, int p) { if (sndlog()) fprintf(stderr, "[snd %lu] music s%d pause %d\n", (unsigned long)s_ticks, st, p); }
int plat_music_playing(int st) { return s_musNum[st] >= 0; }

int plat_read_part(const char *name, u32 off, u32 len, u8 *buf)
{
    char path[512];
    FILE *f;
    sprintf(path, "%s/%s", s_dataDir, name);
    f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, (long)off, SEEK_SET) || fread(buf, 1, len, f) != len) { fclose(f); return 0; }
    fclose(f);
    return 1;
}

static FILE *s_ar;
static u8 *s_arData;
int plat_aread_open(const char *name)
{
    char path[512];
    plat_aread_close();
    sprintf(path, "%s/%s", s_dataDir, name);
    s_ar = fopen(path, "rb");
    return s_ar != NULL;
}
int plat_aread_start(u32 off, u32 len, u8 *buf)
{
    /* land the data at an odd spot, as the block-aligned 3DO read does */
    u8 *d = buf + (off & 2047);
    s_arData = NULL;
    if (!s_ar || fseek(s_ar, (long)off, SEEK_SET) || fread(d, 1, len, s_ar) != len) return 0;
    s_arData = d;
    return 1;
}
u8 *plat_aread_wait(void) { u8 *d = s_arData; s_arData = NULL; return d; }
void plat_aread_close(void) { if (s_ar) fclose(s_ar); s_ar = NULL; }
u32 plat_ms(void) { return s_ticks * 50 / 3; }   /* virtual time, as plat_ticks */

void plat_voice_play(const char *file, u32 off, u32 len, int rate, int fmt, int vol)
{
    if (sndlog()) fprintf(stderr, "[snd %lu] voice %s @%lu len %lu rate %d fmt %d vol %d\n", (unsigned long)s_ticks, file, (unsigned long)off, (unsigned long)len, rate, fmt, vol);
}
void plat_voice_stop(void) { if (sndlog()) fprintf(stderr, "[snd %lu] voice stop\n", (unsigned long)s_ticks); }
void plat_voice_pause(int p) { (void)p; }
int plat_voice_busy(void) { return 0; }
void plat_voice_volume(int v) { (void)v; }

void plat_audio_poll(void) { }
