/* Bump environment map stages on the software rasteriser.
 *
 * Stage programs BUMPENVMAP (6) and BUMPENVMAP_LUMINANCE (7) read the stage
 * before's texel as a signed (du, dv) -- its blue and green bytes, as V8U8
 * and X8L8V8U8 lay them out -- and move this stage's coordinates by the
 * stage's 2x2 matrix (SET_TEXTURE_SET_BUMP_ENV_MAT, 0x1B28) times it. Mode 7
 * then scales the colour by SET_TEXTURE_SET_BUMP_ENV_SCALE (0x1B38) * L +
 * _OFFSET (0x1B3C), L the stage before's red byte. Water and heat haze are
 * drawn this way; JSRF draws its boost blur through a mode-6 stage.
 *
 * Stage 1 is a ramp, red = 16 x + 8 at texel x; stage 0 is a flat bump map.
 *   - du = +1, m00 = 4: pixel x reads texel x + 4;
 *   - dv = -1, m10 = -2: the matrix's second row also moves u, by +2;
 *   - the offset is in the coordinates' own units: texels for these linear
 *     ramps, normalised for a swizzled one (m00 = 0.25 is 4 of its 16);
 *   - mode 7, no offset, L = 255, SCALE 0.5, OFFSET 0: half the ramp, alpha
 *     too; SCALE 1.5 is not clamped to 1 (xemu psh.c; D3D's texbeml).
 *
 * Before, both modes read zero and the stage drew black. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "d3d/d3d8_swizzle.h"

#define W 16
#define H 4
#define COLOR_AT  0x10000u
#define BUMP_AT   0x20000u
#define RAMP_AT   0x30000u
#define POS_AT    0x40000u
#define TC_AT     0x41000u
#define DIFF_AT   0x42000u
#define TC1_AT    0x43000u
#define SWZ_AT    0x44000u
#define MEM_BYTES 0x50000u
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

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Stage `st` reads the 16x4 LIN_A8R8G8B8 image at `at`, nearest, clamped;
 * linear textures are addressed in texels. */
static void texture(int st, uint32_t at)
{
    uint32_t b = 0x40u * (uint32_t)st;
    m(0x1B00 + b, at);                             /* TEXTURE_OFFSET */
    m(0x1B04 + b, (0x12u << 8) | (1u << 16));      /* FORMAT: LIN_A8R8G8B8 */
    m(0x1B08 + b, 3u | (3u << 8));                 /* ADDRESS: clamp */
    m(0x1B10 + b, (W * 4u) << 16);                 /* CONTROL1: pitch */
    m(0x1B14 + b, (1u << 24) | (1u << 16));        /* FILTER: nearest */
    m(0x1B1C + b, ((uint32_t)W << 16) | H);        /* IMAGE_RECT */
}

/* Stage `st` reads the 16x4 swizzled A8R8G8B8 image at `at`, nearest,
 * clamped; swizzled textures are addressed 0..1. */
static void texture_swizzled(int st, uint32_t at)
{
    uint32_t b = 0x40u * (uint32_t)st;
    m(0x1B00 + b, at);                             /* TEXTURE_OFFSET */
    m(0x1B04 + b, (0x06u << 8) | (1u << 16)        /* FORMAT: A8R8G8B8, */
                | (4u << 20) | (2u << 24));        /* 2^4 x 2^2 */
    m(0x1B08 + b, 3u | (3u << 8));                 /* ADDRESS: clamp */
    m(0x1B14 + b, (1u << 24) | (1u << 16));        /* FILTER: nearest */
}

/* Stage 1's bump environment: matrix m00 m01 m10 m11, scale, offset. */
static void bump(float m00, float m01, float m10, float m11, float scale, float offset)
{
    mf(0x1B28 + 0x40, m00); mf(0x1B2C + 0x40, m01);
    mf(0x1B30 + 0x40, m10); mf(0x1B34 + 0x40, m11);
    mf(0x1B38 + 0x40, scale); mf(0x1B3C + 0x40, offset);
}

/* Every texel of the bump map the same X8L8V8U8 word: L in red, V in green,
 * U in blue. */
static void bump_map(uint32_t word)
{
    uint32_t i;
    for (i = 0; i < W * H; i++)
        memcpy(s_mem + BUMP_AT + 4u * i, &word, 4);
}

/* Stage 0 reads the 16x4 16-bit image at BUMP_AT in `fmt`, every texel `word`. */
static void bump_map16(uint32_t fmt, uint16_t word)
{
    uint32_t i;
    for (i = 0; i < W * H; i++)
        memcpy(s_mem + BUMP_AT + 2u * i, &word, 2);
    m(0x1B04, (fmt << 8) | (1u << 16));           /* FORMAT */
    m(0x1B10, (W * 2u) << 16);                     /* CONTROL1: pitch */
}

/* A full-surface quad; stage 0's coordinates are the pixel's, stage 1's the
 * pixel's times (su, sv). */
static void draw_scaled(uint32_t stage_program, float su, float sv)
{
    const float c[6][2] = { {0, 0}, {W, 0}, {W, H}, {0, 0}, {W, H}, {0, H} };
    uint32_t i, white = 0xFFFFFFFFu;

    memset(s_mem + COLOR_AT, 0x80, 4u * W * H);
    m(0x1E70, stage_program);                      /* SHADER_STAGE_PROGRAM */
    for (i = 0; i < 6; i++) {
        float p[3] = { c[i][0], c[i][1], 0.0f }, t[2] = { c[i][0], c[i][1] };
        float t1[2] = { c[i][0] * su, c[i][1] * sv };
        memcpy(s_mem + POS_AT + 12u * i, p, 12);
        memcpy(s_mem + TC_AT + 8u * i, t, 8);
        memcpy(s_mem + TC1_AT + 8u * i, t1, 8);
        memcpy(s_mem + DIFF_AT + 4u * i, &white, 4);
    }
    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    m(0x1810, 5u << 24);                           /* DRAW_ARRAYS: 6 from 0 */
    m(0x17FC, 0);
}

static void draw(uint32_t stage_program) { draw_scaled(stage_program, 1.0f, 1.0f); }

static int red(int x, int y)
{
    uint32_t p;
    memcpy(&p, s_mem + COLOR_AT + 4u * (uint32_t)(y * W + x), 4);
    return (int)((p >> 16) & 0xFFu);
}

static int alpha(int x, int y)
{
    uint32_t p;
    memcpy(&p, s_mem + COLOR_AT + 4u * (uint32_t)(y * W + x), 4);
    return (int)(p >> 24);
}

static int ramp(int x) { return 16 * (x < W - 1 ? x : W - 1) + 8; }

static void expect(const char *what, int shift, float gain)
{
    int x, y;
    printf("%s: x=0 %d x=5 %d x=15 %d\n", what, red(0, 1), red(5, 1), red(15, 1));
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            int want = (int)(ramp(x + shift) * gain + 0.5f), got = red(x, y);
            want = want > 255 ? 255 : want;
            CHECK(got >= want - 1 && got <= want + 1, "%s (%d,%d) red %d, want %d",
                  what, x, y, got, want);
        }
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t x, y;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=1");
#else
    setenv("RECOMP_RASTER_THREADS", "1", 1);
#endif

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t word = 0xFF000000u | ((uint32_t)ramp((int)x) << 16);
            memcpy(s_mem + RAMP_AT + 4u * (y * W + x), &word, 4);
            memcpy(s_mem + SWZ_AT + 4u * swizzle_offset(x, y, W, H), &word, 4);
        }

    m(0x0208, 0x0008);                             /* SURFACE_FORMAT: A8R8G8B8 */
    m(0x0200, (uint32_t)W << 16);                  /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);                  /* CLIP_VERTICAL */
    m(0x020C, W * 4u);                             /* SURFACE_PITCH */
    m(0x0210, COLOR_AT);                           /* SURFACE_COLOR_OFFSET */
    m(0x0358, 0x01010101u);                        /* COLOR_MASK: all */
    for (x = 0; x < 16; x++)
        mf(0x0680 + 4 * x, I[x]);                  /* composite: positions are pixels */
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));       /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));        /* attr 3: D3DCOLOR */
    m(0x1744, TC_AT);   m(0x1784, 2 | (2 << 4) | (8 << 8));        /* attr 9: float2 */
    m(0x1748, TC1_AT);  m(0x1788, 2 | (2 << 4) | (8 << 8));        /* attr 10: float2 */
    m(0x1E60, 0);                                  /* COMBINER_CONTROL: no general stages */
    m(0x0288, 9u);                                 /* final: D = T1 */
    m(0x028C, 0x19u << 8);                         /* final alpha: T1.a */
    texture(0, BUMP_AT);
    texture(1, RAMP_AT);

    /* The ramp read straight (stage 1 2D projective): the setup is sound. */
    draw(1u | (1u << 5));
    expect("plain", 0, 1.0f);

    bump_map(0x0000007Fu);                         /* du = +1, dv = 0 */
    bump(4, 0, 0, 0, 0, 0);
    draw(1u | (6u << 5));
    expect("mode 6 du", 4, 1.0f);

    bump_map(0x00008100u);                         /* du = 0, dv = -1 */
    bump(0, 0, -2, 0, 0, 0);
    draw(1u | (6u << 5));
    expect("mode 6 dv", 2, 1.0f);

    bump_map(0x00FF0000u);                         /* L = 255, no offset */
    bump(0, 0, 0, 0, 0.5f, 0);
    draw(1u | (7u << 5));
    expect("mode 7", 0, 0.5f);
    CHECK(alpha(5, 1) >= 127 && alpha(5, 1) <= 129, "mode 7 alpha %d, want 128",
          alpha(5, 1));

    bump(0, 0, 0, 0, 1.5f, 0);                     /* L * SCALE = 1.5 */
    draw(1u | (7u << 5));
    expect("mode 7 above 1", 0, 1.5f);

    /* The signed 16-bit bump formats decode too (they used to read as white,
     * so the offset was never applied). U = +127 / +15 gives about +1. */
    bump(4, 0, 0, 0, 0, 0);
    bump_map16(0x15, 0x007F);                      /* LIN_V8U8: V = 0, U = +127 */
    draw(1u | (6u << 5));
    expect("V8U8 du", 4, 1.0f);
    bump_map16(0x15, 0x8100);                      /* V = -127, U = 0: no du */
    draw(1u | (6u << 5));
    expect("V8U8 dv only", 0, 1.0f);
    bump_map16(0x18, 0x0000u | (15u << 11));       /* LIN_L6V5U5: U = +15 */
    draw(1u | (6u << 5));
    {
        int got = red(0, 1), want;
        float du = 120.0f / 127.0f;                /* (15 << 3) as a byte */
        want = ramp((int)(4.0f * du + 0.5f));      /* nearest texel: 3.78 -> 4 */
        CHECK(got >= want - 1 && got <= want + 1, "L6V5U5 du red %d, want %d",
              got, want);
    }
    texture(0, BUMP_AT);                           /* back to A8R8G8B8 */

    /* A swizzled ramp: coordinates 0..1, and so is the offset. */
    texture_swizzled(1, SWZ_AT);
    draw_scaled(1u | (1u << 5), 1.0f / W, 1.0f / H);
    expect("swizzled plain", 0, 1.0f);
    bump_map(0x0000007Fu);                         /* du = +1, dv = 0 */
    bump(0.25f, 0, 0, 0, 0, 0);
    draw_scaled(1u | (6u << 5), 1.0f / W, 1.0f / H);
    expect("swizzled mode 6 du", 4, 1.0f);

    /* Stage 2 bumps by stage 0's texel when OTHER_STAGE_INPUT says so (bits
     * 16-17), not by stage 1's, which is flat here: before, it read stage 1. */
    texture(1, COLOR_AT + 0x8000u);                /* stage 1: a flat, zero map */
    memset(s_mem + COLOR_AT + 0x8000u, 0, 4u * W * H);
    texture(2, RAMP_AT);
    m(0x1748 + 4, TC1_AT);  m(0x1788 + 4, 2 | (2 << 4) | (8 << 8)); /* attr 11 */
    mf(0x1B28 + 0x80, 4); mf(0x1B2C + 0x80, 0); mf(0x1B30 + 0x80, 0); mf(0x1B34 + 0x80, 0);
    m(0x0288, 0xAu);                               /* final: D = T2 */
    m(0x028C, 0x1Au << 8);                         /* final alpha: T2.a */
    bump_map(0x0000007Fu);                         /* stage 0: du = +1 */
    m(0x1E78, 0);                                  /* stage 2 input: stage 0 */
    draw(1u | (1u << 5) | (6u << 10));
    expect("stage 2 reads stage 0", 4, 1.0f);
    m(0x1E78, 1u << 16);                           /* stage 2 input: stage 1 (flat) */
    draw(1u | (1u << 5) | (6u << 10));
    expect("stage 2 reads stage 1", 0, 1.0f);

    if (!s_fail)
        printf("nv2a bump env: ok\n");
    return s_fail ? 1 : 0;
}
