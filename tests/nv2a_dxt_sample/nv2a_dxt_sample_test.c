/* DXT texture sampling and texture-coordinate wrapping on the software
 * rasteriser, after both were made faster.
 *
 *   block    d3d8_dxt_decode_block, which decodes all sixteen texels of a
 *            DXT1/3/5 block at once, against d3d8_dxt_decode_texel one texel
 *            at a time: random blocks, DXT1's three-colour blocks included,
 *            every texel the same.
 *   tent     The bilinear filter has a DXT fast path (taps looked up in their
 *            decoded blocks directly) and the general one (four sample_tex
 *            calls). A texture whose FORMAT picks the border colour takes the
 *            general path; with an address mode other than BORDER that bit
 *            changes nothing else. So each quad is drawn both ways and the two
 *            surfaces must match bit for bit: DXT1 and DXT5, square and not,
 *            wrap, mirror and clamp, magnified and minified, coordinates that
 *            go negative and past the edge.
 *   wrap     Power-of-two sizes wrap and mirror with a mask. Nearest texels
 *            of a 4x4 and a 6x4 linear texture, every texel its own colour,
 *            over texel coordinates -8..8, against the modulo the executor
 *            used before.
 *
 * Harness as tests/nv2a_tex_filter: no back end is registered, so the
 * software path draws, through the register combiners (stage 0 straight to
 * the output). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "d3d/d3d8_swizzle.h"

#define W 64
#define H 64
#define SURF1_AT  0x10000u
#define SURF2_AT  0x14000u
#define TEXA_AT   0x20000u            /* DXT1 16x16: 128 bytes */
#define TEXB_AT   0x21000u            /* DXT5 8x32: 256 bytes  */
#define TEXC_AT   0x22000u            /* linear 4x4 and 6x4    */
#define POS_AT    0x40000u
#define UV_AT     0x41000u
#define DIFF_AT   0x42000u
#define MEM_BYTES 0x50000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
/* The D3D semaphore hooks: an executor that tracks the title's GPU
 * semaphore calls them, one that does not leaves them unused. */
uint32_t xbox_D3dSemaphoreVa(void) { return 0; }
int xbox_D3dCaughtUpFillEnabled(void) { return 0; }
void xbox_Nv2aProgressNotify(void) {}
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
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static uint32_t s_seed = 0x2545F491u;
static uint32_t rnd(void)
{
    s_seed ^= s_seed << 13; s_seed ^= s_seed >> 17; s_seed ^= s_seed << 5;
    return s_seed;
}

/* A random block; for DXT1, every other one with colour0 <= colour1 (the
 * three-colour block with transparent black). */
static void random_block(uint8_t *blk, uint32_t fmt, int three_colour)
{
    uint32_t bytes = d3d8_format_dxt_block_bytes(fmt), i;
    uint8_t *c;
    for (i = 0; i < bytes; i++)
        blk[i] = (uint8_t)rnd();
    c = blk + bytes - 8;
    if (fmt == 0x0C) {
        uint32_t c0 = c[0] | (c[1] << 8), c1 = c[2] | (c[3] << 8);
        if (three_colour != (c0 <= c1)) {
            c[0] = (uint8_t)c1; c[1] = (uint8_t)(c1 >> 8);
            c[2] = (uint8_t)c0; c[3] = (uint8_t)(c0 >> 8);
        }
        if (three_colour && (rnd() & 7) == 0)
            c[2] = c[0], c[3] = c[1];         /* c0 == c1 counts as three-colour */
    }
    if (fmt == 0x0F && (rnd() & 7) == 0)
        blk[1] = blk[0];                      /* a0 == a1: the six-step branch */
}

static void test_block(void)
{
    static const uint32_t fmts[3] = { 0x0C, 0x0E, 0x0F };
    uint32_t f, n, i, bad = 0, total = 0;
    for (f = 0; f < 3; f++) {
        for (n = 0; n < 50000; n++) {
            uint8_t blk[16];
            uint32_t px[16], want;
            random_block(blk, fmts[f], (int)(n & 1));
            CHECK(d3d8_dxt_decode_block(blk, fmts[f], px), "decode_block refused 0x%02X", fmts[f]);
            for (i = 0; i < 16; i++, total++) {
                d3d8_dxt_decode_texel(blk, fmts[f], i & 3, i >> 2, 4, &want);
                if (px[i] != want && bad++ < 5)
                    printf("  fmt 0x%02X block %u texel %u: 0x%08X, texel decode 0x%08X\n",
                           fmts[f], n, i, px[i], want);
            }
        }
    }
    {
        uint32_t px[16];
        CHECK(!d3d8_dxt_decode_block(s_mem, 0x06, px), "decode_block took a non-DXT format");
    }
    printf("block: %u texels, %u differ from d3d8_dxt_decode_texel\n", total, bad);
    CHECK(bad == 0, "%u block texels differ", bad);
}

static void put_vertex(uint32_t n, float x, float y, float u, float v)
{
    float p[3] = { x, y, 0.0f }, t[2] = { u, v };
    uint32_t white = 0xFFFFFFFFu;
    memcpy(s_mem + POS_AT + 12u * n, p, 12);
    memcpy(s_mem + UV_AT + 8u * n, t, 8);
    memcpy(s_mem + DIFF_AT + 4u * n, &white, 4);
}

/* The W x H surface at `surf`, covered by a quad textured (u0, v0) at the
 * top left to (u1, v1) at the bottom right. */
static void draw(uint32_t surf, float u0, float v0, float u1, float v1)
{
    memset(s_mem + surf, 0, W * H * 4);
    m(0x0210, surf);                               /* SET_SURFACE_COLOR_OFFSET */
    put_vertex(0, 0, 0, u0, v0);
    put_vertex(1, W, 0, u1, v0);
    put_vertex(2, W, H, u1, v1);
    put_vertex(3, 0, 0, u0, v0);
    put_vertex(4, W, H, u1, v1);
    put_vertex(5, 0, H, u0, v1);
    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    m(0x1810, (6u - 1u) << 24);                    /* DRAW_ARRAYS: 6 from 0 */
    m(0x17FC, 0);
}

static uint32_t pixel(uint32_t surf, int x, int y)
{
    uint32_t p;
    memcpy(&p, s_mem + surf + 4u * (uint32_t)(y * W + x), 4);
    return p;
}

/* FORMAT for a DXT texture of 2^lw x 2^lh, one level. */
static uint32_t dxt_format(uint32_t fmt, uint32_t lw, uint32_t lh, int border_colour)
{
    return (fmt << 8) | (1u << 16) | (lw << 20) | (lh << 24)
         | (border_colour ? 1u << 3 : 0u);
}

static void test_tent(void)
{
    static const struct { uint32_t at, fmt, lw, lh; const char *name; } tex[2] = {
        { TEXA_AT, 0x0C, 4, 4, "DXT1 16x16" },
        { TEXB_AT, 0x0F, 3, 5, "DXT5 8x32" },
    };
    static const struct { uint32_t u, v; const char *name; } addr[4] = {
        { 1, 1, "wrap" }, { 2, 2, "mirror" }, { 3, 3, "clamp" }, { 1, 2, "wrap/mirror" },
    };
    static const struct { float u0, v0, u1, v1; const char *name; } win[3] = {
        { -0.30f,  0.20f, 0.45f,  0.90f, "magnified" },
        { -1.37f, -0.81f, 2.61f,  1.93f, "minified"  },
        {  0.93f,  1.12f, -0.18f, -0.07f, "flipped"  },
    };
    uint32_t t, a, w, i, n = 0, compared = 0;

    for (t = 0; t < 2; t++) {
        uint32_t blocks = ((1u << tex[t].lw) / 4) * ((1u << tex[t].lh) / 4);
        uint32_t bytes = d3d8_format_dxt_block_bytes(tex[t].fmt);
        for (i = 0; i < blocks; i++)
            random_block(s_mem + tex[t].at + i * bytes, tex[t].fmt, (int)(i & 1));
    }
    m(0x1B14, 0x02020000u);                        /* FILTER: min and mag tent */
    m(0x1B24, 0xFF00FF00u);                        /* BORDER_COLOR: never read here */
    for (t = 0; t < 2; t++)
        for (a = 0; a < 4; a++)
            for (w = 0; w < 3; w++) {
                uint32_t distinct = 0, x, y, last = 0, covered = 1, diff = 0;
                m(0x1B00, tex[t].at);              /* TEXTURE_OFFSET */
                m(0x1B08, addr[a].u | (addr[a].v << 8));
                m(0x1B04, dxt_format(tex[t].fmt, tex[t].lw, tex[t].lh, 0));
                draw(SURF1_AT, win[w].u0, win[w].v0, win[w].u1, win[w].v1);
                m(0x1B04, dxt_format(tex[t].fmt, tex[t].lw, tex[t].lh, 1));
                draw(SURF2_AT, win[w].u0, win[w].v0, win[w].u1, win[w].v1);
                for (y = 0; y < H; y++)
                    for (x = 0; x < W; x++) {
                        uint32_t p = pixel(SURF1_AT, (int)x, (int)y);
                        if (p != pixel(SURF2_AT, (int)x, (int)y))
                            diff++;
                        if ((p >> 24) != 0xFF)
                            covered = 0;
                        if (p != last)
                            distinct++;
                        last = p;
                    }
                n++;
                compared += W * H;
                CHECK(diff == 0, "%s %s %s: %u pixels differ between the DXT fast path and sample_tex",
                      tex[t].name, addr[a].name, win[w].name, diff);
                /* Not vacuous: the quad covered the surface with a real image. */
                CHECK(covered && distinct > W * H / 8, "%s %s %s: covered %d, %u colour changes",
                      tex[t].name, addr[a].name, win[w].name, covered, distinct);
            }
    m(0x1B14, 0);                                  /* FILTER back to nearest */
    printf("tent: %u quads, %u pixels compared\n", n, compared);
}

/* The executor's wrap and mirror before the power-of-two path. */
static uint32_t ref_wrap(int32_t c, int32_t n, uint32_t mode)
{
    if (mode == 1)
        return (uint32_t)(((c % n) + n) % n);
    {
        int32_t mm = ((c % (2 * n)) + 2 * n) % (2 * n);
        return (uint32_t)(mm < n ? mm : 2 * n - 1 - mm);
    }
}

static void test_wrap(void)
{
    static const uint32_t widths[2] = { 4, 6 };
    uint32_t wi, mu, mv, x, y, bad = 0, total = 0;

    for (wi = 0; wi < 2; wi++) {
        uint32_t tw = widths[wi];
        for (y = 0; y < 4; y++)
            for (x = 0; x < tw; x++) {
                uint32_t c = 0xFF000000u | (x << 20) | (y << 12) | 0x5Au;
                memcpy(s_mem + TEXC_AT + 4u * (y * tw + x), &c, 4);
            }
        m(0x1B00, TEXC_AT);
        m(0x1B04, (0x12u << 8) | (1u << 16));      /* LIN_A8R8G8B8, one level */
        m(0x1B10, (tw * 4) << 16);                 /* CONTROL1: pitch */
        m(0x1B1C, (tw << 16) | 4u);                /* IMAGE_RECT: tw x 4 */
        for (mu = 1; mu <= 2; mu++)
            for (mv = 1; mv <= 2; mv++) {
                m(0x1B08, mu | (mv << 8));
                /* Texel coordinates -8..8 over 64 pixels: a quarter texel a
                 * pixel, so every pixel centre is well inside one texel. */
                draw(SURF1_AT, -8.0f, -8.0f, 8.0f, 8.0f);
                for (y = 0; y < H; y++)
                    for (x = 0; x < W; x++, total++) {
                        int32_t tu = (int32_t)(x / 4) - 8, tv = (int32_t)(y / 4) - 8;
                        uint32_t ex = ref_wrap(tu, (int32_t)tw, mu), ey = ref_wrap(tv, 4, mv);
                        uint32_t want = 0xFF000000u | (ex << 20) | (ey << 12) | 0x5Au;
                        uint32_t got = pixel(SURF1_AT, (int)x, (int)y);
                        if (got != want && bad++ < 5)
                            printf("  %ux4 modes %u/%u pixel (%u,%u): 0x%08X, want 0x%08X\n",
                                   tw, mu, mv, x, y, got, want);
                    }
            }
    }
    printf("wrap: %u pixels, %u wrong\n", total, bad);
    CHECK(bad == 0, "%u wrapped or mirrored texels wrong", bad);
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    int i;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=1");
#else
    setenv("RECOMP_RASTER_THREADS", "1", 1);
#endif

    test_block();

    m(0x0208, 0x0008);                           /* SET_SURFACE_FORMAT: A8R8G8B8, no AA */
    m(0x0200, (uint32_t)W << 16);                /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);                /* CLIP_VERTICAL */
    m(0x020C, W * 4);                            /* SET_SURFACE_PITCH */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * (uint32_t)i, I[i]);      /* composite: positions are pixels */
    m(0x1E60, 0);                                /* COMBINER_CONTROL: no general stages */
    m(0x1E70, 1);                                /* stage 0: 2D texture */
    m(0x0288, 8u);                               /* final: D = T0 */
    m(0x028C, 0x20u << 8);                       /* final alpha: 1 */
    m(0x1E94, 0);                                /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));       /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));        /* attr 3: D3DCOLOR */
    m(0x1744, UV_AT);   m(0x1784, 2 | (2 << 4) | (8 << 8));        /* attr 9: float2 */

    test_tent();
    test_wrap();

    printf("%s\n", s_fail ? "FAIL" : "PASS");
    return s_fail ? 1 : 0;
}
