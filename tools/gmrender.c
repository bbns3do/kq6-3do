/* Render a KQ6 (SCI1.1) song's General MIDI track through FluidSynth and
   encode it as 3DO SDX2 stereo (22050 Hz) for streaming.  Also turns a raw digital clip into the same format.

   usage: gmrender <font.sf2> <song.SND> <out.MUS>
          gmrender -pcm <clip.raw (u8 mono)> <rate> <out.MUS>

   Output file (big-endian header, 32 bytes):
     "MUS1", u32 dataBytes, u32 loopByte, u32 endByte, u32 rate, u32 resyncFrames, 8 reserved
   followed by SDX2 stereo bytes (L,R interleaved).  endByte = where the song's
   events end (loop jumps from here to loopByte); data after it is release tail. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <fluidsynth.h>

#define RATE 22050
#define RESYNC 2048   /* force an absolute SDX2 byte every N frames */
#define GAIN 0.55f

static unsigned char *load(const char *p, long *n)
{
    FILE *f = fopen(p, "rb");
    unsigned char *b;
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc(*n);
    if (fread(b, 1, *n, f) != (size_t)*n) exit(1);
    fclose(f);
    return b;
}

typedef struct {
    const unsigned char *d;
    long n, p;
    long next;        /* absolute tick of next event */
    int status, done;
} Chan;

static int read_delta(Chan *c)
{
    int t = 0;
    while (c->p < c->n && c->d[c->p] == 0xF8) { t += 240; c->p++; }
    if (c->p >= c->n) { c->done = 1; return 0; }
    t += c->d[c->p++];
    return t;
}

/* --- SDX2 encoder --- */
static int sq(int n) { return n < 0 ? -2 * n * n : 2 * n * n; }

static unsigned char enc1(int target, int *prev, int force_abs)
{
    int best = 0, bestErr = 1 << 30, n, cand[6], k, nc = 0;
    double r;
    /* absolute (even) candidates */
    r = sqrt(fabs((double)target) / 2.0);
    n = (int)r; if (target < 0) n = -n;
    cand[nc++] = n & ~1; cand[nc++] = (n & ~1) + (target < 0 ? -2 : 2);
    if (!force_abs) {
        int dlt = target - *prev;
        r = sqrt(fabs((double)dlt) / 2.0);
        n = (int)r; if (dlt < 0) n = -n;
        cand[nc++] = n | 1; cand[nc++] = (n | 1) + (dlt < 0 ? -2 : 2); cand[nc++] = (n | 1) - (dlt < 0 ? -2 : 2);
    }
    for (k = 0; k < nc; k++) {
        int c = cand[k], val, err;
        if (c < -128 || c > 127) continue;
        val = (c & 1) ? *prev + sq(c) : sq(c);
        if (val < -32768 || val > 32767) continue;
        err = abs(val - target);
        if (err < bestErr) { bestErr = err; best = c; }
    }
    *prev = (best & 1) ? *prev + sq(best) : sq(best);
    return (unsigned char)(signed char)best;
}


static void write_mus(const char *path, short *pcm, long totalFrames, long loopFrame, long endFrame)
{
    unsigned char *enc = malloc(totalFrames * 2);
    int prevL = 0, prevR = 0;
    long i;
    FILE *out;
    for (i = 0; i < totalFrames; i++) {
        int force = (i % RESYNC) == 0 || i == loopFrame;
        enc[i * 2] = enc1(pcm[i * 2], &prevL, force);
        enc[i * 2 + 1] = enc1(pcm[i * 2 + 1], &prevR, force);
    }
    out = fopen(path, "wb");
    if (!out) { perror(path); exit(1); }
    {
        unsigned char h[32];
        unsigned long v[5];
        int k;
        memset(h, 0, 32);
        memcpy(h, "MUS1", 4);
        v[0] = totalFrames * 2; v[1] = loopFrame * 2; v[2] = endFrame * 2; v[3] = RATE; v[4] = RESYNC;
        for (k = 0; k < 5; k++) {
            h[4 + k * 4] = v[k] >> 24; h[5 + k * 4] = v[k] >> 16; h[6 + k * 4] = v[k] >> 8; h[7 + k * 4] = v[k];
        }
        fwrite(h, 1, 32, out);
    }
    fwrite(enc, 1, totalFrames * 2, out);
    {   /* pad to whole 2048-byte CD blocks: the player reads whole blocks asynchronously */
        long sz = 32 + (long)totalFrames * 2;
        while (sz % 2048) { fputc(0, out); sz++; }
    }
    fclose(out);
    free(enc);
}

static int pcm_mode(int argc, char **argv)
{
    long n, i, frames;
    unsigned char *u = load(argv[2], &n);
    int rate = atoi(argv[3]);
    short *pcm;
    frames = (long)((double)n * RATE / rate);
    pcm = malloc(frames * 2 * sizeof(short));
    for (i = 0; i < frames; i++) {
        double pos = (double)i * rate / RATE;
        long a = (long)pos;
        double f = pos - a;
        double s0 = u[a < n ? a : n - 1] - 128.0, s1 = u[a + 1 < n ? a + 1 : n - 1] - 128.0;
        int v = (int)((s0 + (s1 - s0) * f) * 256.0 * 0.9);
        pcm[i * 2] = pcm[i * 2 + 1] = (short)v;
    }
    write_mus(argv[4], pcm, frames, 0, frames);
    printf("%s: digital %ld frames\n", argv[2], frames);
    (void)argc;
    return 0;
}

int main(int argc, char **argv)
{
    long nsnd, p, nchan = 0, i;
    unsigned char *snd;
    const unsigned char *d;
    Chan ch[16];
    long tick = 0, endTick = -1, loopTick = 0, totalFrames, frame = 0, loopFrame, endFrame, tailFrames = RATE;
    short *pcm;
    long cap = RATE * 60 * 4, done = 0;
    int found = 0, want_type;
    fluid_settings_t *set;
    fluid_synth_t *syn;

    if (argc >= 5 && !strcmp(argv[1], "-pcm")) return pcm_mode(argc, argv);
    if (argc < 4) { fprintf(stderr, "usage\n"); return 1; }
    snd = load(argv[2], &nsnd);
    d = snd + 2 + snd[1]; nsnd -= 2 + snd[1];

    /* General MIDI track (type 7), else the MT-32 one (12: KQ6's GM map is identity) */
    for (want_type = 7; want_type >= 0 && !found; want_type = want_type == 7 ? 12 : -1) {
        p = (d[0] == 0xF0) ? 8 : 0;
        while (p < nsnd && d[p] != 0xFF) {
            int t = d[p++];
            long q = p;
            while (q < nsnd && d[q] != 0xFF) q += 6;
            if (t == want_type && !found) {
                long r;
                for (r = p; r < q; r += 6) {
                    unsigned off = d[r + 2] | (d[r + 3] << 8), sz = d[r + 4] | (d[r + 5] << 8);
                    if (off + sz > (unsigned)nsnd || sz < 2 || d[off] == 0xFE || nchan >= 16) continue;
                    ch[nchan].d = d + off + 2; ch[nchan].n = sz - 2; ch[nchan].p = 0;
                    ch[nchan].status = 0; ch[nchan].done = 0;
                    ch[nchan].next = read_delta(&ch[nchan]);
                    nchan++;
                }
                found = nchan > 0;
            }
            p = q + 1;
        }
    }
    if (!found) { fprintf(stderr, "%s: no GM/MT-32 track\n", argv[2]); return 2; }

    set = new_fluid_settings();
    fluid_settings_setnum(set, "synth.sample-rate", RATE);
    fluid_settings_setnum(set, "synth.gain", GAIN);
    fluid_settings_setint(set, "synth.polyphony", 128);
    syn = new_fluid_synth(set);
    if (fluid_synth_sfload(syn, argv[1], 1) < 0) { fprintf(stderr, "sf2\n"); return 1; }
    for (i = 0; i < 16; i++) {   /* SCI GM driver: pitch bend range 12 semitones */
        fluid_synth_cc(syn, i, 101, 0); fluid_synth_cc(syn, i, 100, 0);
        fluid_synth_cc(syn, i, 6, 12); fluid_synth_cc(syn, i, 38, 0);
    }
    pcm = malloc(cap * 2 * sizeof(short));

    for (;;) {
        int alive = 0;
        long want;
        for (i = 0; i < nchan; i++) {
            Chan *c = &ch[i];
            while (!c->done && c->next <= tick) {
                int b, st, d1 = 0, d2 = 0, chn;
                if (c->p >= c->n) { c->done = 1; break; }
                b = c->d[c->p];
                if (b & 0x80) { st = b; c->p++; c->status = st; } else st = c->status;
                if (st == 0xFC) { c->done = 1; break; }
                if (st == 0xF0) { while (c->p < c->n && c->d[c->p] != 0xF7) c->p++; c->p++; }
                else {
                    switch (st & 0xF0) {
                    case 0xC0: case 0xD0: d1 = c->d[c->p++]; break;
                    default: d1 = c->d[c->p++]; d2 = c->d[c->p++]; break;
                    }
                    chn = st & 0x0F;
                    if (chn == 15) {
                        if ((st & 0xF0) == 0xC0 && d1 == 127) loopTick = tick;
                    } else if ((st & 0xF0) == 0xB0 && (d1 == 0x4B || d1 == 0x4C || d1 == 0x4E || d1 == 0x50 || d1 == 0x51 || d1 == 0x60)) {
                        /* SCI-specific controllers: not sent to the device */
                    } else {
                        switch (st & 0xF0) {
                        case 0x80: fluid_synth_noteoff(syn, chn, d1); break;
                        case 0x90: if (d2) fluid_synth_noteon(syn, chn, d1, d2); else fluid_synth_noteoff(syn, chn, d1); break;
                        case 0xA0: fluid_synth_key_pressure(syn, chn, d1, d2); break;
                        case 0xB0: fluid_synth_cc(syn, chn, d1, d2); break;
                        case 0xC0: fluid_synth_program_change(syn, chn, d1); break;
                        case 0xD0: fluid_synth_channel_pressure(syn, chn, d1); break;
                        case 0xE0: fluid_synth_pitch_bend(syn, chn, d1 | (d2 << 7)); break;
                        }
                    }
                }
                c->next += read_delta(c);
            }
            if (!c->done) alive = 1;
        }
        if (!alive) { endTick = tick; break; }
        if (tick > 60L * 60 * 15) { fprintf(stderr, "song too long, cut\n"); endTick = tick; break; }
        want = (long)((tick + 1) * RATE / 60) - done;
        if (frame + want + tailFrames > cap) { cap *= 2; pcm = realloc(pcm, cap * 2 * sizeof(short)); }
        fluid_synth_write_s16(syn, want, pcm + frame * 2, 0, 2, pcm + frame * 2, 1, 2);
        frame += want; done += want;
        tick++;
    }
    endFrame = frame;
    for (i = 0; i < 16; i++) fluid_synth_all_notes_off(syn, i);
    if (frame + tailFrames > cap) { cap = frame + tailFrames; pcm = realloc(pcm, cap * 2 * sizeof(short)); }
    fluid_synth_write_s16(syn, tailFrames, pcm + frame * 2, 0, 2, pcm + frame * 2, 1, 2);
    totalFrames = frame + tailFrames;
    loopFrame = (long)loopTick * RATE / 60;
    write_mus(argv[3], pcm, totalFrames, loopFrame, endFrame);
    if (getenv("WAVOUT")) {
        FILE *w = fopen(getenv("WAVOUT"), "wb");
        unsigned int sz = totalFrames * 4, v;
        fwrite("RIFF", 1, 4, w); v = 36 + sz; fwrite(&v, 4, 1, w); fwrite("WAVEfmt ", 1, 8, w);
        v = 16; fwrite(&v, 4, 1, w); v = 1 | (2 << 16); fwrite(&v, 4, 1, w); v = RATE; fwrite(&v, 4, 1, w);
        v = RATE * 4; fwrite(&v, 4, 1, w); v = 4 | (16 << 16); fwrite(&v, 4, 1, w);
        fwrite("data", 1, 4, w); fwrite(&sz, 4, 1, w); fwrite(pcm, 4, totalFrames, w); fclose(w);
    }
    printf("%s: %ld ticks (%.1fs), loop at %.1fs, %ld bytes\n", argv[2], endTick, endTick / 60.0, loopTick / 60.0, totalFrames * 2);
    delete_fluid_synth(syn);
    delete_fluid_settings(set);
    return 0;
}
