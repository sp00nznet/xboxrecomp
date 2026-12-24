/* RECOMP_RASTER_SPANS=1 against the rasteriser's own pixel loop.
 *
 * The switch promises speed and nothing else: the same picture. So this draws
 * random scenes both ways and compares them, every bit of every pixel. A
 * scene is a handful of triangles under a state made of random pieces:
 *
 *   surface     32 and 16 bits a pixel, row-major and swizzled, any clip
 *   depth       every compare, with and without writes, polygon offset
 *   textures    four stages: every format the sampler knows and some it does
 *               not, all address modes, border colours, both filters, cube
 *               maps, palettes, depth textures, the surface itself
 *   combiners   0 to 8 stages of random words, final combiner or none
 *   output      alpha test, every blend factor and equation, colour masks
 *
 * and after its triangles the depth buffer is copied into the picture, so a
 * wrong depth shows as well as a wrong colour. The visibility test's pixel
 * count has to agree too.
 *
 * Every thread looks the switch up once, the first time it draws. So the main
 * thread draws all scenes before the switch is set, then a second thread sets
 * it and draws them again.
 *
 * The switches for texture filtering are read once per process: CTest runs
 * this once for each (see CMakeLists.txt), and once more built with
 * SPAN_PORTABLE, the plain C lanes of processors without SSE2, and a
 * SPAN_BLOCKS so small that decoded texture blocks keep pushing each other out.
 *
 *   nv2a-raster-span-test [scenes [first seed]] */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#define W 64
#define H 48
#define COLOR_AT  0x010000u         /* room for a 64 x 64 swizzled surface */
#define COPY_AT   0x020000u         /* the depth copy goes here */
#define REPORT_AT 0x030000u
#define ZETA_AT   0x040000u         /* names the depth buffer; also texel data */
#define TEX_AT    0x050000u
#define VERTEX_AT 0x0D0000u
#define MEM_BYTES 0x0E0000u
static uint8_t s_mem[MEM_BYTES];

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

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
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
static float between(float lo, float hi)
{
    return lo + (hi - lo) * ((float)(rnd() >> 8) / 16777216.0f);
}
#define PICK(...) pick((const uint32_t[]){__VA_ARGS__}, \
                       sizeof((const uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t))
static uint32_t pick(const uint32_t *of, size_t n) { return of[below((uint32_t)n)]; }

/* One vertex, as the attribute setup in scene() describes it. */
typedef struct { float pos[4], tc[4][4]; uint32_t diffuse, specular; } Vertex;

static void texture(uint32_t st)
{
    static const uint8_t formats[] = {
        0x0C, 0x0E, 0x0F, 0x0C, 0x0F,                        /* DXT1, 3, 5     */
        0x06, 0x07, 0x02, 0x03, 0x04, 0x05, 0x00, 0x01, 0x19, 0x0B,  /* swizzled */
        0x12, 0x1E, 0x10, 0x1C, 0x1D, 0x11, 0x13, 0x1B, 0x1F,        /* linear   */
        0x3F, 0x40, 0x41, 0x24, 0x25,                        /* others it reads */
        0x2A, 0x2C, 0x2E, 0x30,                              /* depth          */
        0x27 };                                              /* one it does not */
    const uint32_t at = 0x40u * st, fmt = formats[below(sizeof formats)];
    const uint32_t big = one_in(4) ? 9 : 7, cube = big == 7 && one_in(5);
    const uint32_t lw = below(big), lh = below(big);
    const uint32_t w = one_in(2) ? 1u << lw : 1 + below(64), h = one_in(2) ? 1u << lh : 1 + below(64);
    uint32_t offset = TEX_AT + below(0x10000) / 16 * 16;

    if (one_in(12))
        offset = PICK(COLOR_AT, ZETA_AT, 0);                 /* itself, its depths, none */
    m(0x1B00 + at, offset);
    m(0x1B04 + at, fmt << 8 | 1u << 16 | lw << 20 | lh << 24 | cube << 2 | below(2) << 3);
    m(0x1B08 + at, (1 + below(5)) | (1 + below(5)) << 8);    /* ADDRESS */
    m(0x1B10 + at, (w * 4 + below(3) * 4) << 16);            /* pitch */
    m(0x1B14 + at, PICK(1, 2, 2) << 24 | PICK(1, 2, 3, 4, 5, 6) << 16);   /* FILTER */
    m(0x1B1C + at, w << 16 | h);
    m(0x1B20 + at, TEX_AT + 0x70000 + below(16) * 0x400);    /* PALETTE */
    m(0x1B24 + at, rnd());                                   /* BORDER_COLOR */
}

/* An input word: four of register | alpha << 4 | mapping << 5. */
static uint32_t input_word(void)
{
    uint32_t w = 0, i;
    for (i = 0; i < 4; i++)
        w = w << 8 | PICK(0, 0, 1, 2, 3, 4, 5, 8, 8, 9, 10, 11, 12, 12, 13)
          | below(2) << 4 | (one_in(2) ? 0 : below(8)) << 5;
    return w;
}

static uint32_t output_word(void)
{
    uint32_t to[3], i;
    for (i = 0; i < 3; i++)
        to[i] = PICK(0, 0, 12, 12, 13, 8, 9, 4, 14);
    return to[0] | to[1] << 4 | to[2] << 8
         | (one_in(4) ? below(256) : PICK(0, 0, 0x10, 0x08, 0x18, 0x20, 0x30)) << 12;
}

static void combiners(void)
{
    uint32_t i;

    m(0x1E60, (one_in(20) ? 0 : 1 + below(one_in(3) ? 8 : 3))
              | (rnd() & 0x11100u));              /* stages; mux by top bit, own factors */
    for (i = 0; i < 8; i++) {
        m(0x0AC0 + 4 * i, input_word());          /* COLOR_ICW */
        m(0x0260 + 4 * i, input_word());          /* ALPHA_ICW */
        m(0x1E40 + 4 * i, output_word());         /* COLOR_OCW */
        m(0x0AA0 + 4 * i, output_word());         /* ALPHA_OCW */
        m(0x0A60 + 4 * i, rnd());                 /* FACTOR0, 1 */
        m(0x0A80 + 4 * i, rnd());
    }
    if (one_in(6)) {                              /* no final combiner: r0 */
        m(0x0288, 0);
        m(0x028C, 0);
    } else {
        uint32_t f0 = input_word(), f1 = input_word() & ~0xFFu;
        if (one_in(3)) f0 = (f0 & ~0xF0000u) | PICK(14, 15) << 16;
        if (one_in(3)) f0 = (f0 & ~0xFu) | PICK(14, 15);
        m(0x0288, f0);
        m(0x028C, f1 | (below(8) << 5));
    }
    m(0x1E20, rnd());
    m(0x1E24, rnd());
    {
        uint32_t modes = 0;
        for (i = 0; i < 4; i++)
            modes |= PICK(0, 1, 1, 1, 1, 2, 2, 3, 3, 4, one_in(4) ? 5u : 1u, one_in(4) ? 6u : 1u) << (5 * i);
        m(0x1E70, modes);                         /* SHADER_STAGE_PROGRAM */
    }
    m(0x17F8, rnd() & 0xFFFF);                    /* SHADER_CLIP_PLANE_MODE */
    m(0x1E6C, below(8));                          /* SHADOW_COMPARE_FUNC */
}

static void triangles(uint32_t n)
{
    Vertex *v = (Vertex *)(void *)(s_mem + VERTEX_AT);
    const int near_far = one_in(2), plain_q = one_in(2), white = one_in(3);
    const float reach = one_in(3) ? 40.0f : 3.0f;
    uint32_t i, st, k;

    for (i = 0; i < 3 * n; i++, v++) {
        const float w = near_far ? between(0.5f, 6.0f) : 1.0f;
        /* One triangle in a few has whole coordinates: edges on pixel corners. */
        const float x = i / 3 % 3 ? between(-40.0f, W + 40.0f) : (float)below(W + 1);
        const float y = i / 3 % 3 ? between(-40.0f, H + 40.0f) : (float)below(H + 1);
        v->pos[0] = x * w;
        v->pos[1] = y * w;
        v->pos[2] = between(0.0f, 60000.0f) * w;
        v->pos[3] = w;
        v->diffuse = white ? 0xFFFFFFFFu : rnd();
        v->specular = one_in(2) ? 0 : rnd();
        for (st = 0; st < 4; st++) {
            for (k = 0; k < 3; k++)
                v->tc[st][k] = between(-reach, reach);
            v->tc[st][3] = plain_q ? 1.0f : between(0.5f, 2.0f);
        }
    }
    m(0x17FC, 5);                                 /* BEGIN_END: triangles */
    m(0x1810, (3 * n - 1) << 24);
    m(0x17FC, 0);
}

/* The depth buffer, read as a colour texture, onto the copy surface. */
static void copy_depths(void)
{
    static const float at[3][2] = {{0, 0}, {2 * W, 0}, {0, 2 * H}};
    Vertex *v = (Vertex *)(void *)(s_mem + VERTEX_AT);
    uint32_t i;

    memset(v, 0, 3 * sizeof *v);
    for (i = 0; i < 3; i++) {
        memcpy(v[i].pos, at[i], sizeof at[i]);
        memcpy(v[i].tc[0], at[i], sizeof at[i]);
        v[i].pos[3] = v[i].tc[0][3] = 1.0f;
    }
    m(0x0208, 0x0128);                            /* SURFACE_FORMAT: A8R8G8B8, Z24S8 */
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    m(0x020C, W * 4);
    m(0x0210, COPY_AT);
    m(0x0358, 0x01010101);
    m(0x030C, 0); m(0x035C, 0);                   /* no depth test, no writes */
    m(0x0300, 0); m(0x0304, 0); m(0x0338, 0);     /* alpha test, blending, offset */
    m(0x032C, 0);
    m(0x1B00, ZETA_AT);
    m(0x1B04, 0x12u << 8 | 1u << 16);             /* LIN_A8R8G8B8 */
    m(0x1B08, 0x303);
    m(0x1B10, (W * 4u) << 16);
    m(0x1B14, 1u << 24 | 1u << 16);
    m(0x1B1C, (uint32_t)W << 16 | H);
    m(0x1E60, 0); m(0x1E70, 1);                   /* t0 as it is */
    m(0x0288, 8); m(0x028C, 0x18u << 8);
    m(0x17FC, 5);
    m(0x1810, 2u << 24);
    m(0x17FC, 0);
}

/* Scene `seed`, whole: nothing of an earlier one is left. */
static void scene(uint32_t seed)
{
    static const uint32_t blend[] = {0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305,
                                     0x306, 0x307, 0x308, 0x8001, 0x8002, 0x8003, 0x8004};
    uint32_t i, bits16, swizzled, zeta, x0, y0;

    s_rng = seed * 2654435761u + 1;
    if (!s_rng) s_rng = 1;
    for (i = 0; i < 8; i++) rnd();

    for (i = COLOR_AT; i < COPY_AT + 0x10000u; i += 4) {          /* what was there */
        uint32_t v = rnd();
        memcpy(s_mem + i, &v, 4);
    }
    bits16 = one_in(4); swizzled = one_in(6); zeta = one_in(4) ? 1 : 2;
    x0 = one_in(2) ? 0 : below(W / 2); y0 = one_in(2) ? 0 : below(H / 2);
    m(0x0208, PICK(bits16 ? 3u : 8u, bits16 ? 3u : 5u) | zeta << 4
              | (swizzled ? 2u | 6u << 8 | 6u << 16 : 1u) << 8);  /* SURFACE_FORMAT */
    m(0x0200, (W - x0) << 16 | x0);
    m(0x0204, (H - y0) << 16 | y0);
    m(0x020C, W * (bits16 ? 2 : 4) | (W * 4) << 16);
    m(0x0210, COLOR_AT);
    m(0x0214, ZETA_AT);
    m(0x1D8C, zeta == 1 ? below(65536) : below(65536) << 8);      /* ZSTENCIL_CLEAR_VALUE */
    m(0x1D94, 0x03);                                              /* CLEAR_SURFACE */
    m(0x030C, !one_in(4));                        /* DEPTH_TEST_ENABLE */
    m(0x0354, 0x200 + (one_in(2) ? 3 : below(9)));
    m(0x035C, !one_in(3));                        /* DEPTH_MASK */
    m(0x0338, one_in(6));                         /* POLY_OFFSET_FILL */
    m(0x0384, f2u(between(-2.0f, 2.0f)));
    m(0x0388, f2u(between(-50.0f, 50.0f)));
    m(0x0300, one_in(3));                         /* ALPHA_TEST */
    m(0x033C, 0x200 + below(9));
    m(0x0340, below(256));
    m(0x0304, one_in(2));                         /* BLEND */
    m(0x0344, blend[below(sizeof blend / sizeof *blend)]);
    m(0x0348, blend[below(sizeof blend / sizeof *blend)]);
    m(0x034C, rnd());
    m(0x0350, PICK(0x8006, 0x8006, 0x800A, 0x800B, 0x8007, 0x8008));
    m(0x0358, one_in(4) ? rnd() & 0x01010101u : 0x01010101u);     /* COLOR_MASK */
    m(0x02A4, one_in(2));                         /* FOG */
    m(0x02A8, rnd());
    m(0x029C, 0x2601);
    m(0x09C0, f2u(1.5f)); m(0x09C4, f2u(-0.1f));
    m(0x032C, one_in(16));                        /* STENCIL_TEST */
    for (i = 0; i < 4; i++)
        texture(i);
    combiners();
    m(0x17C8, 1); m(0x17CC, one_in(2));           /* visibility test */
    triangles(1 + below(4));
    m(0x17D0, REPORT_AT);
    copy_depths();
}

/* ---- both ways ----------------------------------------------------------- */
static uint32_t s_scenes = 1000, s_first = 1;
static uint8_t *s_pictures;                       /* of the first pass, one after another */
static int s_fail;
#define PICTURE (COPY_AT + W * H * 4 - COLOR_AT)

static uint32_t report(void)
{
    uint32_t n;
    memcpy(&n, s_mem + REPORT_AT + 8, 4);
    return n;
}

static void pass(int compare)
{
    uint32_t i, k, bad = 0;

    for (i = 0; i < s_scenes; i++) {
        uint8_t *was = s_pictures + (size_t)i * (PICTURE + 4);
        uint32_t n;

        scene(s_first + i);
        n = report();
        if (!compare) {
            memcpy(was, s_mem + COLOR_AT, PICTURE);
            memcpy(was + PICTURE, &n, 4);
            continue;
        }
        if (memcmp(was, s_mem + COLOR_AT, PICTURE) == 0 && memcmp(was + PICTURE, &n, 4) == 0)
            continue;
        s_fail++;
        if (++bad > 5)
            continue;
        for (k = 0; k < PICTURE && was[k] == s_mem[COLOR_AT + k]; k++)
            ;
        if (k < PICTURE)
            printf("FAIL: scene %u differs at byte 0x%X (%s): 0x%02X, was 0x%02X\n", s_first + i, k,
                   k < COPY_AT - COLOR_AT ? "colour" : "depth", s_mem[COLOR_AT + k], was[k]);
        else
            printf("FAIL: scene %u counted %u pixels\n", s_first + i, n);
    }
}

#if defined(_WIN32)
static DWORD WINAPI second(LPVOID arg)
{
    (void)arg;
    _putenv("RECOMP_RASTER_SPANS=1");
    pass(1);
    return 0;
}
#else
static void *second(void *arg)
{
    (void)arg;
    setenv("RECOMP_RASTER_SPANS", "1", 1);
    pass(1);
    return NULL;
}
#endif

int main(int argc, char **argv)
{
    uint32_t i;

    if (argc > 1) s_scenes = (uint32_t)strtoul(argv[1], NULL, 0);
    if (argc > 2) s_first = (uint32_t)strtoul(argv[2], NULL, 0);
#if defined(_WIN32)
    _putenv("RECOMP_RASTER_THREADS=1");
    _putenv("RECOMP_RASTER_SPANS=");
#else
    setenv("RECOMP_RASTER_THREADS", "1", 1);      /* all pixels on the caller's thread */
    unsetenv("RECOMP_RASTER_SPANS");
#endif
    s_pictures = (uint8_t *)malloc((size_t)s_scenes * (PICTURE + 4));
    if (!s_pictures) {
        printf("FAIL: no memory\n");
        return 1;
    }
    s_rng = 4711;
    for (i = 0; i < MEM_BYTES; i += 4) {          /* texels, palettes */
        uint32_t v = rnd();
        memcpy(s_mem + i, &v, 4);
    }
    m(0x1E94, 0);                                 /* TRANSFORM_EXECUTION_MODE: fixed */
    for (i = 0; i < 16; i++)
        m(0x0680 + 4 * i, f2u(i % 5 ? 0.0f : 1.0f));              /* composite: identity */
    m(0x1720, VERTEX_AT + (uint32_t)offsetof(Vertex, pos));
    m(0x1760, 2 | 4 << 4 | (uint32_t)sizeof(Vertex) << 8);
    m(0x172C, VERTEX_AT + (uint32_t)offsetof(Vertex, diffuse));
    m(0x176C, 0 | 4 << 4 | (uint32_t)sizeof(Vertex) << 8);
    m(0x1730, VERTEX_AT + (uint32_t)offsetof(Vertex, specular));
    m(0x1770, 0 | 4 << 4 | (uint32_t)sizeof(Vertex) << 8);
    for (i = 0; i < 4; i++) {
        m(0x1744 + 4 * i, VERTEX_AT + (uint32_t)offsetof(Vertex, tc) + 16 * i);
        m(0x1784 + 4 * i, 2 | 4 << 4 | (uint32_t)sizeof(Vertex) << 8);
    }

    pass(0);
#if defined(_WIN32)
    {
        HANDLE t = CreateThread(NULL, 0, second, NULL, 0, NULL);
        if (!t) { printf("FAIL: no thread\n"); return 1; }
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
#else
    {
        pthread_t t;
        if (pthread_create(&t, NULL, second, NULL) != 0) { printf("FAIL: no thread\n"); return 1; }
        pthread_join(t, NULL);
    }
#endif
    printf(s_fail ? "%d of %u scenes differ\n" : "%d of %u scenes differ: ok\n", s_fail, s_scenes);
    return s_fail != 0;
}
