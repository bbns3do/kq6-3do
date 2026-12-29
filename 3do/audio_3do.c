/* 3DO audio for the KQ6 port.
   mixer12x2.dsp: Input0/1, 2/3, 6/7 = three music streams (dcsqxdvarmono.dsp at
                  16 kHz, the same signal to L and R, fed by SoundSpoolers from
                  MUSIC.PAK), Input4/5 = two varmono8.dsp voices for the
                  game's digital sound effects, Input8 = speech
                  (halfmonosample.dsp fed by a SoundSpooler with PCM the CPU
                  decodes from the original SOL DPCM8 data in <module>.SPK).

   Disc reads: a real 3DO drive needs 0.1-0.3 s to seek, so streaming is
   built around few, big, sequential reads.  All music is in one file
   (MUSIC.PAK, mono SDX2 at 16 kHz, 16 KB/s per stream); one music read is in flight at
   a time, up to 48 KB, for whichever stream has the least queued; reads only
   go forward (whole blocks, nothing read twice); and the game never waits
   for a music read (a stream that runs dry just has a gap). */
#include "types.h"
#include "audio.h"
#include "soundspooler.h"
#include "kernel.h"
#include "mem.h"
#include "stdio.h"
#include "io.h"
#include "item.h"
#include "filefunctions.h"
#include "filesystem.h"
#include "string.h"
#include "../src/sci.h"

#define MUS_GAIN  0x2200
#define SFX_GAIN  0x1A00
#define NIN       9
#define SPK_GAIN  0x3000
#define NBUF      5
#define BUFSZ     12288       /* 0.77 s of 16 kHz mono SDX2 per spooler buffer */
#define READMAX   49152       /* biggest single music read */
#define READMIN   24576       /* refill a stream once this much room is free */
#define NVOICE    2
#define BLK       2048
#define RESYNC    2048        /* SDX2 absolute byte every N frames (bytes) */

static int s_ok;
u32 g_adbg[4];
static Item s_mixer;
static Item s_gainL[NIN], s_gainR[NIN];
static int s_driveBusy;       /* a speech read is in flight */

typedef struct {
    Item ins;
    SoundSpooler *sspl;
    char *buf[NBUF];
    int busy[NBUF];
    int dry;                     /* ran out of queued music (counted once per gap) */
    int fillIdx;                 /* buffer being filled (-1 none) */
    s32 fillGot;                 /* bytes in it */
    u32 block;                   /* song's first block in MUSIC.PAK */
    u32 pos, loopB, endB, totalB;
    int num, gen;                /* gen: bumped on every (re)start, so a read for an old song is dropped */
    int loop, on, paused, started, eof;
} MusStream;
static MusStream s_st[MUSIC_STREAMS];
/* mixer inputs: streams 0/1 on Input0-3, stream 2 on Input6/7 (4/5 are sfx) */
#define ST_IN(st) ((st) < 2 ? (st) * 2 : 6)

/* MUSIC.PAK index and the one shared read */
typedef struct { u32 num, block, totalB, loopB, endB; } MusEnt;
static MusEnt *s_mus;
static int s_nMus;
static u32 s_musRate = 16000;
static Item s_pakFile = -1, s_pakIO = -1;
static char *s_stage;            /* READMAX + BLK, DMA */
static int s_rdSt = -1, s_rdGen;  /* stream the read in flight is for */
static s32 s_rdSkip, s_rdLen;     /* bytes to skip at the start / to deliver */
static u32 s_rdT0; u32 g_rdMax, g_rdSum, g_rdN;   /* read timing (test overlay) */

static Item s_sfxIns[NVOICE], s_sfxFreq[NVOICE], s_sfxSmp[NVOICE], s_sfxAtt[NVOICE];
#ifdef AUTOTEST
u32 g_sev[4], g_sevN;   /* test barcode: last sound events */
void sev_log(int kind, int num, int arg)
{
    g_sev[3] = g_sev[2]; g_sev[2] = g_sev[1]; g_sev[1] = g_sev[0];
    g_sev[0] = (u32)(kind & 31) | ((u32)(num & 1023) << 5) | ((u32)(arg & 255) << 15) | (((plat_ticks() >> 3) & 511) << 23);
    g_sevN++;
}
#endif
u32 g_musUnderruns;   /* music gaps since boot (test barcode) */
static u8 *s_sfxMem[NVOICE];
static u32 s_sfxMemLen[NVOICE];

/* user data = stream * 16 + buffer + 1 */
static s32 buf_func(SoundSpooler *sspl, SoundBufferNode *sbn, s32 msg)
{
    int u = (int)(long)ssplGetUserData(sspl, sbn) - 1, st = u >> 4, idx = u & 15;
    if (u >= 0 && st < MUSIC_STREAMS && idx < NBUF && (msg == SSPL_SBMSG_COMPLETE || msg == SSPL_SBMSG_ABORT))
        s_st[st].busy[idx] = 0;
    return 0;
}

static void set_gain(int input, int l, int r)
{
    if (s_gainL[input] > 0) TweakKnob(s_gainL[input], l);
    if (s_gainR[input] > 0) TweakKnob(s_gainR[input], r);
}

static u32 rd32(const u8 *p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

static void mus_open(void)
{
    u8 h[16];
    u8 *idx;
    u32 bytes;
    int i;
    if (!plat_read_part("MUSIC.PAK", 0, 16, h) || memcmp(h, "MPK1", 4)) return;
    s_nMus = (int)rd32(h + 4);
    if (rd32(h + 8)) s_musRate = rd32(h + 8);
    bytes = 16 + (u32)s_nMus * 32;
    idx = (u8 *)AllocMem((s32)bytes, MEMTYPE_ANY);
    s_mus = (MusEnt *)AllocMem((s32)(s_nMus * sizeof(MusEnt)), MEMTYPE_ANY);
    if (!idx || !s_mus || !plat_read_part("MUSIC.PAK", 0, bytes, idx)) { s_nMus = 0; return; }
    for (i = 0; i < s_nMus; i++) {
        const u8 *p = idx + 16 + i * 32;
        s_mus[i].num = rd32(p); s_mus[i].block = rd32(p + 4); s_mus[i].totalB = rd32(p + 8);
        s_mus[i].loopB = rd32(p + 12); s_mus[i].endB = rd32(p + 16);
    }
    FreeMem(idx, (s32)bytes);
    s_pakFile = OpenDiskFile("$boot/kq6data/MUSIC.PAK");
    if (s_pakFile < 0) { s_pakFile = -1; s_nMus = 0; return; }
    s_pakIO = CreateIOReq(NULL, 0, s_pakFile, 0);
    if (s_pakIO < 0) { s_pakIO = -1; s_nMus = 0; return; }
    s_stage = (char *)AllocMem(READMAX + BLK, MEMTYPE_DMA);
    if (!s_stage) s_nMus = 0;
}

static const MusEnt *mus_find(int num)
{
    int lo = 0, hi = s_nMus - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if ((int)s_mus[mid].num == num) return &s_mus[mid];
        if ((int)s_mus[mid].num < num) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static int io_done(Item io)
{
    IOReq *r = (IOReq *)LookupItem(io);
    return !r || (r->io_Flags & IO_DONE);
}

static void voice_init(void);
void plat_audio_init(void)
{
    int i;
    char name[16];
    if (OpenAudioFolio() < 0) return;
    s_mixer = LoadInstrument("mixer12x2.dsp", 0, 100);
    if (s_mixer < 0) return;
    for (i = 0; i < NIN; i++) {
        sprintf(name, "LeftGain%d", i);  s_gainL[i] = GrabKnob(s_mixer, name);
        sprintf(name, "RightGain%d", i); s_gainR[i] = GrabKnob(s_mixer, name);
    }
    for (i = 0; i < NIN; i++) set_gain(i, 0, 0);
    StartInstrument(s_mixer, NULL);
    mus_open();

    for (i = 0; i < MUSIC_STREAMS; i++) {
        MusStream *m = &s_st[i];
        int b;
        m->fillIdx = -1; m->num = -1;
        m->ins = LoadInstrument("dcsqxdvarmono.dsp", 0, 100);
        if (m->ins < 0) continue;
        {   Item fk = GrabKnob(m->ins, "Frequency");
            s32 f = (s32)((u32)s_musRate * 0x8000UL / 44100UL);
            if (fk >= 0) { TweakKnob(fk, f); ReleaseKnob(fk); } }
        sprintf(name, "Input%d", ST_IN(i));     ConnectInstruments(m->ins, "Output", s_mixer, name);
        sprintf(name, "Input%d", ST_IN(i) + 1); ConnectInstruments(m->ins, "Output", s_mixer, name);
        m->sspl = ssplCreateSoundSpooler(NBUF, m->ins);
        if (m->sspl) ssplSetSoundBufferFunc(m->sspl, buf_func);
        for (b = 0; b < NBUF; b++) m->buf[b] = (char *)AllocMem(BUFSZ, MEMTYPE_AUDIO);
    }
    for (i = 0; i < NVOICE; i++) {
        s_sfxIns[i] = LoadInstrument("varmono8.dsp", 0, 100);
        if (s_sfxIns[i] < 0) continue;
        sprintf(name, "Input%d", 4 + i);
        ConnectInstruments(s_sfxIns[i], "Output", s_mixer, name);
        s_sfxFreq[i] = GrabKnob(s_sfxIns[i], "Frequency");
    }
    s_ok = 1;
    voice_init();
}

/* ---------------- sound effects ---------------- */

static void sfx_free(int v)
{
    if (s_sfxIns[v] > 0) StopInstrument(s_sfxIns[v], NULL);
    if (s_sfxAtt[v] > 0) DetachSample(s_sfxAtt[v]);
    if (s_sfxSmp[v] > 0) UnloadSample(s_sfxSmp[v]);
    if (s_sfxMem[v]) FreeMem(s_sfxMem[v], (s32)s_sfxMemLen[v]);
    s_sfxAtt[v] = 0; s_sfxSmp[v] = 0; s_sfxMem[v] = NULL; s_sfxMemLen[v] = 0;
}

int plat_sfx_play(int v, const u8 *pcm, u32 len, int rate, int vol, int loop)
{
    u32 i;
    s32 f;
    if (!s_ok || v < 0 || v >= NVOICE || s_sfxIns[v] <= 0 || !len) return 0;
    sfx_free(v);
    s_sfxMem[v] = (u8 *)AllocMem((s32)len, MEMTYPE_AUDIO);
    if (!s_sfxMem[v]) return 0;
    s_sfxMemLen[v] = len;
    for (i = 0; i < len; i++) s_sfxMem[v][i] = (u8)(pcm[i] ^ 0x80);   /* unsigned -> signed */
    if (loop)
        s_sfxSmp[v] = CreateSampleVA(AF_TAG_ADDRESS, s_sfxMem[v], AF_TAG_FRAMES, len, AF_TAG_CHANNELS, 1,
                                     AF_TAG_WIDTH, 1, AF_TAG_SUSTAINBEGIN, 0, AF_TAG_SUSTAINEND, len, TAG_END);
    else
        s_sfxSmp[v] = CreateSampleVA(AF_TAG_ADDRESS, s_sfxMem[v], AF_TAG_FRAMES, len, AF_TAG_CHANNELS, 1,
                                     AF_TAG_WIDTH, 1, TAG_END);
    if (s_sfxSmp[v] < 0) { s_sfxSmp[v] = 0; sfx_free(v); return 0; }
    s_sfxAtt[v] = AttachSample(s_sfxIns[v], s_sfxSmp[v], NULL);
    if (s_sfxAtt[v] < 0) { s_sfxAtt[v] = 0; sfx_free(v); return 0; }
    f = (s32)rate * 0x8000L / 44100L;
    if (f > 0xFFFF) f = 0xFFFF;
    if (s_sfxFreq[v] > 0) TweakKnob(s_sfxFreq[v], f);
    set_gain(4 + v, SFX_GAIN * vol / 127, SFX_GAIN * vol / 127);
    StartInstrument(s_sfxIns[v], NULL);
    return 1;
}

void plat_sfx_stop(int v)
{
    if (!s_ok || v < 0 || v >= NVOICE) return;
    sfx_free(v);
}

void plat_sfx_volume(int v, int vol)
{
    if (!s_ok || v < 0 || v >= NVOICE) return;
    set_gain(4 + v, SFX_GAIN * vol / 127, SFX_GAIN * vol / 127);
}

/* ---------------- speech ---------------- */
#define VNB   4
#define VBUF  8192            /* PCM bytes per spooler buffer (4096 16-bit samples) */
#define CBUF  16384           /* compressed bytes per disc read */
typedef struct {
    Item ins;
    SoundSpooler *sspl;
    char *buf[VNB];
    int busy[VNB];
    Item file, io;
    char *stage;              /* block-aligned read target */
    u8 *cbuf;                 /* compressed bytes waiting to be decoded */
    s32 cpos, clen;
    int pending;
    s32 segOff, segLen;
    u32 src, srcEnd;          /* file offsets still to read */
    int fmt, dup, on, paused, started;
    u8 smp;                   /* DPCM8 decoder state */
    int vol;
} Voice;
static Voice s_v;
u32 g_vdbg[8];   /* 0 ins, 1 sspl, 2 plays, 3 open fail, 4 reads, 5 spooled, 6 started, 7 io err */
#define VSTAGE (CBUF + 2 * BLK)

static s32 vbuf_func(SoundSpooler *sspl, SoundBufferNode *sbn, s32 msg)
{
    int idx = (int)(long)ssplGetUserData(sspl, sbn) - 1;
    if (idx >= 0 && idx < VNB && (msg == SSPL_SBMSG_COMPLETE || msg == SSPL_SBMSG_ABORT)) s_v.busy[idx] = 0;
    return 0;
}

static void voice_init(void)
{
    int b;
    Voice *v = &s_v;
    memset(v, 0, sizeof(*v));
    v->file = -1; v->io = -1;
    v->ins = LoadInstrument("halfmonosample.dsp", 0, 100);
    g_vdbg[0] = (u32)v->ins;
    if (v->ins < 0) return;
    g_vdbg[7] = (u32)ConnectInstruments(v->ins, "Output", s_mixer, "Input8");
    v->sspl = ssplCreateSoundSpooler(VNB, v->ins);
    if (v->sspl) ssplSetSoundBufferFunc(v->sspl, vbuf_func);
    g_vdbg[1] = (u32)(v->sspl != NULL);
    for (b = 0; b < VNB; b++) v->buf[b] = (char *)AllocMem(VBUF, MEMTYPE_AUDIO);
    v->stage = (char *)AllocMem(VSTAGE, MEMTYPE_DMA);
    v->vol = 127;
}

static void voice_close(Voice *v)
{
    int i;
    if (v->sspl && v->started) { ssplAbort(v->sspl, NULL); ssplStopSpooler(v->sspl); }
    for (i = 0; i < VNB; i++) v->busy[i] = 0;
    v->started = 0;
    if (v->io >= 0) {
        if (v->pending) { AbortIO(v->io); WaitIO(v->io); s_driveBusy = 0; }
        DeleteIOReq(v->io);
    }
    if (v->file >= 0) CloseDiskFile(v->file);
    v->io = -1; v->file = -1; v->pending = 0;
    v->on = 0; v->paused = 0; v->clen = 0; v->cpos = 0;
}

static const u8 s_dpcm8[8] = { 0, 1, 2, 3, 6, 10, 15, 21 };

/* decode up to n compressed bytes into out (16-bit big-endian samples);
   returns bytes of PCM written */
static s32 voice_decode(Voice *v, const u8 *in, s32 n, s16 *out)
{
    s16 *o = out;
    s32 i;
    u8 s = v->smp;
    for (i = 0; i < n; i++) {
        u8 b = in[i];
        if (v->fmt == 1) {
            int k;
            for (k = 0; k < 2; k++) {
                u8 nib = (u8)(k ? (b & 15) : (b >> 4)), last = s;
                s16 smp;
                if (nib & 8) s = (u8)(s - s_dpcm8[7 - (nib & 7)]);
                else s = (u8)(s + s_dpcm8[nib & 7]);
                smp = (s16)((((u32)last + s) << 7) ^ 0x8000);
                *o++ = smp;
                if (v->dup) *o++ = smp;
            }
        } else {
            s16 smp = (s16)(((s32)b - 128) << 8);
            *o++ = smp;
            if (v->dup) *o++ = smp;
        }
    }
    v->smp = s;
    return (s32)((char *)o - (char *)out);
}

static int voice_start_read(Voice *v)
{
    IOInfo info;
    u32 want = v->srcEnd - v->src, a0, a1;
    if (!want) return 0;
    if (want > CBUF) want = CBUF;
    a0 = v->src & ~(u32)(BLK - 1);
    a1 = (v->src + want + BLK - 1) & ~(u32)(BLK - 1);
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_READ;
    info.ioi_Offset = (s32)(a0 / BLK);
    info.ioi_Recv.iob_Buffer = v->stage;
    info.ioi_Recv.iob_Len = (s32)(a1 - a0);
    v->segOff = (s32)(v->src - a0);
    /* keep every byte read up to the block end, so the next read carries on
       from the next block instead of seeking back */
    v->segLen = (s32)((a1 < v->srcEnd ? a1 : v->srcEnd) - v->src);
    if (SendIO(v->io, &info) < 0) { v->srcEnd = v->src; return 0; }
    v->pending = 1;
    s_driveBusy = 1;
    g_vdbg[4]++;
    return 1;
}

static void voice_service(int wait)
{
    Voice *v = &s_v;
    s32 sig;
    int i, guard = 0;
    if (!v->sspl) return;
    sig = GetCurrentSignals() & v->sspl->sspl_SignalMask;
    if (sig) { WaitSignal(sig); ssplProcessSignals(v->sspl, sig, NULL); }
    if (!v->on || v->paused) return;
    while (guard++ < VNB * 4) {
        if (v->pending) {
            IOReq *r;
            if (!io_done(v->io)) { if (!wait) break; WaitIO(v->io); }
            s_driveBusy = 0;
            v->pending = 0;
            r = (IOReq *)LookupItem(v->io);
            if (!r || r->io_Error < 0) { v->srcEnd = v->src; break; }
            v->cbuf = (u8 *)v->stage + v->segOff;   /* decoded from the stage before the next read */
            v->cpos = 0; v->clen = v->segLen;
            v->src += (u32)v->segLen;
        }
        if (v->clen > 0) {
            /* compressed bytes that fill one PCM buffer */
            s32 per = VBUF / ((v->fmt == 1 ? 4 : 2) * (v->dup ? 2 : 1)), n, got;
            for (i = 0; i < VNB; i++) if (!v->busy[i]) break;
            if (i == VNB) break;
            n = v->clen < per ? v->clen : per;
            got = voice_decode(v, v->cbuf + v->cpos, n, (s16 *)v->buf[i]);
            v->cpos += n; v->clen -= n;
            if (ssplSpoolData(v->sspl, v->buf[i], got, (void *)(long)(i + 1)) > 0) { v->busy[i] = 1; g_vdbg[5]++; }
            continue;
        }
        if (!v->pending && !voice_start_read(v)) break;
    }
    if (!v->started) {
        int nb = 0;
        for (i = 0; i < VNB; i++) nb += v->busy[i];
        if (nb && (nb >= VNB - 1 || (v->src >= v->srcEnd && !v->clen && !v->pending))) {
            g_vdbg[6] = (u32)ssplStartSpooler(v->sspl, 0x7FFF);
            v->started = 1;
        }
    }
    if (v->src >= v->srcEnd && !v->clen && !v->pending) {
        int any = 0;
        for (i = 0; i < VNB; i++) any |= v->busy[i];
        if (!any) voice_close(v);
    }
}

void plat_voice_play(const char *file, u32 off, u32 len, int rate, int fmt, int vol)
{
    char path[64];
    Voice *v = &s_v;
    g_vdbg[3] = (u32)(s_ok | (v->sspl ? 2 : 0) | (v->stage ? 4 : 0));
    if (!s_ok || !v->sspl || !v->stage) return;
    voice_close(v);
    sprintf(path, "$boot/kq6data/%s", file);
    g_vdbg[2]++;
    v->file = OpenDiskFile(path);
    if (v->file < 0) { v->file = -1; g_vdbg[3] |= 0x100; return; }
    v->io = CreateIOReq(NULL, 0, v->file, 0);
    if (v->io < 0) { v->io = -1; voice_close(v); return; }
    v->src = off; v->srcEnd = off + len;
    v->fmt = fmt; v->dup = rate < 16000;
    v->smp = 0x80;
    v->vol = vol;
    v->on = 1;
    set_gain(8, SPK_GAIN * vol / 127, SPK_GAIN * vol / 127);
    voice_service(1);            /* first read and decode right away */
}

void plat_voice_stop(void) { if (s_ok) voice_close(&s_v); }

/* still sounding (or about to): the clip's samples are not all played yet */
int plat_voice_busy(void) { return s_ok && s_v.on; }

void plat_voice_pause(int p)
{
    Voice *v = &s_v;
    if (!s_ok || !v->sspl || !v->on) return;
    if (p && !v->paused) { if (v->started) ssplPause(v->sspl); v->paused = 1; }
    else if (!p && v->paused) { if (v->started) ssplResume(v->sspl); v->paused = 0; }
}

void plat_voice_volume(int vol)
{
    s_v.vol = vol;
    if (s_ok) set_gain(8, SPK_GAIN * vol / 127, SPK_GAIN * vol / 127);
}


/* ---------------- music streams ---------------- */


static int queued(const MusStream *m)
{
    int k, nb = 0;
    for (k = 0; k < NBUF; k++) nb += m->busy[k] == 1;
    return nb;
}

/* bytes the spooler buffers can still take */
static s32 room(const MusStream *m)
{
    int k;
    s32 r = 0;
    for (k = 0; k < NBUF; k++) if (!m->busy[k]) r += BUFSZ;
    if (m->fillIdx >= 0) r += BUFSZ - m->fillGot;    /* the one being filled (reserved) */
    return r;
}

static void spool(MusStream *m, int st)
{
    int i = m->fillIdx;
    s32 n = m->fillGot & ~1;
    m->fillIdx = -1; m->fillGot = 0;
    if (n <= 0) return;
    if (ssplSpoolData(m->sspl, m->buf[i], n, (void *)(long)(st * 16 + i + 1)) > 0) m->busy[i] = 1; else g_adbg[3]++;
}

/* copy n bytes into the spooler buffers, queueing each one as it fills */
static void deliver(MusStream *m, int st, const char *p, s32 n)
{
    while (n > 0) {
        s32 c;
        if (m->fillIdx < 0) {
            int i;
            for (i = 0; i < NBUF; i++) if (!m->busy[i]) break;
            if (i == NBUF) break;          /* no room (cannot happen: reads fit the room) */
            m->fillIdx = i; m->fillGot = 0;
            m->busy[i] = 2;                /* reserved while it fills */
        }
        c = BUFSZ - m->fillGot;
        if (c > n) c = n;
        memcpy(m->buf[m->fillIdx] + m->fillGot, p, (u32)c);
        m->fillGot += c; p += c; n -= c;
        if (m->fillGot >= BUFSZ) { m->busy[m->fillIdx] = 0; spool(m, st); }
    }
}

static void flush_fill(MusStream *m, int st)
{
    if (m->fillIdx >= 0) { m->busy[m->fillIdx] = 0; spool(m, st); }
}

static void start_play(MusStream *m)
{
    if (!m->started && queued(m)) { ssplStartSpooler(m->sspl, 0x7FFF); m->started = 1; if (m->paused) ssplPause(m->sspl); }
}

static u32 limit_of(const MusStream *m) { return m->loop && m->endB > m->loopB ? m->endB : m->totalB; }

/* Head cache: the start of recently started songs, so sounds that are
   replayed often start at once instead of waiting for the disc. */
#define HC_N   2
#define HC_LEN BUFSZ
typedef struct { int num; u32 len, stamp; char *data; } HeadCache;
static HeadCache s_hc[HC_N];
static u32 s_hcStamp;

static HeadCache *hc_find(int num)
{
    int i;
    for (i = 0; i < HC_N; i++)
        if (s_hc[i].data && s_hc[i].num == num) { s_hc[i].stamp = ++s_hcStamp; return &s_hc[i]; }
    return NULL;
}

static void hc_store(int num, const char *p, u32 len)
{
    int i, lru = 0;
    if (len > HC_LEN) len = HC_LEN;
    for (i = 0; i < HC_N; i++) if (s_hc[i].stamp < s_hc[lru].stamp) lru = i;
    if (!s_hc[lru].data) s_hc[lru].data = (char *)AllocMem(HC_LEN, MEMTYPE_ANY);
    if (!s_hc[lru].data) return;
    memcpy(s_hc[lru].data, p, len);
    s_hc[lru].num = num; s_hc[lru].len = len;
    s_hc[lru].stamp = ++s_hcStamp;
}

/* a finished read: hand its bytes to the stream it was for */
static void read_done(void)
{
    IOReq *r = (IOReq *)LookupItem(s_pakIO);
    MusStream *m;
    int st = s_rdSt;
    s_rdSt = -1;
    if (st < 0) return;
    m = &s_st[st];
    if (m->gen != s_rdGen || !m->on) return;          /* stopped or restarted meanwhile */
    if (!r || r->io_Error < 0) { m->eof = 1; flush_fill(m, st); return; }
    if (m->pos == 0) hc_store(m->num, s_stage + s_rdSkip, (u32)s_rdLen);
    deliver(m, st, s_stage + s_rdSkip, s_rdLen);
    m->pos += (u32)s_rdLen;
    if (m->pos >= limit_of(m)) {
        if (m->loop && m->endB > m->loopB) m->pos = m->loopB;
        else { m->eof = 1; flush_fill(m, st); }
    }
    start_play(m);
}

/* start the next read for stream st (room permitting); 1 if one was sent */
static int start_read(int st)
{
    MusStream *m = &s_st[st];
    IOInfo info;
    u32 lim = limit_of(m), file, a0, a1, want;
    s32 r = room(m);
    if (m->pos >= lim) return 0;
    file = m->block * BLK + m->pos;
    a0 = file & ~(u32)(BLK - 1);
    want = lim - m->pos;
    if (want > (u32)r) want = (u32)r;
    if (want > READMAX) want = READMAX;
    a1 = file + want;
    if (m->pos + want < lim) {
        /* stop on a block boundary so the next read carries straight on */
        a1 &= ~(u32)(BLK - 1);
        if (a1 <= file) return 0;
        want = a1 - file;
    }
    a1 = (a1 + BLK - 1) & ~(u32)(BLK - 1);
    memset(&info, 0, sizeof(info));
    info.ioi_Command = CMD_READ;
    info.ioi_Offset = (s32)(a0 / BLK);
    info.ioi_Recv.iob_Buffer = s_stage;
    info.ioi_Recv.iob_Len = (s32)(a1 - a0);
    if (SendIO(s_pakIO, &info) < 0) { m->eof = 1; flush_fill(m, st); return 0; }
    s_rdSt = st; s_rdGen = m->gen; s_rdT0 = plat_ms();
    s_rdSkip = (s32)(file - a0); s_rdLen = (s32)want;
    g_adbg[1]++;
    return 1;
}

static void mus_service(void)
{
    int st, best = -1;
    s32 bestQ = 0x7FFFFFFF;
    for (st = 0; st < MUSIC_STREAMS; st++) {
        MusStream *m = &s_st[st];
        s32 sig;
        if (!m->sspl) continue;
        sig = GetCurrentSignals() & m->sspl->sspl_SignalMask;
        if (sig) { WaitSignal(sig); ssplProcessSignals(m->sspl, sig, NULL); }
        if (!m->on) continue;
        if (m->started && !m->eof && !m->paused) {   /* every queued chunk played out: a gap */
            if (!queued(m)) { if (!m->dry) g_musUnderruns++; m->dry = 1; } else m->dry = 0;
        }
        if (m->eof && s_rdSt != st && !queued(m)) { plat_music_stop(st); continue; }
    }
    if (s_rdSt >= 0) {
        if (!io_done(s_pakIO)) return;
        { u32 d = plat_ms() - s_rdT0; if (d > g_rdMax) g_rdMax = d; g_rdSum += d; g_rdN++; }
        read_done();
    }
    if (s_driveBusy) return;                           /* speech is reading */
    /* next read: the stream with the least queued that has room for a big read
       (or has nothing queued yet) */
    for (st = 0; st < MUSIC_STREAMS; st++) {
        MusStream *m = &s_st[st];
        s32 q;
        if (!m->on || m->eof || m->pos >= limit_of(m)) continue;
        if (room(m) < READMIN && m->started) continue;
        q = (s32)(NBUF * BUFSZ) - room(m);
        if (q < bestQ) { bestQ = q; best = st; }
    }
    if (best >= 0) start_read(best);
}

static void stream_reset(MusStream *m)
{
    int i;
    if (m->sspl && m->started) {
        ssplAbort(m->sspl, NULL);
        ssplStopSpooler(m->sspl);
    }
    for (i = 0; i < NBUF; i++) m->busy[i] = 0;
    m->started = 0;
    m->fillIdx = -1; m->fillGot = 0;
}

void plat_music_stop(int st)
{
    MusStream *m;
#ifdef AUTOTEST
    sev_log(30, 0, st);
#endif
    if (!s_ok || st < 0 || st >= MUSIC_STREAMS) return;
    m = &s_st[st];
    stream_reset(m);
    m->gen++;                    /* a read still in flight for it is dropped */
    m->on = 0; m->paused = 0; m->num = -1;
}

u32 audio_state_word(void)   /* test overlay: read stream+1, drive busy, voice on/pending, per-stream on/started/eof/queued */
{
    u32 v = (u32)(s_rdSt + 1) | ((u32)s_driveBusy << 4); int st;
    for (st = 0; st < MUSIC_STREAMS; st++) {
        MusStream *m = &s_st[st];
        v |= (u32)((m->on ? 1 : 0) | (m->started ? 2 : 0) | (m->eof ? 4 : 0) | (queued(m) << 3)) << (8 + st * 6);
    }
    return v;
}
u32 g_svcCalls;   /* test barcode: refill calls */
u32 audio_debug_word(void)   /* test barcode: stream 0 state */
{
    MusStream *m = &s_st[0];
    return (u32)queued(m) | ((u32)(m->on != 0) << 4) | ((u32)(m->paused != 0) << 5) | ((u32)(m->started != 0) << 6) | ((u32)(s_rdSt == 0) << 7);
}
u32 audio_queued(void)   /* test bars: queued buffers per stream, 4 bits each, +8 if not playing */
{
    u32 v = 0; int st;
    for (st = 0; st < MUSIC_STREAMS; st++) {
        MusStream *m = &s_st[st];
        v |= (u32)((m->on && !m->paused) ? queued(m) : 8 + queued(m)) << (st * 4);
    }
    return v;
}
u32 g_svcLast;     /* plat_ms() of the last refill */
u32 g_svcGapMax;   /* test barcode: longest time between refills (ms) */
u32 g_svcDurMax;   /* test barcode: longest single refill (ms) */
void plat_audio_service(void)
{
    static u32 last;
    u32 now = plat_ms();
    if (last && now - last > g_svcGapMax) g_svcGapMax = now - last;
    last = now; g_svcLast = now;
    g_svcCalls++;
    if (!s_ok) return;
    mus_service();
    voice_service(0);
    { u32 d = plat_ms() - now; if (d > g_svcDurMax) g_svcDurMax = d; }
    { MusStream *m = &s_st[0]; g_adbg[2] = (u32)queued(m); }
}

int plat_music_play(int st, int num, u32 startTick, int vol, int loop)
{
    const MusEnt *e;
    MusStream *m;
    u32 off;
#ifdef AUTOTEST
    sev_log(29, num, st);
#endif
    if (!s_ok || st < 0 || st >= MUSIC_STREAMS || !s_st[st].sspl) return 0;
    m = &s_st[st];
    g_adbg[0]++;
    plat_music_stop(st);
    e = mus_find(num);
    if (!e) return 0;
    m->block = e->block; m->totalB = e->totalB; m->loopB = e->loopB; m->endB = e->endB;
    m->loop = loop;
    /* position: one byte per frame */
    off = startTick * s_musRate / 60;
    if (loop && m->endB > m->loopB && off >= m->endB) off = m->loopB + (off - m->endB) % (m->endB - m->loopB);
    off &= ~(u32)(RESYNC - 1);   /* land on an absolute SDX2 byte */
    if (off >= m->totalB) return 1;
    m->pos = off;
    m->num = num;
    m->eof = 0; m->on = 1; m->paused = 0; m->started = 0; m->dry = 0;
    m->fillIdx = -1; m->fillGot = 0;
    plat_music_volume(st, vol);
    if (off == 0) {
        HeadCache *hc = hc_find(num);
        u32 lim = limit_of(m);
        if (hc && hc->len <= lim) {
            deliver(m, st, hc->data, (s32)hc->len);
            flush_fill(m, st);
            m->pos = hc->len;
            if (m->pos >= lim) { if (m->loop && m->endB > m->loopB) m->pos = m->loopB; else m->eof = 1; }
            start_play(m);
        }
    }
    mus_service();
    return 1;
}

void plat_music_volume(int st, int vol)
{
    if (st < 0 || st >= MUSIC_STREAMS) return;
    set_gain(ST_IN(st), MUS_GAIN * vol / 127, 0);
    set_gain(ST_IN(st) + 1, 0, MUS_GAIN * vol / 127);
}

void plat_music_pause(int st, int p)
{
    MusStream *m;
    if (!s_ok || st < 0 || st >= MUSIC_STREAMS) return;
    m = &s_st[st];
    if (!m->sspl || !m->on) return;
    if (p && !m->paused) { if (m->started) ssplPause(m->sspl); m->paused = 1; }
    else if (!p && m->paused) { if (m->started) ssplResume(m->sspl); m->paused = 0; }
}

int plat_music_playing(int st) { return st >= 0 && st < MUSIC_STREAMS && s_st[st].on; }
