/* Fixed memory regions ("arenas") managed by the game itself.

   The 3DO heap fragments over a long session: hundreds of KB stay free, but
   in pieces too small for a dialog window or a room picture.  So at startup,
   while memory is still in one piece, the game claims whole regions for the
   big users (the resource cache; windows, movies and the help screen) and
   allocates inside them here.  Blocks are kept in address order; freeing
   merges neighbours, so emptying a region always gives back one piece. */
#include <stddef.h>
#include "sci.h"

#define HDR 8u                      /* u32 size incl. header, u32 used flag */
#define ALIGN(n) (((n) + 7u) & ~7u)

void arena_init(Arena *a, void *mem, u32 size)
{
    a->base = (u8 *)mem;
    a->size = mem ? (size & ~7u) : 0;
    a->used = 0;
    if (a->size >= HDR) {
        ((u32 *)a->base)[0] = a->size;
        ((u32 *)a->base)[1] = 0;
    }
}

int arena_owns(const Arena *a, const void *p)
{
    return a->size && (const u8 *)p >= a->base && (const u8 *)p < a->base + a->size;
}

void *arena_alloc(Arena *a, u32 size)
{
    u32 need = ALIGN(size + HDR), off = 0;
    if (!a->size) return NULL;
    while (off < a->size) {
        u32 *h = (u32 *)(a->base + off), bs = h[0];
        if (bs < HDR || off + bs > a->size) return NULL;   /* corrupt: refuse */
        if (!h[1] && bs >= need) {
            if (bs - need >= HDR + 16) {                     /* split */
                u32 *t = (u32 *)(a->base + off + need);
                t[0] = bs - need; t[1] = 0;
                h[0] = need;
            }
            h[1] = 1;
            a->used += h[0];
            return h + 2;
        }
        off += bs;
    }
    return NULL;
}

void arena_free(Arena *a, void *p)
{
    u32 *h = (u32 *)p - 2, off = 0, *prev = NULL;
    if (!arena_owns(a, p) || !h[1]) return;
    h[1] = 0;
    a->used -= h[0];
    /* merge each free block with the free blocks that follow it */
    while (off < a->size) {
        u32 *b = (u32 *)(a->base + off);
        if (b[0] < HDR || off + b[0] > a->size) break;
        if (!b[1] && prev && !prev[1]) { prev[0] += b[0]; off += b[0]; continue; }
        prev = b;
        off += b[0];
    }
}

u32 arena_largest_free(const Arena *a)
{
    u32 off = 0, best = 0;
    while (off < a->size) {
        const u32 *h = (const u32 *)(a->base + off);
        if (h[0] < HDR || off + h[0] > a->size) break;
        if (!h[1] && h[0] - HDR > best) best = h[0] - HDR;
        off += h[0];
    }
    return best;
}
