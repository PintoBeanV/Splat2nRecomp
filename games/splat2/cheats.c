/* Splat2nRecomp test cheats (2026-11-28), for testing only (offline, single player): shown as checkboxes on the menu's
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

/* One-hit enemies (2026-12-05, user: replays could not clear "defeat all enemies" arenas, so the gate stayed shut).
 * Every enemy type's health is an int param named "mLife" (string 0x71024313b1; made inline in the param objects'
 * constructors, e.g. 0x71005ee31c: defaults 300 / 700 / 1000 / 10000). A param is 48 bytes: +0 vtable, +16 name,
 * +24 next, +32 owner (list head at owner + 48, added by 0x7101971d58); vtable + 216 returns the pointer to its value.
 * The heap is searched (~0.5 s) once a new player object appears (a scene load); the values found
 * are kept at 1 while the cheat is on. Default: on in input replays (SPLAT_REPLAY_ONEHIT=0 = off), off in normal play. */
#define MLIFE_NAME    0x71024313b1ull
#define MLIFE_VALUE   44         /* the int value inside the param (its getter, vtable slot 27 = 0x710002ab6c, returns +44) */
#define ONEHIT_MAX    1024
static volatile int g_onehit;
static uint64_t g_oh_par[ONEHIT_MAX]; static int g_oh_n, g_oh_hooks; static long long g_oh_set;
static SRWLOCK g_oh_lock = SRWLOCK_INIT;
static long long g_oh_frames, g_oh_scan_at = -1; static uint64_t g_oh_player;
static int oh_image(uint64_t a) { return a >= 0x7100000000ull && a < 0x7104000000ull; }
/* E089 (2026-12-23): replay mission_19 crashed in a sead list erase: the heap search had matched a FREED mLife param whose
 * bytes were still there, inside memory another object owned by then; its "+44 value" was the high half of that object's
 * list-node pointer (0x2eb, read as a life of 747), set to 1 -> pointer 0x1_xxxxxxxx. Every param is checked first: the int
 * param class (getter, vtable slot 27, = 0x710002ab6c) and still linked into its owner's list. */
#define MLIFE_GETTER 0x710002ab6cull
static int oh_is_int_param(uint64_t par) {
    /* + a LIVE param: still in its owner's list (0x7101971d58 adds it: first param at owner+48, next at +24, owner at +32).
     * The heap search also met freed params whose bytes were left in memory that another object owns now (E089:
     * the mission_19 crash, a list node 0x20 bytes past such a leftover). Guarded: a leftover's pointers may be garbage. */
    __try {
        uint64_t vt = *(volatile uint64_t *)(uintptr_t)par;
        if (!oh_image(vt) || *(volatile uint64_t *)(uintptr_t)(vt + 216) != MLIFE_GETTER) return 0;
        uint64_t owner = *(volatile uint64_t *)(uintptr_t)(par + 32);
        if (owner < 0x10000) return 0;
        uint64_t p = *(volatile uint64_t *)(uintptr_t)(owner + 48);
        for (int k = 0; p && k < 4096; k++) { if (p == par) return 1; p = *(volatile uint64_t *)(uintptr_t)(p + 24); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}
/* an mLife param: its value -> 1, and kept in the list (re-applied every player update) */
static void oh_note(uint64_t par) {
    if (*(volatile uint64_t *)(uintptr_t)(par + 16) != MLIFE_NAME || !oh_is_int_param(par)) return;
    volatile int32_t *v = (volatile int32_t *)(uintptr_t)(par + MLIFE_VALUE);
    if (*v > 1) { *v = 1; g_oh_set++; }
    AcquireSRWLockExclusive(&g_oh_lock);
    int i = 0; while (i < g_oh_n && g_oh_par[i] != par) i++;
    if (i == g_oh_n && g_oh_n < ONEHIT_MAX) g_oh_par[g_oh_n++] = par;
    ReleaseSRWLockExclusive(&g_oh_lock);
}
/* one committed region; guarded, since the scan runs on its own thread (2026-12-10) and the game may free (decommit) the
 * pages meanwhile: a fault ends this region only */
static int oh_scan_region(uint64_t p, uint64_t end) {
    int hits = 0;
    __try {
        for (uint64_t q = ((p + 7) & ~7ull) + 16; q + 32 <= end; q += 8) {
            if (*(const uint64_t *)(uintptr_t)q != MLIFE_NAME) continue;
            uint64_t par = q - 16;
            if (!oh_image(*(const uint64_t *)(uintptr_t)par) || !*(const uint64_t *)(uintptr_t)(par + 32) || !oh_is_int_param(par)) continue;
            int32_t life = *(const int32_t *)(uintptr_t)(par + MLIFE_VALUE);
            if (life < 1 || life > 1000000) continue;
            oh_note(par); hits++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return hits;
}
static void onehit_scan(void) {      /* backup for params loaded before the cheat was switched on */
    uint64_t base, size; os_heap_range(&base, &size);
    ULONGLONG t0 = GetTickCount64(); int hits = 0;
    for (uint64_t p = base; p < base + size; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)p, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; if (end > base + size) end = base + size;
        if (mi.State == MEM_COMMIT && (mi.Protect & PAGE_READWRITE) && !(mi.Protect & PAGE_GUARD))
            hits += oh_scan_region(p, end);
        p = end;
    }
    printf("splat_cheat: one-hit enemies: search found %d mLife params (%d listed, %lld set to 1 by the loader hooks so far), %llu ms\n",
           hits, g_oh_n, g_oh_set, (unsigned long long)(GetTickCount64() - t0)); fflush(stdout);
}
static DWORD WINAPI oh_scan_thread(LPVOID busy) { onehit_scan(); InterlockedExchange((volatile LONG *)busy, 0); return 0; }
/* The search alone came too late (2026-12-05 level2 replay: 13 params set, arena still not cleared): an enemy copies its
 * health when it spawns, during the scene load. So the int param class's own methods are wrapped (vtable 0x71029e9bb0,
 * found with SPLAT_ONEHIT_DUMP): every slot that calls the getter (loaders, copiers) is followed by "mLife -> 1", before
 * anything reads the loaded value. Calls made directly (not through the vtable) are not seen: the search covers those. */
#define OH_SLOTS 12
static const uint64_t g_oh_slot_at[OH_SLOTS] = {0x710002a6b8, 0x710002a6ec, 0x710002a730, 0x710002a780, 0x710002ad54, 0x710002a918,
                                                0x710002aa40, 0x710002aa70, 0x710002aab8, 0x710002ab74, 0x710002abb8, 0x710002ac30};
static void (*g_oh_orig[OH_SLOTS])(Ctx *c);
#define OH_WRAP(k) static void oh_wrap##k(Ctx *c) { uint64_t par = c->x[0]; g_oh_orig[k](c); if (g_onehit && par) oh_note(par); }
OH_WRAP(0) OH_WRAP(1) OH_WRAP(2) OH_WRAP(3) OH_WRAP(4) OH_WRAP(5) OH_WRAP(6) OH_WRAP(7) OH_WRAP(8) OH_WRAP(9) OH_WRAP(10) OH_WRAP(11)
static void (*const g_oh_wrap[OH_SLOTS])(Ctx *c) = {oh_wrap0, oh_wrap1, oh_wrap2, oh_wrap3, oh_wrap4, oh_wrap5, oh_wrap6, oh_wrap7, oh_wrap8, oh_wrap9, oh_wrap10, oh_wrap11};
static int onehit_hook(void) {
    int n = 0;
    for (int k = 0; k < OH_SLOTS; k++) if ((g_oh_orig[k] = rt_hook_indirect(g_oh_slot_at[k], g_oh_wrap[k]))) n++;
    return n;
}
static void onehit_tick(uint64_t pl) {
    if (pl != g_oh_player) {      /* new scene: search soon */
        g_oh_player = pl; g_oh_frames = 0; g_oh_scan_at = 2;
        /* E089: the last scene's params were freed with it and their memory may hold other objects now (a stale entry still
         * read as an int mLife param: its leftover bytes were not overwritten): the list starts again; the loader hooks and
         * the search fill it for this scene */
        AcquireSRWLockExclusive(&g_oh_lock); g_oh_n = 0; ReleaseSRWLockExclusive(&g_oh_lock);
    }
    g_oh_frames++;
    if (g_oh_frames == g_oh_scan_at) {      /* once, while the scene fades in (a second search 3 s in was a 0.3-1.2 s hitch in perf runs) */
        /* 2026-12-10 perf pass: the search took 0.4 s of the game thread at every scene (hub replay dips of 440-460 ms,
         * 70% onehit_scan): it runs on a thread of its own now; one at a time */
        static volatile LONG busy;
        if (!InterlockedExchange(&busy, 1)) { HANDLE h = CreateThread(NULL, 0, oh_scan_thread, (LPVOID)&busy, 0, NULL); if (h) CloseHandle(h); else busy = 0; }
        g_oh_scan_at = -1;
    }
    AcquireSRWLockExclusive(&g_oh_lock);
    for (int i = 0; i < g_oh_n; i++) {
        uint64_t par = g_oh_par[i];
        if (*(volatile uint64_t *)(uintptr_t)(par + 16) != MLIFE_NAME || !oh_is_int_param(par)) { g_oh_par[i--] = g_oh_par[--g_oh_n]; continue; }      /* freed (or reused by another class) */
        volatile int32_t *v = (volatile int32_t *)(uintptr_t)(par + MLIFE_VALUE);
        if (*v > 1) { *v = 1; g_oh_set++; }
    }
    ReleaseSRWLockExclusive(&g_oh_lock);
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
    if (pl) { void offbat_player_tick(uint64_t); offbat_player_tick(pl); }      /* offline battles (offline_battle.c) */
    g_player_calc(c);
    if (pl) { void offbat_player_after(uint64_t); offbat_player_after(pl); }
    if (pl) { void hid_input_player(uint64_t, float, float, float); const float *p = (const float *)(uintptr_t)(pl + PLAYER_POS); hid_input_player(pl, p[0], p[1], p[2]); }      /* drift check */
    { void hid_input_anchor(void); hid_input_anchor(); }      /* input recording/replay: the player acts from here */
    {   /* SPLAT_POSSCAN=1 (2026-12-04, search aid): the player object's first 8 KB every 30 player updates -> logs/posscan.bin */
        static int on = -1; static FILE *f; static unsigned n;
        if (on < 0) { on = getenv("SPLAT_POSSCAN") && atoi(getenv("SPLAT_POSSCAN")); if (on) f = fopen("logs\\posscan.bin", "wb"); if (!f) on = 0; }
        if (on && pl && n++ % 30 == 0) { long long nvn_front_frame_next(void); long long fr = nvn_front_frame_next(); fwrite(&fr, 8, 1, f); fwrite(&pl, 8, 1, f); fwrite((const void *)(uintptr_t)pl, 1, 0x2000, f); fflush(f); }
    }
    if (g_inf_eggs) egg_fill(); else g_egg_n = 0;
    if (g_onehit && pl) onehit_tick(pl); else g_oh_player = 0;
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

/* 2026-12-09 TEST (SPLAT_ATKTAP_LOG=1): the audio output tap's callback (f_7101884bb4 via vtable +0x48, from the ring loop
 * f_71018847cc): calls per second and the step (x4 = samples per call, x2 = channels). Why aal::LowPrioWorkerThread uses a core. */
static void (*g_tap_orig)(Ctx *c);
static void tap_hook(Ctx *c) {
    static LONG64 n, t0, sum; static LARGE_INTEGER fq; LARGE_INTEGER now; QueryPerformanceCounter(&now); if (!fq.QuadPart) { QueryPerformanceFrequency(&fq); t0 = now.QuadPart; }
    n++; sum += (LONG64)(uint32_t)c->x[4];
    if (now.QuadPart - t0 > 2 * fq.QuadPart) { printf("splat_atktap: %lld calls in 2 s, samples per call avg %.1f (last x2 %llu x4 %llu x5 %llu x6 %llu)\n", n, n ? (double)sum / n : 0.0, (unsigned long long)c->x[2], (unsigned long long)(uint32_t)c->x[4], (unsigned long long)c->x[5], (unsigned long long)c->x[6]); fflush(stdout); n = sum = 0; t0 = now.QuadPart; }
    {   static int once; if (once++ == 5) {      /* the ring loop's object: a callee-saved register of f_71018847cc; fields +0xa0 slots, +0xa8 write, +0xb0 read, +0xb8 step */
            for (int r = 19; r <= 28; r++) { uint64_t p = c->x[r]; MEMORY_BASIC_INFORMATION mi;
                if (p < 0x10000 || !VirtualQuery((void *)(uintptr_t)(p + 0xa0), &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
                printf("splat_atktap: x%d=%llx  +0x88 %d  +0xa0 %u  +0xa8 %u  +0xb0 %u  +0xb8 %u  +0xc4 %u\n", r, (unsigned long long)p, *(int *)(uintptr_t)(p + 0x88), *(uint32_t *)(uintptr_t)(p + 0xa0), *(uint32_t *)(uintptr_t)(p + 0xa8), *(uint32_t *)(uintptr_t)(p + 0xb0), *(uint32_t *)(uintptr_t)(p + 0xb8), *(uint32_t *)(uintptr_t)(p + 0xc4)); }
            printf("splat_atktap: x0 %llx x1 %llx x2 %llx x3 %llu x4 %llu\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[4]); fflush(stdout); } }
    g_tap_orig(c);
}
static void (*g_tapw_orig)(Ctx *c);
static void tapw_hook(Ctx *c) {      /* TEST: the stereo tap writer f_7101883db8 (args in w0..w5) */
    static int n; if (n++ < 12) { printf("splat_atktap: writer x0 %llx w1? %llx w2 %u x3 %llx x4 %llu w5 %u\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned)c->x[5]); fflush(stdout); }
    g_tapw_orig(c);
}
void splat2_cheats_init(void) {
    if (getenv("SPLAT_ATKTAP_LOG") && atoi(getenv("SPLAT_ATKTAP_LOG"))) { g_tapw_orig = rt_hook_indirect(0x7101883db8ull, tapw_hook); printf("splat_atktap: writer hook %s\n", g_tapw_orig ? "on" : "NOT found"); }
    if (getenv("SPLAT_ATKTAP_LOG") && atoi(getenv("SPLAT_ATKTAP_LOG"))) { g_tap_orig = rt_hook_indirect(0x7101884bb4ull, tap_hook); printf("splat_atktap: hook %s\n", g_tap_orig ? "on" : "NOT found"); }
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
    testing_add_toggle("One-Hit Enemies", "Enemies are defeated by the first hit (their health is set to 1).\n"
                       "On by default in input replays, so arenas that need every enemy defeated still open.", &g_onehit);
    {   const char *o = getenv("SPLAT_REPLAY_ONEHIT"), *r = getenv("SPLAT_INPUT_REPLAY");
        g_onehit = o ? atoi(o) != 0 : (r && r[0]); }
    g_oh_hooks = onehit_hook();
    if (g_onehit) printf("splat_cheat: one-hit enemies on (%d of %d param methods hooked)\n", g_oh_hooks, OH_SLOTS);
    if (g_inf_ink) printf("splat_cheat: infinite ink on (SPLAT_INFINK)\n");
}
