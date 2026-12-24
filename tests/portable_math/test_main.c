/*
 * portable_math: recomp_sin and the other x87 transcendentals give the same
 * bits on every host once g_recomp_portable_fp is set (the deterministic
 * mode), the SSE estimates likewise, and each stays within an ulp or two of
 * the host libm. The expected bits are pinned (pm_vectors.h, written on an
 * arm64 Mac by `portable_math_test --gen`); an x86-64 host that disagrees in
 * any of them would part from a Mac in lockstep.
 */
#include "recomp_types.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_fail;
/* RECOMP_FP_PC reads the guest's x87 control word; the kernel defines it. */
RECOMP_TLS uint16_t g_fp_control_word = 0x027F;   /* PC = 53 */
RECOMP_TLS uint16_t g_fp_cc;   /* fprem's condition codes */

static uint64_t bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

static uint32_t fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static double from_bits(uint64_t u)
{
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

/* Inputs: small, around the reduction thresholds, angles a game
 * accumulates, the large-argument path (__rem_pio2_large) and specials. */
static const uint64_t k_in[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x3e50000000000000ull,
    0x3fb999999999999aull, 0x3fe0000000000000ull, 0x3fe921fb54442d18ull,
    0x3fe921fb54442d19ull, 0x3ff0000000000000ull, 0x3ff921fb54442d18ull,
    0x400921fb54442d18ull, 0x4012d97c7f3321d2ull, 0x401921fb54442d18ull,
    0xbff3333333333333ull, 0xc00bd70a3d70a3d7ull, 0x4024000000000000ull,
    0x405edcccccccccccull, 0x408f400000000000ull, 0xc0c3880000000000ull,
    0x4141c37937e08000ull, 0x4202a05f20000000ull, 0x42d6bcc41e900000ull,
    0x4415af1d78b58c40ull, 0x7fefffffffffffffull, 0x0000000000000001ull,
    0x3f1a36e2eb1c432dull, 0x3fefae147ae147aeull, 0x3ff028f5c28f5c29ull,
    0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
};
#define N_IN (sizeof k_in / sizeof k_in[0])

enum { F_SIN, F_COS, F_TAN, F_ATAN2, F_LOG2, F_LOG1P, F_EXPM1, F_COUNT };
static const char *const k_name[F_COUNT] = {
    "sin", "cos", "tan", "atan2", "log2", "log1p", "expm1",
};

static double eval(int f, double x, double y)
{
    switch (f) {
    case F_SIN: return recomp_sin(x);
    case F_COS: return recomp_cos(x);
    case F_TAN: return recomp_tan(x);
    case F_ATAN2: return recomp_atan2(x, y);
    case F_LOG2: return recomp_log2(fabs(x));
    case F_LOG1P: return recomp_log1p(x);
    default: return recomp_expm1(x > 700.0 ? 700.0 : x);
    }
}

static double host(int f, double x, double y)
{
    switch (f) {
    case F_SIN: return sin(x);
    case F_COS: return cos(x);
    case F_TAN: return tan(x);
    case F_ATAN2: return atan2(x, y);
    case F_LOG2: return log2(fabs(x));
    case F_LOG1P: return log1p(x);
    default: return expm1(x > 700.0 ? 700.0 : x);
    }
}

/* The atan2 second operand: a fixed partner per input. */
static double partner(size_t i)
{
    return from_bits(k_in[(i * 7 + 3) % N_IN]);
}

#include "pm_vectors.h"

static uint64_t ulps(double a, double b)
{
    int64_t ia, ib;
    if (a != a || b != b)
        return (a != a) == (b != b) ? 0 : UINT64_MAX;
    if (a == b)
        return 0;
    memcpy(&ia, &a, sizeof ia);
    memcpy(&ib, &b, sizeof ib);
    if (ia < 0) ia = INT64_MIN - ia;
    if (ib < 0) ib = INT64_MIN - ib;
    return ia > ib ? (uint64_t)(ia - ib) : (uint64_t)(ib - ia);
}

/* apu.h's hook, which recomp_portable_fp_set installs: kept here to check
 * the portable powf against pinned bits and the host's powf. */
static float (*s_apu_powf)(float, float);
void apu_vp_set_powf(float (*fn)(float base, float exp));
void apu_vp_set_powf(float (*fn)(float base, float exp)) { s_apu_powf = fn; }

static void check_apu_powf(void)
{
    /* The APU's calls: pitch rates, a decay step, the release curve. */
    static const float b[] = { 2.0f, 2.0f, 2.0f, 0.99988799f, 2.718281828f, 10.0f, 1.0f };
    static const float e[] = { 0.25f, -1.5f, 0.0009765625f, 4096.0f, -3.455f, -0.5f, 7.0f };
    for (size_t k = 0; k < sizeof b / sizeof b[0]; k++) {
        float r = s_apu_powf ? s_apu_powf(b[k], e[k]) : 0.0f, h = powf(b[k], e[k]);
        if (!(fabsf(r - h) <= fabsf(h) * 4e-7f)) {
            printf("FAIL apu powf(%a, %a) = %a, host %a\n", b[k], e[k], r, h);
            g_fail++;
        }
    }
    recomp_portable_fp_set(0);
    if (s_apu_powf) {
        printf("FAIL portable_fp off leaves the APU's portable powf in\n");
        g_fail++;
    }
    recomp_portable_fp_set(1);
}

int main(int argc, char **argv)
{
    int gen = argc > 1 && strcmp(argv[1], "--gen") == 0;
    size_t i;
    int f;

    recomp_portable_fp_set(1);
    if (!gen)
        check_apu_powf();
    if (gen) {
        printf("/* written by portable_math_test --gen: [function][input] */\n");
        printf("static const uint64_t k_want[%d][%zu] = {\n", F_COUNT, N_IN);
    }
    for (f = 0; f < F_COUNT; f++) {
        if (gen)
            printf("    { /* %s */\n", k_name[f]);
        for (i = 0; i < N_IN; i++) {
            double x = from_bits(k_in[i]), y = partner(i);
            double r = eval(f, x, y), h = host(f, x, y);
            uint64_t u = ulps(r, h);
            if (gen) {
                printf("        0x%016llxull,\n", (unsigned long long)bits(r));
                continue;
            }
            if (bits(r) != k_want[f][i]) {
                printf("FAIL %s(%a, %a): %016llx, pinned %016llx\n", k_name[f], x, y,
                       (unsigned long long)bits(r), (unsigned long long)k_want[f][i]);
                g_fail++;
            }
            /* Accuracy against the host's libm: musl and the hosts' are
             * both within an ulp of the true value away from the
             * function's zeros and poles. */
            if (u > 2 && fabs(h) > 1e-300 && fabs(h) < 1e300) {
                printf("FAIL %s(%a): %a, host %a (%llu ulps)\n", k_name[f], x, r, h,
                       (unsigned long long)u);
                g_fail++;
            }
        }
        if (gen)
            printf("    },\n");
    }
    if (gen) {
        printf("};\n");
        return 0;
    }

    /* A NaN made from a number is the x87's default NaN on every host;
     * a NaN operand comes back quieted. */
    if (bits(recomp_sin(INFINITY)) != 0xFFF8000000000000ull) {
        printf("FAIL sin(inf) %016llx\n", (unsigned long long)bits(recomp_sin(INFINITY)));
        g_fail++;
    }
    if (bits(recomp_cos(from_bits(0x7FF0000000000123ull))) != 0x7FF8000000000123ull) {
        printf("FAIL cos(sNaN) %016llx\n",
               (unsigned long long)bits(recomp_cos(from_bits(0x7FF0000000000123ull))));
        g_fail++;
    }

    /* The SSE estimates: exact in the mode on every host, and the x87
     * helpers built on recomp_sin follow the switch. */
    {
        float xs[] = {3.0f, 0.1f, 1e-40f, -7.5f, 1e30f};
        for (i = 0; i < sizeof xs / sizeof xs[0]; i++) {
            float want = 1.0f / (fpclassify(xs[i]) == FP_SUBNORMAL ? copysignf(0.0f, xs[i]) : xs[i]);
            if (fbits(recomp_rcpss(xs[i])) != fbits(want)) {
                printf("FAIL rcpss(%a) = %a\n", xs[i], recomp_rcpss(xs[i]));
                g_fail++;
            }
        }
        /* A negative input: the indefinite, as x86's rsqrtss. */
        if (fbits(recomp_rsqrtss(-4.0f)) != 0xFFC00000u) {
            printf("FAIL rsqrtss(-4) = %08x\n", fbits(recomp_rsqrtss(-4.0f)));
            g_fail++;
        }
        if (fbits(recomp_rsqrtss(4.0f)) != fbits(0.5f)) {
            printf("FAIL rsqrtss(4) = %a\n", recomp_rsqrtss(4.0f));
            g_fail++;
        }
    }

    /* x87 arithmetic: a NaN made from numbers is the indefinite (sign set)
     * on every host, in the register and stored as a float; a NaN operand
     * propagates unchanged; PC = 24 too. */
    {
        volatile double inf = INFINITY, zero = 0.0;
        volatile double qnan = from_bits(0x7FF8000000000123ull);
        double r = RECOMP_FP_PC(inf - inf);
        float f = (float)r;
        if (bits(r) != 0xFFF8000000000000ull || fbits(f) != 0xFFC00000u) {
            printf("FAIL inf-inf %016llx / %08x\n", (unsigned long long)bits(r), fbits(f));
            g_fail++;
        }
        r = RECOMP_FP_PC(zero * inf);
        if (bits(r) != 0xFFF8000000000000ull) {
            printf("FAIL 0*inf %016llx\n", (unsigned long long)bits(r));
            g_fail++;
        }
        r = RECOMP_FP_PC(sqrt(-inf));
        if (bits(r) != 0xFFF8000000000000ull) {
            printf("FAIL sqrt(-inf) %016llx\n", (unsigned long long)bits(r));
            g_fail++;
        }
        r = RECOMP_FP_PC(qnan + 1.0);
        if (bits(r) != 0x7FF8000000000123ull) {
            printf("FAIL qnan+1 %016llx\n", (unsigned long long)bits(r));
            g_fail++;
        }
        /* The x87 trig of +-inf and fprem's invalid cases: the indefinite. */
        {
            double c = 0;
            double got[] = {recomp_x87_sin(inf), recomp_x87_cos(-inf),
                            recomp_x87_sincos(inf, &c), c, recomp_x87_tan(inf),
                            recomp_fprem(inf, 2.0, 0), recomp_fprem(5.0, zero, 0),
                            recomp_fprem(inf, 2.0, 1), recomp_fprem(5.0, zero, 1)};
            for (i = 0; i < sizeof got / sizeof got[0]; i++)
                if (bits(got[i]) != 0xFFF8000000000000ull) {
                    printf("FAIL x87 invalid case %zu: %016llx\n", i,
                           (unsigned long long)bits(got[i]));
                    g_fail++;
                }
            if (recomp_fprem(5.0, 3.0, 0) != 2.0 || recomp_fprem(5.0, 3.0, 1) != -1.0) {
                printf("FAIL fprem(5, 3)\n");
                g_fail++;
            }
        }
        /* fptan's push, fyl2x and fyl2xp1 (the helpers the lifter emits). */
        if (bits(recomp_x87_fptan_push(inf)) != 0xFFF8000000000000ull ||
            bits(recomp_x87_fptan_push(2.0)) != bits(1.0) ||
            bits(recomp_x87_fyl2x(zero, inf)) != 0xFFF8000000000000ull ||
            bits(recomp_x87_fyl2x(1.0, -1.0)) != 0xFFF8000000000000ull ||
            bits(recomp_x87_fyl2xp1(inf, zero)) != 0xFFF8000000000000ull ||
            bits(recomp_x87_fyl2x(1.0, 8.0)) != bits(3.0)) {
            printf("FAIL x87 helpers %016llx %016llx %016llx %016llx\n",
                   (unsigned long long)bits(recomp_x87_fptan_push(inf)),
                   (unsigned long long)bits(recomp_x87_fyl2x(zero, inf)),
                   (unsigned long long)bits(recomp_x87_fyl2x(1.0, -1.0)),
                   (unsigned long long)bits(recomp_x87_fyl2xp1(inf, zero)));
            g_fail++;
        }
        g_fp_control_word = 0x007F;   /* PC = 24 */
        r = RECOMP_FP_PC(inf - inf);
        g_fp_control_word = 0x027F;
        if (bits(r) != 0xFFF8000000000000ull) {
            printf("FAIL inf-inf at PC 24 %016llx\n", (unsigned long long)bits(r));
            g_fail++;
        }
    }

    /* SSE: the same indefinite from numbers on every host, scalar and
     * packed; a NaN operand propagates (quieted). */
    {
        volatile float inf = INFINITY, zero = 0.0f;
        volatile float qn = 0;
        uint32_t qbits = 0x7FC00123u;
        RecompXmm a, b, r;
        float q;
        memcpy(&q, &qbits, sizeof q);
        qn = q;
        if (fbits(recomp_addss(inf, -inf)) != 0xFFC00000u ||
            fbits(recomp_mulss(zero, inf)) != 0xFFC00000u ||
            fbits(recomp_sqrtss(-inf)) != 0xFFC00000u ||
            bits(recomp_divsd(0.0 * zero, 0.0 * zero)) != 0xFFF8000000000000ull) {
            printf("FAIL SSE scalar indefinite %08x %08x %08x\n", fbits(recomp_addss(inf, -inf)),
                   fbits(recomp_mulss(zero, inf)), fbits(recomp_sqrtss(-inf)));
            g_fail++;
        }
        if (fbits(recomp_addss(qn, 1.0f)) != 0x7FC00123u) {
            printf("FAIL SSE qnan+1 %08x\n", fbits(recomp_addss(qn, 1.0f)));
            g_fail++;
        }
        for (i = 0; i < 4; i++) {
            a.f[i] = inf;
            b.f[i] = i == 1 ? 2.0f : -inf;
        }
        r = XMM_ADD(a, b);
        if (r.u[0] != 0xFFC00000u || r.f[1] != INFINITY) {
            printf("FAIL SSE packed inf-inf %08x %08x\n", r.u[0], r.u[1]);
            g_fail++;
        }
    }

    /* Off: the host's libm again. */
    recomp_portable_fp_set(0);
    if (bits(recomp_sin(1e22)) != bits(sin(1e22))) {
        printf("FAIL off: sin(1e22) is not the host's\n");
        g_fail++;
    }
    {
        volatile double inf = INFINITY;
        double host = inf - inf;
        if (bits(RECOMP_FP_PC(inf - inf)) != bits(host)) {
            printf("FAIL off: inf-inf is not the host's NaN\n");
            g_fail++;
        }
    }

    if (g_fail)
        printf("portable_math: %d failure(s)\n", g_fail);
    else
        printf("portable_math: ok (%d functions x %zu inputs)\n", F_COUNT, N_IN);
    return g_fail != 0;
}
