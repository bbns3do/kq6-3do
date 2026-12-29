/* RES.PAK: all resource files in one archive, so the disc directory stays
   small.  "PAK1", u32 count, then count x { char name[12], u32 off, u32 len }
   sorted by name (little-endian).  Loaded once; lookups are a binary search. */
#include <string.h>
#include "sci.h"

static u8 *s_idx;
static u32 s_n;
static int s_tried;

#define RD32(p) ((u32)(p)[0] | ((u32)(p)[1] << 8) | ((u32)(p)[2] << 16) | ((u32)(p)[3] << 24))

static void pak_open(void)
{
    u8 h[8];
    s_tried = 1;
    if (!plat_read_part("RES.PAK", 0, 8, h) || memcmp(h, "PAK1", 4)) return;
    s_n = RD32(h + 4);
    s_idx = (u8 *)plat_alloc(s_n * 20);
    if (!plat_read_part("RES.PAK", 8, s_n * 20, s_idx)) { plat_free(s_idx); s_idx = NULL; s_n = 0; }
}

int pak_find(const char *name, u32 *off, u32 *len)
{
    s32 lo = 0, hi;
    if (!s_tried) pak_open();
    if (!s_idx) return 0;
    hi = (s32)s_n - 1;
    while (lo <= hi) {
        s32 mid = (lo + hi) / 2;
        const u8 *e = s_idx + mid * 20;
        int c = strncmp(name, (const char *)e, 12);
        if (!c) { *off = RD32(e + 12); *len = RD32(e + 16); return 1; }
        if (c < 0) hi = mid - 1; else lo = mid + 1;
    }
    return 0;
}

/* whole resource file from the archive, or NULL */
u8 *pak_load(const char *name, u32 *len)
{
    u32 off;
    u8 *b;
    if (!pak_find(name, &off, len)) return NULL;
    b = (u8 *)plat_alloc(*len ? *len : 1);
    if (!plat_read_part("RES.PAK", off, *len, b)) { plat_free(b); return NULL; }
    return b;
}
