/* Volume textures on the software rasteriser (RECOMP_VOLUME_TEXTURES=1): the
 * 3D_PROJECTIVE stage mode on a texture of three dimensions.
 *
 * Every texel of a volume is another colour, and every pixel drawn has to show
 * the texel that the coordinates name: swizzled with sides of three lengths,
 * 16 and 32 bits, linear, and compressed in VTC order with slices in full and
 * in short groups; each wrap mode on the third axis, q other than 1, and the
 * blend between two slices. Run as "off", with RECOMP_VOLUME_TEXTURES=0, it
 * checks that the first slice is read whatever the third coordinate. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 32, H = 32, PITCH = W * 4, SURF = 0x10000, ZETA = 0x20000, POS = 0x1000, TC = 0x3000, TEX = 0x40000 };
#define MEM_BYTES 0x80000u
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

enum { WRAP = 1, MIRROR, CLAMP, BORDER };
#define NEAREST (1u << 24 | 1u << 16)
#define LINEAR  (2u << 24 | 2u << 16)
#define BORDER_COLOUR 0xFF8020FFu

static int s_lw, s_lh, s_ld;                       /* log2 of the sides */
static int s_stage;

static uint32_t pixel(int x, int y)
{
    uint32_t v;
    memcpy(&v, s_mem + SURF + y * PITCH + x * 4, 4);
    return v;
}

/* Volume of format fmt and sides 1 << lw, lh, ld, with its bits set by put(). */
static void volume(uint32_t fmt, int lw, int lh, int ld, uint32_t address, uint32_t filter)
{
    uint32_t r = 0x1B00 + 0x40u * (uint32_t)s_stage;

    s_lw = lw; s_lh = lh; s_ld = ld;
    m(r, TEX);                                     /* OFFSET */
    m(r + 4, 1u | 8u | 3u << 4 | fmt << 8 | 1u << 16 | (uint32_t)lw << 20
             | (uint32_t)lh << 24 | (uint32_t)ld << 28);
    m(r + 8, address);
    m(r + 0xC, 1u << 30 | 0xFFFu << 6);            /* CONTROL0: enabled */
    m(r + 0x10, (uint32_t)(4 << lw) << 16);        /* CONTROL1: a linear one's pitch */
    m(r + 0x14, filter);
    m(r + 0x1C, (uint32_t)(1 << lw) << 16 | (uint32_t)(1 << lh));
    m(r + 0x24, BORDER_COLOUR);
    m(0x1E70, 2u << (5 * s_stage));                /* 3D_PROJECTIVE */
    m(0x0288, 8u + (uint32_t)s_stage);             /* final combiner: the stage's colour */
}

/* Bits of x, y and z in turn, from the lowest, each as long as it has any. */
static uint32_t swizzled(int x, int y, int z)
{
    uint32_t at = 0;
    int i, n = 0;

    for (i = 0; i < 12; i++) {
        if (i < s_lw) at |= (uint32_t)(x >> i & 1) << n++;
        if (i < s_lh) at |= (uint32_t)(y >> i & 1) << n++;
        if (i < s_ld) at |= (uint32_t)(z >> i & 1) << n++;
    }
    return at;
}

/* A colour of its own for each texel of the largest volume here, 16x16x8. */
static uint32_t argb(int x, int y, int z)
{
    return 0xFF000000u | (uint32_t)(x * 16 + 3) << 16 | (uint32_t)(y * 16 + 5) << 8 | (uint32_t)(z * 32 + 7);
}

/* The quad over the whole picture, its texture coordinates s from s0 to s1 to the
 * right and t from 0 to 1 down, r the same everywhere, all times q. */
static void draw(float s0, float s1, float ss, float tt, float r, float q)
{
    static const float c[4][2] = { {0, 0}, {1, 0}, {1, 1}, {0, 1} };
    int i;

    for (i = 0; i < 4; i++) {
        float p[3] = { c[i][0] * W, c[i][1] * H, 0 };
        float t[4] = { (s0 + (s1 - s0) * c[i][0]) * ss * q, c[i][1] * tt * q, r * q, q };
        memcpy(s_mem + POS + 12 * i, p, 12);
        memcpy(s_mem + TC + 16 * i, t, 16);
    }
    memset(s_mem + SURF, 0, PITCH * H);
    m(0x17FC, 8); m(0x1810, 3u << 24); m(0x17FC, 0);
}

/* Slice z face on: every pixel against want(x, y, z). */
static void slice(const char *what, uint32_t (*want)(int, int, int), int z, float r, float ss, float tt, float q)
{
    int x, y, bad = 0;

    draw(0, 1, ss, tt, r, q);
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t w = z < 0 ? BORDER_COLOUR : want((x << s_lw) / W, (y << s_lh) / H, z);
            if (pixel(x, y) != w && !bad++)
                CHECK(0, "%s, slice %d, r %g, stage %d: (%d,%d) is %08X, want %08X",
                      what, z, r, s_stage, x, y, pixel(x, y), w);
        }
}

static void every_slice(const char *what, uint32_t (*want)(int, int, int))
{
    int z;
    for (z = 0; z < 1 << s_ld; z++)
        slice(what, want, z, ((float)z + 0.5f) / (float)(1 << s_ld), 1, 1, 1);
}

/* ---- swizzled and linear ---------------------------------------------------- */

static void fill32(int linear)
{
    int x, y, z;
    for (z = 0; z < 1 << s_ld; z++)
        for (y = 0; y < 1 << s_lh; y++)
            for (x = 0; x < 1 << s_lw; x++) {
                uint32_t v = argb(x, y, z);
                uint32_t at = linear ? (uint32_t)((((z << s_lh) + y) << s_lw) + x) : swizzled(x, y, z);
                memcpy(s_mem + TEX + 4 * at, &v, 4);
            }
}

/* R5G6B5: the texel's place as its bits, and what those bits say in 8 bits each. */
static uint32_t rgb565(int x, int y, int z)
{
    uint32_t r = (uint32_t)x, g = (uint32_t)y, b = (uint32_t)z;
    return 0xFF000000u | (r * 255 / 31) << 16 | (g * 255 / 63) << 8 | (b * 255 / 31);
}

static void fill16(void)
{
    int x, y, z;
    for (z = 0; z < 1 << s_ld; z++)
        for (y = 0; y < 1 << s_lh; y++)
            for (x = 0; x < 1 << s_lw; x++) {
                uint16_t v = (uint16_t)(x << 11 | y << 5 | z);
                memcpy(s_mem + TEX + 2 * swizzled(x, y, z), &v, 2);
            }
}

/* ---- DXT1, in VTC order ------------------------------------------------------- */

static uint32_t of_block(int x, int y, int z) { return rgb565(1 + x / 4, 2 + y / 4, 4 + z); }

/* Blocks of one colour: for each group of up to four slices the rows of blocks,
 * in each row the blocks, and of each block one after the other its slices. */
static void fill_dxt1(void)
{
    int first, by, bx, s, d = 1 << s_ld;
    uint8_t *p = s_mem + TEX;

    for (first = 0; first < d; first += 4)
        for (by = 0; by < (1 << s_lh) / 4; by++)
            for (bx = 0; bx < (1 << s_lw) / 4; bx++)
                for (s = first; s < first + 4 && s < d; s++, p += 8) {
                    uint16_t c = (uint16_t)((1 + bx) << 11 | (2 + by) << 5 | (4 + s));
                    memset(p, 0, 8);
                    memcpy(p, &c, 2);
                }
}

/* ---- */

static void third_axis(void)
{
    static const struct { int mode; int at[6]; } k[] = {    /* slices for r = -3/8 .. 7/8 step 1/4 */
        { WRAP,   { 2, 3, 0, 1, 2, 3 } }, { MIRROR, { 1, 0, 0, 1, 2, 3 } },
        { CLAMP,  { 0, 0, 0, 1, 2, 3 } }, { BORDER, { -1, -1, 0, 1, 2, 3 } },
    };
    int i, j;

    for (i = 0; i < 4; i++) {
        volume(0x06, 3, 3, 2, WRAP | WRAP << 8 | (uint32_t)k[i].mode << 16, NEAREST);
        fill32(0);
        for (j = 0; j < 6; j++) {
            slice("wrap mode", argb, k[i].at[j], -0.375f + 0.25f * (float)j, 1, 1, 1);
            slice("wrap mode", argb, k[i].at[j], -0.375f + 0.25f * (float)j, 1, 1, 4);
        }
    }
}

/* Between the middles of two slices each weighs as near as it is. */
static void blend(void)
{
    static const struct { float r; int blue; } k[] = {
        { 0.125f, 7 }, { 0.1875f, 15 }, { 0.25f, 23 }, { 0.625f, 71 }, { 0, 7 }, { 1, 103 },
    };
    unsigned i;

    volume(0x06, 3, 3, 2, CLAMP | CLAMP << 8 | CLAMP << 16, LINEAR);
    fill32(0);
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        uint32_t v;
        int want = k[i].blue;
        draw(0, 1, 1, 1, k[i].r, 1);
        v = pixel(0, 0);                           /* the corner: texel (0,0) alone */
        CHECK((v >> 8) == 0xFF0305u && abs((int)(v & 0xFF) - want) <= 1,
              "blend at r %g: %08X, want blue %d", k[i].r, v, want);
    }
}

int main(int argc, char **argv)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const uint32_t wrap = WRAP | WRAP << 8 | WRAP << 16;
    int off = argc > 1 && !strcmp(argv[1], "off");
    uint32_t i;

    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
    m(0x1D98, (W - 1) << 16); m(0x1D9C, (H - 1) << 16);
    m(0x0208, 0x0028); m(0x020C, (uint32_t)PITCH << 16 | PITCH);
    m(0x0210, SURF); m(0x0214, ZETA);
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);                  /* composite: positions are pixels */
    m(0x1720, POS); m(0x1760, 2 | (3 << 4) | (12 << 8));
    for (i = 0; i < 4; i++) {
        m(0x1744 + 4 * i, TC);                     /* attributes 9-12: float4 */
        m(0x1784 + 4 * i, 2 | (4 << 4) | (16 << 8));
    }
    m(0x1E60, 0); m(0x028C, 0x20u << 8);           /* no combiner stages; alpha 1 */
    m(0x0358, 0x01010101u);

    if (off) {
        /* A swizzled first slice has its x and y bits apart, so only its first
         * texel is where a two-dimensional texture has it. */
        volume(0x06, 3, 3, 2, wrap, NEAREST);
        fill32(0);
        draw(0, 1, 1, 1, 0.9f, 1);
        CHECK(pixel(0, 0) == argb(0, 0, 0), "off: %08X", pixel(0, 0));
    } else {
        for (s_stage = 0; s_stage < 4; s_stage += 3) {
            volume(0x06, 3, 3, 2, wrap, NEAREST); fill32(0); every_slice("8x8x4", argb);
            volume(0x06, 4, 2, 1, wrap, NEAREST); fill32(0); every_slice("16x4x2", argb);
            volume(0x06, 1, 3, 3, wrap, NEAREST); fill32(0); every_slice("2x8x8", argb);
            volume(0x05, 4, 4, 3, wrap, NEAREST); fill16();  every_slice("R5G6B5 16x16x8", rgb565);
            volume(0x0C, 4, 3, 3, wrap, NEAREST); fill_dxt1(); every_slice("DXT1 16x8x8", of_block);
            volume(0x0C, 3, 3, 1, wrap, NEAREST); fill_dxt1(); every_slice("DXT1 8x8x2", of_block);
            third_axis();
            blend();
        }
        s_stage = 0;                               /* linear: s and t count texels */
        volume(0x12, 3, 2, 2, CLAMP | CLAMP << 8 | CLAMP << 16, NEAREST);
        fill32(1);
        for (i = 0; i < 4; i++)
            slice("linear 8x4x4", argb, (int)i, ((float)i + 0.5f) / 4, 8, 4, 1);
    }
    if (!s_fail)
        printf("nv2a volume textures%s: ok\n", off ? " off" : "");
    return s_fail ? 1 : 0;
}
