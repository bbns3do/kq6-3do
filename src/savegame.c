/* Save / restore for the console port.

   Saved games use the same names as Sierra's interpreter so the game's own
   save dialog (SAVE.SC) works unchanged, including its Delete button:
     KQ6SG.DIR   directory: { u16 num, description, '\n' } ... u16 0xFFFF
                  (most recent first)
     KQ6SG.nnn   one saved game:
                    "K6SZ", description[36], then packed with lzrc.c:
                      u32 soundLen, sound state,
                      VM snapshot (script table + heap delta, see vm.c)
                  (older saves: "K6SV" with the same parts unpacked; still read)
   Packing roughly halves a save (about 2 KB): the 3DO has 32 KB for all
   games' saves.

   There is no keyboard, so the dialog's name box is pre-filled with a fresh
   "Save N - Place" (script 990 is patched to call SaveDefaultName instead of
   copying the newest save's name). */
#include <string.h>
#include <stdio.h>
#include "vm.h"
#include "lzrc.h"

#define COMMENT   36
#define MAXSAVES  20
#define GLOBAL_CUR_ROOM 11

typedef struct { int num; char desc[COMMENT]; } DirEnt;

static void file_name(char *d, int num) { sprintf(d, "KQ6SG.%03d", num); }

static int dir_read(DirEnt *e)
{
    u32 len, p = 0;
    const u8 *d = vfs_get("KQ6SG.DIR", &len);
    int n = 0;
    if (!d) return 0;
    while (p + 2 <= len && n < MAXSAVES) {
        u16 num = (u16)(d[p] | (d[p + 1] << 8));
        int k = 0;
        if (num == 0xFFFF) break;
        p += 2;
        while (p < len && d[p] != '\n' && d[p]) {
            if (k < COMMENT - 1) e[n].desc[k++] = (char)d[p];
            p++;
        }
        p++;
        e[n].desc[k] = 0;
        e[n].num = num;
        n++;
    }
    return n;
}

static int dir_write(const DirEnt *e, int n)
{
    u8 buf[MAXSAVES * (COMMENT + 3) + 2];
    u32 o = 0;
    int i;
    for (i = 0; i < n; i++) {
        u32 l = (u32)strlen(e[i].desc);
        buf[o++] = (u8)e[i].num; buf[o++] = (u8)(e[i].num >> 8);
        memcpy(buf + o, e[i].desc, l); o += l;
        buf[o++] = '\n';
    }
    buf[o++] = 0xFF; buf[o++] = 0xFF;
    return vfs_put("KQ6SG.DIR", buf, o);
}

/* GetSaveFiles gameName names nums -> count */
u16 k_GetSaveFiles(int argc, u16 *argv)
{
    DirEnt e[MAXSAVES];
    int n = dir_read(e), i;
    u16 names = argc > 1 ? argv[1] : 0, nums = argc > 2 ? argv[2] : 0;
    for (i = 0; i < n; i++) {
        if (names) { strncpy(HSTR(names + i * COMMENT), e[i].desc, COMMENT - 1); HSTR(names + i * COMMENT)[COMMENT - 1] = 0; }
        if (nums) HW(nums + i * 2, e[i].num);
    }
    if (names) HSTR(names + n * COMMENT)[0] = 0;
    return (u16)n;
}

/* N from a generated "Save N ..." name, else 0 (the 3DO has no sscanf) */
static int save_number(const char *d)
{
    int n = 0;
    if (strncmp(d, "Save ", 5)) return 0;
    for (d += 5; *d >= '0' && *d <= '9'; d++) n = n * 10 + (*d - '0');
    return (*d == ' ' || !*d) ? n : 0;
}

/* one more than the highest "Save N ..." number among the listed saves */
static int next_save_number(const DirEnt *e, int ne)
{
    int i, n, hi = 0;
    for (i = 0; i < ne; i++)
        if ((n = save_number(e[i].desc)) > hi) hi = n;
    return hi + 1;
}

static const char *place_name(int room);
long g_lastSave;   /* test overlay: size of the last save (negative: failed) */

/* A failed save (save memory full): Game::save puts up its "could not save"
   message while the wait cursor (the crown) is still set.  Show the normal
   pointer for it instead. */
static u16 save_failed(void)
{
    u16 game = HR(vm_globals() + 1 * 2), nc = HR(vm_globals() + 20 * 2), a[2];
    if (vm_is_object(game) && vm_is_object(nc)) {
        a[0] = nc; a[1] = 1;
        vm_invoke(game, vm_find_selector("setCursor"), 2, a);
    }
    return 0;
}

/* SaveGame gameName num description version -> TRUE if saved */
u16 k_SaveGame(int argc, u16 *argv)
{
    char fname[16], desc[COMMENT];
    DirEnt e[MAXSAVES];
    u32 max = 0x2000, o, n;      /* saves are ~3KB; grow only if needed */
    u8 *buf;
    int num = argc > 1 ? argv[1] : 0, ne, i, ok;
    memset(desc, 0, sizeof(desc));
    if (argc > 2 && argv[2]) strncpy(desc, HSTR(argv[2]), COMMENT - 1);
    /* overwriting a save that has a generated "Save N - Place" name: give it
       the number a new save would get, and the current place */
    {
        int dn, nn, k, over = 0;
        ne = dir_read(e);
        for (k = 0; k < ne; k++) if (e[k].num == num) over = 1;
        if (!desc[0])   /* no name given: the usual generated one */
            sprintf(desc, "Save %d - %s", next_save_number(e, ne), place_name((s16)HR(vm_globals() + GLOBAL_CUR_ROOM * 2)));
        dn = save_number(desc);
        if (over && dn > 0 && strstr(desc, " - ")) {
            nn = next_save_number(e, ne);
            sprintf(desc, "Save %d - %s", nn, place_name((s16)HR(vm_globals() + GLOBAL_CUR_ROOM * 2)));
        }
    }
    for (;;) {
        buf = (u8 *)plat_alloc(max);
        memcpy(buf, "K6SV", 4);
        memcpy(buf + 4, desc, COMMENT);
        o = 4 + COMMENT + 4;
        n = snd_save(buf + o, 512);
        buf[o - 4] = (u8)n; buf[o - 3] = (u8)(n >> 8); buf[o - 2] = 0; buf[o - 1] = 0;
        o += n;
        n = vm_snapshot(buf + o, max - o);
        if (n) break;
        plat_free(buf);
        if (max >= 0x12000) return save_failed();
        max *= 3;
    }
    o += n;
    {   /* pack everything after the description */
        u32 hd = 4 + COMMENT, pn;
        u8 *pk = (u8 *)plat_alloc(o + 64);
        pn = pk ? lzrc_pack(buf + hd, o - hd, pk + hd, o + 64 - hd) : 0;
        if (pn && hd + pn < o) {
            memcpy(pk, "K6SZ", 4);
            memcpy(pk + 4, desc, COMMENT);
            plat_free(buf);
            buf = pk; o = hd + pn;
        } else if (pk) plat_free(pk);
    }
    file_name(fname, num);
    ok = vfs_put(fname, buf, o);
    { extern long g_lastSave; g_lastSave = ok ? (long)o : -(long)o; }
    plat_log("SaveGame %s \"%s\": %lu bytes%s\n", fname, desc, (unsigned long)o, ok ? "" : " FAILED");
    plat_free(buf);
    if (!ok) return save_failed();
    /* directory: this game moves to the top */
    ne = dir_read(e);
    for (i = 0; i < ne; i++)
        if (e[i].num == num) { memmove(&e[i], &e[i + 1], sizeof(DirEnt) * (ne - i - 1)); ne--; break; }
    if (ne >= MAXSAVES) ne = MAXSAVES - 1;
    memmove(&e[1], &e[0], sizeof(DirEnt) * ne);
    e[0].num = num;
    strcpy(e[0].desc, desc);
    if (!dir_write(e, ne + 1)) {
        vfs_delete(fname);
        return save_failed();
    }
    return 1;
}

/* a save in the unpacked "K6SV" layout, in a buffer the caller frees */
static u8 *load_save(int num, u32 *len)
{
    char fname[16];
    const u8 *d;
    u8 *r;
    u32 n, hd = 4 + COMMENT;
    file_name(fname, num);
    d = vfs_get(fname, &n);
    if (!d || n < hd + 4) return NULL;
    if (!memcmp(d, "K6SV", 4)) {
        r = (u8 *)plat_alloc(n);
        if (!r) return NULL;
        memcpy(r, d, n);
        *len = n;
        return r;
    }
    if (memcmp(d, "K6SZ", 4)) return NULL;
    {
        u32 un = d[hd] | ((u32)d[hd + 1] << 8) | ((u32)d[hd + 2] << 16) | ((u32)d[hd + 3] << 24);
        if (un > 0x40000) return NULL;
        r = (u8 *)plat_alloc(hd + un + 4);
        if (!r) return NULL;
        if (lzrc_unpack(d + hd, n - hd, r + hd, un) != un) { plat_free(r); return NULL; }
        memcpy(r, "K6SV", 4);
        memcpy(r + 4, d + 4, COMMENT);
        *len = hd + un;
        return r;
    }
}

/* CheckSaveGame gameName num version */
u16 k_CheckSaveGame(int argc, u16 *argv)
{
    u32 len, sl;
    u16 ok;
    u8 *d = load_save(argc > 1 ? argv[1] : 0, &len);
    if (!d) return 0;
    sl = d[4 + COMMENT] | (d[4 + COMMENT + 1] << 8);
    ok = (u16)(4 + COMMENT + 4 + sl <= len && vm_snapshot_valid(d + 4 + COMMENT + 4 + sl, len - (4 + COMMENT + 4 + sl)));
    plat_free(d);
    return ok;
}

static u8 *s_pendingSnd;
static u8 *s_startupScreen;   /* office screen kept during the startup restore */
static u32 s_pendingSndLen;

/* RestoreGame gameName num version: does not return on success */
u16 k_RestoreGame(int argc, u16 *argv)
{
    u32 len, sl, off;
    u8 *copy;
    if (!k_CheckSaveGame(argc, argv)) return 0;
    copy = load_save(argc > 1 ? argv[1] : 0, &len);
    if (!copy) return 0;
    sl = copy[4 + COMMENT] | (copy[4 + COMMENT + 1] << 8);
    off = 4 + COMMENT + 4;
    if (s_pendingSnd) plat_free(s_pendingSnd);
    s_pendingSnd = (u8 *)plat_alloc(sl + 1);
    memcpy(s_pendingSnd, copy + off, sl);
    s_pendingSndLen = sl;
    snd_init();
    gfx_restore_reset();
    vm_restore_snapshot(copy + off + sl, len - off - sl);   /* longjmps */
    return 0;
}

/* called by the VM once the heap is back, before theGame::replay */
void kernel_after_restore(void)
{
    kernel_flush_events();
    if (s_startupScreen) { plat_free(s_startupScreen); s_startupScreen = NULL; }
    g_freezeAnimate = 0;
    if (s_pendingSnd) {
        snd_restore(s_pendingSnd, s_pendingSndLen);
        plat_free(s_pendingSnd);
        s_pendingSnd = NULL;
    }
}

/* where the player is, for save names */
static const char *place_name(int room)
{
    if (room < 200) return "Opening";
    if (room < 300) return "Isle of the Crown";
    if (room < 380) return "Sacred Mountain";
    if (room < 450) return "Catacombs";
    if (room < 500) return "Isle of Wonder";
    if (room < 550) return "Isle of the Beast";
    if (room < 600) return "Isle of the Mists";
    if (room < 700) return "Realm of the Dead";
    return "Castle";
}

/* SaveDefaultName dest names: write "Save N - Place" (N one past the highest
   existing save number) into dest; replaces the dialog's StrCpy */
u16 k_SaveDefaultName(int argc, u16 *argv)
{
    u16 dest = argc > 0 ? argv[0] : 0;
    DirEnt e[MAXSAVES];
    (void)argv;
    if (!dest) return 0;
    sprintf(HSTR(dest), "Save %d - %s", next_save_number(e, dir_read(e)), place_name((s16)HR(vm_globals() + GLOBAL_CUR_ROOM * 2)));
    return dest;
}

/* HaveSaves -> number of saved games (used by the patched password room) */
u16 k_HaveSaves(int argc, u16 *argv)
{
    DirEnt e[MAXSAVES];
    (void)argc; (void)argv;
    return (u16)dir_read(e);
}
