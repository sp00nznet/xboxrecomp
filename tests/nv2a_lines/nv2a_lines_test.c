/* Lines and outlined polygons on the software rasteriser (RECOMP_LINES=1).
 *
 * The first check is against a console: the quad and the polygon that
 * nxdk_pgraph_tests' "Line width" draws with SET_FRONT_POLYGON_MODE on "line".
 * Its pictures are published with the project
 * (https://abaire.github.io/nxdk_pgraph_tests_golden_results). What is kept here
 * of each is the number of pixels drawn and a checksum of which ones, at widths
 * from a quarter of a pixel to 12. The corners were worked out from the
 * pictures too: they are the ones with which every pixel agrees.
 *
 * The rest: which pixel a line between two columns takes, batches of lines,
 * strips and loops, colours along a line, blending (no pixel twice), the near
 * plane, culling, polygon offset, anti-aliased surfaces, widths that do not fit,
 * and what a render back end is given. Run as "off", with RECOMP_LINES=0, it
 * checks that lines draw nothing and outlines are filled, as without the switch. */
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

enum { LINES = 2, LOOP, STRIP, TRIS, TSTRIP, FAN, QUADS, QSTRIP, POLYGON };
enum { POINT_MODE = 0x1B00, LINE_MODE, FILL_MODE };
#define WHITE 0xFFFFFFFFu

static uint32_t pixel(int x, int y)
{
    uint32_t v;
    memcpy(&v, s_mem + SURF + y * PITCH + x * 4, 4);
    return v;
}

static void clear(void) { memset(s_mem + SURF, 0, PITCH * H); }

static int count(int x0, int y0, int x1, int y1)
{
    int x, y, n = 0;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++)
            n += pixel(x, y) != 0;
    return n;
}

/* CRC-32 of the pixels in a box: a byte each, 1 where something is drawn. */
static uint32_t shape(int x0, int y0, int x1, int y1)
{
    uint32_t c = 0xFFFFFFFFu;
    int x, y, k;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) {
            c ^= pixel(x, y) != 0;
            for (k = 0; k < 8; k++)
                c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        }
    return ~c;
}

static void vertex(int i, float x, float y, float z, float w, uint32_t color)
{
    float p[4];
    p[0] = x * w; p[1] = y * w; p[2] = z * w; p[3] = w;
    memcpy(s_mem + POS + 16 * i, p, 16);
    memcpy(s_mem + COL + 4 * i, &color, 4);
}

static void draw(uint32_t prim, int n)
{
    m(0x17FC, prim);                               /* BEGIN_END */
    m(0x1810, (uint32_t)(n - 1) << 24);            /* DRAW_ARRAYS */
    m(0x17FC, 0);
}

static void polygon_mode(uint32_t front, uint32_t back) { m(0x038C, front); m(0x0390, back); }

static void line(float x0, float y0, float x1, float y1)
{
    clear();
    vertex(0, x0, y0, 0, 1, WHITE);
    vertex(1, x1, y1, 0, 1, WHITE);
    draw(LINES, 2);
}

/* ---- the console's pictures ---------------------------------------------- */

typedef struct { uint32_t width; int pixels; uint32_t crc; } Picture;

static void pictures(void)
{
    static const float quad[4][2] = { {160, 398}, {220, 388}, {218.5f, 473.375f}, {172.75f, 455.5f} };
    static const float poly[5][2] = { {378, 280}, {397.75f, 190.0625f}, {418.75f, 168},
                                      {462.625f, 217.25f}, {477, 278.5f} };
    static const Picture of_quad[] = {
        { 2, 68, 0xD3B45356u },    { 5, 166, 0x474D0BCBu },   { 8, 263, 0xB1879ACDu },
        { 12, 405, 0xF8D59290u },  { 24, 802, 0x0ADBDD91u },  { 40, 1312, 0x39DA6A6Eu },
        { 64, 2079, 0xE511BD16u }, { 96, 3064, 0x9D62540Du } };
    /* without its left end, where the picture has another shape as well */
    static const Picture of_poly[] = {
        { 5, 196, 0xECB777B5u },   { 8, 296, 0x85D980A7u },   { 9, 331, 0x4C4CC828u },
        { 24, 889, 0x854B95E3u },  { 32, 1184, 0xEC8A8466u }, { 48, 1765, 0xB181E014u },
        { 64, 2343, 0x87FC5ADBu } };
    size_t i;
    int k;

    polygon_mode(LINE_MODE, LINE_MODE);
    for (i = 0; i < sizeof of_quad / sizeof of_quad[0]; i++) {
        const Picture *p = &of_quad[i];
        for (k = 0; k < 4; k++)
            vertex(k, quad[k][0], quad[k][1], 0, 1, WHITE);
        clear();
        m(0x0380, p->width);
        draw(QUADS, 4);
        CHECK(count(130, 372, 250, 479) == p->pixels && shape(130, 372, 250, 479) == p->crc,
              "quad, width %u/8: %d pixels, the console has %d", p->width,
              count(130, 372, 250, 479), p->pixels);
    }
    for (i = 0; i < sizeof of_poly / sizeof of_poly[0]; i++) {
        const Picture *p = &of_poly[i];
        for (k = 0; k < 5; k++)
            vertex(k, poly[k][0], poly[k][1], 0, 1, WHITE);
        clear();
        m(0x0380, p->width);
        draw(POLYGON, 5);
        CHECK(count(390, 162, 490, 290) == p->pixels && shape(390, 162, 490, 290) == p->crc,
              "polygon, width %u/8: %d pixels, the console has %d", p->width,
              count(390, 162, 490, 290), p->pixels);
    }
    polygon_mode(FILL_MODE, FILL_MODE);
}

/* ---- which pixels ---------------------------------------------------------- */

/* Columns [x0, x1) and rows [y0, y1), and nothing else. */
static void is_box(const char *what, int x0, int y0, int x1, int y1)
{
    CHECK(count(0, 0, W, H) == (x1 - x0) * (y1 - y0) && count(x0, y0, x1, y1) == (x1 - x0) * (y1 - y0),
          "%s: %d pixels, %d of them in %d,%d..%d,%d", what, count(0, 0, W, H),
          count(x0, y0, x1, y1), x0, y0, x1, y1);
}

static void level(void)
{
    /* As in the console's "AntiAliasedSurface" pictures: between two columns
     * the right one, between two rows the upper one. */
    m(0x0380, 8);
    line(12, 10, 12, 30);         is_box("upright at 12", 12, 10, 13, 30);
    line(28.25f, 30, 28.25f, 10); is_box("upright at 28.25, drawn upwards", 28, 10, 29, 30);
    line(10, 64, 50, 64);         is_box("level at 64", 10, 63, 50, 64);
    line(50, 64, 10, 64);         is_box("level at 64, drawn leftwards", 10, 63, 50, 64);
    m(0x0380, 12);
    line(12, 10, 12, 30);         is_box("upright at 12, width 1.5", 11, 10, 13, 30);
    line(28.25f, 10, 28.25f, 30); is_box("upright at 28.25, width 1.5", 28, 10, 29, 30);
    line(10, 80.25f, 50, 80.25f); is_box("level at 80.25, width 1.5", 10, 79, 50, 81);
    m(0x0380, 16);
    line(44.5f, 10, 44.5f, 30);   is_box("upright at 44.5, width 2", 44, 10, 46, 30);
    line(10, 96.5f, 50, 96.5f);   is_box("level at 96.5, width 2", 10, 95, 50, 97);
    m(0x0380, 8);
    line(100, 100, 100, 100);     is_box("no length", 0, 0, 0, 0);
    /* Long and slanted: drawn in pieces, one pixel per column all the same. */
    line(1, 1, 639, 201);
    CHECK(count(0, 0, W, H) >= 638 && count(0, 0, W, H) <= 740, "long line: %d pixels", count(0, 0, W, H));
    {
        int x, holes = 0;
        for (x = 1; x < 639; x++)
            holes += !count(x, 0, x + 1, H);
        CHECK(!holes, "long line: %d columns without a pixel", holes);
    }
    /* Partly off the surface. */
    line(-1000, 20.5f, 1e6f, 20.5f); is_box("across and far beyond", 0, 20, W, 21);
}

static void widths(void)
{
    m(0x0380, 0);
    line(10, 20.5f, 50, 20.5f);   is_box("width 0", 0, 0, 0, 0);
    m(0x0380, 0x1FF);
    line(10, 100, 50, 100);       is_box("width 63.875", 10, 68, 50, 132);
    m(0x0380, 24);
    m(0x0380, 0x200);             /* does not fit: as if never sent */
    line(10, 20.5f, 50, 20.5f);   is_box("width 3, then one too large", 10, 19, 50, 22);
    m(0x0380, 8);
}

/* ---- batches --------------------------------------------------------------- */

static void batches(void)
{
    static const float p[4][2] = { {10, 10.5f}, {30, 10.5f}, {30, 40.5f}, {10, 40.5f} };
    int i;

    for (i = 0; i < 4; i++)
        vertex(i, p[i][0], p[i][1], 0, 1, WHITE);
    clear(); draw(LINES, 4);
    CHECK(count(0, 0, W, H) == 40, "two lines: %d pixels", count(0, 0, W, H));
    clear(); draw(LINES, 3);
    CHECK(count(0, 0, W, H) == 20, "a line and one vertex over: %d pixels", count(0, 0, W, H));
    clear(); draw(STRIP, 4);
    CHECK(count(0, 12, 11, 40) == 0 && count(30, 12, 31, 40) == 28, "strip: left %d, right %d",
          count(0, 12, 11, 40), count(30, 12, 31, 40));
    clear(); draw(LOOP, 4);
    CHECK(count(10, 12, 11, 40) == 28 && count(30, 12, 31, 40) == 28, "loop: left %d, right %d",
          count(10, 12, 11, 40), count(30, 12, 31, 40));
    /* An outlined quad has no diagonal; its two triangles have. */
    polygon_mode(LINE_MODE, LINE_MODE);
    clear(); draw(QUADS, 4);
    CHECK(count(12, 12, 29, 40) == 0, "quad: %d pixels inside", count(12, 12, 29, 40));
    clear(); draw(FAN, 4);
    CHECK(count(12, 12, 29, 40) >= 26, "fan: %d pixels inside", count(12, 12, 29, 40));
    polygon_mode(FILL_MODE, FILL_MODE);
    clear(); draw(QUADS, 4);
    CHECK(count(12, 12, 29, 40) == 17 * 28, "filled quad: %d pixels inside", count(12, 12, 29, 40));
    /* Two vertices of a filled primitive are nothing. */
    clear(); draw(TRIS, 2);
    CHECK(count(0, 0, W, H) == 0, "two vertices of a triangle: %d pixels", count(0, 0, W, H));
}

static void facing(void)
{
    static const float p[4][2] = { {10, 10.5f}, {30, 10.5f}, {30, 40.5f}, {10, 40.5f} };
    static const int clockwise[4] = { 0, 1, 2, 3 }, strip[4] = { 0, 1, 3, 2 };
    int i, n;

    m(0x0308, 1);                                  /* SET_CULL_FACE_ENABLE */
    m(0x039C, 0x0405);                             /* SET_CULL_FACE: back */
    for (i = 0; i < 4; i++)
        vertex(i, p[clockwise[i]][0], p[clockwise[i]][1], 0, 1, WHITE);
    polygon_mode(LINE_MODE, LINE_MODE);
    m(0x03A0, 0x0900);                             /* SET_FRONT_FACE: clockwise */
    clear(); draw(QUADS, 4);
    CHECK(count(0, 0, W, H) > 90, "front face: %d pixels", count(0, 0, W, H));
    m(0x03A0, 0x0901);
    clear(); draw(QUADS, 4);
    CHECK(count(0, 0, W, H) == 0, "culled: %d pixels", count(0, 0, W, H));
    /* The second triangle of a strip faces as the first one does. */
    for (i = 0; i < 4; i++)
        vertex(i, p[strip[i]][0], p[strip[i]][1], 0, 1, WHITE);
    m(0x03A0, 0x0900);
    clear(); draw(TSTRIP, 4);
    n = count(30, 12, 31, 40);
    CHECK(n == 28 && count(10, 12, 11, 40) == 28, "strip: %d of 28 on the right", n);
    m(0x0308, 0);
    /* Front and back can differ. */
    polygon_mode(FILL_MODE, LINE_MODE);
    clear(); draw(TSTRIP, 4);
    CHECK(count(12, 12, 29, 40) == 17 * 28, "front filled: %d", count(12, 12, 29, 40));
    m(0x03A0, 0x0901);
    clear(); draw(TSTRIP, 4);
    CHECK(count(12, 12, 29, 40) < 60, "back outlined: %d", count(12, 12, 29, 40));
    polygon_mode(FILL_MODE, FILL_MODE);
}

/* ---- what the pixels hold --------------------------------------------------- */

static void colours(void)
{
    int x;

    m(0x0380, 40);
    clear();
    vertex(0, 0, 20.5f, 0, 1, 0xFF000000u);
    vertex(1, 256, 20.5f, 0, 1, 0xFF0000FFu);
    draw(LINES, 2);
    for (x = 3; x < 256; x += 50) {
        int blue = (int)(pixel(x, 20) & 0xFF);
        CHECK(abs(blue - x) <= 1, "blue at %d is %d", x, blue);
        CHECK(pixel(x, 18) == pixel(x, 20) && pixel(x, 22) == pixel(x, 20), "across at %d", x);
    }
    /* In perspective: three times as far at the right end, so the middle of
     * the line is a quarter of the way along it. */
    clear();
    vertex(0, 0, 20.5f, 0, 1, 0xFF000000u);
    vertex(1, 256, 20.5f, 0, 3, 0xFF0000FFu);
    draw(LINES, 2);
    CHECK(abs((int)(pixel(128, 20) & 0xFF) - 64) <= 1, "perspective: %d", (int)(pixel(128, 20) & 0xFF));

    /* Added to what is there: a pixel drawn twice would show. */
    clear();
    m(0x0304, 1); m(0x0344, 1); m(0x0348, 1); m(0x0350, 0x8006);
    vertex(0, 20, 20, 0, 1, 0xFF000010u);
    vertex(1, 300, 220, 0, 1, 0xFF000010u);
    draw(LINES, 2);
    m(0x0304, 0);
    {
        int y, twice = 0, n = 0;
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                n += pixel(x, y) != 0;
                twice += (pixel(x, y) & 0xFF) > 0x10;
            }
        CHECK(n > 1400 && !twice, "blended: %d pixels, %d of them twice", n, twice);
    }
    m(0x0380, 8);
}

static void near_plane(void)
{
    /* The far end at w 1, the other behind the eye: cut, and drawn as far as
     * the surface's edge. */
    float v[2][4] = { { 100, 50.5f, 10, 1 }, { -2000, -50.5f, -10, -1 } };

    m(0x1760 + 0, 2 | (4 << 4) | (16 << 8));
    clear();
    vertex(0, 0, 0, 0, 1, WHITE); vertex(1, 0, 0, 0, 1, WHITE);
    memcpy(s_mem + POS, v, sizeof v);
    draw(LINES, 2);
    CHECK(count(0, 50, 100, 51) + count(100, 50, W, 51) >= 100 && count(0, 0, W, 50) == 0,
          "cut at the near plane: %d pixels", count(0, 0, W, H));
    v[0][3] = -1;
    memcpy(s_mem + POS, v, sizeof v);
    clear(); draw(LINES, 2);
    CHECK(count(0, 0, W, H) == 0, "all behind the eye: %d pixels", count(0, 0, W, H));
}

static int at_depth(float z, uint32_t func)
{
    clear();
    m(0x0354, func); m(0x035C, 0);
    vertex(0, 10, 20.5f, z, 1, WHITE);
    vertex(1, 50, 20.5f, z, 1, WHITE);
    draw(LINES, 2);
    return count(0, 0, W, H);
}

static void depth(void)
{
    m(0x1D8C, 0xFFFFFF00u); m(0x1D94, 3);          /* clear Z */
    m(0x030C, 1); m(0x0354, 0x0207); m(0x035C, 1);
    mf(0x0384, 0); mf(0x0388, 20);                 /* polygon offset: bias 20 */
    m(0x0334, 1);                                  /* SET_POLY_OFFSET_LINE_ENABLE */
    vertex(0, 10, 20.5f, 1000, 1, WHITE);
    vertex(1, 50, 20.5f, 1000, 1, WHITE);
    draw(LINES, 2);
    m(0x0334, 0);
    CHECK(at_depth(1020, 0x0202) == 40, "offset: %d pixels at 1020", at_depth(1020, 0x0202));
    m(0x0354, 0x0207); m(0x035C, 1); m(0x0338, 1); /* the switch for filled ones */
    clear();
    vertex(0, 10, 20.5f, 1000, 1, WHITE);
    vertex(1, 50, 20.5f, 1000, 1, WHITE);
    draw(LINES, 2);
    m(0x0338, 0);
    CHECK(at_depth(1000, 0x0202) == 40, "no offset: %d pixels at 1000", at_depth(1000, 0x0202));
    m(0x030C, 0); m(0x035C, 0);
}

static void antialiased(void)
{
    /* Two samples to a pixel each way: a line of width 1 is two samples wide. */
    m(0x0208, 0x0028 | (2u << 12));
    m(0x0200, (uint32_t)(W / 2) << 16); m(0x0204, (uint32_t)(H / 2) << 16);
    clear();
    vertex(0, 12.5f, 10, 0, 1, WHITE); vertex(1, 12.5f, 30, 0, 1, WHITE);
    draw(LINES, 2);
    is_box("upright, 2x2 samples", 24, 20, 26, 60);
    m(0x0208, 0x0028);
    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
}

/* ---- a render back end -------------------------------------------------------- */

static Nv2aVertex s_got[64];
static uint32_t s_count, s_cull;
static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    (void)s;
    s_count = b->count;
    s_cull = b->state->cull_enable;
    memcpy(s_got, b->vertices, (b->count < 64 ? b->count : 64) * sizeof s_got[0]);
}

static void back_end(void)
{
    static const Nv2aBackend be = { NULL, be_draw, NULL };
    float least = 1e9f, most = -1e9f;
    uint32_t i;

    nv2a_backend_register(&be);
    m(0x0308, 1);
    m(0x0380, 32);
    vertex(0, 10, 20, 0, 1, WHITE); vertex(1, 50, 20, 0, 1, WHITE);
    draw(LINES, 2);
    for (i = 0; i < s_count && i < 64; i++) {
        least = fminf(least, s_got[i].y);
        most = fmaxf(most, s_got[i].y);
    }
    CHECK(s_count == 6 && !s_cull && least == 18.0f && most == 22.0f,
          "back end: %u vertices, cull %u, y %g to %g", s_count, s_cull, least, most);
    m(0x0308, 0);
    m(0x0380, 8);
    nv2a_backend_register(NULL);
}

int main(int argc, char **argv)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    int x;

    m(0x0208, 0x0028);                             /* SURFACE_FORMAT: A8R8G8B8, Z24S8 */
    m(0x0200, (uint32_t)W << 16);                  /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);                  /* CLIP_VERTICAL */
    m(0x020C, ((uint32_t)PITCH << 16) | PITCH);    /* SURFACE_PITCH: zeta, colour */
    m(0x0210, SURF);
    m(0x0214, ZETA);
    m(0x0358, 0x01010101u);                        /* SET_COLOR_MASK: all */
    for (x = 0; x < 16; x++)
        mf(0x0680 + 4 * x, I[x]);                  /* composite: positions are pixels */
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS); m(0x1760, 2 | (4 << 4) | (16 << 8));           /* attr 0: float4 */
    m(0x172C, COL); m(0x176C, 0 | (4 << 4) | (4 << 8));            /* attr 3: D3DCOLOR */

    if (argc > 1 && !strcmp(argv[1], "off")) {
        line(10, 20.5f, 50, 20.5f);
        is_box("switch off", 0, 0, 0, 0);
        polygon_mode(LINE_MODE, LINE_MODE);
        clear();
        vertex(0, 10, 10, 0, 1, WHITE); vertex(1, 30, 10, 0, 1, WHITE);
        vertex(2, 30, 40, 0, 1, WHITE); vertex(3, 10, 40, 0, 1, WHITE);
        draw(QUADS, 4);
        is_box("switch off, outlined", 10, 10, 30, 40);
    } else {
        pictures();
        level();
        widths();
        batches();
        facing();
        colours();
        near_plane();
        depth();
        antialiased();
        back_end();
    }
    if (!s_fail)
        printf("nv2a lines: ok\n");
    return s_fail ? 1 : 0;
}
