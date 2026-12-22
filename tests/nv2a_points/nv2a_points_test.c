/* Points and point sprites on the software rasteriser.
 *
 * The sizes a console draws are read off the pictures published with
 * nxdk_pgraph_tests ("Point size", "Point params"): how many pixels wide a point
 * is for each SET_POINT_SIZE, for a vertex program's oPts, and for the fixed
 * function's SET_POINT_PARAMS near and far from the eye. The rest checks a
 * sprite's texture coordinates, that no pixel is drawn twice, and what a render
 * back end is given. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "nv2a_vsh_interp.h"

#define MEM_BYTES 0x40000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
uint32_t xbox_D3dSemaphoreVa(void) { return 0; }
int xbox_D3dCaughtUpFillEnabled(void) { return 0; }
void xbox_Nv2aProgressNotify(void) {}
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
/* The software-method trap: off here. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }

enum { W = 160, H = 160, PITCH = W * 4, SURF = 0x10000, POS = 0x1000, COL = 0x2000, SIZE = 0x3000,
       TC = 0x4000, TEX = 0x5000, ZETA = 0x2A000 };
enum { ALWAYS = 0x207, LESS = 0x201 };
#define XYZW 0x1B

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); \
                                       printf("\n"); s_fail++; } } while (0)

/* mov o[out].xyzw, v[in] */
static void mov(uint32_t slot, uint32_t out, uint32_t in, int final)
{
    uint32_t w[4] = {0};
    w[1] = (1u << 21) | (in << 9) | XYZW;
    w[2] = 2u << 26;
    w[3] = (0xFu << 12) | (1u << 11) | (out << 3) | (final ? 1u : 0u);
    nv2a_vsh_set_instruction(slot, w);
}

static uint32_t pixel(int x, int y)
{
    uint32_t v;
    memcpy(&v, s_mem + SURF + y * PITCH + x * 4, 4);
    return v;
}

static void clear(void) { memset(s_mem + SURF, 0, PITCH * H); }

/* What is drawn: the box around it, and whether it fills that. */
typedef struct { int x, y, w, h, n; } Box;

static Box drawn(void)
{
    int x, y, x0 = W, y0 = H, x1 = -1, y1 = -1;
    Box b = {0, 0, 0, 0, 0};

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            if (pixel(x, y)) {
                b.n++;
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x > x1) x1 = x;
                if (y > y1) y1 = y;
            }
    if (b.n) {
        b.x = x0; b.y = y0; b.w = x1 - x0 + 1; b.h = y1 - y0 + 1;
    }
    return b;
}

/* One vertex; the position is what the program or the matrix makes of it. */
static void vertex(int i, float x, float y, float z, float w, uint32_t color, float size)
{
    float p[4];
    p[0] = x; p[1] = y; p[2] = z; p[3] = w;
    memcpy(s_mem + POS + 16 * i, p, 16);
    memcpy(s_mem + COL + 4 * i, &color, 4);
    memcpy(s_mem + SIZE + 4 * i, &size, 4);
}

static void points(int n)
{
    m(0x17FC, 1);                               /* BEGIN_END: points */
    m(0x1810, (uint32_t)(n - 1) << 24);
    m(0x17FC, 0);
}

static void use_program(int on) { m(0x1E94, on ? 2 : 0); }

static void params(float a, float b, float c, float range, float bias, float least)
{
    mf(0x0A30, a); mf(0x0A34, b); mf(0x0A38, c);
    mf(0x0A3C, range); mf(0x0A40, range); mf(0x0A44, range);
    mf(0x0A48, bias); mf(0x0A4C, least);
}

/* The fixed function: a camera 7 in front of the origin that puts every point at
 * the same place of the surface, whatever its position is. */
static void camera(float x, float y)
{
    float mv[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 7, 0, 0, 0, 1 };
    float c[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 7 };
    uint32_t i;

    c[2] = x; c[3] = 7 * x;
    c[6] = y; c[7] = 7 * y;
    for (i = 0; i < 16; i++) {
        mf(0x0480 + 4 * i, mv[i]);
        mf(0x0680 + 4 * i, c[i]);
    }
}

/* ---- SET_POINT_SIZE -------------------------------------------------------- */

static void sizes(void)
{
    /* { size in eighths, pixels, the first one's distance from the point's own } */
    static const int fixed[][3] = {            /* positions with D3D's 17/32 added */
        { 0, 1, 0 }, { 1, 1, 0 }, { 8, 1, 0 }, { 15, 1, 0 }, { 16, 2, 1 }, { 17, 3, 1 }, { 31, 3, 1 },
        { 32, 4, 2 }, { 33, 5, 2 }, { 47, 5, 2 }, { 48, 7, 3 }, { 60, 7, 3 }, { 64, 8, 4 }, { 68, 9, 4 },
        { 80, 11, 5 }, { 96, 13, 6 }, { 128, 16, 8 }, { 132, 17, 8 }, { 208, 27, 13 }, { 224, 29, 14 } };
    static const int whole[][3] = {            /* a program's, at a whole pixel */
        { 0, 1, 0 }, { 1, 0, 0 }, { 7, 0, 0 }, { 8, 1, 1 }, { 9, 2, 1 }, { 15, 2, 1 }, { 16, 2, 1 },
        { 23, 2, 1 }, { 24, 4, 2 }, { 32, 4, 2 }, { 40, 6, 3 }, { 48, 6, 3 }, { 56, 8, 4 }, { 72, 10, 5 } };
    uint32_t i;
    Box b;

    m(0x0318, 0);
    use_program(0);
    camera(80.0f, 60.0f);
    mf(0x0A20, 0.53125f); mf(0x0A24, 0.53125f);
    vertex(0, 0, 0, 0, 1, 0xFF0000FFu, 50);
    for (i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        clear();
        m(0x043C, (uint32_t)fixed[i][0]);
        points(1);
        b = drawn();
        CHECK(b.w == fixed[i][1] && b.h == b.w && b.n == b.w * b.h && b.x == 80 - fixed[i][2]
              && b.y == 60 - fixed[i][2], "size %d/8: %dx%d (%d) at %d,%d", fixed[i][0], b.w, b.h,
              b.n, b.x, b.y);
    }
    use_program(1);
    vertex(0, 80, 60, 0, 1, 0xFF0000FFu, 50);
    for (i = 0; i < sizeof whole / sizeof whole[0]; i++) {
        clear();
        m(0x043C, (uint32_t)whole[i][0]);
        points(1);
        b = drawn();
        CHECK(b.w == whole[i][1] && b.h == b.w && b.n == b.w * b.h
              && (!b.n || (b.x == 80 - whole[i][2] && b.y == 60 - whole[i][2])),
              "size %d/8, whole pixel: %dx%d (%d) at %d,%d", whole[i][0], b.w, b.h, b.n, b.x, b.y);
    }
    /* A value that does not fit changes nothing. */
    m(0x043C, 0x1FF);
    m(0x043C, 0x20008);
    clear(); points(1); b = drawn();
    CHECK(b.w == 64 && b.h == 64, "0x1FF, then one that is too large: %dx%d", b.w, b.h);
}

/* ---- SET_POINT_PARAMS ------------------------------------------------------ */

static void program_size(void)
{
    static const float size[8] = { 3, 31, 33, 62.5f, 63, 63.875f, 64, 100 };
    static const int whole[8] = { 4, 32, 34, 62, 64, 64, 64, 64 }, half[8] = { 3, 31, 33, 63, 63, 63, 63, 63 };
    int i;
    Box b;

    use_program(1);
    m(0x0318, 1);                               /* SET_POINT_PARAMS_ENABLE */
    m(0x043C, 40);
    params(0.25f, 0, 0, 8, 0, 16);
    for (i = 0; i < 8; i++) {
        vertex(0, 80, 80, 0, 1, 0xFF0000FFu, size[i]);
        clear(); points(1); b = drawn();
        CHECK(b.w == whole[i] && b.h == b.w, "oPts %g: %dx%d", size[i], b.w, b.h);
        vertex(0, 80.5f, 80.5f, 0, 1, 0xFF0000FFu, size[i]);
        clear(); points(1); b = drawn();
        CHECK(b.w == half[i] && b.h == b.w, "oPts %g at a half: %dx%d", size[i], b.w, b.h);
    }
    m(0x0318, 0);
    clear(); points(1); b = drawn();
    CHECK(b.w == 5, "oPts with SET_POINT_PARAMS_ENABLE off: %d wide", b.w);
}

static void fixed_size(void)
{
    /* The width of sixteen points a sixteenth of a pixel apart, on average. */
    static const struct { float a, range, bias, least, width; } k[] = {
        { 1, 16, 0, 0, 15.9375f }, { 4, 16, 0, 0, 7.9375f }, { 16, 16, 0, 0, 3.9375f },
        { 2, 16, 0, 0, 11.3125f }, { 4, 16, 0, 2, 9.9375f }, { 0.25f, 16, 0, 2, 18.0625f },
        { 4, 16, 0.25f, 2, 13.9375f }, { 4, 16, -0.25f, 2, 5.9375f }, { 1, 0, 0, 8, 8 },
        { 1, 64, 0, 0, 63.5625f }, { 1, 64, 0, 4, 63.9375f }, { 1, 0, 0, 70, 63.9375f } };
    /* Range 64, least 0.5, at (32 + 32 * (z % 18), 116 + 32 * (z / 18)) of a
     * 640x480 surface seen through a 45 degree lens, 7 + z away. */
    static const struct { float a, b, c; int z, width; } far[] = {
        { 0, 1, 0, 0, 23 }, { 0, 1, 0, 3, 21 }, { 0, 1, 0, 9, 17 }, { 0, 1, 0, 14, 15 }, { 0, 1, 0, 17, 13 },
        { 0, 1, 0, 27, 11 }, { 0, 1, 0, 40, 9 }, { 0, 1, 0, 70, 7 }, { 0, 1, 0, 150, 5 }, { 0, 0, 1, 0, 9 },
        { 0, 0, 1, 3, 7 }, { 0, 0, 1, 9, 5 }, { 0, 0, 1, 14, 3 }, { 0, 0, 1, 40, 1 }, { 0, 1, 1, 0, 8 },
        { 0, 1, 1, 5, 5 }, { 4, 0, 1, 0, 9 }, { 4, 0, 1, 3, 7 }, { 4, 1, 0, 0, 19 }, { 4, 1, 0, 3, 17 },
        { 4, 1, 0, 9, 15 }, { 4, 1, 0, 17, 13 }, { 4, 1, 0, 110, 7 }, { 4, 1, 1, 0, 7 }, { 4, 1, 1, 9, 5 } };
    /* Nothing to scale by: as large as it may be, whatever the bias. */
    static const float bias[3] = { 0, -100, 100 };
    const float lens = 0.41421356f;
    uint32_t i, j;
    Box b;

    use_program(0);
    m(0x0318, 1);
    m(0x043C, 400);
    vertex(0, 0, 0, 0, 1, 0xFF0000FFu, 5);
    mf(0x0A20, 0); mf(0x0A24, 0);
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        float sum = 0;
        params(k[i].a, 0, 0, k[i].range, k[i].bias, k[i].least);
        for (j = 0; j < 16; j++) {
            camera(80.0f + (float)j / 16.0f, 80.5f);
            clear(); points(1);
            sum += (float)drawn().w;
        }
        CHECK(sum / 16 == k[i].width || k[i].range == 0, "A %g range %g bias %g least %g: %g wide, not %g",
              k[i].a, k[i].range, k[i].bias, k[i].least, sum / 16, k[i].width);
        CHECK(fabsf(sum / 16 - k[i].width) < 0.07f, "range %g least %g: %g wide, not %g", k[i].range,
              k[i].least, sum / 16, k[i].width);
    }
    camera(80.5f, 80.5f);
    for (i = 0; i < sizeof far / sizeof far[0]; i++) {
        float d = (float)far[i].z + 7;
        params(far[i].a, far[i].b, far[i].c, 64, 0, 0.5f);
        vertex(0, (float)(32 * (far[i].z % 18) - 288) / 320 * d * lens * 4 / 3,
               (float)(124 - 32 * (far[i].z / 18)) / 240 * d * lens, (float)far[i].z, 1, 0xFF0000FFu, 5);
        clear(); points(1); b = drawn();
        CHECK(b.w == far[i].width && b.h == b.w, "A %g B %g C %g, %g away: %d wide, not %d", far[i].a,
              far[i].b, far[i].c, d, b.w, far[i].width);
    }
    vertex(0, 0, 0, 0, 1, 0xFF0000FFu, 5);
    /* A bias that takes away more than there is leaves the least size. */
    params(4, 0, 0, 16, -1, 3);
    clear(); points(1); b = drawn();
    CHECK(b.w == 3, "bias -1: %d wide", b.w);
    for (i = 0; i < 3; i++) {
        params(0, 0, 0, 15, bias[i], 1);
        clear(); points(1); b = drawn();
        CHECK(b.w == 16, "no scale factors, bias %g: %d wide", bias[i], b.w);
    }
    m(0x0318, 0);
}

/* ---- sprites --------------------------------------------------------------- */

static void combiner(uint32_t reg) { m(0x0288, reg); m(0x028C, 0x20u << 8); }

static void texture(uint32_t st, int linear)
{
    uint32_t r = 0x1B00 + 0x40 * st;
    m(r, TEX);
    m(r + 4, (linear ? 0x1200u : 0x600u | 3u << 20 | 3u << 24) | (1u << 16) | (2u << 4));
    m(r + 8, 3u | (3u << 8));
    m(r + 0x10, 32u << 16);
    m(r + 0x14, (1u << 24) | (1u << 16));
    m(r + 0x1C, (8u << 16) | 8u);
    m(r + 0x0C, 1u << 30);
}

static void sprites(void)
{
    uint32_t x, y, i, at, c;
    float tc[4] = { 0.7f, 0.2f, 0, 1 };
    int wrong = 0;
    Box b;

    /* 8x8 texels, each its own colour: 0xFF, x, y, 0x80 */
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            for (i = at = 0; i < 3; i++)
                at |= ((x >> i) & 1) << (2 * i) | ((y >> i) & 1) << (2 * i + 1);
            c = 0xFF000080u | (x + 1) << 20 | (y + 1) << 12;
            memcpy(s_mem + TEX + 4 * at, &c, 4);
        }
    memcpy(s_mem + TC, tc, 16);
    use_program(1);
    vertex(0, 80, 60, 0, 1, 0xFF0000FFu, 5);
    m(0x043C, 128);
    texture(3, 0);
    m(0x1E70, 1u << 15);                        /* stage 3: a 2D texture */
    combiner(0x0B);                             /* its colour */
    m(0x031C, 1);                               /* SET_POINT_SMOOTH_ENABLE */
    clear(); points(1); b = drawn();
    CHECK(b.x == 72 && b.y == 52 && b.w == 16 && b.h == 16 && b.n == 256, "a sprite: %dx%d (%d) at %d,%d",
          b.w, b.h, b.n, b.x, b.y);
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++)
            wrong += pixel(72 + (int)x, 52 + (int)y) != (0xFF000080u | (x / 2 + 1) << 20 | (y / 2 + 1) << 12);
    CHECK(!wrong, "%d of the sprite's pixels are another texel, the first is %08X", wrong, pixel(72, 52));

    m(0x031C, 0);                               /* the vertex's coordinate all over */
    clear(); points(1);
    CHECK(pixel(72, 52) == 0xFF602080u && pixel(87, 67) == 0xFF602080u, "no sprite: %08X, %08X",
          pixel(72, 52), pixel(87, 67));

    m(0x031C, 1);
    texture(0, 0);                              /* another stage keeps it */
    m(0x1E70, 1u);
    combiner(0x08);
    clear(); points(1);
    CHECK(pixel(72, 52) == 0xFF602080u && pixel(87, 67) == 0xFF602080u, "stage 0 of a sprite: %08X, %08X",
          pixel(72, 52), pixel(87, 67));

    texture(3, 1);                              /* 0 to 1 is the first texel of a linear one */
    m(0x1E70, 1u << 15);
    combiner(0x0B);
    clear(); points(1);
    CHECK(pixel(72, 52) == pixel(87, 67) && pixel(72, 52) == 0xFF101080u, "a linear texture: %08X, %08X",
          pixel(72, 52), pixel(87, 67));

    /* Size 0: the one pixel, with a coordinate that is a number. */
    texture(3, 0);
    m(0x043C, 0);
    clear(); points(1); b = drawn();
    CHECK(b.n == 1 && pixel(80, 60) == 0xFF101080u, "a sprite of size 0: %d pixels, %08X", b.n, pixel(80, 60));
    m(0x031C, 0);
    m(0x1E70, 0);
    combiner(0x04);                             /* the vertex colour */
}

/* ---- the rest -------------------------------------------------------------- */

static void others(void)
{
    int x, y, twice = 0;
    Box b;

    use_program(1);
    /* Three points in one batch, each its own colour. */
    vertex(0, 20, 20, 0, 1, 0xFF0000FFu, 1);
    vertex(1, 60, 20, 0, 1, 0xFF00FF00u, 1);
    vertex(2, 20, 60, 0, 1, 0xFFFF0000u, 1);
    m(0x043C, 64);
    clear(); points(3);
    CHECK(pixel(20, 20) == 0xFF0000FFu && pixel(60, 20) == 0xFF00FF00u && pixel(20, 60) == 0xFFFF0000u
          && drawn().n == 192, "three points: %08X %08X %08X, %d pixels", pixel(20, 20), pixel(60, 20),
          pixel(20, 60), drawn().n);
    clear(); points(2);
    CHECK(drawn().n == 128, "two points: %d pixels", drawn().n);

    /* Added to what is there, each pixel once. */
    vertex(0, 80, 60, 0, 1, 0xFF101010u, 1);
    m(0x0304, 1); m(0x0344, 1); m(0x0348, 1); m(0x0350, 0x8006);
    clear(); points(1);
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            twice += pixel(x, y) && (pixel(x, y) & 0xFFFFFF) != 0x101010;
    CHECK(!twice && drawn().n == 64, "%d pixels are drawn twice", twice);
    m(0x0304, 0);

    /* Cut at the surface's edge; nothing of it behind the eye. */
    vertex(0, 2, 158, 0, 1, 0xFF0000FFu, 1);
    clear(); points(1); b = drawn();
    CHECK(b.x == 0 && b.y == 154 && b.w == 6 && b.h == 6, "at the edge: %dx%d at %d,%d", b.w, b.h, b.x, b.y);
    vertex(0, 80, 60, 0.5f, -1, 0xFF0000FFu, 1);
    clear(); points(1);
    CHECK(!drawn().n, "a point behind the eye is drawn");
    vertex(0, 80, 60, -0.5f, 1, 0xFF0000FFu, 1);
    clear(); points(1);
    CHECK(!drawn().n, "a point nearer than the near plane is drawn");
    vertex(0, NAN, 60, 0.5f, 1, 0xFF0000FFu, 1);
    clear(); points(1);
    CHECK(!drawn().n, "a point that is nowhere is drawn");

    /* Depth, and the offset that is for points. */
    m(0x030C, 1); m(0x035C, 1); m(0x0354, ALWAYS);
    vertex(0, 80, 60, 1000, 1, 0xFF0000FFu, 1);
    points(1);
    m(0x0354, LESS);
    vertex(0, 80, 60, 1000, 1, 0xFF00FF00u, 1);
    clear(); points(1);
    CHECK(!drawn().n, "a point at the same depth passes LESS");
    mf(0x0384, 0); mf(0x0388, -2);
    m(0x0338, 1);                               /* SET_POLY_OFFSET_FILL_ENABLE */
    clear(); points(1);
    CHECK(!drawn().n, "the offset for filled triangles moves a point");
    m(0x0338, 0); m(0x0330, 1);                 /* _POINT_ENABLE */
    clear(); points(1);
    CHECK(drawn().n == 64, "the offset for points does not move one");
    m(0x0330, 0); m(0x030C, 0); m(0x035C, 0);

    /* A triangle after a point is not cut to the point. */
    vertex(0, 100, 100, 0, 1, 0xFF0000FFu, 1);
    vertex(1, 150, 100, 0, 1, 0xFF0000FFu, 1);
    vertex(2, 100, 150, 0, 1, 0xFF0000FFu, 1);
    clear();
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    b = drawn();
    CHECK(b.w == 50 && b.h == 50, "a triangle after a point: %dx%d", b.w, b.h);

    /* Four samples to a pixel: still 8 pixels, so 16 samples. */
    m(0x0208, 0x2028); m(0x0200, (uint32_t)(W / 2) << 16); m(0x0204, (uint32_t)(H / 2) << 16);
    vertex(0, 40, 30, 0, 1, 0xFF0000FFu, 1);
    clear(); points(1); b = drawn();
    CHECK(b.x == 72 && b.y == 52 && b.w == 16 && b.h == 16, "four samples: %dx%d at %d,%d", b.w, b.h,
          b.x, b.y);
    m(0x0208, 0x1028); m(0x0204, (uint32_t)H << 16);
    clear(); points(1); b = drawn();
    CHECK(b.x == 72 && b.y == 26 && b.w == 16 && b.h == 8, "two samples: %dx%d at %d,%d", b.w, b.h,
          b.x, b.y);
    m(0x0208, 0x0028); m(0x0200, (uint32_t)W << 16);
}

static uint32_t s_n, s_cull;
static Nv2aVertex s_v[6];
static void draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    (void)s;
    s_n = b->count;
    s_cull = b->state->cull_enable;
    memcpy(s_v, b->vertices, sizeof *s_v * (b->count < 6 ? b->count : 6));
}

static void back_end(void)
{
    static const Nv2aBackend k = { NULL, draw, NULL };
    static const float want[6][2] = { {72, 52}, {88, 52}, {88, 68}, {72, 52}, {88, 68}, {72, 68} };
    int i, ok = 1;

    nv2a_backend_register(&k);
    m(0x0308, 1);                               /* SET_CULL_FACE_ENABLE */
    m(0x043C, 128);
    vertex(0, 80, 60, 0, 1, 0xFF0000FFu, 1);
    points(1);
    for (i = 0; i < 6; i++)
        ok = ok && s_v[i].x == want[i][0] && s_v[i].y == want[i][1] && s_v[i].diffuse == 0xFF0000FFu;
    CHECK(s_n == 6 && ok, "a back end is given %u vertices, the third at %g,%g", s_n, s_v[2].x, s_v[2].y);
    CHECK(!s_cull, "a back end is asked to cull points");
    s_n = 0;
    vertex(0, 80, 60, 0.5f, -1, 0xFF0000FFu, 1);
    points(1);
    CHECK(!s_n, "a back end is given a point behind the eye");
    vertex(0, 80, 60, 0.5f, 5e-4f, 0xFF0000FFu, 1);  /* where a triangle is cut */
    points(1);
    CHECK(!s_n, "a back end is given a point at the eye");
    vertex(0, 80, 60, 0, 1, 0xFF0000FFu, 1);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_cull, "a back end is not asked to cull triangles");
    nv2a_backend_register(NULL);
}

int main(void)
{
    m(0x0208, 0x0028);                          /* SURFACE_FORMAT: A8R8G8B8, Z24S8 */
    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
    m(0x020C, (uint32_t)PITCH << 16 | PITCH);
    m(0x0210, SURF); m(0x0214, ZETA);
    m(0x1720, POS);  m(0x1760, 2 | (4 << 4) | (16 << 8));       /* v0: float4 */
    m(0x172C, COL);  m(0x176C, 0 | (4 << 4) | (4 << 8));        /* v3: D3DCOLOR */
    m(0x1738, SIZE); m(0x1778, 2 | (1 << 4) | (4 << 8));        /* v6: one float */
    m(0x1744, TC);   m(0x1784, 2 | (4 << 4) | (16 << 8));       /* v9 and v12: float4 */
    m(0x1750, TC);   m(0x1790, 2 | (4 << 4) | (16 << 8));
    mov(0, 0, 0, 0); mov(1, 3, 3, 0); mov(2, 6, 6, 0); mov(3, 9, 9, 0); mov(4, 12, 12, 1);
    m(0x1E60, 0);
    m(0x1E70, 0);
    combiner(0x04);

    sizes();
    program_size();
    fixed_size();
    sprites();
    others();
    back_end();
    if (!s_fail)
        printf("nv2a points: ok\n");
    return s_fail ? 1 : 0;
}
