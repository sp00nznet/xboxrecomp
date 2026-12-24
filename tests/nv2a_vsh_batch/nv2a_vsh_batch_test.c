/* RECOMP_VSH_BATCH=1 against the vertex program run one vertex at a time.
 *
 * The switch promises speed and nothing else: the same vertices. So this draws
 * random batches both ways and compares every float that comes out of them. A
 * batch is made of random pieces:
 *
 *   program     1 to 40 random instructions: every operation of both units,
 *               every source, swizzle, negation, mask and output, constants
 *               read through a0, some past the end of c[]
 *   attributes  every type the fetch knows and some it does not, all sizes and
 *               strides, some without an array, at offset 0 or running out of
 *               memory; and current values for those that have none
 *   vertices    a range, a list of 16 or 32 bit indices with repeats, or
 *               written into the pushbuffer
 *
 * and in some the program may write c[], where every vertex depends on the ones
 * before it: those have to take the old way with the switch on.
 *
 * The executor's own state is compared, so its source is part of this file.
 *
 *   nv2a-vsh-batch-test [batches [first seed]] */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/kernel/nv2a_pb_exec.c"

#define COLOR_AT  0x010000u
#define VERTEX_AT 0x100000u
#define VERTICES  600u                         /* the most in one batch */
/* All the memory the guest has: a vertex may lie at its end, not past it. */
#define MEM_BYTES XBOX_CONTIG_SIZE
static uint8_t *s_mem;

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
void xbox_Nv2aProgressNotify(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* ---- random pieces ------------------------------------------------------ */
static uint32_t s_rng;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}
static uint32_t below(uint32_t n) { return (rnd() >> 8) % n; }
static int one_in(uint32_t n)     { return below(n) == 0; }
static float some_float(void)     { return ((float)below(65536) / 65535.0f - 0.5f) * 8.0f; }

static void program(void)
{
    const uint32_t len = 1 + below(40), start = below(NV2A_VSH_SLOTS - len);
    uint32_t i;

    m(0x1E9C, start);                          /* TRANSFORM_PROGRAM_LOAD */
    for (i = 0; i < len; i++) {
        uint32_t w1 = rnd() & 0x0FFFFFFFu, w3 = rnd();

        if (one_in(2))                         /* fewer that do nothing at all */
            w3 |= 1u << 11;                    /* the output is o[], not c[] */
        if (one_in(2))
            w3 = (w3 & ~(0xFFu << 3)) | below(13) << 3;
        if (!one_in(8))                        /* a0 + this mostly inside c[] */
            w1 = (w1 & ~(0xFFu << 13)) | below(192) << 13;
        m(0x0B00, 0);
        m(0x0B04, w1);
        m(0x0B08, rnd());
        m(0x0B0C, (w3 & ~1u) | (i + 1 == len));
    }
    m(0x1EA0, start);                          /* TRANSFORM_PROGRAM_START */
}

static void attributes(void)
{
    uint32_t a, i;

    for (a = 0; a < 16; a++) {
        static const uint8_t type[] = { 0, 1, 2, 2, 2, 4, 5, 6, 3, 7 };
        const uint32_t t = type[below(one_in(8) ? 10 : 8)];
        const uint32_t size = one_in(4) ? 0 : one_in(16) ? below(16) : 1 + below(4);
        const uint32_t stride = one_in(16) ? 0 : one_in(4) ? below(256) : 4 * (1 + below(16));
        uint32_t at = VERTEX_AT + below(0x10000);

        if (!one_in(4))
            at &= ~3u;
        if (one_in(16))
            at = 0;
        else if (one_in(12))                   /* the last vertices do not exist */
            at = MEM_BYTES - below(0x800);
        m(0x1720 + 4 * a, at);
        m(0x1760 + 4 * a, t | size << 4 | stride << 8);
        for (i = 0; i < 4; i++)                /* SET_VERTEX_DATA4F */
            m(0x1A00 + 16 * a + 4 * i, f2u(some_float()));
    }
}

/* The vertices of one batch: the same for the same state of s_rng. */
static void draw(void)
{
    const uint32_t n = 3 + below(one_in(3) ? VERTICES - 3 : 40);
    const uint32_t from = below(200), span = 1 + below(one_in(2) ? 24 : 2000);
    uint32_t i, words;

    m(0x17FC, 5 + below(6));                   /* BEGIN: triangles to a polygon */
    switch (below(4)) {
    case 0:                                    /* DRAW_ARRAYS, 256 at a time */
        for (i = 0; i < n; i += 256)
            m(0x1810, ((n - i > 256 ? 256 : n - i) - 1) << 24 | (from + i));
        break;
    case 1:                                    /* ARRAY_ELEMENT16, in pairs */
        for (i = 0; i < n; i += 2)
            m(0x1800, (from + below(span)) << 16 | (from + below(span)));
        break;
    case 2:                                    /* ARRAY_ELEMENT32 */
        for (i = 0; i < n; i++)
            m(0x1808, one_in(400) ? below(0x700000) : from + below(span));
        break;
    default:                                   /* INLINE_ARRAY */
        for (i = 0, words = 20 * n; i < words; i++)
            m(0x1818, one_in(3) ? rnd() : f2u(some_float()));
        break;
    }
    m(0x17FC, 0);
}

static Nv2aVshOutput s_want[VERTICES * 40];    /* an inline vertex may be one word */

/* Draw with the switch on or off; how many vertices came out, in s_xf. */
static uint32_t pass(int on, uint32_t seed)
{
    const uint32_t before = s_gpu.verts_program;

    s_rng = seed;
    s_vsh_batch = on;
    if (s_xf)                                  /* a vertex nobody makes will show */
        memset(s_xf, 0xA5, sizeof s_want);
    draw();
    return s_gpu.verts_program - before;
}

int main(int argc, char **argv)
{
    const uint32_t batches = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 4000;
    const uint32_t first = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 1;
    uint32_t b, i, k, n, vertices = 0;
    int fails = 0;

    s_mem = (uint8_t *)calloc(1, MEM_BYTES);
    if (!s_mem) {
        printf("FAIL: no memory\n");
        return 1;
    }
    s_rng = 4711;
    for (i = VERTEX_AT; i < VERTEX_AT + 0xA0000; i += 4) {
        uint32_t v = one_in(3) ? rnd() : f2u(some_float());
        memcpy(s_mem + i, &v, 4);
    }
    for (i = MEM_BYTES - 0x1000; i < MEM_BYTES; i += 4) {
        uint32_t v = f2u(some_float());
        memcpy(s_mem + i, &v, 4);
    }
    m(0x0208, 0x0128);                         /* a surface of 16 x 16 */
    m(0x0200, 16u << 16);
    m(0x0204, 16u << 16);
    m(0x020C, 64 | 64u << 16);
    m(0x0210, COLOR_AT);
    m(0x1E94, 2);                              /* TRANSFORM_EXECUTION_MODE: program */

    for (b = 0; b < batches && fails < 8; b++) {
        const uint32_t seed = (first + b) * 2654435761u | 1u;
        float c[NV2A_VSH_CONSTANTS][4];

        s_rng = seed;
        if (!one_in(4))
            program();
        attributes();
        for (i = 0; i < NV2A_VSH_CONSTANTS; i++)
            for (k = 0; k < 4; k++)
                c[i][k] = some_float();
        m(0x1E98, one_in(8));                  /* TRANSFORM_PROGRAM_CXT_WRITE_EN */

        for (i = 0; i < NV2A_VSH_CONSTANTS; i++)
            nv2a_vsh_set_constant(i, c[i]);
        n = pass(0, seed);
        if (n > sizeof s_want / sizeof *s_want) {
            printf("FAIL: batch %u has %u vertices\n", first + b, n);
            return 1;
        }
        if (n)
            memcpy(s_want, s_xf, n * sizeof *s_xf);
        for (i = 0; i < NV2A_VSH_CONSTANTS; i++)
            nv2a_vsh_set_constant(i, c[i]);
        k = pass(1, seed);
        if (k != n) {
            printf("FAIL: batch %u: %u vertices, not %u\n", first + b, k, n);
            fails++;
            continue;
        }
        vertices += n;
        for (i = 0; i < n * (sizeof *s_xf / 4); i++) {
            const float x = ((const float *)s_want)[i], y = ((const float *)s_xf)[i];

            if (memcmp(&x, &y, 4) != 0 && !(x != x && y != y)) {      /* any NaN is one */
                k = i / (uint32_t)(sizeof *s_xf / 4);
                printf("FAIL: batch %u vertex %u, index %u, float %u: %g, not %g\n",
                       first + b, k, s_gpu.idx[k], i % (uint32_t)(sizeof *s_xf / 4), y, x);
                fails++;
                break;
            }
        }
    }
    printf("%u batches, %u vertices: %s\n", b, vertices, fails ? "FAIL" : "ok");
    return fails != 0;
}
