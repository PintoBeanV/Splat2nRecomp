/* SPDX-License-Identifier: GPL-3.0-or-later
 * nocrt math.h (see string.h here). Declarations with the C standard's names, so clang treats them as builtins as it does
 * with the Windows SDK's math.h; runtime/nocrt/nocrt.c implements the ones that are not inlined. */
#ifndef NOCRT_MATH_H
#define NOCRT_MATH_H
#ifdef __cplusplus
extern "C" {
#endif
#define INFINITY  __builtin_inff()
#define NAN       __builtin_nanf("")
#define HUGE_VAL  __builtin_huge_val()
#define HUGE_VALF __builtin_huge_valf()
#define FP_NAN       0
#define FP_INFINITE  1
#define FP_ZERO      2
#define FP_SUBNORMAL 3
#define FP_NORMAL    4
#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, x)
#define isnan(x)      __builtin_isnan(x)
#define isinf(x)      __builtin_isinf(x)
#define isfinite(x)   __builtin_isfinite(x)
#define isnormal(x)   __builtin_isnormal(x)
#define signbit(x)    __builtin_signbit(x)
double fabs(double); float fabsf(float);
double sqrt(double); float sqrtf(float);
double floor(double); float floorf(float);
double ceil(double); float ceilf(float);
double trunc(double); float truncf(float);
double round(double); float roundf(float);
double rint(double); float rintf(float);
double nearbyint(double); float nearbyintf(float);
double fma(double, double, double); float fmaf(float, float, float);
double fmin(double, double); float fminf(float, float);
double fmax(double, double); float fmaxf(float, float);
double copysign(double, double); float copysignf(float, float);
double fmod(double, double); float fmodf(float, float);
double ldexp(double, int); float ldexpf(float, int);
double frexp(double, int *); float frexpf(float, int *);
double sin(double); float sinf(float);
double cos(double); float cosf(float);
double tan(double); float tanf(float);
double atan2(double, double); float atan2f(float, float);
double exp(double); float expf(float);
double log(double); float logf(float);
double pow(double, double); float powf(float, float);
long lrint(double); long lrintf(float);
long long llrint(double); long long llrintf(float);
#ifdef __cplusplus
}
#endif
#endif
