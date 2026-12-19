/* Splat2nRecomp games/splat2/lookup_fast.c (2026-12-11, hub perf pass)
 * 0x710178d39c, natively: an object finds the index of its name in a list (25 % of the remaining hub dips, all of it
 * call dispatch and byte-by-byte compares in lifted code). What the game's function does:
 *   - nothing when [this+112] is 0 (x0 stays this);
 *   - name = the sead SafeString at this+24 (string pointer at +8); g = the SafeString at [0x7102cfe000+832];
 *     terminator = the byte at [[0x7102cfc000+3968]] (sead's null char);
 *   - name equal to g (same pointer, or the same bytes up to the terminator; at most 0x80001 bytes): index -1 at this+80,
 *     and g's text is copied into the name's buffer (length capped at s32 [this+40] - 1, terminator after it);
 *   - else index -2, then for i < count (vtable +152) the item (vtable +144, i) whose name (+8) is equal: index i;
 *   - then a tail call: [this+104] (if not 0) gets (callback, this) through its vtable slot 0; with none, x0 = 0.
 * Every string is "assured" first (virtual call +24): 0x7101723ad0 (writes 0 at buffer + s32 size - 1) and 0x7100003054
 * (nothing) are done inline, any other runs the game's code. The call order and return addresses are the game's.
 * SPLAT_LOOKUP_FAST=0: off. =2: the game's function runs and the native search is checked against it (logs mismatches). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include "hostrt.h"

#define LOOKUP        0x710178d39cull
#define ASSURE_BUF    0x7101723ad0ull      /* BufferedSafeString: terminator at the end of the buffer */
#define ASSURE_NONE   0x7100003054ull      /* SafeString: nothing */
#define MEMCPY_FN     0x7101b06b90ull
#define G_STR         (0x7102cfe000ull + 832)
#define G_TERM        (0x7102cfc000ull + 3968)
#define LIM           0x80000

static LONG64 g_lk_calls, g_lk_items, g_lk_bad, g_lk_checked;
static int g_lk_verify;

static uint64_t lk_call(Ctx *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t lr) {
    c->x[0] = a0; c->x[1] = a1; c->x[30] = lr;
    call_indirect(c, fn);
    return c->x[0];
}
static void lk_assure(Ctx *c, uint64_t s, uint64_t lr) {
    uint64_t fn = rd64(rd64(s) + 24);
    if (fn == ASSURE_BUF) { wr8(rd64(s + 8) + (uint64_t)(int64_t)(int32_t)rd32(s + 16) - 1, 0); return; }
    if (fn == ASSURE_NONE) return;
    lk_call(c, fn, s, c->x[1], lr);
}
static int lk_eq(uint64_t a, uint64_t b, uint8_t term) {      /* the game's compare: equal up to the terminator, indices 0..0x80000 */
    const uint8_t *p = (const uint8_t *)(uintptr_t)a, *q = (const uint8_t *)(uintptr_t)b;
    for (uint64_t k = 0;; k++) {
        if (p[k] != q[k]) return 0;
        if (p[k] == term) return 1;
        if (k >= LIM) return 0;
    }
}
static void lk_find(Ctx *c) {
    uint64_t lr0 = c->x[30], th = c->x[0];
    g_lk_calls++;
    if (rd64(th + 112) == 0) return;
    uint64_t nm = th + 24, g = rd64(G_STR);
    lk_assure(c, nm, 0x710178d3d4ull);
    lk_assure(c, nm, 0x710178d3e4ull);
    uint64_t ns0 = rd64(nm + 8);
    lk_assure(c, g, 0x710178d400ull);
    uint64_t gs = rd64(g + 8), ns = rd64(nm + 8);
    uint8_t term = 0; int same = ns0 == gs;
    if (!same) { term = rd8(rd64(G_TERM)); same = lk_eq(ns, gs, term); }
    if (same) {
        wr32(th + 80, 0xffffffffu);
        lk_assure(c, g, 0x710178d488ull);
        uint64_t gs2 = rd64(g + 8);
        if (ns != gs2) {
            lk_assure(c, g, 0x710178d4a4ull);
            uint8_t t2 = rd8(rd64(G_TERM));
            const uint8_t *s = (const uint8_t *)(uintptr_t)rd64(g + 8);
            uint32_t len = 0;
            for (uint64_t k = 0;; k += 3) {
                if (s[k] == t2) { len = (uint32_t)k; break; }
                if (s[k + 1] == t2) { len = (uint32_t)(k + 1); break; }
                if (s[k + 2] == t2) { len = (uint32_t)(k + 2); break; }
                if (k + 2 >= LIM) { len = 0; break; }
            }
            int32_t sz = (int32_t)rd32(th + 40);
            int32_t n = (int32_t)len < sz ? (int32_t)len : sz - 1;
            c->x[2] = (uint64_t)(int64_t)n;
            lk_call(c, MEMCPY_FN, ns, gs2, 0x710178d62cull);
            wr8(ns + (uint64_t)(int64_t)n, t2);
        }
    } else {
        wr32(th + 80, 0xfffffffeu);
        int32_t cnt = (int32_t)(uint32_t)lk_call(c, rd64(rd64(th) + 152), th, c->x[1], 0x710178d514ull);
        for (int32_t i = 0; i < cnt; i++) {
            g_lk_items++;
            uint64_t item = lk_call(c, rd64(rd64(th) + 144), th, (uint32_t)i, 0x710178d538ull);
            lk_assure(c, nm, 0x710178d54cull);
            lk_assure(c, nm, 0x710178d55cull);
            uint64_t n26 = rd64(th + 32);
            lk_assure(c, item, 0x710178d570ull);
            uint64_t is = rd64(item + 8);
            if (n26 == is || lk_eq(rd64(th + 32), is, term)) { wr32(th + 80, (uint32_t)i); break; }
        }
    }
    uint64_t cb = rd64(th + 104);
    c->x[30] = lr0;
    if (!cb) { c->x[0] = 0; return; }
    c->x[0] = cb; c->x[1] = th; c->x[2] = rd64(rd64(cb));
    call_indirect(c, c->x[2]);      /* the game's tail call: returns to our caller with the callback's x0 */
}

/* SPLAT_LOOKUP_FAST=2: the game's function runs (rt_hook_direct: a copy of its start, then the rest of it), then the index is worked out
 * again natively, reading only, and compared with what the game stored. */
static void (*g_lk_orig)(Ctx *);
static void lk_check(Ctx *c) {
    uint64_t th = c->x[0], lr = c->x[30];
    g_lk_orig(c);
    if (rd64(th + 112) == 0) return;
    uint64_t save[31]; memcpy(save, c->x, sizeof save);
    int32_t got = (int32_t)rd32(th + 80), want;
    uint64_t g = rd64(G_STR), ns = rd64(th + 32), gs = rd64(g + 8);
    uint8_t term = rd8(rd64(G_TERM));
    if (ns == gs || lk_eq(ns, gs, term)) want = -1;
    else {
        want = -2;
        int32_t cnt = (int32_t)(uint32_t)lk_call(c, rd64(rd64(th) + 152), th, 0, 0x710178d514ull);
        for (int32_t i = 0; i < cnt; i++) {
            uint64_t item = lk_call(c, rd64(rd64(th) + 144), th, (uint32_t)i, 0x710178d538ull), is = rd64(item + 8);
            if (ns == is || lk_eq(ns, is, term)) { want = i; break; }
        }
    }
    memcpy(c->x, save, sizeof save); c->x[30] = lr;
    InterlockedIncrement64(&g_lk_checked);
    if (want != got && InterlockedIncrement64(&g_lk_bad) <= 20) printf("splat_lookupfast: MISMATCH object %llx: game index %d, native %d\n", (unsigned long long)th, got, want);
}
static void lk_report(const char *why) {
    (void)why;
    if (g_lk_verify) printf("splat_lookupfast: checked %lld lookups against the game: %lld mismatches\n", (long long)g_lk_checked, (long long)g_lk_bad);
    else printf("splat_lookupfast: %lld lookups done natively, %lld list items compared\n", (long long)g_lk_calls, (long long)g_lk_items);
}
void splat2_lookup_fast_init(void) {
    const char *e = getenv("SPLAT_LOOKUP_FAST");
    if (e && !atoi(e)) { printf("splat_lookupfast: off (SPLAT_LOOKUP_FAST=0)\n"); return; }
    g_lk_verify = e && atoi(e) == 2;
    if (g_lk_verify) {
        g_lk_orig = rt_hook_direct(LOOKUP, lk_check);
        printf("splat_lookupfast: CHECK mode (the game's function runs, compared natively): %s\n", g_lk_orig ? "on" : "NOT found");
    } else {
        if (!rt_replace_direct(LOOKUP, lk_find)) { printf("splat_lookupfast: NOT on (function %llx not found)\n", (unsigned long long)LOOKUP); return; }
        printf("splat_lookupfast: on (name lookup runs natively; SPLAT_LOOKUP_FAST=0 = off, =2 = check)\n");
    }
    rt_at_exit(lk_report);
}
