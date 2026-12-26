/*
 * portable_math.c - the x87 transcendentals with the same bits on every host
 * (RECOMP_PORTABLE_MATH, recomp_types.h), and the switch that picks them.
 *
 * The lifter sends fsin, fcos, fptan, fpatan, fyl2x, fyl2xp1 and f2xm1
 * through recomp_sin and friends. With the host's libm, Apple's, the UCRT's
 * and glibc's results differ in the last bit for some inputs, so two
 * machines given the same pads part as soon as the game feeds one of those
 * into its state (a camera angle, a homing turn). Input lockstep (online
 * co-op) needs both peers to compute the same guest state, so in
 * the deterministic mode these come from one implementation, musl's
 * (third_party/musl-math, MIT; the trig kernels are fdlibm's), built in
 * their own units with -ffp-contract=off and no fma: a fixed sequence of IEEE
 * double operations, the same bits on x86-64 and arm64.
 *
 * Outside the mode the host libm stays, so stock runs are unchanged
 * (g_recomp_portable_fp is 0); the branch is one load of a global the
 * caller's cache already holds.
 *
 * NaN results are made host-independent as well: an invalid operation
 * makes a NaN with the sign bit set on x86 and clear on arm64. An x87
 * produces the x86 one (0xFFF8...), so that is what is returned for a NaN
 * made from a number, and a NaN operand comes back quieted, as the x87
 * returns it.
 */
#include "recomp_types.h"
#include "portable_math.h"
#include "apu/apu.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The vendored sources (third_party/musl-math/src, one unit each, built
 * with the flags in src/kernel/CMakeLists.txt); their shim libm.h renames
 * the public names so they never meet the host libm's. */
double recomp_musl_sin(double x);
double recomp_musl_cos(double x);
double recomp_musl_tan(double x);
double recomp_musl_atan2(double y, double x);
double recomp_musl_log2(double x);
double recomp_musl_log1p(double x);
double recomp_musl_expm1(double x);

int g_recomp_portable_fp;

/* pow for the APU's voice processor (apu.h), from musl's log2 and expm1
 * in double: not powf's last bit, but the same bits on every host. */
static float portable_powf(float b, float e)
{
    double r;
    if (b == 1.0f || e == 0.0f)
        return 1.0f;
    if (!(b > 0.0f))
        return powf(b, e);   /* the APU passes positive bases only */
    r = recomp_musl_expm1((double)e * recomp_musl_log2((double)b) * 0.69314718055994530942)
        + 1.0;
    return (float)r;
}

void recomp_portable_fp_set(int on)
{
    g_recomp_portable_fp = on ? 1 : 0;
    apu_vp_set_powf(on ? portable_powf : NULL);
}

/* Rare by nature (a title's arithmetic overflowing to NaN), so a plain
 * atomic count and a line at 1, 2, 4, ... is cheap and keeps the log short. */
static atomic_uint s_sse_nans;

void recomp_portable_sse_nan(void)
{
    unsigned n = atomic_fetch_add(&s_sse_nans, 1u) + 1u;
    if ((n & (n - 1u)) == 0)
        fprintf(stderr, "[TIME] portable floats: %u SSE NaN(s) made from numbers, written as"
                        " the x86 indefinite\n", n);
}

static double pm_nan1(double r, double a)
{
    uint64_t u;

    if (r == r)
        return r;
    if (a != a) {
        memcpy(&u, &a, sizeof u);
        u |= 0x0008000000000000ull;
    } else {
        u = 0xFFF8000000000000ull;
    }
    memcpy(&r, &u, sizeof r);
    return r;
}

static double pm_nan2(double r, double a, double b)
{
    /* The x87 returns the NaN operand of larger significand; for the
     * single NaN operand cases that matter, the first NaN found. */
    if (r == r)
        return r;
    return pm_nan1(r, a != a ? a : b);
}

double recomp_portable_sin(double x) { return pm_nan1(recomp_musl_sin(x), x); }
double recomp_portable_cos(double x) { return pm_nan1(recomp_musl_cos(x), x); }
double recomp_portable_tan(double x) { return pm_nan1(recomp_musl_tan(x), x); }
double recomp_portable_atan2(double y, double x) { return pm_nan2(recomp_musl_atan2(y, x), y, x); }
double recomp_portable_log2(double x) { return pm_nan1(recomp_musl_log2(x), x); }
double recomp_portable_log1p(double x) { return pm_nan1(recomp_musl_log1p(x), x); }
double recomp_portable_expm1(double x) { return pm_nan1(recomp_musl_expm1(x), x); }

double recomp_sin(double x) { return g_recomp_portable_fp ? recomp_portable_sin(x) : sin(x); }
double recomp_cos(double x) { return g_recomp_portable_fp ? recomp_portable_cos(x) : cos(x); }
double recomp_tan(double x) { return g_recomp_portable_fp ? recomp_portable_tan(x) : tan(x); }
double recomp_atan2(double y, double x)
{
    return g_recomp_portable_fp ? recomp_portable_atan2(y, x) : atan2(y, x);
}
double recomp_log2(double x) { return g_recomp_portable_fp ? recomp_portable_log2(x) : log2(x); }
double recomp_log1p(double x) { return g_recomp_portable_fp ? recomp_portable_log1p(x) : log1p(x); }
double recomp_expm1(double x) { return g_recomp_portable_fp ? recomp_portable_expm1(x) : expm1(x); }
