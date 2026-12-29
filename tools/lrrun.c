/* Minimal headless libretro frontend: lrrun core.so game.iso frames inputscript outdir
   input script lines: "<frame> <buttons>" where buttons is a string of: U D L R A B C S X (or '-' for none)
   and "<frame> dump <name>" */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include "libretro.h"

static unsigned s_fmt = RETRO_PIXEL_FORMAT_0RGB1555;
static unsigned char s_frame[1024 * 1024 * 4];
static unsigned s_w, s_h;
static int s_buttons[16];
static const char *s_sysdir = ".";

static void lg(enum retro_log_level l, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    if (l >= RETRO_LOG_WARN || getenv("LRVERBOSE")) vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static bool env(unsigned cmd, void *data)
{
    switch (cmd) {
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: s_fmt = *(unsigned *)data; return true;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: *(const char **)data = s_sysdir; return true;
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: ((struct retro_log_callback *)data)->log = lg; return true;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE: *(bool *)data = true; return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        struct retro_variable *v = (struct retro_variable *)data;
        v->value = NULL;
        if (!strcmp(v->key, "opera_bios") && getenv("OPERA_BIOS")) { v->value = getenv("OPERA_BIOS"); return true; }
        if (!strcmp(v->key, "opera_random_seed")) { v->value = getenv("OPERA_SEED") ? getenv("OPERA_SEED") : "1"; return true; }
        return false;
    }
    default: return false;
    }
}

static void video(const void *data, unsigned w, unsigned h, size_t pitch)
{
    unsigned x, y;
    if (!data) return;
    s_w = w; s_h = h;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            unsigned r, g, b;
            if (s_fmt == RETRO_PIXEL_FORMAT_XRGB8888) {
                unsigned v = ((const unsigned *)((const char *)data + y * pitch))[x];
                r = (v >> 16) & 255; g = (v >> 8) & 255; b = v & 255;
            } else if (s_fmt == RETRO_PIXEL_FORMAT_RGB565) {
                unsigned v = ((const unsigned short *)((const char *)data + y * pitch))[x];
                r = (v >> 11) << 3; g = ((v >> 5) & 63) << 2; b = (v & 31) << 3;
            } else {
                unsigned v = ((const unsigned short *)((const char *)data + y * pitch))[x];
                r = ((v >> 10) & 31) << 3; g = ((v >> 5) & 31) << 3; b = (v & 31) << 3;
            }
            s_frame[(y * w + x) * 3] = r; s_frame[(y * w + x) * 3 + 1] = g; s_frame[(y * w + x) * 3 + 2] = b;
        }
}
static FILE *s_aout;
static void audio(int16_t l, int16_t r) { if (s_aout) { fwrite(&l, 2, 1, s_aout); fwrite(&r, 2, 1, s_aout); } }
static size_t audiob(const int16_t *d, size_t f) { if (s_aout) fwrite(d, 4, f, s_aout); return f; }
static void poll(void) {}
static int16_t input(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
    (void)dev; (void)idx;
    if (port != 0) return 0;
    if (id < 16) return (int16_t)s_buttons[id];
    return 0;
}

static void dump(const char *dir, const char *name)
{
    char p[512];
    FILE *f;
    sprintf(p, "%s/%s.ppm", dir, name);
    f = fopen(p, "wb");
    fprintf(f, "P6\n%u %u\n255\n", s_w, s_h);
    fwrite(s_frame, 1, s_w * s_h * 3, f);
    fclose(f);
    fprintf(stderr, "dumped %s (%ux%u)\n", p, s_w, s_h);
}

int main(int argc, char **argv)
{
    void *h;
    struct retro_game_info gi;
    long frames, i;
    static char lines[8192][64];
    int nl = 0, li = 0;
    FILE *in;
    void (*set_env)(retro_environment_t), (*set_video)(retro_video_refresh_t), (*set_audio)(retro_audio_sample_t),
         (*set_audiob)(retro_audio_sample_batch_t), (*set_poll)(retro_input_poll_t), (*set_input)(retro_input_state_t),
         (*init)(void), (*run)(void);
    bool (*load)(const struct retro_game_info *);
    if (argc < 6) { fprintf(stderr, "usage\n"); return 1; }
    h = dlopen(argv[1], RTLD_NOW);
    if (!h) { fprintf(stderr, "%s\n", dlerror()); return 1; }
#define SYM(v, n) *(void **)&v = dlsym(h, n)
    SYM(set_env, "retro_set_environment"); SYM(set_video, "retro_set_video_refresh");
    SYM(set_audio, "retro_set_audio_sample"); SYM(set_audiob, "retro_set_audio_sample_batch");
    SYM(set_poll, "retro_set_input_poll"); SYM(set_input, "retro_set_input_state");
    SYM(init, "retro_init"); SYM(run, "retro_run"); SYM(load, "retro_load_game");
    set_env(env); set_video(video); set_audio(audio); set_audiob(audiob); set_poll(poll); set_input(input);
    if (getenv("AUDIOOUT")) s_aout = fopen(getenv("AUDIOOUT"), "wb");
    init();
    memset(&gi, 0, sizeof(gi));
    gi.path = argv[2];
    if (!load(&gi)) { fprintf(stderr, "load failed\n"); return 1; }
    {
        void (*setdev)(unsigned, unsigned);
        SYM(setdev, "retro_set_controller_port_device");
        if (setdev) setdev(0, RETRO_DEVICE_JOYPAD);
    }
    frames = atol(argv[3]);
    in = fopen(argv[4], "r");
    while (in && nl < 8192 && fgets(lines[nl], 64, in)) if (lines[nl][0] != '#') nl++;
    if (in) fclose(in);
    for (i = 0; i < frames; i++) {
        while (li < nl && atol(lines[li]) <= i) {
            char a[32], b[32];
            a[0] = b[0] = 0;
            sscanf(lines[li], "%*ld %31s %31s", a, b);
            if (!strcmp(a, "dump")) { run(); i++; dump(argv[5], b); }
            else {
                const char *c;
                memset(s_buttons, 0, sizeof(s_buttons));
                for (c = a; *c; c++) switch (*c) {
                    case 'U': s_buttons[RETRO_DEVICE_ID_JOYPAD_UP] = 1; break;
                    case 'D': s_buttons[RETRO_DEVICE_ID_JOYPAD_DOWN] = 1; break;
                    case 'L': s_buttons[RETRO_DEVICE_ID_JOYPAD_LEFT] = 1; break;
                    case 'R': s_buttons[RETRO_DEVICE_ID_JOYPAD_RIGHT] = 1; break;
                    case 'A': s_buttons[RETRO_DEVICE_ID_JOYPAD_Y] = 1; break;
                    case 'B': s_buttons[RETRO_DEVICE_ID_JOYPAD_B] = 1; break;
                    case 'C': s_buttons[RETRO_DEVICE_ID_JOYPAD_A] = 1; break;
                    case 'S': s_buttons[RETRO_DEVICE_ID_JOYPAD_START] = 1; break;
                    case 'X': s_buttons[RETRO_DEVICE_ID_JOYPAD_SELECT] = 1; break;
                    case 'l': s_buttons[RETRO_DEVICE_ID_JOYPAD_L] = 1; break;
                    case 'r': s_buttons[RETRO_DEVICE_ID_JOYPAD_R] = 1; break;
                }
            }
            li++;
        }
        run();
    }
    dump(argv[5], "last");
    return 0;
}
