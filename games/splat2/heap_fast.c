/* Splat2nRecomp games/splat2/heap_fast.c (2026-12-11, hub perf pass)
 * The heap search behind every free, run natively. operator delete -> 0x710171f75c -> 0x710171e994 asks "which heap holds
 * this pointer": it walks the heap tree from a root (children in an intrusive list: head node at heap+80, first at +88,
 * the node's offset inside a child at s32 heap+100, next at node+8), calling the virtual isInclude (vtable +136) on each
 * child until one holds the pointer, then goes down into it. With the many actor heaps of the hub, a scene teardown that
 * frees thousands of blocks spent most of its time here (hub arrival dip 616 ms: 46 % of the main thread's samples, mostly
 * the indirect-call dispatch, analysis/perf/dipstacks_2026-12-11_hub.txt).
 * isInclude: 0x710171b25c (sead heap: start u64 +56, size u64 +64, direction u32 +144; the 272-byte
 * header is left out at the low end when the direction is 1, else at the high end), 0x710171d890 (the same, 240 bytes) and
 * 0x71019fbe14 (any child holds it) and 0x71019fb9d8 (several regions) are done inline; others run the game's code. SPLAT_HEAP_FAST=0: off (the game's code runs). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include "hostrt.h"

#define FIND_CONTAIN 0x710171e994ull      /* (heap x0, pointer x1) -> heap holding it or 0 */
#define IS_INCLUDE   0x710171b25cull      /* sead heap isInclude, vtable +136 (272-byte header) */
#define IS_INCLUDE_240 0x710171d890ull    /* the same with a 240-byte header */
#define IS_INCLUDE_KIDS 0x71019fbe14ull   /* a heap that holds p when one of its children does */
#define IS_INCLUDE_REGIONS 0x71019fb9d8ull  /* a heap of several regions (hf_regions) */

static volatile LONG64 g_hf_calls, g_hf_other;
static uint64_t g_hf_ofn[8]; static LONG64 g_hf_on[8];      /* the other isInclude functions met, with counts (unlocked: a report only) */

/* 0x71019fb9d8, a heap of several regions: two sorted sead OffsetLists of regions (head node prev/next at +0/+8, count u32
 * +16, node offset s32 +20; region start u64 +16, size u64 +24): p is held when a region starts at p or holds it. The
 * early outs are the game's (first region past p, last region's end before p). */
static LONG64 g_hf_rsteps, g_hf_rcalls;      /* region visits, region-list scans (report) */
static int hf_regions(uint64_t head, uint64_t p) {
    g_hf_rcalls++;
    uint64_t cw = rd64(head + 16);
    if ((uint32_t)cw == 0) return 0;
    int64_t ofs = (int32_t)(uint32_t)(cw >> 32);
    uint64_t neg = (uint64_t)(int64_t)(int32_t)(0u - (uint32_t)(cw >> 32));
    uint64_t first = rd64(head + 8) + neg, sent = head + neg;
    if (rd64(first + 16) > p) return 0;
    uint64_t last = rd64(head) + neg;
    if (rd64(last + 16) + rd64(last + 24) < p) return 0;
    if (first == sent) return 0;
    for (uint64_t it = first;;) {
        g_hf_rsteps++;
        uint64_t st = rd64(it + 16);
        if (st > p) return 0;
        if (st == p || st + rd64(it + 24) > p) return 1;
        it = rd64(it + (uint64_t)ofs + 8) + neg;
        if (it == sent) return 0;
    }
}
static LONG64 g_hf_steps;      /* isInclude checks (report) */
static int g_hf_verify; static volatile LONG64 g_hf_bad;      /* SPLAT_HEAP_FAST=2: every inline answer checked against the game's function */
static int hf_include2(Ctx *c, uint64_t h, uint64_t p);
static int hf_game(Ctx *c, uint64_t fn, uint64_t h, uint64_t p) {
    uint64_t lr = c->x[30];
    c->x[0] = h; c->x[1] = p; c->x[30] = FIND_CONTAIN + 0x5c;      /* a return address inside the original */
    call_indirect(c, fn);
    c->x[30] = lr;
    return (int)(c->x[0] & 1);
}
static int hf_include(Ctx *c, uint64_t h, uint64_t p) {
    int r = hf_include2(c, h, p);
    if (g_hf_verify) {
        uint64_t fn = rd64(rd64(h) + 136);
        if (fn == IS_INCLUDE || fn == IS_INCLUDE_240 || fn == IS_INCLUDE_KIDS || fn == IS_INCLUDE_REGIONS) {
            int g = hf_game(c, fn, h, p);
            if (g != r && InterlockedIncrement64(&g_hf_bad) <= 20) printf("splat_heapfast: MISMATCH isInclude %llx heap %llx p %llx: native %d game %d\n", (unsigned long long)fn, (unsigned long long)h, (unsigned long long)p, r, g);
            r = g;
        }
    }
    return r;
}
static int hf_include2(Ctx *c, uint64_t h, uint64_t p) {
    g_hf_steps++;
    uint64_t fn = rd64(rd64(h) + 136);
    if (fn == IS_INCLUDE || fn == IS_INCLUDE_240) {
        uint64_t s = rd64(h + 56), z = rd64(h + 64), hd = fn == IS_INCLUDE ? 272 : 240;
        int dir1 = rd32(h + 144) == 1;
        uint64_t lo = dir1 ? s + hd : s, hi = dir1 ? s + z : s + z - hd;
        return lo <= p && p < hi;
    }
    if (fn == IS_INCLUDE_REGIONS) return hf_regions(h + 272, p) || hf_regions(h + 312, p);
    if (fn == IS_INCLUDE_KIDS) {      /* true when one of its children holds p (same child list as the search) */
        uint64_t head = h + 80, node = rd64(h + 88);
        if (node == head) return 0;
        int64_t off = (int32_t)rd32(h + 100);
        uint64_t end = head - (uint64_t)off;
        for (uint64_t ch = node - (uint64_t)off;;) {
            if (hf_include(c, ch, p)) return 1;
            ch = rd64(ch + (uint64_t)off + 8) - (uint64_t)off;
            if (ch == end) return 0;
        }
    }
    InterlockedIncrement64(&g_hf_other);
    for (int i = 0; i < 8; i++) { if (g_hf_ofn[i] == fn) { g_hf_on[i]++; break; } if (!g_hf_ofn[i]) { g_hf_ofn[i] = fn; g_hf_on[i] = 1; break; } }      /* which (report) */
    return hf_game(c, fn, h, p);
}
/* the same walk as the game's code: the caller-saved registers it leaves are not used by its callers (AAPCS64) */
static LONG64 g_hf_tk, g_hf_tk_max;      /* time in the search (QPC ticks; report) */
static void hf_find2(Ctx *c);
static void hf_find(Ctx *c) {
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    hf_find2(c);
    QueryPerformanceCounter(&b); LONG64 d = b.QuadPart - a.QuadPart; g_hf_tk += d; if (d > g_hf_tk_max) g_hf_tk_max = d;
}
static void hf_find2(Ctx *c) {
    uint64_t h = c->x[0], p = c->x[1];
    g_hf_calls++;
    if (!hf_include(c, h, p)) { c->x[0] = 0; return; }
    for (;;) {      /* h holds p: look for a child that holds it */
        uint64_t head = h + 80, node = rd64(h + 88);
        if (node == head) { c->x[0] = h; return; }
        int64_t off = (int32_t)rd32(h + 100);
        uint64_t end = head - (uint64_t)off, ch = node - (uint64_t)off;
        int down = 0;
        for (;;) {
            if (hf_include(c, ch, p)) {
                if (!hf_include(c, ch, p)) { c->x[0] = 0; return; }      /* the game asks twice; kept */
                h = ch; down = 1; break;
            }
            ch = rd64(ch + (uint64_t)off + 8) - (uint64_t)off;
            if (ch == end) break;
        }
        if (!down) { c->x[0] = h; return; }
    }
}
static void hf_report(const char *why) { (void)why; printf("splat_heapfast: %lld heap searches done natively, %lld isInclude calls to other functions, %.1f checks per search, %lld mismatches (checked: %s)\n", (long long)g_hf_calls, (long long)g_hf_other, g_hf_calls ? (double)g_hf_steps / (double)g_hf_calls : 0.0, (long long)g_hf_bad, g_hf_verify ? "yes, SPLAT_HEAP_FAST=2" : "no");
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); printf("splat_heapfast: %.1f ms in the search in all, %.0f ns per search, longest %.3f ms\n", g_hf_tk * 1000.0 / (double)f.QuadPart, g_hf_calls ? g_hf_tk * 1e9 / (double)f.QuadPart / (double)g_hf_calls : 0.0, g_hf_tk_max * 1000.0 / (double)f.QuadPart); }
    printf("splat_heapfast: %lld region-list scans, %.1f regions per scan\n", (long long)g_hf_rcalls, g_hf_rcalls ? (double)g_hf_rsteps / (double)g_hf_rcalls : 0.0);
    for (int i = 0; i < 8 && g_hf_ofn[i]; i++) printf("splat_heapfast:   other isInclude %llx: %lld calls\n", (unsigned long long)g_hf_ofn[i], (long long)g_hf_on[i]); }
void splat2_heap_fast_init(void) {
    const char *e = getenv("SPLAT_HEAP_FAST");
    if (e && !atoi(e)) { printf("splat_heapfast: off (SPLAT_HEAP_FAST=0)\n"); return; }
    g_hf_verify = e && atoi(e) == 2;
    if (!rt_replace_direct(FIND_CONTAIN, hf_find)) { printf("splat_heapfast: NOT on (function %llx not found)\n", (unsigned long long)FIND_CONTAIN); return; }
    rt_at_exit(hf_report);
    printf("splat_heapfast: on (heap search per free runs natively; SPLAT_HEAP_FAST=0 = off)\n");
}
