/* Splat2nRecomp games/splat2/yaz0_fast.c (2026-12-16, PERF_PLAN step 6)
 * 0x7101aa9e5c, natively: the game's Yaz0 (SZS) decoder. tools/66 (octo_a07): it is the top function of the SceneLoad /
 * SceneGeneralSub threads in the loading dips (boot, Plaza, base camp, mission start). Lifted, every byte is a guest load,
 * a store and a few branches; here back-references that do not overlap their own output are memcpy.
 * What the game's function does (analysis/decomp/7101aa9e5c.c):
 *   x0 = dst, x1 = the Yaz0 file (header 16 bytes: "Yaz0", u32 big-endian size at +4, data at +16);
 *   group byte, 8 flags MSB first: 1 = copy one byte; 0 = back-reference: b0 b1, n = b0 >> 4,
 *   n == 0: count = b2 + 0x12 (3 bytes) else count = n + 2; distance = ((b0 & 0xf) << 8 | b1) + 1, copied byte by byte;
 *   stops when the size is reached (checked after each literal and after each back-reference); w0 = the size.
 * SPLAT_YAZ0_FAST=0: off (the lifted code). =2: each call is also decoded by a plain transcription of the game's loop
 * into a second buffer and compared (mismatches logged). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include "hostrt.h"

#define YAZ0_DECODE 0x7101aa9e5cull

static LONG64 g_yz_calls, g_yz_bytes, g_yz_tk, g_yz_bad;
static int g_yz_verify;

static uint32_t yz_size(const uint8_t *h) { return (uint32_t)h[4] << 24 | (uint32_t)h[5] << 16 | (uint32_t)h[6] << 8 | h[7]; }

/* the game's loop, written out as it is (the verify reference) */
static void yz_ref(uint8_t *d, const uint8_t *s, uint32_t size) {
    uint32_t left = size, mask = 0, grp = 0;
    for (;;) {
        mask >>= 1;
        if (!mask) { grp = *s++; mask = 0x80; }
        if (grp & mask) { *d++ = *s++; if (--left == 0) return; continue; }
        uint32_t b0 = s[0], b1 = s[1], n = b0 >> 4, cnt;
        if (n == 0) { cnt = (uint32_t)s[2] + 0x12; s += 3; } else { cnt = n + 2; s += 2; }
        uint32_t dist = ((b0 & 0xf) << 8 | b1) + 1;
        left -= cnt;
        while (cnt--) { *d = d[-(int64_t)dist]; d++; }
        if (left == 0) return;
    }
}
static void yz_fast(uint8_t *d, const uint8_t *s, uint32_t size) {
    uint8_t *end = d + size;
    for (;;) {
        uint32_t grp = *s++;
        for (uint32_t mask = 0x80; mask; mask >>= 1) {
            if (grp & mask) { *d++ = *s++; if (d >= end) return; continue; }
            uint32_t b0 = s[0], b1 = s[1], n = b0 >> 4, cnt;
            if (n == 0) { cnt = (uint32_t)s[2] + 0x12; s += 3; } else { cnt = n + 2; s += 2; }
            uint32_t dist = ((b0 & 0xf) << 8 | b1) + 1;
            const uint8_t *from = d - dist;
            if (dist >= cnt) memcpy(d, from, cnt);
            else for (uint32_t i = 0; i < cnt; i++) d[i] = from[i];      /* overlapping: a repeat of the last dist bytes */
            d += cnt;
            if (d >= end) return;      /* the game stops when its count reaches 0 (well-formed data lands exactly on the end) */
        }
    }
}
static void yz_decode(Ctx *c) {
    uint8_t *dst = (uint8_t *)(uintptr_t)c->x[0];
    const uint8_t *hdr = (const uint8_t *)(uintptr_t)c->x[1];
    uint32_t size = yz_size(hdr);
    LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
    if (size) yz_fast(dst, hdr + 16, size);
    QueryPerformanceCounter(&t1);
    g_yz_calls++; g_yz_bytes += size; g_yz_tk += t1.QuadPart - t0.QuadPart;
    if (g_yz_verify && size) {
        uint8_t *ref = malloc(size);
        if (ref) {
            yz_ref(ref, hdr + 16, size);
            if (memcmp(ref, dst, size) && g_yz_bad++ < 8) printf("splat_yaz0: MISMATCH in a %u-byte file (call %lld)\n", size, (long long)g_yz_calls);
            free(ref);
        }
    }
    c->x[0] = size;
}
static void yz_report(const char *dir) {
    (void)dir;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    printf("splat_yaz0: %lld files decoded natively, %.1f MB, %.0f ms%s\n", (long long)g_yz_calls, (double)g_yz_bytes / 1048576.0,
           (double)g_yz_tk * 1000.0 / (double)f.QuadPart, g_yz_verify ? (g_yz_bad ? ", MISMATCHES (see above)" : ", all checked equal") : "");
}
void splat2_yaz0_fast_init(void) {
    const char *e = getenv("SPLAT_YAZ0_FAST");
    if (e && *e == '0') { printf("splat_yaz0: off (SPLAT_YAZ0_FAST=0)\n"); return; }
    g_yz_verify = e && *e == '2';
    if (!rt_replace_direct(YAZ0_DECODE, yz_decode)) { printf("splat_yaz0: NOT on (function %llx not found)\n", (unsigned long long)YAZ0_DECODE); return; }
    printf("splat_yaz0: on (native Yaz0 decoder%s; SPLAT_YAZ0_FAST=0 = off)\n", g_yz_verify ? ", every file checked" : "");
    rt_at_exit(yz_report);
}
