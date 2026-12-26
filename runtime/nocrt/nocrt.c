/* SPDX-License-Identifier: GPL-3.0-or-later
 * nocrt: the C runtime pieces the game DLL needs, so a player's PC builds it with clang + lld-link alone (no Visual
 * Studio, no Windows SDK; RELEASE_PLAN.md). A /NODEFAULTLIB link of all the generated code (2026-12-26) left only:
 *   __chkstk _fltused ceilf floorf fmaf memcpy memset sqrt sqrtf trunc truncf
 * Compile this file with -fno-builtin (clang must not turn these bodies back into calls to themselves).
 * Exactness matters (the game's float results must match the Switch): sqrt = the SSE instruction (correctly rounded),
 * floor / ceil / trunc are exact, fmaf uses the FMA instruction when the CPU has it and an exact round-to-odd sum when not. */
#include <stddef.h>
#include <stdint.h>

int _fltused = 0x9875;

/* x64 stack probe: rax = bytes the caller will take; touch each 4 KB page below rsp (the caller does the sub itself) */
__attribute__((naked)) void __chkstk(void) {
    __asm__ volatile(
        "pushq %rcx\n\t"
        "pushq %rax\n\t"
        "cmpq $0x1000, %rax\n\t"
        "leaq 24(%rsp), %rcx\n\t"
        "jb 1f\n"
        "2:\n\t"
        "subq $0x1000, %rcx\n\t"
        "testq %rcx, (%rcx)\n\t"
        "subq $0x1000, %rax\n\t"
        "cmpq $0x1000, %rax\n\t"
        "ja 2b\n"
        "1:\n\t"
        "subq %rax, %rcx\n\t"
        "testq %rcx, (%rcx)\n\t"
        "popq %rax\n\t"
        "popq %rcx\n\t"
        "retq\n\t");
}

void *memcpy(void *d, const void *s, size_t n) {
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
void *memset(void *d, int c, size_t n) {
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
void *memmove(void *d, const void *s, size_t n) {
    unsigned char *dp = (unsigned char *)d; const unsigned char *sp = (const unsigned char *)s;
    if (dp == sp || n == 0) return d;
    if (dp < sp || dp >= sp + n) return memcpy(d, s, n);
    while (n--) dp[n] = sp[n];      /* overlapping, destination above: copy backwards */
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) if (p[i] != q[i]) return p[i] < q[i] ? -1 : 1;
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return (unsigned char)*a - (unsigned char)*b; }
int strncmp(const char *a, const char *b, size_t n) { for (; n; n--, a++, b++) { if (*a != *b || !*a) return (unsigned char)*a - (unsigned char)*b; } return 0; }

/* ---- square roots: the SSE instructions (IEEE correctly rounded) */
double sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }
float sqrtf(float x) { float r; __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x)); return r; }

/* ---- rounding to whole numbers (SSE2 only: no roundss). Large values, inf and NaN are whole already (a NaN goes
 * through as it is, as the instructions would return it). The sign of zero is kept: trunc(-0.5) = -0.0. */
static inline float sgnf(float t, float x) { return __builtin_copysignf(t, x); }
static inline double sgn(double t, double x) { return __builtin_copysign(t, x); }
float truncf(float x) { if (!(__builtin_fabsf(x) < 8388608.0f)) return x; return sgnf((float)(int32_t)x, x); }
float floorf(float x) { if (!(__builtin_fabsf(x) < 8388608.0f)) return x; float t = sgnf((float)(int32_t)x, x); return t > x ? t - 1.0f : t; }
float ceilf(float x) { if (!(__builtin_fabsf(x) < 8388608.0f)) return x; float t = sgnf((float)(int32_t)x, x); return t < x ? sgnf(t + 1.0f, x) : t; }
double trunc(double x) { if (!(__builtin_fabs(x) < 4503599627370496.0)) return x; return sgn((double)(int64_t)x, x); }
double floor(double x) { if (!(__builtin_fabs(x) < 4503599627370496.0)) return x; double t = sgn((double)(int64_t)x, x); return t > x ? t - 1.0 : t; }
double ceil(double x) { if (!(__builtin_fabs(x) < 4503599627370496.0)) return x; double t = sgn((double)(int64_t)x, x); return t < x ? sgn(t + 1.0, x) : t; }

/* ---- fused multiply-add, one rounding */
static int g_has_fma = -1;
static int cpu_has_fma(void) {
    unsigned a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(c & (1u << 12)) || !(c & (1u << 27))) return 0;      /* FMA, OSXSAVE */
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (lo & 6) == 6;                                      /* the OS saves the YMM state */
}
__attribute__((target("fma"))) static float fmaf_hw(float a, float b, float c) { return __builtin_fmaf(a, b, c); }
__attribute__((target("fma"))) static double fma_hw(double a, double b, double c) { return __builtin_fma(a, b, c); }
/* no FMA instruction: a*b is exact in double (24+24 bits); the sum is rounded to ODD (exact error by TwoSum, then the last
 * bit made 1 when anything was lost), and rounding that to float is then the correctly rounded a*b+c */
static float fmaf_sw(float a, float b, float c) {
    double x = (double)a * (double)b, y = (double)c, s = x + y;
    if (!__builtin_isfinite(s)) return (float)s;
    double bb = s - x, e = (x - (s - bb)) + (y - bb);
    if (e != 0.0) {
        union { double d; uint64_t u; } v; v.d = s;
        if (!(v.u & 1)) { if ((e > 0) == (s > 0)) v.u++; else v.u--; }
        s = v.d;
    }
    return (float)s;
}
float fmaf(float a, float b, float c) {
    if (g_has_fma < 0) g_has_fma = cpu_has_fma();
    return g_has_fma ? fmaf_hw(a, b, c) : fmaf_sw(a, b, c);
}
/* double fma without the instruction is not needed so far (the /NODEFAULTLIB link did not ask for it); a CPU without
 * FMA gets a*b+c with two roundings here: say so in the log if this ever shows up as referenced */
double fma(double a, double b, double c) {
    if (g_has_fma < 0) g_has_fma = cpu_has_fma();
    return g_has_fma ? fma_hw(a, b, c) : a * b + c;
}
#ifdef NOCRT_TEST      /* tools/86_nocrt_test: the no-FMA path on a PC that has FMA */
float nc_fmaf_sw(float a, float b, float c) { return fmaf_sw(a, b, c); }
#endif
