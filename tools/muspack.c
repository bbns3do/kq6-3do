/* Pack the streamed music (<num>.MUS, 22050 Hz SDX2 stereo from gmrender)
   into one file for the 3DO, as mono at 16000 Hz.

   Real 3DO drives take a tenth to a third of a second per seek, so the
   player reads big chunks from one file instead of small reads from many
   files; mono at 16 kHz cuts the data to 16 KB/s per stream (from 44), so
   three streams fit the drive's time even at the 3DO's ~320 ms per seek.

   usage: muspack <music dir> <out MUSIC.PAK>

   MUSIC.PAK (big-endian):
     "MPK1", u32 count, u32 rate, u32 resyncFrames, then count entries of
       u32 num, u32 block (2048-byte block where the song's data starts),
       u32 totalB, u32 loopB, u32 endB, 3 x u32 reserved
     padded to a whole block; then each song's SDX2 mono bytes (one byte per
     frame), each starting on a block boundary.  endB = where the song's events
     end (a looping song jumps from there to loopB). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dirent.h>

#define RESYNC 2048
#define IN_RATE 22050
#define OUT_RATE 16000
#define NTAP 31
#define BLK 2048

static int sq(int n) { return n < 0 ? -2 * n * n : 2 * n * n; }

static unsigned char enc1(int target, int *prev, int force_abs)
{
    int best = 0, bestErr = 1 << 30, n, cand[6], k, nc = 0;
    double r;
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

static int dec1(unsigned char b, int *prev)
{
    int x = (signed char)b, s = sq(x);
    if (x & 1) s += *prev;
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    *prev = s;
    return s;
}

static unsigned long rd32(const unsigned char *p) { return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3]; }
static void wr32(unsigned char *p, unsigned long v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

typedef struct { int num; unsigned long block, total, loop, end; } Ent;
static int cmp(const void *a, const void *b) { return ((const Ent *)a)->num - ((const Ent *)b)->num; }

int main(int argc, char **argv)
{
    DIR *d;
    struct dirent *e;
    Ent *ents = NULL;
    int n = 0, cap = 0, i;
    unsigned long idxBytes, block;
    unsigned char *hdr, zero[BLK];
    FILE *out;
    if (argc != 3) { fprintf(stderr, "usage: muspack <music dir> <out>\n"); return 1; }
    d = opendir(argv[1]);
    if (!d) { perror(argv[1]); return 1; }
    while ((e = readdir(d)) != NULL) {
        int num; char ext[8];
        if (sscanf(e->d_name, "%d.%3s", &num, ext) != 2 || strcmp(ext, "MUS")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; ents = realloc(ents, cap * sizeof(Ent)); }
        ents[n++].num = num;
    }
    closedir(d);
    qsort(ents, n, sizeof(Ent), cmp);
    idxBytes = 16 + (unsigned long)n * 32;
    idxBytes = (idxBytes + BLK - 1) / BLK * BLK;
    hdr = calloc(1, idxBytes);
    memset(zero, 0, BLK);
    out = fopen(argv[2], "wb");
    if (!out) { perror(argv[2]); return 1; }
    fwrite(hdr, 1, idxBytes, out);
    block = idxBytes / BLK;
    for (i = 0; i < n; i++) {
        char path[1024];
        unsigned char h[32], *in, *mono;
        unsigned long tot, frames, f;
        int pl = 0, pr = 0, pm = 0;
        FILE *fi;
        sprintf(path, "%s/%d.MUS", argv[1], ents[i].num);
        fi = fopen(path, "rb");
        if (!fi || fread(h, 1, 32, fi) != 32 || memcmp(h, "MUS1", 4)) { fprintf(stderr, "%s: bad\n", path); return 1; }
        tot = rd32(h + 4);
        in = malloc(tot + 1);
        if (fread(in, 1, tot, fi) != tot) { fprintf(stderr, "%s: short\n", path); return 1; }
        fclose(fi);
        {
            long nin = (long)(tot / 2), k, t;
            float *src = malloc((nin + 1) * sizeof(float)), *lp = malloc((nin + 1) * sizeof(float));
            static float tap[NTAP];
            unsigned long loopIn = rd32(h + 8) / 2, endIn = rd32(h + 12) / 2, loopOut;
            if (!tap[NTAP / 2]) {   /* windowed-sinc low-pass at 7.2 kHz */
                double fc = 7200.0 / IN_RATE, sum = 0;
                for (t = 0; t < NTAP; t++) {
                    double x = t - NTAP / 2, w = 0.54 - 0.46 * cos(2 * M_PI * t / (NTAP - 1));
                    tap[t] = (float)(w * (x == 0 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x)));
                    sum += tap[t];
                }
                for (t = 0; t < NTAP; t++) tap[t] /= (float)sum;
            }
            for (k = 0; k < nin; k++) src[k] = (float)(dec1(in[k * 2], &pl) + dec1(in[k * 2 + 1], &pr)) * 0.5f;
            for (k = 0; k < nin; k++) {
                float acc = 0;
                for (t = 0; t < NTAP; t++) { long j = k + t - NTAP / 2; if (j >= 0 && j < nin) acc += tap[t] * src[j]; }
                lp[k] = acc;
            }
            frames = (unsigned long)((double)nin * OUT_RATE / IN_RATE);
            loopOut = (unsigned long)((double)loopIn * OUT_RATE / IN_RATE);
            mono = malloc(frames + 1);
            for (f = 0; f < frames; f++) {
                double pos = (double)f * IN_RATE / OUT_RATE;
                long a = (long)pos;
                double fr = pos - a;
                double v = lp[a < nin ? a : nin - 1] * (1 - fr) + lp[a + 1 < nin ? a + 1 : nin - 1] * fr;
                int iv = (int)(v < 0 ? v - 0.5 : v + 0.5);
                if (iv > 32767) iv = 32767;
                if (iv < -32768) iv = -32768;
                mono[f] = enc1(iv, &pm, (f % RESYNC) == 0 || f == loopOut);
            }
            ents[i].loop = loopOut;
            ents[i].end = (unsigned long)((double)endIn * OUT_RATE / IN_RATE);
            if (ents[i].end > frames) ents[i].end = frames;
            free(src); free(lp);
        }
        ents[i].block = block;
        ents[i].total = frames;
        fwrite(mono, 1, frames, out);
        if (frames % BLK) fwrite(zero, 1, BLK - frames % BLK, out);
        block += (frames + BLK - 1) / BLK;
        free(in); free(mono);
    }
    memcpy(hdr, "MPK1", 4); wr32(hdr + 4, n); wr32(hdr + 8, OUT_RATE); wr32(hdr + 12, RESYNC);
    for (i = 0; i < n; i++) {
        unsigned char *p = hdr + 16 + i * 32;
        wr32(p, ents[i].num); wr32(p + 4, ents[i].block); wr32(p + 8, ents[i].total);
        wr32(p + 12, ents[i].loop); wr32(p + 16, ents[i].end);
    }
    fseek(out, 0, SEEK_SET);
    fwrite(hdr, 1, idxBytes, out);
    fclose(out);
    printf("%d songs, %lu blocks (%.1f MB)\n", n, block, block * 2048.0 / 1048576.0);
    return 0;
}
