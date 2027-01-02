/* W-buffers on the software rasteriser (RECOMP_WBUFFER=1).
 *
 * The first checks are against a console: the wall and the floor of the
 * W_buffering suite of abaire's nxdk_pgraph_tests, whose pictures are published
 * (https://abaire.github.io/nxdk_pgraph_tests_golden_results). The corners below
 * were worked out from the pictures' depth values. With them every pixel of both
 * agrees, but for one column of the wall that is off by 1. The numbers kept here
 * are the console's own, polygon offset by slope included.
 *
 * The rest: depth limits, cut and clamped, a window z out of range, bias, and
 * what a render back end is given. Run as "off", with RECOMP_WBUFFER=0, it
 * checks that depth is z, as without the switch. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

enum { W = 640, H = 480, PITCH = W * 4, SURF = 0x10000, ZETA = 0x150000, POS = 0x1000, COL = 0x3000 };
#define MEM_BYTES 0x200000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
/* Memory model 2 is off here. */
int xbox_mem2_phys_to_guest(uint32_t pa, uint32_t *va) { (void)pa; (void)va; return 0; }
int xbox_mem2_arena_has(uint32_t va, uint32_t bytes) { (void)va; (void)bytes; return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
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
void xbox_RegisterTitleEvent(uint32_t guest_va) { (void)guest_va; }
void xbox_SetTitleEvent(uint32_t guest_va) { (void)guest_va; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL line %d: ", __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { QUADS = 8 };
enum { LESS = 0x201, LEQUAL = 0x203, GEQUAL = 0x206, ALWAYS = 0x207 };
#define WHITE 0xFFFFFFFFu
#define FAR24 0xFFFFFFu

static uint32_t pixel(int x, int y)
{
    uint32_t v;
    memcpy(&v, s_mem + SURF + y * PITCH + x * 4, 4);
    return v;
}

static void put(int x, int y, uint32_t v) { memcpy(s_mem + SURF + y * PITCH + x * 4, &v, 4); }

static float s_z;                                  /* window z of what is drawn */

static void vertex(int i, float x, float y, float w)
{
    float p[4];
    uint32_t color = WHITE;
    p[0] = x * w; p[1] = y * w; p[2] = s_z * w; p[3] = w;
    memcpy(s_mem + POS + 16 * i, p, 16);
    memcpy(s_mem + COL + 4 * i, &color, 4);
}

static void quad(void)
{
    m(0x17FC, QUADS); m(0x1810, 3u << 24); m(0x17FC, 0);
}

static void clip(int x, int y)                     /* draw right of x, below y */
{
    m(0x0200, (uint32_t)(W - x) << 16 | (uint32_t)x);
    m(0x0204, (uint32_t)(H - y) << 16 | (uint32_t)y);
}

static void offset(float scale, float bias)
{
    mf(0x0384, scale); mf(0x0388, bias);
    m(0x0338, scale != 0 || bias != 0);
}

static void limits(float lo, float hi) { mf(0x0394, lo); mf(0x0398, hi); }

static void clear(void)
{
    m(0x1D8C, FAR24 << 8); m(0x1D90, 0); m(0x1D94, 0xF3);
}

/* The depth stored at a pixel, found by drawing at a known depth there and
 * seeing whether it passes. What is drawn with has one w over its whole area. */
static uint32_t depth(int x, int y)
{
    uint32_t lo = 0, hi = FAR24;                   /* lowest depth that is >= */
    m(0x0354, GEQUAL); m(0x035C, 0); m(0x0290, 1u << 16);
    clip(x, y);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        float w = mid ? (float)mid : 0.5f;
        float fx = (float)x, fy = (float)y;
        s_z = (float)mid;
        put(x, y, 0);
        vertex(0, fx, fy, w); vertex(1, fx + 1, fy, w);
        vertex(2, fx + 1, fy + 1, w); vertex(3, fx, fy + 1, w);
        quad();
        if (pixel(x, y)) hi = mid;
        else lo = mid + 1;
    }
    clip(0, 0);
    m(0x0354, LESS); m(0x035C, 1);
    s_z = 0;
    return lo;
}

/* ---- the console's pictures ---------------------------------------------- */

static void wall(void)                             /* w 58 at the left, 325 at the right */
{
    vertex(0, 146.0877f, 1747.5f, 58);   vertex(1, 146.0877f, -1267.5f, 58);
    vertex(2, 637.0454f, -29, 325);      vertex(3, 637.0454f, 509, 325);
    quad();
}

static void ground(void)                           /* w 325 at the top, 58 at the bottom */
{
    vertex(0, 52, -34.0479f, 325);       vertex(1, 588, -34.0479f, 325);
    vertex(2, 1822, 456.8944f, 58);      vertex(3, -1182, 456.8944f, 58);
    quad();
}

static void expect(const char *what, int x, int y, uint32_t want, uint32_t slack)
{
    uint32_t got = depth(x, y);
    CHECK(got + slack >= want && got <= want + slack,
          "%s: depth at (%d,%d) is %u, want %u", what, x, y, got, want);
}

static void pictures(void)
{
    static const struct { int at; uint32_t depth; } of_wall[] = {
        { 150, 58 }, { 160, 59 }, { 200, 63 }, { 251, 70 }, { 300, 78 }, { 349, 87 }, { 400, 100 },
        { 455, 120 }, { 500, 142 }, { 550, 179 }, { 590, 226 }, { 620, 281 }, { 630, 306 }, { 636, 323 },
    }, of_floor[] = {
        { 0, 245 }, { 5, 237 }, { 20, 215 }, { 41, 190 }, { 60, 172 }, { 100, 143 }, { 151, 118 },
        { 200, 101 }, { 250, 88 }, { 300, 78 }, { 350, 70 }, { 400, 64 }, { 430, 60 }, { 452, 58 },
    };
    /* SCALE_FACTOR 65536, drawn right of a clip edge: what it adds in the upper
     * left triangle, and in the lower right one (the same wherever the edge is). */
    static const struct { int clip; uint32_t adds; } sloped[] = {
        { 150, 6466 }, { 159, 6644 }, { 261, 9749 }, { 363, 15673 },
    };
    uint32_t i;

    clear(); wall();
    for (i = 0; i < 14; i++)
        expect("wall", of_wall[i].at, 240, of_wall[i].depth, 0);
    clear(); ground();
    for (i = 0; i < 14; i++)
        expect("floor", 300, of_floor[i].at, of_floor[i].depth, 0);
    for (i = 0; i < 4; i++) {
        offset(65536, 0);
        clear(); clip(sloped[i].clip, 0); wall();
        offset(0, 0);
        expect("sloped wall", 400, 240, 100 + sloped[i].adds, 2);
        expect("sloped wall", 630, 240, 306 + 199541, 2);
    }
    offset(65536, 0);
    clear(); clip(150, 0); ground();
    offset(0, 0);
    expect("sloped floor", 300, 100, 143 + 113137, 2);
    expect("sloped floor", 300, 400, 64 + 113137, 2);
}

/* ---- the rest -------------------------------------------------------------- */

static void rest(void)
{
    /* The window z has no say, neither in front of the near plane nor past the
     * far one. */
    s_z = -100; clear(); wall(); s_z = 0;
    expect("z below", 400, 240, 100, 0);
    s_z = 3.0e7f; clear(); wall(); s_z = 0;
    expect("z above", 400, 240, 100, 0);

    offset(0, 16); clear(); wall(); offset(0, 0);
    expect("bias", 400, 240, 116, 0);
    offset(0, -1000); clear(); wall(); offset(0, 0);
    expect("bias below 0", 400, 240, 0, 0);

    /* SET_CLIP_MIN/MAX are limits on w: cut, or clamped to. */
    limits(70.5f, 200); m(0x1D78, 1); clear(); wall(); limits(0, FAR24);
    expect("cut near", 200, 240, FAR24, 0);
    expect("kept", 400, 240, 100, 0);
    expect("cut far", 620, 240, FAR24, 0);
    limits(70.5f, 200); m(0x1D78, 0x11); clear(); wall(); limits(0, FAR24); m(0x1D78, 1);
    expect("clamped near", 200, 240, 70, 0);
    expect("clamped far", 620, 240, 200, 0);

    /* Without the register's bit the depth is z, switch or not. */
    s_z = 5000; clear(); m(0x0290, 0); wall(); s_z = 0;
    expect("z buffer", 400, 240, 5000, 0);
    m(0x0290, 1u << 16);
}

static uint32_t s_w_buffer;
static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs, uint32_t f, uint32_t c, uint32_t z)
{ (void)s; (void)rs; (void)f; (void)c; (void)z; }
static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b) { (void)s; s_w_buffer = b->state->w_buffer; }
static void be_flip(void) {}

static void back_end(uint32_t want)
{
    static const Nv2aBackend be = { be_clear, be_draw, be_flip };
    nv2a_backend_register(&be);
    s_w_buffer = 9; wall();
    CHECK(s_w_buffer == want, "back end: w_buffer is %u, want %u", s_w_buffer, want);
    m(0x0290, 0); s_w_buffer = 9; wall();
    CHECK(s_w_buffer == 0, "back end: w_buffer is %u without the bit", s_w_buffer);
    m(0x0290, 1u << 16);
    nv2a_backend_register(NULL);
}

int main(int argc, char **argv)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    int off = argc > 1 && !strcmp(argv[1], "off");
    uint32_t i;

    clip(0, 0);
    m(0x0208, 0x0028);                             /* A8R8G8B8, Z24S8 */
    m(0x020C, (uint32_t)PITCH << 16 | PITCH);
    m(0x0210, SURF); m(0x0214, ZETA);
    m(0x1D98, (W - 1) << 16); m(0x1D9C, (H - 1) << 16);
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);                  /* composite: positions are pixels */
    m(0x1720, POS); m(0x1760, 2 | (4 << 4) | (16 << 8));
    m(0x172C, COL); m(0x176C, 0 | (4 << 4) | (4 << 8));
    m(0x0358, 0x01010101u);
    m(0x030C, 1); m(0x0354, LESS); m(0x035C, 1);
    limits(0, FAR24);
    m(0x1D78, 1);
    m(0x0290, 1u << 16);                           /* SET_CONTROL0: Z_PERSPECTIVE_ENABLE */
    if (off) {
        clear(); s_z = 5000; wall(); s_z = 0;
        expect("off", 400, 240, 5000, 0);
    } else {
        pictures();
        rest();
    }
    back_end(!off);
    if (!s_fail)
        printf("nv2a w-buffer%s: ok\n", off ? " off" : "");
    return s_fail ? 1 : 0;
}
