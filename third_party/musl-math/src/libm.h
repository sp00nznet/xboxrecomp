/* xboxrecomp shim for musl's internal libm.h: just what the vendored files
 * (sin, cos, tan, atan, atan2, log2, log1p, expm1 and their kernels) use,
 * written without compound literals so every compiler takes it.
 *
 * Each .c file here is its own unit (src/kernel/CMakeLists.txt lists them,
 * with -ffp-contract=off and no warnings), called only from
 * src/kernel/portable_math.c: the public names are renamed below to
 * recomp_musl_* so they never clash with the host libm. __FP_FAST_FMA is
 * forced off so log2 takes its fma-free path on arm64 too: every host then
 * runs the same sequence of IEEE double operations and gets the same bits. */
#ifndef RECOMP_MUSL_LIBM_H
#define RECOMP_MUSL_LIBM_H

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef __FP_FAST_FMA
#undef __FP_FAST_FMA
#endif
#define __FP_FAST_FMA 0

#ifndef FLT_EVAL_METHOD
#define FLT_EVAL_METHOD 0
#endif
#if FLT_EVAL_METHOD != 0
#error "portable math needs FLT_EVAL_METHOD 0 (SSE2 or arm64 doubles)"
#endif
/* double_t is double under FLT_EVAL_METHOD 0; spelled out so a host
 * header's double_t cannot differ. */
#define double_t double
#define float_t float

#define hidden
#define WANT_ROUNDING 1

#if defined(__GNUC__) || defined(__clang__)
#define predict_true(x) __builtin_expect(!!(x), 1)
#define predict_false(x) __builtin_expect(x, 0)
#else
#define predict_true(x) (x)
#define predict_false(x) (x)
#endif

static inline uint64_t recomp_musl_asuint64(double f)
{
    uint64_t i;
    memcpy(&i, &f, sizeof i);
    return i;
}
static inline double recomp_musl_asdouble(uint64_t i)
{
    double f;
    memcpy(&f, &i, sizeof f);
    return f;
}
#define asuint64(f) recomp_musl_asuint64(f)
#define asdouble(i) recomp_musl_asdouble(i)

#define EXTRACT_WORDS(hi, lo, d) do { uint64_t __u = asuint64(d); \
    (hi) = (uint32_t)(__u >> 32); (lo) = (uint32_t)__u; } while (0)
#define GET_HIGH_WORD(hi, d) do { (hi) = (uint32_t)(asuint64(d) >> 32); } while (0)
#define GET_LOW_WORD(lo, d) do { (lo) = (uint32_t)asuint64(d); } while (0)
#define INSERT_WORDS(d, hi, lo) do { \
    (d) = asdouble(((uint64_t)(hi) << 32) | (uint32_t)(lo)); } while (0)
#define SET_HIGH_WORD(d, hi) INSERT_WORDS(d, hi, (uint32_t)asuint64(d))
#define SET_LOW_WORD(d, lo) INSERT_WORDS(d, asuint64(d) >> 32, lo)

static inline double eval_as_double(double x) { return x; }

/* Raises the flag an operation would; the value is unused. volatile keeps
 * the compiler from dropping it, as musl's does. */
static inline void recomp_musl_force_eval(double x)
{
    volatile double y = x;
    (void)y;
}
#define FORCE_EVAL(x) recomp_musl_force_eval((double)(x))

/* Public names: never the host libm's. */
#define sin recomp_musl_sin
#define cos recomp_musl_cos
#define tan recomp_musl_tan
#define atan recomp_musl_atan
#define atan2 recomp_musl_atan2
#define log2 recomp_musl_log2
#define log1p recomp_musl_log1p
#define expm1 recomp_musl_expm1
#define __sin recomp_musl___sin
#define __cos recomp_musl___cos
#define __tan recomp_musl___tan
#define __rem_pio2 recomp_musl___rem_pio2
#define __rem_pio2_large recomp_musl___rem_pio2_large
#define __log2_data recomp_musl_log2_data
#define __math_divzero recomp_musl_math_divzero
#define __math_invalid recomp_musl_math_invalid

double sin(double);
double cos(double);
double tan(double);
double atan(double);
double atan2(double, double);
double log2(double);
double log1p(double);
double expm1(double);
double __sin(double, double, int);
double __cos(double, double);
double __tan(double, double, int);
int __rem_pio2(double, double *);
int __rem_pio2_large(double *, double *, int, int, int);

/* musl's __math_divzero and __math_invalid (src/math/__math_*.c). */
static inline double __math_divzero(uint32_t sign)
{
    volatile double one = sign ? -1.0 : 1.0;
    return one / 0.0;
}
static inline double __math_invalid(double x)
{
    return (x - x) / (x - x);
}

#endif
