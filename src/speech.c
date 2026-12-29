/* Digital audio for SCI1.1: DoAudio (speech, keyed by module + noun/verb/
   cond/seq, and numbered audio clips in module 65535) and DoSync (lip-sync
   cue streams).

   The packer stores each module's clips in "<module>.SPK":
     "SPK1", u32 count, count x 20-byte entries sorted by key:
       u32 key (noun<<24|verb<<16|cond<<8|seq, or the clip number),
       u32 audio offset, u32 audio bytes, u32 sync offset, u16 sync bytes,
       u8 rate (0 = 22050, 1 = 11025), u8 format (1 = SOL DPCM8, 0 = u8 PCM)
   (all little-endian).  The audio itself is the original SOL data, streamed
   by the platform layer. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "vm.h"
#ifdef TDO
extern u32 g_vdbg[8];
#endif

#define ARG(i) ((i) < argc ? argv[i] : 0)
#define RD32(p) ((u32)(p)[0] | ((u32)(p)[1] << 8) | ((u32)(p)[2] << 16) | ((u32)(p)[3] << 24))

typedef struct { int module; u32 count; u8 *ent; u32 stamp; } SpkIndex;
#define NIDX 3
static SpkIndex s_idx[NIDX];
static u32 s_idxStamp;

static SpkIndex *index_get(int module)
{
    int i, lru = 0;
    char name[24];
    u8 hdr[8];
    for (i = 0; i < NIDX; i++)
        if (s_idx[i].ent && s_idx[i].module == module) { s_idx[i].stamp = ++s_idxStamp; return &s_idx[i]; }
    for (i = 1; i < NIDX; i++) if (s_idx[i].stamp < s_idx[lru].stamp) lru = i;
    sprintf(name, "spk/%d.SPK", module);
    if (!plat_read_part(name, 0, 8, hdr) || memcmp(hdr, "SPK1", 4)) return NULL;
    if (s_idx[lru].ent) plat_free(s_idx[lru].ent);
    s_idx[lru].ent = NULL;
    s_idx[lru].count = RD32(hdr + 4);
    s_idx[lru].ent = (u8 *)plat_alloc(s_idx[lru].count * 20 + 1);
    if (!plat_read_part(name, 8, s_idx[lru].count * 20, s_idx[lru].ent)) {
        plat_free(s_idx[lru].ent); s_idx[lru].ent = NULL; return NULL;
    }
    s_idx[lru].module = module;
    s_idx[lru].stamp = ++s_idxStamp;
    return &s_idx[lru];
}

typedef struct { u32 off, len, syncOff; u16 syncLen; int rate, fmt; } Clip;

static int clip_find(int module, u32 key, Clip *c)
{
    SpkIndex *x = index_get(module);
    s32 lo = 0, hi;
    if (!x) return 0;
    hi = (s32)x->count - 1;
    while (lo <= hi) {
        s32 mid = (lo + hi) / 2;
        const u8 *e = x->ent + mid * 20;
        u32 k = RD32(e);
        if (k == key) {
            c->off = RD32(e + 4); c->len = RD32(e + 8);
            c->syncOff = RD32(e + 12); c->syncLen = (u16)(e[16] | (e[17] << 8));
            c->rate = e[18] ? 11025 : 22050;
            c->fmt = e[19];
            return 1;
        }
        if (k < key) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

static u32 clip_ticks(const Clip *c)
{
    u32 samples = c->fmt == 1 ? c->len * 2 : c->len;
    return (u32)((samples * 60UL + (u32)c->rate - 1) / (u32)c->rate);
}

/* ---- DoAudio ---- */
static int s_playing, s_paused, s_volume = 127;
static u32 s_start, s_len, s_pauseAt;
int g_speechTrace = -1;

static void audio_stop(void)
{
    if (s_playing) plat_voice_stop();
    s_playing = 0; s_paused = 0;
}

static u16 audio_start(int module, u32 key, int play)
{
    Clip c;
    char name[24];
    audio_stop();
#ifndef TDO
    if (g_speechTrace < 0) g_speechTrace = getenv("SPEECHTRACE") != NULL;
#else
    if (g_speechTrace < 0) g_speechTrace = 0;
#endif
    if (!clip_find(module, key, &c)) {
#ifdef TDO
        g_vdbg[7] += 0x10000;
#endif
        if (g_speechTrace) plat_log("DoAudio: no clip %d %08lx\n", module, (unsigned long)key);
        return 0;
    }
    s_len = clip_ticks(&c);
    if (g_speechTrace) plat_log("DoAudio: %s %d %08lx -> %lu ticks\n", play ? "play" : "wplay", module, (unsigned long)key, (unsigned long)s_len);
    if (!play) return (u16)s_len;
    sprintf(name, "spk/%d.SPK", module);
    plat_voice_play(name, c.off, c.len, c.rate, c.fmt, s_volume);
    s_playing = 1; s_paused = 0;
    s_start = plat_ticks();
    return (u16)s_len;
}

/* ticks played, or -1 when finished */
static u16 audio_position(void)
{
    u32 el;
    if (!s_playing) return 0xFFFF;
    el = (s_paused ? s_pauseAt : plat_ticks()) - s_start;
    if (el >= s_len) {
        /* the clock says done, but the 3DO starts a clip only after reading
           and decoding its first buffers (and a slow frame can delay a
           refill), so let the sound itself finish - else the last word is cut */
#ifndef NOGRACE
        if (plat_voice_busy() && el < s_len + 240) {
#if defined(TDO) && defined(AUTOTEST)
            { extern volatile u32 g_beat; g_beat = el - s_len + 1; }   /* how far past the old cut-off it still sounds */
#endif
            return (u16)(s_len ? s_len - 1 : 0); }
#endif
        audio_stop();
        return 0xFFFF;
    }
    return (u16)el;
}

u16 k_DoAudio(int argc, u16 *argv)
{
#ifndef TDO
    if (getenv("AUDLOG") && argc && ARG(0) != 6) { int q; fprintf(stderr, "[%lu] DoAudio", (unsigned long)plat_ticks()); for (q = 0; q < argc; q++) fprintf(stderr, " %d", (s16)ARG(q)); fprintf(stderr, "\n"); }
#endif
#ifdef TDO
    g_vdbg[7] += ARG(0) == 2 ? 0x1000 : 1;
#endif
    switch (ARG(0)) {
    case 1: case 2: { /* WPlay / Play */
        int module;
        u32 key;
        if (argc == 2) { module = 65535; key = ARG(1); }
        else if (argc >= 6) {
            module = ARG(1);
            key = ((u32)(ARG(2) & 0xFF) << 24) | ((u32)(ARG(3) & 0xFF) << 16) | ((u32)(ARG(4) & 0xFF) << 8) | (ARG(5) & 0xFF);
        } else return 0;
        return audio_start(module, key, ARG(0) == 2);
    }
    case 3: audio_stop(); return 0;
    case 4: if (s_playing && !s_paused) { s_paused = 1; s_pauseAt = plat_ticks(); plat_voice_pause(1); } return 0;
    case 5: if (s_playing && s_paused) { s_paused = 0; s_start += plat_ticks() - s_pauseAt; plat_voice_pause(0); } return 0;
    case 6: return audio_position();
    case 7: return 0;
    case 8: { /* volume 0..127 */
        int v = (s16)ARG(1);
        if (v < 0) v = 0;
        if (v > 127) v = 127;
        s_volume = v;
        plat_voice_volume(v);
        return 0;
    }
    case 9: return 1;     /* digital audio present */
    case 10: return 0;    /* CD audio: none */
    case 12: return 1;
    default: return 0;
    }
}

/* ---- DoSync ---- */
static u8 *s_sync;
static u16 s_syncLen, s_syncPos;
static int s_selSyncTime = -2, s_selSyncCue;

static void sync_stop(void)
{
    if (s_sync) plat_free(s_sync);
    s_sync = NULL; s_syncLen = s_syncPos = 0;
}

u16 k_DoSync(int argc, u16 *argv)
{
#ifdef TDO
    g_vdbg[6] += 0x100;
#endif
    if (s_selSyncTime == -2) {
        s_selSyncTime = vm_find_selector("syncTime");
        s_selSyncCue = vm_find_selector("syncCue");
    }
    switch (ARG(0)) {
    case 0: { /* start obj module noun verb cond seq */
        u16 o = ARG(1);
        Clip c;
        sync_stop();
        if (argc >= 7) {
            u32 key = ((u32)(ARG(3) & 0xFF) << 24) | ((u32)(ARG(4) & 0xFF) << 16) | ((u32)(ARG(5) & 0xFF) << 8) | (ARG(6) & 0xFF);
            if (clip_find(ARG(2), key, &c) && c.syncLen) {
                char name[24];
                sprintf(name, "spk/%d.SPK", ARG(2));
                s_sync = (u8 *)plat_alloc(c.syncLen);
                if (!plat_read_part(name, c.syncOff, c.syncLen, s_sync)) sync_stop();
                else {
                    s_syncLen = c.syncLen;
                    /* the stream starts with the resource's 2-byte header */
                    if (s_sync[0] == 0x8E) s_syncPos = 2;
                }
            }
        }
        vm_set_prop(o, s_selSyncCue, s_sync ? 0 : 0xFFFF);
#if defined(TDO) && defined(SYNCDBG)
        { extern volatile u32 g_beat; g_beat += s_sync ? 1 : 100; }
#endif
        return 0;
    }
    case 1: { /* next obj */
        u16 o = ARG(1);
        if (s_sync && s_syncPos + 1 < s_syncLen) {
            s16 t = (s16)(s_sync[s_syncPos] | (s_sync[s_syncPos + 1] << 8)), cue = -1;
            s_syncPos += 2;
            if (t != -1 && s_syncPos + 1 < s_syncLen) {
                cue = (s16)(s_sync[s_syncPos] | (s_sync[s_syncPos + 1] << 8));
                s_syncPos += 2;
            }
            vm_set_prop(o, s_selSyncTime, (u16)t);
            vm_set_prop(o, s_selSyncCue, (u16)cue);
        }
#if defined(TDO) && defined(SYNCDBG)
        { extern volatile u32 g_dbgv; g_dbgv++; }
#endif
        return 0;
    }
    case 2: sync_stop(); return 0;
    }
    return 0;
}

/* ResCheck for AUDIO36 (want_sync 0) / SYNC36 (want_sync 1) */
int speech_has(int module, int noun, int verb, int cond, int seq, int want_sync)
{
    Clip c;
    u32 key = ((u32)(noun & 0xFF) << 24) | ((u32)(verb & 0xFF) << 16) | ((u32)(cond & 0xFF) << 8) | (seq & 0xFF);
    if (!clip_find(module, key, &c)) return 0;
    return want_sync ? c.syncLen > 2 : 1;
}

void speech_reset(void)
{
    audio_stop();
    sync_stop();
}
