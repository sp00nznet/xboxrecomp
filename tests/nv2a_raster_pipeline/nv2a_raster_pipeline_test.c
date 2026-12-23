/* The software rasteriser drawing behind the executor (RECOMP_RASTER_PIPELINE):
 * a batch is drawn by the workers while the executor goes on to later ones.
 * Without the switch each batch is waited for: tests/nv2a_raster_batch.
 *
 * What that may not change is the picture. So:
 *
 *   - a stream of batches that changes the drawing state before every one
 *     (textures, combiners, blending, alpha and depth tests, shadow compare,
 *     clip planes, surfaces) is drawn twice, once waiting for the workers
 *     after every batch and once only at the end. Per-pixel code that reads
 *     the executor's live state, and not the batch's own copy, draws the
 *     second one with the state of some later batch;
 *   - a batch that samples the surface it draws into sees the batches before
 *     it and none after it, although its workers read rows others write;
 *   - a batch that samples a depth buffer still finds it when the next batch
 *     needs the place that buffer has among the four the rasteriser keeps;
 *   - the job counters wrap on the way (NV_PIPE_FIRST_JOB, CMakeLists.txt).
 *
 * To put the workers well apart, some batches are heavy on one worker's rows
 * only: the others run ahead into the next batches meanwhile. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define W 128
#define H 128
#define THREADS 4

#define SURF_A    0x10000u                  /* two colour surfaces of W x H */
#define SURF_B    0x20000u
#define TEX_AT    0x30000u                  /* three textures of 64 x 64 x 4 */
#define TEX_BYTES 0x4000u
#define REPORT_AT 0x40000u
#define ZETA_AT   0x50000u                  /* names only: depth is kept on the host */
#define POS_AT    0x80000u
#define TC0_AT    0x90000u
#define TC1_AT    0xA0000u
#define DIFF_AT   0xB0000u
#define MEM_BYTES 0xC0000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
void xbox_Nv2aProgressNotify(void) {}
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_sync(void);
extern int nv2a_raster_pool_size(void);
extern int nv2a_raster_last_workers(void);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static int s_fail;

static uint32_t s_seed;
static uint32_t rnd(uint32_t n)             /* 0 .. n-1 */
{
    s_seed = s_seed * 1103515245u + 12345u;
    return (s_seed >> 12) % n;
}
#define PICK(a) ((a)[rnd(sizeof(a) / sizeof((a)[0]))])

/* ---- batches ------------------------------------------------------------ */

static uint32_t s_nv;                       /* vertices in the arrays */

static void vertex(float x, float y, float z, const float t0[4],
                   const float t1[4], uint32_t diffuse)
{
    float p[3] = { x, y, z };
    memcpy(s_mem + POS_AT + 12u * s_nv, p, 12);
    memcpy(s_mem + TC0_AT + 16u * s_nv, t0, 16);
    memcpy(s_mem + TC1_AT + 16u * s_nv, t1, 16);
    memcpy(s_mem + DIFF_AT + 4u * s_nv, &diffuse, 4);
    s_nv++;
}

/* x0..x1 by y0..y1 at depth z. Stage 0 reads texel (x, y) + (u0, v0) with r
 * the shadow compare's reference; stage 1 gets signed coordinates, for the
 * clip planes. */
static void quad(int x0, int y0, int x1, int y1, float z, float u0, float v0,
                 float r, uint32_t diffuse)
{
    static const int at[6][2] = { {0,0}, {1,0}, {1,1}, {0,0}, {1,1}, {0,1} };
    int i;

    for (i = 0; i < 6; i++) {
        float x = (float)(at[i][0] ? x1 : x0), y = (float)(at[i][1] ? y1 : y0);
        float t0[4] = { x + u0, y + v0, r, 1.0f };
        float t1[4] = { x - 61.5f, y - 47.5f, x - y + 0.5f, 90.5f - x };
        vertex(x, y, z, t0, t1, diffuse);
    }
}

static void draw(void)
{
    uint32_t at;

    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    for (at = 0; at < s_nv; at += 240)
        m(0x1810, ((s_nv - at > 240 ? 240 : s_nv - at) - 1) << 24 | at);
    m(0x17FC, 0);
    s_nv = 0;
}

/* Many one-row quads, all on worker 0's rows. */
static void uneven(int layers, float z, uint32_t diffuse)
{
    int i, y;

    for (i = 0; i < layers; i++)
        for (y = 0; y < H; y += 4 * THREADS)
            quad(0, y, W, y + 1, z, 0.0f, 0.0f, 0.0f, diffuse + (uint32_t)i);
}

static void texture0(uint32_t at, uint32_t format, uint32_t pitch,
                     uint32_t w, uint32_t h, uint32_t filter, uint32_t wrap)
{
    m(0x1B00, at);                                 /* TEXTURE_OFFSET */
    m(0x1B04, (format << 8) | (1u << 16));         /* FORMAT: 1 level */
    m(0x1B08, wrap | (wrap << 8));                 /* ADDRESS */
    m(0x1B10, pitch << 16);                        /* CONTROL1: pitch */
    m(0x1B14, filter << 24 | filter << 16);        /* FILTER: 1 nearest, 2 linear */
    m(0x1B1C, w << 16 | h);                        /* IMAGE_RECT */
}

/* Everything the streams change, back to where each begins. */
static void reset_state(void)
{
    m(0x0208, 0x0128);                             /* A8R8G8B8, Z24S8, pitch */
    m(0x020C, (W * 4u) << 16 | W * 4u);
    m(0x0210, SURF_A);
    m(0x0358, 0x01010101u);                        /* COLOR_MASK: all */
    m(0x0304, 0); m(0x0300, 0);                    /* blend, alpha test: off */
    m(0x0344, 1); m(0x0348, 0);                    /* blend ONE, ZERO */
    m(0x0350, 0x8006); m(0x034C, 0);               /* ADD, blend colour 0 */
    m(0x033C, 0x207); m(0x0340, 0);                /* alpha func ALWAYS, ref 0 */
    m(0x030C, 0); m(0x035C, 0); m(0x0354, 0x207);  /* depth test, mask, func */
    m(0x17CC, 0); m(0x17C8, 1);                    /* counting off, count 0 */
    m(0x1E6C, 0); m(0x17F8, 0);                    /* shadow compare, clip planes */
    m(0x1E60, 0); m(0x1E70, 0);                    /* no combiner or texture stage */
    m(0x0288, 4u); m(0x028C, 0x20u << 8);          /* final: diffuse, alpha 1 */
    m(0x1E20, 0); m(0x1E24, 0);
    texture0(TEX_AT, 0x12, 64 * 4, 64, 64, 1, 3);
    s_nv = 0;
}

/* ---- a state per batch --------------------------------------------------- */

#define ZETAS 6                                    /* the rasteriser keeps four */
static uint32_t s_zeta;

static void random_target(void)
{
    /* Pitch or swizzled (128 = 1 << 7 on a side). */
    m(0x0208, rnd(3) ? 0x0128u : 7u << 24 | 7u << 16 | 0x0228u);
    m(0x0210, rnd(2) ? SURF_A : SURF_B);
    s_zeta = rnd(ZETAS);
    m(0x0214, ZETA_AT + 0x1000u * s_zeta);
}

static void random_state(void)
{
    static const uint32_t factor[] = { 0, 1, 0x300, 0x301, 0x302, 0x303, 0x304,
                                       0x306, 0x307, 0x8001, 0x8002, 0x8003 };
    static const uint32_t equation[] = { 0x8006, 0x8006, 0x800A, 0x800B, 0x8007, 0x8008 };
    static const uint32_t stage0[] = { 0, 1, 1, 1, 1, 3, 4 };
    static const uint32_t stage1[] = { 0, 0, 0, 4, 5 };
    static const uint32_t source[] = { 1, 2, 4, 8, 8, 9 };      /* c0 c1 v0 t0 t1 */
    static const uint32_t alpha[] = { 0x20, 0x18, 0x14, 0x11 }; /* 1, t0.a v0.a c0.a */
    uint32_t s1 = PICK(stage1);

    m(0x0358, rnd(3) ? 0x01010101u : rnd(16) * 0x01111111u & 0x01010101u);
    m(0x0304, rnd(2));
    m(0x0344, PICK(factor)); m(0x0348, PICK(factor));
    m(0x0350, PICK(equation)); m(0x034C, rnd(0x1000) * 0x00100401u);
    m(0x0300, rnd(3) == 0); m(0x033C, 0x200 + rnd(8)); m(0x0340, rnd(256));
    m(0x030C, rnd(2)); m(0x035C, rnd(2)); m(0x0354, 0x200 + rnd(8));
    m(0x1E6C, rnd(8)); m(0x17F8, rnd(256) << 4);
    m(0x1E70, PICK(stage0) | s1 << 5);
    /* final combiner: A * B + (1 - A) * C + D */
    m(0x0288, PICK(source) << 24 | PICK(source) << 16 | PICK(source) << 8
              | (rnd(2) ? PICK(source) : 0u));
    m(0x028C, PICK(alpha) << 8);
    m(0x1E20, rnd(0x10000) * 0x00010101u); m(0x1E24, rnd(0x10000) * 0x01000203u);

    switch (rnd(6)) {
    case 0:                                        /* one of the depth buffers... */
    case 1: {
        uint32_t z = rnd(ZETAS);
        if (z == s_zeta)                           /* ...but not the one in use */
            z = (z + 1) % ZETAS;
        texture0(ZETA_AT + 0x1000u * z, rnd(3) ? 0x2E : 0x12, W * 4, W, H,
                 1 + rnd(2), 1 + rnd(3));
        break;
    }
    case 2:                                        /* depths in memory */
        texture0(TEX_AT + 2 * TEX_BYTES, 0x2E, 64 * 4, 64, 64, 1 + rnd(2), 1 + rnd(3));
        break;
    default:
        texture0(TEX_AT + rnd(2) * TEX_BYTES, rnd(4) ? 0x12 : 0x11, 64 * 4, 64, 64,
                 1 + rnd(2), 1 + rnd(3));
        break;
    }
}

/* A depth buffer the rasteriser has not seen, cleared to `depth`. It takes the
 * place of the oldest of the four that are kept. */
static uint32_t fresh_zeta(uint32_t depth)
{
    static uint32_t next = ZETA_AT + 0x10000u;

    next += 0x40u;
    m(0x0214, next);                               /* SURFACE_ZETA_OFFSET */
    m(0x1D8C, depth << 8);                         /* ZSTENCIL_CLEAR_VALUE */
    m(0x1D94, 0x03);                               /* CLEAR_SURFACE: Z, stencil */
    return next;
}

/* Draws the stream `seed` names; the picture is s_mem and *passed. */
static void stream(uint32_t seed, int batches, int sync_each, uint32_t *passed)
{
    int i, k;

    s_seed = seed;
    reset_state();
    /* Four depth buffers nobody uses again: the stream starts with none. */
    for (i = 0; i < 4; i++)
        fresh_zeta(0xFFFFFFu);
    memset(s_mem + SURF_A, 0, SURF_B - SURF_A);
    memset(s_mem + SURF_B, 0, TEX_AT - SURF_B);
    random_target();
    m(0x17CC, 1);                                  /* count the pixels that pass */

    for (i = 0; i < batches; i++) {
        if (rnd(25) == 0)
            random_target();
        random_state();
        if (rnd(6) == 0)
            uneven(4, (float)rnd(0xFFFFFF), 0x80402010u);
        for (k = (int)rnd(5); k >= 0; k--) {
            int x = (int)rnd(W - 8), y = (int)rnd(H - 8);
            quad(x, y, x + 8 + (int)rnd((uint32_t)(W - 7 - x)),
                 y + 8 + (int)rnd((uint32_t)(H - 7 - y)), (float)rnd(0xFFFFFF),
                 (float)rnd(32) - 16.0f, (float)rnd(32) - 16.0f,
                 (float)rnd(0xFFFFFF), rnd(0x10000) * 0x00010001u);
        }
        draw();
        if (sync_each)
            nv2a_pb_exec_sync();
    }
    m(0x17D0, REPORT_AT);                          /* GET_REPORT */
    memcpy(passed, s_mem + REPORT_AT + 8, 4);
    nv2a_pb_exec_sync();
}

static void check_streams(void)
{
    static uint8_t want[TEX_AT - SURF_A];
    uint32_t seed, at, passed_want, passed;
    int differ, drawn;

    for (seed = 1; seed <= 12; seed++) {
        stream(seed, 300, 1, &passed_want);
        memcpy(want, s_mem + SURF_A, sizeof want);
        stream(seed, 300, 0, &passed);
        differ = drawn = 0;
        for (at = 0; at < sizeof want; at += 4) {
            differ += memcmp(want + at, s_mem + SURF_A + at, 4) != 0;
            drawn += want[at] || want[at + 1] || want[at + 2];
        }
        printf("stream %u: %d pixels drawn, %d differ; %u passed the depth test, "
               "want %u\n", seed, drawn, differ, passed, passed_want);
        if (differ || passed != passed_want) {
            printf("FAIL -- a batch was not drawn with its own state\n");
            s_fail = 1;
        }
        if (drawn < W * H / 2 || !passed_want) {
            printf("FAIL -- the stream draws too little to show anything\n");
            s_fail = 1;
        }
    }
}

/* ---- sampling the surface being drawn ------------------------------------ */

/* Three batches: the top of the surface filled, a copy of it to the bottom by
 * sampling the surface itself, and the top filled again. The first and last are
 * slow on worker 0's rows, and the copy moves those to rows of worker 1, which
 * reaches the copy first. */
static void check_feedback(void)
{
    enum { HALF = H / 2 };
    int round, x, y, bad = 0;

    for (round = 0; round < 20; round++) {
        uint32_t first = 0xFF102030u + 0x00010101u * (uint32_t)round;

        reset_state();
        memset(s_mem + SURF_A, 0, W * H * 4);
        texture0(SURF_A, 0x12, W * 4, W, H, 1, 3);

        for (x = 0; x < 40; x++)
            for (y = 0; y < HALF; y += THREADS)
                quad(0, y, W, y + 1, 0.0f, 0.0f, 0.0f, 0.0f, 0xFF000000u + (uint32_t)x);
        quad(0, 0, W, HALF, 0.0f, 0.0f, 0.0f, 0.0f, first);
        draw();

        m(0x1E70, 1);                              /* stage 0: 2D */
        m(0x0288, 8u);                             /* final: the texel */
        quad(0, HALF + 1, W, H, 0.0f, 0.0f, -(float)(HALF + 1), 0.0f, 0u);
        draw();
        m(0x1E70, 0);
        m(0x0288, 4u);                             /* final: diffuse */

        quad(0, 0, W, HALF, 0.0f, 0.0f, 0.0f, 0.0f, 0xFFF0E0D0u);
        draw();
        nv2a_pb_exec_sync();

        for (y = HALF + 1; y < H; y++)
            for (x = 0; x < W; x++) {
                uint32_t got;
                memcpy(&got, s_mem + SURF_A + 4u * (uint32_t)(y * W + x), 4);
                bad += got != first;
            }
    }
    printf("sampling the target: %d wrong pixels\n", bad);
    if (bad) {
        printf("FAIL -- a batch that samples its own surface saw it too early "
               "or too late\n");
        s_fail = 1;
    }
}

/* ---- a depth buffer replaced ---------------------------------------------- */

static void check_depth_slots(void)
{
    int round, i, x, y, bad = 0;

    for (round = 0; round < 20; round++) {
        uint32_t zeta, want = 0x203040u + 0x010101u * (uint32_t)round;

        reset_state();
        memset(s_mem + SURF_A, 0, W * H * 4);
        zeta = fresh_zeta(want);
        for (i = 0; i < 3; i++)
            fresh_zeta(0);
        m(0x0214, ZETA_AT + 0x8000u + 0x40u * (uint32_t)round);   /* not kept yet */

        texture0(zeta, 0x12, W * 4, W, H, 1, 3);   /* its words: depth << 8 */
        m(0x1E70, 1);                              /* stage 0: 2D */
        m(0x0288, 8u);                             /* final: the texel */
        uneven(40, 0.0f, 0u);
        quad(0, 0, W, H, 0.0f, 0.0f, 0.0f, 0.0f, 0u);
        draw();

        m(0x0358, 0);                              /* COLOR_MASK: none */
        m(0x030C, 1); m(0x035C, 1);                /* depth: now it is needed */
        quad(0, 0, 8, 8, 0.0f, 0.0f, 0.0f, 0.0f, 0u);
        draw();
        nv2a_pb_exec_sync();

        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                uint32_t got;
                memcpy(&got, s_mem + SURF_A + 4u * (uint32_t)(y * W + x), 4);
                bad += (got & 0xFFFFFFu) != ((want << 8) & 0xFFFFFFu);
            }
    }
    printf("sampling a depth buffer about to go: %d wrong pixels\n", bad);
    if (bad) {
        printf("FAIL -- a depth buffer was replaced while a batch still read it\n");
        s_fail = 1;
    }
}

/* Is the pipeline on? Then the workers draw even a batch so small that the
 * executor would draw it itself, which every other test here relies on. */
static void check_on(void)
{
    int workers;

    reset_state();
    quad(8, 8, 40, 40, 0.0f, 0.0f, 0.0f, 0.0f, 0xFFFFFFFFu);
    draw();
    nv2a_pb_exec_sync();
    workers = nv2a_raster_last_workers();
    printf("a small batch: %d worker(s)\n", workers);
    if (workers < 2) {
        printf("FAIL -- RECOMP_RASTER_PIPELINE=1 did not turn the pipeline on\n");
        s_fail = 1;
    }
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t i;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=4");
    _putenv("RECOMP_RASTER_PIPELINE=1");
#else
    setenv("RECOMP_RASTER_THREADS", "4", 1);
    setenv("RECOMP_RASTER_PIPELINE", "1", 1);
#endif

    s_seed = 99;
    for (i = 0; i < 3 * TEX_BYTES; i++)
        s_mem[TEX_AT + i] = (uint8_t)rnd(256);

    m(0x0200, (uint32_t)W << 16);                  /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);                  /* CLIP_VERTICAL */
    for (i = 0; i < 16; i++)
        m(0x0680 + 4 * i, f2u(I[i]));              /* composite: positions are pixels */
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));       /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));        /* attr 3: D3DCOLOR */
    m(0x1744, TC0_AT);  m(0x1784, 2 | (4 << 4) | (16 << 8));       /* attr 9: float4 */
    m(0x1748, TC1_AT);  m(0x1788, 2 | (4 << 4) | (16 << 8));       /* attr 10: float4 */

    if (nv2a_raster_pool_size() != THREADS) {
        printf("FAIL -- asked for %d raster threads, got %d\n", THREADS,
               nv2a_raster_pool_size());
        return 1;
    }
    check_on();
    check_streams();
    check_feedback();
    check_depth_slots();

    if (!s_fail)
        printf("nv2a raster pipeline: ok\n");
    return s_fail;
}
