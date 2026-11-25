/* SPDX-License-Identifier: GPL-3.0-or-later
 * C library imports of a Switch main module (the libc lives in the sdk module on the console). Game-agnostic.
 * AArch64 ABI: integer args x0..x7, float/double args v0..v7, results in x0 / v0. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <windows.h>
#include "hostrt.h"

#define P(i) ((void *)(uintptr_t)c->x[i])
#define S(i) ((const char *)(uintptr_t)c->x[i])
#define F(i) (c->v[i].f[0])
#define D(i) (c->v[i].df[0])
static inline void retf(Ctx *c, float f) { vzero(&c->v[0]); c->v[0].f[0] = f; }
static inline void retd(Ctx *c, double d) { vzero(&c->v[0]); c->v[0].df[0] = d; }

/* call a guest function with up to 3 integer args, returning x0; registers other than x0 are kept */
static uint64_t guest_call3(Ctx *c, uint64_t fn, uint64_t a, uint64_t b, uint64_t d) {
    uint64_t save[31];
    memcpy(save, c->x, sizeof save);
    c->x[0] = a; c->x[1] = b; c->x[2] = d;
    call_guest(c, fn);
    uint64_t r = c->x[0];
    memcpy(c->x, save, sizeof save);
    return r;
}
static uint64_t g_malloc;
static void *guest_malloc(Ctx *c, size_t n) {
    if (!g_malloc) g_malloc = main_export("malloc");
    return g_malloc ? (void *)(uintptr_t)guest_call3(c, g_malloc, n, 0, 0) : malloc(n);
}

/* ---------------------------------------------------------------- memory / strings */
static void i_memcpy(Ctx *c) { memcpy(P(0), P(1), c->x[2]); }
static void i_memmove(Ctx *c) { memmove(P(0), P(1), c->x[2]); }
static void i_memset(Ctx *c) { memset(P(0), (int)c->x[1], c->x[2]); }
static void i_memcmp(Ctx *c) { c->x[0] = (uint64_t)(int64_t)memcmp(P(0), P(1), c->x[2]); }
static void i_memchr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)memchr(P(0), (int)c->x[1], c->x[2]); }
static void i_strlen(Ctx *c) { c->x[0] = strlen(S(0)); }
static void i_strnlen(Ctx *c) { c->x[0] = strnlen(S(0), c->x[1]); }
static void i_strcmp(Ctx *c) { c->x[0] = (uint64_t)(int64_t)strcmp(S(0), S(1)); }
static void i_strncmp(Ctx *c) { c->x[0] = (uint64_t)(int64_t)strncmp(S(0), S(1), c->x[2]); }
static void i_strcasecmp(Ctx *c) { c->x[0] = (uint64_t)(int64_t)_stricmp(S(0), S(1)); }
static void i_strcpy(Ctx *c) { strcpy(P(0), S(1)); }
static void i_strncpy(Ctx *c) { strncpy(P(0), S(1), c->x[2]); }
static void i_strcat(Ctx *c) { strcat(P(0), S(1)); }
static void i_strncat(Ctx *c) { strncat(P(0), S(1), c->x[2]); }
static void i_strchr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strchr(S(0), (int)c->x[1]); }
static void i_strrchr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strrchr(S(0), (int)c->x[1]); }
static void i_strstr(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strstr(S(0), S(1)); }
static void i_strpbrk(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)strpbrk(S(0), S(1)); }
static void i_strcspn(Ctx *c) { c->x[0] = strcspn(S(0), S(1)); }
static void i_strdup(Ctx *c) { size_t n = strlen(S(0)) + 1; char *p = guest_malloc(c, n); if (p) memcpy(p, S(0), n); c->x[0] = (uint64_t)(uintptr_t)p; }
static void i_wcslen(Ctx *c) { const uint32_t *s = P(0); uint64_t n = 0; while (s[n]) n++; c->x[0] = n; }   /* wchar_t is 32-bit on the Switch */
static void i_strerror(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)"error"; }
static void i_tolower(Ctx *c) { c->x[0] = (uint64_t)tolower((int)c->x[0]); }
static void i_toupper(Ctx *c) { c->x[0] = (uint64_t)toupper((int)c->x[0]); }
static void i_isspace(Ctx *c) { c->x[0] = isspace((int)c->x[0] & 0xff) != 0; }
static void i_isalnum(Ctx *c) { c->x[0] = isalnum((int)c->x[0] & 0xff) != 0; }
static void i_isxdigit(Ctx *c) { c->x[0] = isxdigit((int)c->x[0] & 0xff) != 0; }
static void i_abs(Ctx *c) { c->x[0] = (uint32_t)abs((int)c->x[0]); }
static void i_atoi(Ctx *c) { c->x[0] = (uint32_t)atoi(S(0)); }
static void i_atof(Ctx *c) { retd(c, atof(S(0))); }
static void i_strtol(Ctx *c) { char *e; c->x[0] = (uint64_t)strtoll(S(0), &e, (int)c->x[2]); if (c->x[1]) *(uint64_t *)P(1) = (uint64_t)(uintptr_t)e; }
static void i_strtoul(Ctx *c) { char *e; c->x[0] = strtoull(S(0), &e, (int)c->x[2]); if (c->x[1]) *(uint64_t *)P(1) = (uint64_t)(uintptr_t)e; }
static void i_strtod(Ctx *c) { char *e; retd(c, strtod(S(0), &e)); if (c->x[1]) *(uint64_t *)P(1) = (uint64_t)(uintptr_t)e; }
static __declspec(thread) int t_errno;
static void i_errno(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)&t_errno; }
static void i_getenv(Ctx *c) { c->x[0] = 0; }
static uint32_t g_rand = 1;     /* deterministic, musl-style LCG */
static void i_srand(Ctx *c) { g_rand = (uint32_t)c->x[0]; }
static void i_rand(Ctx *c) { g_rand = g_rand * 1103515245u + 12345u; c->x[0] = (g_rand >> 1) & 0x7fffffff; }

/* qsort / bsearch with a guest comparator */
static void i_qsort(Ctx *c) {
    uint8_t *base = P(0); uint64_t n = c->x[1], sz = c->x[2], cmp = c->x[3];
    uint8_t *tmp = malloc(sz ? sz : 1);
    for (uint64_t gap = n / 2; gap > 0; gap /= 2)            /* shell sort: few lines, no recursion */
        for (uint64_t i = gap; i < n; i++) {
            memcpy(tmp, base + i * sz, sz);
            uint64_t j = i;
            while (j >= gap && (int32_t)guest_call3(c, cmp, (uint64_t)(uintptr_t)(base + (j - gap) * sz), (uint64_t)(uintptr_t)tmp, 0) > 0) {
                memcpy(base + j * sz, base + (j - gap) * sz, sz);
                j -= gap;
            }
            memcpy(base + j * sz, tmp, sz);
        }
    free(tmp);
}
static void i_bsearch(Ctx *c) {
    uint64_t key = c->x[0], base = c->x[1], n = c->x[2], sz = c->x[3], cmp = c->x[4], lo = 0, hi = n;
    c->x[0] = 0;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2, e = base + mid * sz;
        int32_t r = (int32_t)guest_call3(c, cmp, key, e, 0);
        if (r == 0) { c->x[0] = e; return; }
        if (r < 0) hi = mid; else lo = mid + 1;
    }
}

/* ---------------------------------------------------------------- math */
#define MF1(n) static void i_##n(Ctx *c) { retf(c, n(F(0))); }
#define MF2(n) static void i_##n(Ctx *c) { retf(c, n(F(0), F(1))); }
#define MD1(n) static void i_##n(Ctx *c) { retd(c, n(D(0))); }
#define MD2(n) static void i_##n(Ctx *c) { retd(c, n(D(0), D(1))); }
MF1(sqrtf) MF1(acosf) MF1(asinf) MF1(sinf) MF1(cosf) MF1(tanf) MF1(atanf) MF1(coshf) MF1(logf) MF1(log10f) MF1(expf) MF1(exp2f) MF1(fabsf)
MF2(atan2f) MF2(powf) MF2(fmodf)
MD1(sqrt) MD1(sin) MD1(cos) MD1(exp) MD2(pow)
static void i_ldexpf(Ctx *c) { retf(c, ldexpf(F(0), (int)c->x[0])); }

/* ---------------------------------------------------------------- printf family (guest varargs)
 * Args come from registers (x[gi..7], v[fi..7]) then the guest stack, or from an AArch64 va_list:
 * { void *stack; void *gr_top; void *vr_top; int32 gr_offs; int32 vr_offs; }. */
typedef struct { Ctx *c; int gi, fi; uint64_t sp; uint64_t va; } GArgs;
static uint64_t ga_int(GArgs *a) {
    if (a->va) {
        int32_t off = *(int32_t *)(uintptr_t)(a->va + 24);
        if (off < 0) { *(int32_t *)(uintptr_t)(a->va + 24) = off + 8; return rd64(rd64(a->va + 8) + (int64_t)off); }
        uint64_t s = rd64(a->va); wr64(a->va, s + 8); return rd64(s);
    }
    if (a->gi < 8) return a->c->x[a->gi++];
    uint64_t v = rd64(a->sp); a->sp += 8; return v;
}
static double ga_dbl(GArgs *a) {
    double d;
    if (a->va) {
        int32_t off = *(int32_t *)(uintptr_t)(a->va + 28);
        if (off < 0) { *(int32_t *)(uintptr_t)(a->va + 28) = off + 16; memcpy(&d, (void *)(uintptr_t)(rd64(a->va + 16) + (int64_t)off), 8); return d; }
        uint64_t s = rd64(a->va); wr64(a->va, s + 8); memcpy(&d, (void *)(uintptr_t)s, 8); return d;
    }
    if (a->fi < 8) return a->c->v[a->fi++].df[0];
    memcpy(&d, (void *)(uintptr_t)a->sp, 8); a->sp += 8; return d;
}
static int gformat(char *out, size_t cap, const char *fmt, GArgs *a) {
    size_t n = 0;
    char spec[32], tmp[512];
#define PUT(s, len) do { size_t L_ = (len); for (size_t q_ = 0; q_ < L_; q_++) { if (n + 1 < cap) out[n] = (s)[q_]; n++; } } while (0)
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { PUT(p, 1); continue; }
        const char *st = p++;
        int k = 0; spec[k++] = '%';
        while (strchr("-+ #0", *p) && k < 8) spec[k++] = *p++;
        if (*p == '*') { k += snprintf(spec + k, 12, "%d", (int)ga_int(a)); p++; } else while (isdigit((unsigned char)*p) && k < 16) spec[k++] = *p++;
        if (*p == '.') { spec[k++] = *p++; if (*p == '*') { k += snprintf(spec + k, 12, "%d", (int)ga_int(a)); p++; } else while (isdigit((unsigned char)*p) && k < 24) spec[k++] = *p++; }
        int lng = 0;                                     /* 0 int, 1 long/64-bit, -1 short, -2 char */
        for (;; p++) {
            if (*p == 'l' || *p == 'z' || *p == 'j' || *p == 't' || *p == 'q') lng = 1;
            else if (*p == 'h') lng = lng == -1 ? -2 : -1;
            else if (*p == 'L') lng = 1;
            else break;
        }
        char cv = *p;
        if (!cv) break;
        int len = 0;
        switch (cv) {
        case 'd': case 'i': {
            int64_t v = (int64_t)ga_int(a);
            if (lng == 0) v = (int32_t)v; else if (lng == -1) v = (int16_t)v; else if (lng == -2) v = (int8_t)v;
            spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = cv; spec[k] = 0; len = snprintf(tmp, sizeof tmp, spec, (long long)v); break; }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t v = ga_int(a);
            if (lng == 0) v = (uint32_t)v; else if (lng == -1) v = (uint16_t)v; else if (lng == -2) v = (uint8_t)v;
            spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = cv; spec[k] = 0; len = snprintf(tmp, sizeof tmp, spec, (unsigned long long)v); break; }
        case 'p': len = snprintf(tmp, sizeof tmp, "0x%llx", (unsigned long long)ga_int(a)); break;
        case 'c': spec[k++] = 'c'; spec[k] = 0; len = snprintf(tmp, sizeof tmp, spec, (int)ga_int(a)); break;
        case 's': {
            const char *s = (const char *)(uintptr_t)ga_int(a);
            if (!s) s = "(null)";
            spec[k++] = 's'; spec[k] = 0;
            int need = snprintf(NULL, 0, spec, s);
            if (need >= (int)sizeof tmp) { char *big = malloc((size_t)need + 1); snprintf(big, (size_t)need + 1, spec, s); PUT(big, (size_t)need); free(big); continue; }
            len = snprintf(tmp, sizeof tmp, spec, s); break; }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            spec[k++] = cv; spec[k] = 0; len = snprintf(tmp, sizeof tmp, spec, ga_dbl(a)); break;
        case 'n': ga_int(a); continue;
        case '%': tmp[0] = '%'; len = 1; break;
        default: PUT(st, (size_t)(p - st + 1)); continue;
        }
        if (len > (int)sizeof tmp - 1) len = (int)sizeof tmp - 1;
        if (len > 0) PUT(tmp, (size_t)len);
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return (int)n;
#undef PUT
}
static void i_snprintf(Ctx *c) { GArgs a = {c, 3, 0, c->x[31], 0}; c->x[0] = (uint32_t)gformat(P(0), c->x[1], S(2), &a); }
static void i_tsnprintf(Ctx *c) {                         /* nn::util::TSNPrintf: returns the length actually written */
    uint64_t n = c->x[1]; i_snprintf(c);
    int r = (int)(uint32_t)c->x[0];
    if (n && r >= (int)n) r = (int)n - 1;
    c->x[0] = (uint32_t)(r < 0 ? 0 : r);
}
static void i_vsnprintf(Ctx *c) { GArgs a = {c, 8, 8, 0, c->x[3]}; c->x[0] = (uint32_t)gformat(P(0), c->x[1], S(2), &a); }
static void i_sprintf(Ctx *c) { GArgs a = {c, 2, 0, c->x[31], 0}; c->x[0] = (uint32_t)gformat(P(0), 1u << 20, S(1), &a); }
static void i_printf(Ctx *c) {
    char buf[2048]; GArgs a = {c, 1, 0, c->x[31], 0};
    int n = gformat(buf, sizeof buf, S(0), &a);
    size_t L = strlen(buf); while (L && (buf[L - 1] == '\n' || buf[L - 1] == '\r')) buf[--L] = 0;
    rt_log("game", "%s", buf);
    c->x[0] = (uint32_t)n;
}

/* ---------------------------------------------------------------- nn::diag: the game's log, asserts and aborts */
static void game_line(const char *tag, const char *s) {
    char buf[2048];
    snprintf(buf, sizeof buf, "%s", s);
    size_t L = strlen(buf); while (L && (buf[L - 1] == '\n' || buf[L - 1] == '\r')) buf[--L] = 0;
    rt_log("game", "%s%s", tag, buf);
}
static void d_log(Ctx *c) { char buf[2048]; GArgs a = {c, 2, 0, c->x[31], 0}; gformat(buf, sizeof buf, S(1), &a); game_line("", buf); }
static void d_put(Ctx *c) { char buf[2048]; size_t n = c->x[2] < sizeof buf - 1 ? c->x[2] : sizeof buf - 1; memcpy(buf, S(1), n); buf[n] = 0; game_line("", buf); }
static void d_abort(Ctx *c) {                      /* AbortImpl(condition, function, file, line[, const Result *, fmt, ...]) */
    char buf[1024];
    snprintf(buf, sizeof buf, "nn::diag abort: %s in %s (%s:%d)", c->x[0] ? S(0) : "-", c->x[1] ? S(1) : "-", c->x[2] ? S(2) : "-", (int)c->x[3]);
    rt_warn("game", "%s", buf);
    guest_trap(buf, c->x[30] - 4);
}
static void d_assert(Ctx *c) {                     /* OnAssertionFailure(type, condition, function, file, line) */
    char buf[1024];
    snprintf(buf, sizeof buf, "nn::diag assertion failed: %s in %s (%s:%d)", c->x[1] ? S(1) : "-", c->x[2] ? S(2) : "-", c->x[3] ? S(3) : "-", (int)c->x[4]);
    rt_warn("game", "%s", buf);
    guest_trap(buf, c->x[30] - 4);
}
static void d_ret0(Ctx *c) { c->x[0] = 0; }
static void d_nop(Ctx *c) { (void)c; }
static void d_symname(Ctx *c) { if (c->x[1]) *(char *)P(0) = 0; c->x[0] = 0; }

/* ---------------------------------------------------------------- C++ ABI */
static void i_pure_virtual(Ctx *c) { (void)c; guest_trap("__cxa_pure_virtual called", c->x[30]); }
static void i_deleted_virtual(Ctx *c) { (void)c; guest_trap("__cxa_deleted_virtual called", c->x[30]); }

static const ImportDef defs[] = {
    {"memcpy", i_memcpy}, {"memmove", i_memmove}, {"memset", i_memset}, {"memcmp", i_memcmp}, {"memchr", i_memchr},
    {"strlen", i_strlen}, {"strnlen", i_strnlen}, {"strcmp", i_strcmp}, {"strncmp", i_strncmp}, {"strcasecmp", i_strcasecmp},
    {"strcpy", i_strcpy}, {"strncpy", i_strncpy}, {"strcat", i_strcat}, {"strncat", i_strncat}, {"strchr", i_strchr},
    {"strrchr", i_strrchr}, {"strstr", i_strstr}, {"strpbrk", i_strpbrk}, {"strcspn", i_strcspn}, {"strdup", i_strdup},
    {"wcslen", i_wcslen}, {"strerror", i_strerror}, {"tolower", i_tolower}, {"toupper", i_toupper}, {"isspace", i_isspace},
    {"isalnum", i_isalnum}, {"isxdigit", i_isxdigit}, {"abs", i_abs}, {"atoi", i_atoi}, {"atof", i_atof},
    {"strtol", i_strtol}, {"strtoul", i_strtoul}, {"strtoull", i_strtoul}, {"strtod", i_strtod},
    {"__errno_location", i_errno}, {"getenv", i_getenv}, {"srand", i_srand}, {"rand", i_rand},
    {"qsort", i_qsort}, {"bsearch", i_bsearch},
    {"sqrtf", i_sqrtf}, {"acosf", i_acosf}, {"asinf", i_asinf}, {"sinf", i_sinf}, {"cosf", i_cosf}, {"tanf", i_tanf},
    {"atanf", i_atanf}, {"coshf", i_coshf}, {"logf", i_logf}, {"log10f", i_log10f}, {"expf", i_expf}, {"exp2f", i_exp2f},
    {"fabsf", i_fabsf}, {"atan2f", i_atan2f}, {"powf", i_powf}, {"fmodf", i_fmodf}, {"ldexpf", i_ldexpf},
    {"sqrt", i_sqrt}, {"sin", i_sin}, {"cos", i_cos}, {"exp", i_exp}, {"pow", i_pow},
    {"snprintf", i_snprintf}, {"_ZN2nn4util8SNPrintfEPcmPKcz", i_snprintf}, {"_ZN2nn4util9TSNPrintfEPcmPKcz", i_tsnprintf}, {"vsnprintf", i_vsnprintf}, {"_ZN2nn4util9VSNPrintfEPcmPKcSt9__va_list", i_vsnprintf}, {"sprintf", i_sprintf}, {"printf", i_printf},
    {"_ZN2nn4diag6detail7LogImplERKNS0_11LogMetaDataEPKcz", d_log}, {"_ZN2nn4diag6detail7PutImplERKNS0_11LogMetaDataEPKcm", d_put},
    {"_ZN2nn4diag6detail9AbortImplEPKcS3_S3_i", d_abort}, {"_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iPKNS_6ResultES3_z", d_abort},
    {"_ZN2nn4diag6detail18OnAssertionFailureENS0_13AssertionTypeEPKcS4_S4_i", d_assert},
    {"_ZN2nn4diag18IsDebuggerAttachedEv", d_ret0}, {"_ZN2nn4diag12GetBacktraceEPmi", d_ret0},
    {"_ZN2nn4diag21RegisterAbortObserverEPNS0_19AbortObserverHolderE", d_nop},
    {"_ZN2nn4diag29InitializeAbortObserverHolderEPNS0_19AbortObserverHolderEPFvRKNS0_9AbortInfoEE", d_nop},
    {"_ZN2nn4diag13GetSymbolNameEPcmm", d_symname}, {"_ZN2nn4diag13GetSymbolSizeEm", d_ret0},
    {"__cxa_pure_virtual", i_pure_virtual}, {"__cxa_deleted_virtual", i_deleted_virtual},
};
void hle_libc_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
