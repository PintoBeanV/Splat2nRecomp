/* Splat2PC test cheats (2026-11-28), for testing only (offline, single player): shown as checkboxes on the menu's
 * Testing page (testing.h toggles). Environment for automated runs: SPLAT_INFINK=1 starts with infinite ink on.
 *
 * Infinite ink. Found with ink_scan.c (SPLAT_INKSCAN) and write watches, version 5.5.2:
 *   - 0x7101002410 = the player's per-frame update (reached only through a virtual call; this = player object);
 *     it calls 0x710108b268 (the ink tank's update) with x0 = [player + 0xF80] = the ink tank object.
 *   - ink tank object: +0 = its player, +48 = the tank fill 0..1 as an OBFUSCATED float (the game scrambles it with a key
 *     at [[0x7102cff000 + 488]]; read by 0x71000c04e8, written by 0x71000c041c(x0 = &value, s0 = value)), +52 / +60 =
 *     plain copies for the HUD gauge (why a plain memory scan finds only those).
 * The cheat wraps the player update and, after it, stores 1.0 through the game's own setter: the tank is full again
 * before anything reads it next frame (shots and bombs still take their ink, so a bomb is never refused).
 *
 * Infinite Power Eggs (M007, 2026-11-29). The game keeps its save data in memory in the same order as the plain save
 * block (save_snap.c -> saves\<slot>\progress.bin): u32 0x3cbb4 = Power Eggs. The live copy is found by searching the
 * guest heap for the Hero Mode level records (0x3ad48, 0x3c bytes each: level ids, states, best times) of the slot's
 * progress.bin, then the egg field (same distance) is kept at EGG_FILL while the cheat is on. Spending eggs (Sheldon's
 * upgrades) works and is refilled; the value is written into the save the next time the game saves. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <windows.h>
#include "hostrt.h"
#include "testing.h"

#define PLAYER_CALC   0x7101002410ull
#define OBF_SET_F32   0x71000c041cull
#define PLAYER_INK    0xF80
#define INK_FILL      48
#define PLAYER_POS    0x748      /* world position x y z (floats; copies at +0x754, +0xeb0); tools/48_posscan.py, 2026-12-04 */

static volatile int g_inf_ink, g_inf_eggs;
static void (*g_player_calc)(Ctx *c);
static void (*g_obf_set)(Ctx *c);
static long long g_ink_refills;

#define SAVE_LEVELS   0x3ad48      /* progress.bin: Hero Mode level records */
#define SAVE_SIG_LEN  0x258        /* 10 records: the search signature */
#define SAVE_EGGS     0x3cbb4      /* progress.bin: u32 Power Eggs */
#define EGG_FILL      9999u
#define EGG_MAX_HITS  4
void os_heap_range(uint64_t *base, uint64_t *size);      /* hle_os.c */
static uint64_t g_egg_at[EGG_MAX_HITS]; static int g_egg_n;
static ULONGLONG g_egg_next_scan;
static int egg_valid(uint64_t a) { uint32_t v = *(volatile uint32_t *)(uintptr_t)a; return v <= 999999u; }
static void egg_scan(void) {      /* game thread; about 0.5 s for a few GB of heap, at most once every 10 s while unfound */
    char path[MAX_PATH]; const char *slot = getenv("SPLAT_SAVE");
    snprintf(path, sizeof path, "saves\\%s\\progress.bin", slot && slot[0] ? slot : "splat2");
    unsigned char sig[SAVE_SIG_LEN]; uint32_t want = 0;
    FILE *f = fopen(path, "rb");
    if (!f) { printf("splat_cheat: infinite power eggs: no %s yet (the game has not loaded or saved this slot)\n", path); return; }
    int ok = fseek(f, SAVE_LEVELS, SEEK_SET) == 0 && fread(sig, 1, sizeof sig, f) == sizeof sig && fseek(f, SAVE_EGGS, SEEK_SET) == 0 && fread(&want, 4, 1, f) == 1;
    fclose(f);
    if (!ok) return;
    {   /* a save without Hero Mode records is all -1 / 0 there: too plain to search for (it could match other memory) */
        int recs = 0; for (int r = 0; r + 4 <= SAVE_SIG_LEN; r += 0x3c) { int32_t id; memcpy(&id, sig + r, 4); recs += id != -1; }
        if (recs < 2) { printf("splat_cheat: infinite power eggs: this slot has no Hero Mode progress yet (start Octo Canyon first)\n"); return; }
    }
    uint64_t sig0; memcpy(&sig0, sig, 8);
    uint64_t base, size; os_heap_range(&base, &size);
    ULONGLONG t0 = GetTickCount64(); int n = 0;
    for (uint64_t p = base; p < base + size && n < EGG_MAX_HITS; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)p, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; if (end > base + size) end = base + size;
        if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY)) && !(mi.Protect & PAGE_GUARD))
            for (uint64_t q = (p + 7) & ~7ull; q + (SAVE_EGGS - SAVE_LEVELS) + 4 <= end && n < EGG_MAX_HITS; q += 8)
                if (*(const uint64_t *)(uintptr_t)q == sig0 && !memcmp((const void *)(uintptr_t)q, sig, sizeof sig)) {
                    uint64_t a = q + (SAVE_EGGS - SAVE_LEVELS);
                    if (*(volatile uint32_t *)(uintptr_t)a == want || *(volatile uint32_t *)(uintptr_t)a == EGG_FILL) g_egg_at[n++] = a;      /* the count must match the save file's */
                }
        p = end;
    }
    g_egg_n = n;
    printf("splat_cheat: infinite power eggs: %d live copies of the save data found in %llu ms (save file: %u eggs)", n, GetTickCount64() - t0, want);
    for (int i = 0; i < n; i++) printf("%s heap+%llx = %u", i ? "," : ":", (unsigned long long)(g_egg_at[i] - base), *(volatile uint32_t *)(uintptr_t)g_egg_at[i]);
    printf("\n"); fflush(stdout);
}
static void egg_fill(void) {
    if (!g_egg_n) {
        ULONGLONG now = GetTickCount64();
        if (now < g_egg_next_scan) return;
        g_egg_next_scan = now + 10000;
        egg_scan();
        if (!g_egg_n) return;
    }
    for (int i = 0; i < g_egg_n; i++) {
        if (!egg_valid(g_egg_at[i])) { g_egg_n = 0; return; }      /* the memory was reused: search again */
        volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)g_egg_at[i];
        if (*v < EGG_FILL) *v = EGG_FILL;
    }
}

static void player_calc_hook(Ctx *c) {
    uint64_t pl = c->x[0];
    if (pl) {      /* input replay safety net: back on the recorded position before this update (hle_hid.c hid_input_snap) */
        int hid_input_snap(uint64_t, float *); float to[3];
        if (hid_input_snap(pl, to)) {
            static const int offs[3] = {PLAYER_POS, 0x754, 0xeb0};      /* the position and its two copies */
            float *p0 = (float *)(uintptr_t)(pl + PLAYER_POS); float cur[3] = {p0[0], p0[1], p0[2]};
            for (int i = 0; i < 3; i++) { float *p = (float *)(uintptr_t)(pl + offs[i]);
                if (fabsf(p[0] - cur[0]) < 1 && fabsf(p[1] - cur[1]) < 1 && fabsf(p[2] - cur[2]) < 1) { p[0] = to[0]; p[1] = to[1]; p[2] = to[2]; } }
        }
    }
    g_player_calc(c);
    if (pl) { void hid_input_player(uint64_t, float, float, float); const float *p = (const float *)(uintptr_t)(pl + PLAYER_POS); hid_input_player(pl, p[0], p[1], p[2]); }      /* drift check */
    { void hid_input_anchor(void); hid_input_anchor(); }      /* input recording/replay: the player acts from here */
    {   /* SPLAT_POSSCAN=1 (2026-12-04, search aid): the player object's first 8 KB every 30 player updates -> logs/posscan.bin */
        static int on = -1; static FILE *f; static unsigned n;
        if (on < 0) { on = getenv("SPLAT_POSSCAN") && atoi(getenv("SPLAT_POSSCAN")); if (on) f = fopen("logs\\posscan.bin", "wb"); if (!f) on = 0; }
        if (on && pl && n++ % 30 == 0) { long long nvn_front_frame_next(void); long long fr = nvn_front_frame_next(); fwrite(&fr, 8, 1, f); fwrite(&pl, 8, 1, f); fwrite((const void *)(uintptr_t)pl, 1, 0x2000, f); fflush(f); }
    }
    if (g_inf_eggs) egg_fill(); else g_egg_n = 0;
    if (!g_inf_ink || !pl) return;
    uint64_t ink = *(volatile uint64_t *)(uintptr_t)(pl + PLAYER_INK);
    if (!ink || *(volatile uint64_t *)(uintptr_t)ink != pl) return;      /* not the layout we know: leave it alone */
    Ctx save = *c;
    c->x[0] = ink + INK_FILL;
    memset(&c->v[0], 0, sizeof c->v[0]); c->v[0].f[0] = 1.0f;
    c->x[30] = 0;
    g_obf_set(c);
    *c = save;
    if (g_ink_refills++ == 0) { printf("splat_cheat: infinite ink active (player %llx, tank %llx)\n", (unsigned long long)pl, (unsigned long long)ink); fflush(stdout); }
}

void splat2_cheats_init(void) {
    const char *e = getenv("SPLAT_INFINK");
    g_inf_ink = e && atoi(e) != 0;
    e = getenv("SPLAT_INFEGGS");
    g_inf_eggs = e && atoi(e) != 0;
    g_obf_set = rt_guest_fn(OBF_SET_F32);
    g_player_calc = g_obf_set ? rt_hook_indirect(PLAYER_CALC, player_calc_hook) : NULL;
    if (!g_player_calc) { printf("splat_cheat: infinite ink not available (functions not found)\n"); return; }
    testing_add_toggle("Infinite Ink", "The ink tank is refilled after every player update (shots and bombs never run dry).", &g_inf_ink);
    testing_add_toggle("Infinite Power Eggs", "Power Eggs are kept at 9999 (Octo Canyon: spend them at Sheldon's; refilled at once).\n"
                       "Saved into the save file the next time the game saves. Needs the slot to have been loaded or saved once.", &g_inf_eggs);
    if (g_inf_ink) printf("splat_cheat: infinite ink on (SPLAT_INFINK)\n");
}
