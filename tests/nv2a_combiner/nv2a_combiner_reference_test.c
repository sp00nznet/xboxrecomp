/* The register combiners against the evaluator as it stood before it was
 * made faster.
 *
 * eval_generic was reworked for speed: the input mapping is chosen once per
 * input instead of per channel, the dot products are worked out once per
 * stage, results no destination takes are skipped, and constants unpack
 * through a table. None of that may change a single bit of a pixel. Below is
 * the old evaluator, unchanged but for its names (and its memoised unpack,
 * which returned what ref_unpack does). Random programs -- every stage count,
 * flag, mapping, register and destination, the final combiner on and off --
 * run through both on random colours, some out of [0,1], and every output
 * must match bit for bit.
 *
 * Also checked: the unpack table holds exactly b / 255.0f for all 256 bytes. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nv2a_combiner.h"

void nv2a_rc_eval_generic(const Nv2aCombiner *, const float[4],
                          const float[4], const float[4],
                          const float[4][4], float[4]);

enum { R_ZERO = 0, R_C0 = 1, R_C1 = 2, R_FOG = 3, R_V0 = 4, R_V1 = 5,
       R_T0 = 8, R_R0 = 12, R_R1 = 13, R_SUM = 14, R_EF = 15 };

static void ref_unpack(uint32_t c, float o[4])
{
    o[0] = (float)((c >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((c >>  8) & 0xFF) / 255.0f;
    o[2] = (float)( c        & 0xFF) / 255.0f;
    o[3] = (float)( c >> 24        ) / 255.0f;
}

/* ---- the evaluator before the rework ----------------------------------- */
static float ref_clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}
static float ref_map_in(float x, uint32_t byte)
{
    float p = x < 0.0f ? 0.0f : x;
    switch ((byte >> 5) & 7) {
    case 0:  return p;                               /* unsigned identity */
    case 1:  return 1.0f - ref_clampf(x, 0.0f, 1.0f);    /* unsigned invert   */
    case 2:  return 2.0f * p - 1.0f;                 /* expand normal     */
    case 3:  return -2.0f * p + 1.0f;                /* expand negate     */
    case 4:  return p - 0.5f;                        /* half-bias normal  */
    case 5:  return -p + 0.5f;                       /* half-bias negate  */
    case 6:  return x;                               /* signed identity   */
    default: return -x;                              /* signed negate     */
    }
}
static float ref_map_out(float x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: return x - 0.5f;
    case 0x10: return x * 2.0f;
    case 0x18: return (x - 0.5f) * 2.0f;
    case 0x20: return x * 4.0f;
    case 0x30: return x * 0.5f;
    default:   return x;
    }
}
static void ref_read_rgb(float R[16][4], uint32_t byte, float v[3])
{
    const float *r = R[byte & 0xF];
    int i;
    for (i = 0; i < 3; i++)
        v[i] = ref_map_in((byte & 0x10) ? r[3] : r[i], byte);
}
static float ref_read_alpha(float R[16][4], uint32_t byte)
{
    const float *r = R[byte & 0xF];
    return ref_map_in((byte & 0x10) ? r[3] : r[2], byte);
}
static void ref_eval_generic(const Nv2aCombiner *rc, const float v0[4],
                  const float v1[4], const float fog[4],
                  const float t[4][4], float out[4])
{
    float R[16][4];
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
    int i;

    if (n > 8)
        n = 8;
    /* Only the registers a program can read before writing need a value:
     * zero, r0, r1 and the final-combiner specials. */
    for (i = 0; i < 4; i++) {
        R[0][i] = R[6][i] = R[7][i] = 0.0f;
        R[12][i] = R[13][i] = R[14][i] = R[15][i] = 0.0f;
    }
    for (i = 0; i < 4; i++) {
        R[R_FOG][i] = fog[i];
        R[R_V0][i] = v0[i];
        R[R_V1][i] = v1[i];
        R[R_T0 + 0][i] = t[0][i];
        R[R_T0 + 1][i] = t[1][i];
        R[R_T0 + 2][i] = t[2][i];
        R[R_T0 + 3][i] = t[3][i];
    }
    /* r0.a starts as texture 0's alpha, or 1 with stage 0 off (psh.c). */
    R[R_R0][3] = (rc->stage_program & 0x1F) ? t[0][3] : 1.0f;

    for (s = 0; s < n; s++) {
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12;
        float A[3], B[3], C[3], D[3], ab[3], cd[3], ms[3];
        float aA, aB, aC, aD, aab, acd, ams;
        int mux_cd;

        /* One c0/c1 for every stage, or one per stage (COMBINERCOUNT). */
        ref_unpack(rc->factor0[(flags & 0x010) ? s : 0], R[R_C0]);
        ref_unpack(rc->factor1[(flags & 0x100) ? s : 0], R[R_C1]);
        mux_cd = (flags & 1) ? R[R_R0][3] >= 0.5f
                             : ((int)(R[R_R0][3] * 255.0f) & 1);

        /* Both portions read before either writes (psh.c emits all the
         * arithmetic, then the assignments). */
        ref_read_rgb(R, icw >> 24, A); ref_read_rgb(R, icw >> 16, B);
        ref_read_rgb(R, icw >> 8, C);  ref_read_rgb(R, icw, D);
        aA = ref_read_alpha(R, aicw >> 24); aB = ref_read_alpha(R, aicw >> 16);
        aC = ref_read_alpha(R, aicw >> 8);  aD = ref_read_alpha(R, aicw);

        for (i = 0; i < 3; i++) {
            float dab = A[0] * B[0] + A[1] * B[1] + A[2] * B[2];
            float dcd = C[0] * D[0] + C[1] * D[1] + C[2] * D[2];
            float pab = (fl & 2) ? dab : A[i] * B[i];
            float pcd = (fl & 1) ? dcd : C[i] * D[i];
            float sum = (fl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
            ab[i] = ref_clampf(ref_map_out(pab, fl & 0x38), -1.0f, 1.0f);
            cd[i] = ref_clampf(ref_map_out(pcd, fl & 0x38), -1.0f, 1.0f);
            ms[i] = ref_clampf(ref_map_out(sum, fl & 0x38), -1.0f, 1.0f);
        }
        {
            float pab = aA * aB, pcd = aC * aD;
            float sum = (afl & 4) ? (mux_cd ? pcd : pab) : pab + pcd;
            aab = ref_clampf(ref_map_out(pab, afl & 0x38), -1.0f, 1.0f);
            acd = ref_clampf(ref_map_out(pcd, afl & 0x38), -1.0f, 1.0f);
            ams = ref_clampf(ref_map_out(sum, afl & 0x38), -1.0f, 1.0f);
        }

        /* RGB destinations; blue-to-alpha also writes the destination's .a. */
        if ((ocw >> 4) & 0xF) {
            float *d = R[(ocw >> 4) & 0xF];
            d[0] = ab[0]; d[1] = ab[1]; d[2] = ab[2];
            if (fl & 0x80) d[3] = ab[2];
        }
        if (ocw & 0xF) {
            float *d = R[ocw & 0xF];
            d[0] = cd[0]; d[1] = cd[1]; d[2] = cd[2];
            if (fl & 0x40) d[3] = cd[2];
        }
        if ((ocw >> 8) & 0xF) {
            float *d = R[(ocw >> 8) & 0xF];
            d[0] = ms[0]; d[1] = ms[1]; d[2] = ms[2];
        }
        if ((aocw >> 4) & 0xF) R[(aocw >> 4) & 0xF][3] = aab;
        if (aocw & 0xF)        R[aocw & 0xF][3] = acd;
        if ((aocw >> 8) & 0xF) R[(aocw >> 8) & 0xF][3] = ams;
        /* Register 0 is zero whatever was "written" to it. */
        R[R_ZERO][0] = R[R_ZERO][1] = R[R_ZERO][2] = R[R_ZERO][3] = 0.0f;
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, fflags = f1 & 0xFF;
        float A[3], B[3], C[3], D[3], E[3], F[3];

        ref_unpack(rc->final_c0, R[R_C0]);
        ref_unpack(rc->final_c1, R[R_C1]);
        /* V1R0 sum: optional complements (0x40 v1, 0x20 r0), clamp (0x80). */
        for (i = 0; i < 3; i++) {
            float a = (fflags & 0x40) ? 1.0f - R[R_V1][i] : R[R_V1][i];
            float b = (fflags & 0x20) ? 1.0f - R[R_R0][i] : R[R_R0][i];
            R[R_SUM][i] = (fflags & 0x80) ? ref_clampf(a + b, 0.0f, 1.0f) : a + b;
        }
        R[R_SUM][3] = 0.0f;
        ref_read_rgb(R, f1 >> 24, E);
        ref_read_rgb(R, f1 >> 16, F);
        for (i = 0; i < 3; i++)
            R[R_EF][i] = E[i] * F[i];
        R[R_EF][3] = 0.0f;
        ref_read_rgb(R, f0 >> 24, A); ref_read_rgb(R, f0 >> 16, B);
        ref_read_rgb(R, f0 >> 8, C);  ref_read_rgb(R, f0, D);
        /* D + mix(C, B, A), alpha from G. */
        for (i = 0; i < 3; i++)
            out[i] = D[i] + C[i] * (1.0f - A[i]) + B[i] * A[i];
        out[3] = ref_read_alpha(R, f1 >> 8);
    } else {
        for (i = 0; i < 4; i++)
            out[i] = R[R_R0][i];
    }
    for (i = 0; i < 4; i++)
        out[i] = ref_clampf(out[i], 0.0f, 1.0f);
}

/* ------------------------------------------------------------------------ */

static uint32_t s_state = 0x9E3779B9u;
static uint32_t rnd(void)
{
    s_state ^= s_state << 13;
    s_state ^= s_state >> 17;
    s_state ^= s_state << 5;
    return s_state;
}

/* Mostly in [0,1], some negative or above 1, some exactly 0, 0.5 or 1. */
static float colour(void)
{
    static const float edge[] = { 0.0f, 0.5f, 1.0f, -0.0f, 1.5f, -0.25f };
    uint32_t r = rnd();
    if ((r & 7) == 0)
        return edge[(r >> 3) % 6];
    return (float)((int32_t)(rnd() % 2400u) - 600) / 1200.0f;
}

/* An input byte: any register, the alpha bit, any mapping. */
static uint32_t input(void) { return rnd() & 0xFF; }

/* An output word: any destinations, flags (dot products, mux, scale/bias,
 * blue to alpha). */
static uint32_t output(void)
{
    uint32_t w = rnd() & 0xFFF;
    if (rnd() & 1)
        w &= ~0x0FFu;                      /* often only the sum written */
    return w | ((rnd() & 0xFF) << 12);
}

static void random_program(Nv2aCombiner *rc)
{
    int s;
    memset(rc, 0, sizeof *rc);
    rc->control = (1 + rnd() % 8) | ((rnd() & 0x111) << 8);
    rc->stage_program = rnd() & 0xFFFFF;
    for (s = 0; s < 8; s++) {
        rc->color_icw[s] = input() << 24 | input() << 16 | input() << 8 | input();
        rc->alpha_icw[s] = input() << 24 | input() << 16 | input() << 8 | input();
        rc->color_ocw[s] = output();
        rc->alpha_ocw[s] = rnd() & 0xFFF;
        rc->factor0[s] = rnd();
        rc->factor1[s] = rnd();
    }
    if (rnd() % 4) {                       /* the final combiner, usually */
        rc->final0 = input() << 24 | input() << 16 | input() << 8 | input();
        rc->final1 = input() << 24 | input() << 16 | input() << 8 | (rnd() & 0xE0);
    }
    rc->final_c0 = rnd();
    rc->final_c1 = rnd();
}

static int bits_equal(const float *a, const float *b, int n)
{
    return memcmp(a, b, sizeof(float) * (size_t)n) == 0;
}

int main(void)
{
    unsigned long programs = 0, pixels = 0, bad = 0;
    int i, k;

    for (i = 0; i < 256; i++) {
        volatile float b = (float)i, d = 255.0f;
        float want = b / d, got[4];
        nv2a_rc_unpack((uint32_t)i * 0x01010101u, got);
        for (k = 0; k < 4; k++)
            if (memcmp(&got[k], &want, sizeof want) != 0) {
                printf("FAIL -- unpack table: %d gives %.9g, %d / 255 is %.9g\n",
                       i, got[k], i, want);
                return 1;
            }
    }

    for (programs = 0; programs < 100000; programs++) {
        Nv2aCombiner rc;
        random_program(&rc);
        for (k = 0; k < 8; k++, pixels++) {
            float v0[4], v1[4], fog[4], t[4][4], want[4], got[4];
            int j;
            for (j = 0; j < 4; j++) {
                v0[j] = colour(); v1[j] = colour(); fog[j] = colour();
                t[0][j] = colour(); t[1][j] = colour();
                t[2][j] = colour(); t[3][j] = colour();
            }
            ref_eval_generic(&rc, v0, v1, fog, (const float (*)[4])t, want);
            nv2a_rc_eval_generic(&rc, v0, v1, fog, (const float (*)[4])t, got);
            if (!bits_equal(want, got, 4) && bad++ < 8)
                printf("program %lu: control %08X final %08X/%08X -> "
                       "%.9g %.9g %.9g %.9g, before %.9g %.9g %.9g %.9g\n",
                       programs, rc.control, rc.final0, rc.final1,
                       got[0], got[1], got[2], got[3],
                       want[0], want[1], want[2], want[3]);
        }
    }
    printf("%lu programs, %lu pixels: %lu differ from the evaluator before the rework\n",
           programs, pixels, bad);
    if (bad) {
        printf("FAIL\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
