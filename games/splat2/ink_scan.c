/* Splat2nRecomp TEST aid (2026-11-28): find the player's ink tank by a differential scan of the guest heap.
 * SPLAT_INKSCAN=<frame F>: autopress stops at F-600 (the tank refills), then, scripted on player 1's pad (ZR = fire):
 *   F-600..F-60 ZL held (squid: the tank refills), then
 *   F       snapshot A: every 4-byte value that is a whole number 1..100000 as a float, or as an int32
 *   F..+150 ZR held           -> at +155 keep the values that went DOWN (and are >= 0)
 *   (samples at +75 and +148: down to 5..98 %, still falling) +155..+600 ZL (squid refill) -> at +640 back at A
 *   +640..+790 ZR again (samples +715, +788), +795..+1240 ZL -> at +1280 back at A; survivors printed (stdout "inkscan:")
 * Output: address, heap offset, A, the value at each step, and 64 bytes around it. Game thread (the pad read). */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

long long nvn_front_frame_next(void);
void hid_set_button_hook(uint64_t (*fn)(void));
void os_heap_range(uint64_t *base, uint64_t *size);
extern volatile int g_autopress_stop;
void rt_watch_arm(uint64_t addr, uint64_t len, int hits);
static int g_watch_pick = -1; static uint64_t g_watch_off;      /* SPLAT_INKWATCH=<n> or =0x<heap offset> */

#define ZR (1ull << 9)
#define ZL (1ull << 8)
static long long g_f0;
static int g_step;
typedef struct { uint64_t a; uint32_t v0, v[6]; uint8_t isint; } Cand;
static Cand *g_c; static size_t g_n, g_cap;

static void snap_all(void) {
    uint64_t base, size; os_heap_range(&base, &size);
    MEMORY_BASIC_INFORMATION mi;
    size_t nf = 0, ni = 0;
    for (uint64_t p = base; p < base + size; p = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize) {
        if (!VirtualQuery((void *)(uintptr_t)p, &mi, sizeof mi)) break;
        if (mi.State != MEM_COMMIT || !(mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) || (mi.Protect & PAGE_GUARD)) continue;
        const uint32_t *w = (const uint32_t *)mi.BaseAddress; size_t n = mi.RegionSize / 4;
        for (size_t i = 0; i < n; i++) {
            uint32_t x = w[i]; float f; memcpy(&f, &x, 4);
            int isf = f >= 1.0f && f <= 100000.0f && f == (float)(int)f;
            int isi = !isf && x >= 1 && x <= 100000;
            if (!isf && !isi) continue;
            if (g_n == g_cap) { g_cap = g_cap ? g_cap * 2 : (1u << 20); g_c = realloc(g_c, g_cap * sizeof *g_c); if (!g_c) { g_n = g_cap = 0; return; } }
            Cand *c = &g_c[g_n++]; memset(c, 0, sizeof *c); c->a = (uint64_t)(uintptr_t)&w[i]; c->v0 = x; c->isint = (uint8_t)isi;
            if (isf) nf++; else ni++;
        }
    }
    printf("inkscan: frame %lld snapshot A: %zu candidates (%zu float, %zu int) in the heap %llx+%llx\n", nvn_front_frame_next(), g_n, nf, ni, (unsigned long long)base, (unsigned long long)size);
}
static double val(const Cand *c, uint32_t x) { if (c->isint) return (double)(int32_t)x; float f; memcpy(&f, &x, 4); return f; }
/* mode 1: down to 5..98 % of the start; mode 2: as 1 and lower than step k-1 (still falling); mode 0: back to the start */
static void filter(int k, int mode) {
    size_t o = 0;
    for (size_t i = 0; i < g_n; i++) {
        Cand c = g_c[i];
        uint32_t x = *(volatile uint32_t *)(uintptr_t)c.a;
        double v = val(&c, x), a = val(&c, c.v0);
        int keep = mode ? (v >= 0.05 * a && v <= 0.98 * a) : (x == c.v0);
        if (keep && mode == 2) keep = v < val(&c, c.v[k - 1]);
        if (!keep) continue;
        c.v[k] = x; g_c[o++] = c;
    }
    g_n = o;
    printf("inkscan: frame %lld step %d (%s): %zu candidates left%c", nvn_front_frame_next(), k, mode == 2 ? "still falling while firing" : mode ? "went down while firing" : "back to the start value", g_n, 10);
}
static void report(void) {
    uint64_t base, size; os_heap_range(&base, &size);
    printf("inkscan: %zu survivors\n", g_n);
    for (size_t i = 0; i < g_n && i < 40; i++) {
        Cand *c = &g_c[i];
        printf("inkscan: %llx (heap+%llx) %s start %g, firing %g %g, refilled %g, firing %g %g:", (unsigned long long)c->a, (unsigned long long)(c->a - base), c->isint ? "int" : "float",
               val(c, c->v0), val(c, c->v[0]), val(c, c->v[1]), val(c, c->v[2]), val(c, c->v[3]), val(c, c->v[4]));
        const uint32_t *w = (const uint32_t *)(uintptr_t)(c->a - 32);
        for (int k = 0; k < 16; k++) printf(" %08x", w[k]);
        printf("%c", 10);
        /* vtable-looking qwords (a pointer into the main image 0x7100000000..0x7106000000) up to 0x3000 bytes before */
        int nv = 0;
        for (uint64_t q = (c->a & ~7ull); q + 0x3000 > c->a && nv < 4; q -= 8) {
            MEMORY_BASIC_INFORMATION mi;
            if ((q & 0xfff) == 0xff8 || q == (c->a & ~7ull)) { if (!VirtualQuery((void *)(uintptr_t)q, &mi, sizeof mi) || mi.State != MEM_COMMIT) break; }
            uint64_t v = *(volatile uint64_t *)(uintptr_t)q;
            if (v >= 0x7100000000ull && v < 0x7106000000ull && (v & 7) == 0) { printf("inkscan:     object? at %llx (field +0x%llx): vtable %llx%c", (unsigned long long)q, (unsigned long long)(c->a - q), (unsigned long long)v, 10); nv++; }
        }
    }
    if (getenv("SPLAT_INKWATCH_AT")) {      /* =0x<heap offset>[,len]: watch that range instead (through the next fire window) */
        const char *w = getenv("SPLAT_INKWATCH_AT"); char *e; uint64_t off = strtoull(w, &e, 16), len = *e == ',' ? strtoull(e + 1, NULL, 0) : 8;
        printf("inkscan: watching heap+%llx len %llu (rt.log, channel watch)%c", (unsigned long long)off, (unsigned long long)len, 10);
        rt_watch_arm(base + off, len, 24); g_watch_pick = -1;
    }
    {   /* SPLAT_INKWATCH=<n>: watch the n-th float survivor that starts at 1.0 through the next fire window */
        int k = 0;
        for (size_t i = 0; i < g_n && g_watch_pick >= 0; i++) {
            float f; memcpy(&f, &g_c[i].v0, 4);
            if (g_c[i].isint || f != 1.0f) continue;
            if (g_watch_off ? g_c[i].a - base == g_watch_off : k++ == g_watch_pick) { printf("inkscan: watching %llx (rt.log, channel watch)%c", (unsigned long long)g_c[i].a, 10); rt_watch_arm(g_c[i].a, 4, 12); break; }
        }
    }
    fflush(stdout);
}
static uint64_t hook(void) {
    long long f = nvn_front_frame_next(), d = f - g_f0;
    if (d < -600) return 0;
    g_autopress_stop = 1;
    if (d < 0) return d < -60 ? ZL : 0;                                   /* squid before the snapshot: a full tank */
    if (g_step == 0) { snap_all(); g_step = 1; }
    if (g_step == 1 && d >= 75) { filter(0, 1); g_step = 2; }
    if (g_step == 2 && d >= 148) { filter(1, 2); g_step = 3; }
    if (g_step == 3 && d >= 640) { filter(2, 0); g_step = 4; }
    if (g_step == 4 && d >= 715) { filter(3, 1); g_step = 5; }
    if (g_step == 5 && d >= 788) { filter(4, 2); g_step = 6; }
    if (g_step == 6 && d >= 1280) { filter(5, 0); report(); g_step = 7; }
    if ((d < 150) || (d >= 640 && d < 790) || (d >= 1300 && d < 1450)) return ZR;
    if ((d >= 155 && d < 600) || (d >= 795 && d < 1240)) return ZL;      /* squid: fast refill */
    return 0;
}
void splat2_ink_scan_init(void) {
    const char *e = getenv("SPLAT_INKSCAN");
    if (!e || atoll(e) <= 0) return;
    g_f0 = atoll(e);
    if (getenv("SPLAT_INKWATCH")) { const char *w = getenv("SPLAT_INKWATCH"); if (w[0] == '0' && (w[1] == 'x' || w[1] == 'X')) { g_watch_off = strtoull(w, NULL, 16); g_watch_pick = 0; } else g_watch_pick = atoi(w); }
    hid_set_button_hook(hook);
    printf("inkscan: armed, snapshot at frame %lld\n", g_f0);
}
