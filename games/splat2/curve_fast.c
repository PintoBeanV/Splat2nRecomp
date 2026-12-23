/* Splat2nRecomp games/splat2/curve_fast.c (2026-12-23, World 5 hub perf)
 * 0x710016d28c, natively: t on a cubic Bezier curve (control points x0..x3, each 3 floats) -> the t at that fraction of the
 * curve's LENGTH. The World 5 hub (rails, moving curves) calls it many times a frame: MainThread's top samples there
 * (the playthrough save 2026-12-23: frames ~28 ms, game ~17 ms) were it and the Bezier point function it calls 129 times
 * (0x710015a5ac), plus its caller 0x710016d084. What the game's function does (single precision, same operation order):
 *   - t <= 0, t >= 1 or NaN: t is returned as it is;
 *   - u = i/128 for i = 0..128: P(u) = (1-u)^3 p0 + 3u(1-u)^2 p1 + 3u^2(1-u) p2 + u^3 p3; length += |P(u) - previous|
 *     (previous starts at p0); table[i] = length;
 *   - every entry / table[128] (the original value); then the first segment around t (the game's search, kept as it is);
 *   - result = (lo + (hi - lo) * (t - table[lo]) / (table[hi] - table[lo])) / 128.
 * SPLAT_CURVE_FAST=0: off. =2: the game's function runs and the native result is checked against it (logs mismatches). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <windows.h>
#include "hostrt.h"

#define CURVE_LEN_T 0x710016d28cull
static void (*g_cv_orig)(Ctx *c);
static int g_cv_verify;
static volatile LONG64 g_cv_calls, g_cv_checked, g_cv_bad;

static void bez(float out[3], const float *p0, const float *p1, const float *p2, const float *p3, float u) {   /* 0x710015a5ac */
    float s1 = 1.0f - u, s3a = u * 3.0f, s4 = s1 * s1, s2 = s3a * s1, s3 = s1 * s4, s5 = u * u;
    float b1 = s1 * s2, b2 = s2 * u, b3 = s5 * u;
    for (int k = 0; k < 3; k++) {
        float v = s3 * p0[k];
        v = b1 * p1[k] + v;
        v = b2 * p2[k] + v;
        v = b3 * p3[k] + v;
        out[k] = v;
    }
}
static float curve_t(const float *p0, const float *p1, const float *p2, const float *p3, float t) {
    if (!(t > 0.0f) || t >= 1.0f) return t;
    const float c = 0.0078125f;
    float tab[129], len = 0.0f, prev[3] = {p0[0], p0[1], p0[2]};
    for (int i = 0; i < 129; i++) {
        float P[3]; bez(P, p0, p1, p2, p3, (float)i * c);
        float dx = prev[0] - P[0], dy = prev[1] - P[1], dz = prev[2] - P[2];
        float sq = dx * dx + dy * dy; sq = sq + dz * dz;
        len += sqrtf(sq);
        tab[i] = len;
        prev[0] = P[0]; prev[1] = P[1]; prev[2] = P[2];
    }
    float total = tab[128];
    for (int i = 0; i < 129; i++) tab[i] = tab[i] / total;
    /* the search, as the game's code runs it (0x710016d3a0..3f8) */
    int i = 0, lo, hi;
    for (;;) {
        float a = tab[i];
        if (!(a > t)) {                                  /* a <= t (or unordered) */
            lo = i + 1;
            if (tab[i + 1] >= t) { lo = i; hi = i + 1; break; }
        } else lo = i + 1;
        if (i + 2 < 129) { i++; continue; }
        hi = i + 2; break;
    }
    float a = tab[(unsigned)lo < 129 ? lo : 0], b = tab[(unsigned)hi < 129 ? hi : 0];
    float f = (t - a) / (b - a);
    float flo = (float)lo, fhi = (float)hi;
    return (flo + (fhi - flo) * f) * c;
}
static void cv_run(Ctx *c) {
    InterlockedIncrement64(&g_cv_calls);
    float r = curve_t((const float *)(uintptr_t)c->x[0], (const float *)(uintptr_t)c->x[1], (const float *)(uintptr_t)c->x[2], (const float *)(uintptr_t)c->x[3], c->v[0].f[0]);
    memset(&c->v[0], 0, sizeof c->v[0]); c->v[0].f[0] = r;
}
static void cv_check(Ctx *c) {
    float want = curve_t((const float *)(uintptr_t)c->x[0], (const float *)(uintptr_t)c->x[1], (const float *)(uintptr_t)c->x[2], (const float *)(uintptr_t)c->x[3], c->v[0].f[0]), in = c->v[0].f[0];
    g_cv_orig(c);
    float got = c->v[0].f[0];
    { LONG64 n = InterlockedIncrement64(&g_cv_checked); if (n == 1 || n % 20000 == 0) { printf("splat_curvefast: checked %lld calls so far, %lld mismatches\n", (long long)n, (long long)g_cv_bad); fflush(stdout); } }
    if (memcmp(&want, &got, 4) && !(want != want && got != got) && InterlockedIncrement64(&g_cv_bad) <= 20)
        printf("splat_curvefast: MISMATCH t %.9g: game %.9g (%08x), native %.9g (%08x)\n", in, got, *(uint32_t *)&got, want, *(uint32_t *)&want);
}
static void cv_report(const char *why) {
    (void)why;
    if (g_cv_verify) printf("splat_curvefast: checked %lld calls against the game: %lld mismatches\n", (long long)g_cv_checked, (long long)g_cv_bad);
    else printf("splat_curvefast: %lld curve length lookups done natively\n", (long long)g_cv_calls);
}
void splat2_curve_fast_init(void) {
    const char *e = getenv("SPLAT_CURVE_FAST");
    if (e && !atoi(e)) { printf("splat_curvefast: off (SPLAT_CURVE_FAST=0)\n"); return; }
    g_cv_verify = e && atoi(e) == 2;
    if (g_cv_verify) {
        g_cv_orig = rt_hook_direct(CURVE_LEN_T, cv_check);
        printf("splat_curvefast: CHECK mode (the game's function runs, compared natively): %s\n", g_cv_orig ? "on" : "NOT hookable");
        if (!g_cv_orig) return;
    } else {
        if (!rt_replace_direct(CURVE_LEN_T, cv_run)) { printf("splat_curvefast: NOT on (function %llx not found)\n", (unsigned long long)CURVE_LEN_T); return; }
        printf("splat_curvefast: on (Bezier length lookup runs natively; SPLAT_CURVE_FAST=0 = off, =2 = check)\n");
    }
    rt_at_exit(cv_report);
}
