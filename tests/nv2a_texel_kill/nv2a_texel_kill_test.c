/* Alpha kill and colour keys on the software rasteriser (RECOMP_TEXEL_KILL=1).
 *
 * What a colour key does is checked against the "Color key" suite of abaire's
 * nxdk_pgraph_tests, as it ran on a console
 * (https://abaire.github.io/nxdk_pgraph_tests_golden_results): mode 1 takes a
 * matching texel's alpha, 2 its colour as well, 3 the whole pixel, also where
 * the final combiner makes the alpha 1 and where no combiner uses the stage; a
 * texture without alpha matches whatever the key's alpha is. Besides that:
 * alpha kill, the depth a dropped pixel must not leave, and a stage without a
 * texture. Run as "off", with RECOMP_TEXEL_KILL=0, nothing is dropped. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 8, H = 8, SURF = 0x10000, ZETA = 0x20000, POS = 0x1000, COL = 0x3000, TC = 0x4000, TEX = 0x30000 };
#define MEM_BYTES 0x40000u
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

static void vertex(int i, float x, float y, float z, uint32_t color)
{
    float p[3];
    p[0] = x; p[1] = y; p[2] = z;
    memcpy(s_mem + POS + 12 * i, p, 12);
    memcpy(s_mem + COL + 4 * i, &color, 4);
}

/* A rectangle of one colour and depth. */
static void rect(float x0, float y0, float x1, float y1, float z, uint32_t color)
{
    vertex(0, x0, y0, z, color); vertex(1, x1, y0, z, color);
    vertex(2, x1, y1, z, color); vertex(3, x0, y1, z, color);
    m(0x17FC, 8); m(0x1810, 3u << 24); m(0x17FC, 0);
}

#define BACK 0xFF202020u
#define KEY  0x40112233u
/* One row of texels: in the key, its colour with another alpha, alpha 0, neither. */
static const uint32_t k_texel[4] = { KEY, 0xFF112233u, 0x00445566u, 0xFF778899u };

/* Stage st: 4x4 texels, each row as above. */
static void texture(uint32_t st, uint32_t fmt, uint32_t control, uint32_t key)
{
    uint32_t r = 0x1B00 + 0x40 * st;

    m(r, TEX);
    m(r + 4, 1u | 2u << 4 | fmt << 8 | 1u << 16);
    m(r + 8, 0x0303);                              /* clamp */
    m(r + 0xC, 1u << 30 | 0xFFFu << 6 | control);
    m(r + 0x10, 16u << 16);
    m(r + 0x14, 1u << 24 | 1u << 16);              /* nearest */
    m(r + 0x1C, 4u << 16 | 4u);
    m(0x0AE0 + 4 * st, key);
}

/* Final combiner: the colour of stage 0, its alpha or 1. */
static void combiner(int opaque)
{
    m(0x1E60, 0);
    m(0x0288, 8u); m(0x028C, opaque ? 0x20u << 8 : 0x18u << 8);
}

/* Draws the texture over the picture, 2 pixels a texel, and holds the middle row
 * against want[]. */
static void check(const char *what, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint32_t want[4], x, v;

    want[0] = a; want[1] = b; want[2] = c; want[3] = d;
    m(0x1D90, BACK); m(0x1D94, 0xF3);
    rect(0, 0, W, H, 1000, 0xFFFFFFFFu);
    for (x = 0; x < W; x++) {
        memcpy(&v, s_mem + SURF + 4 * (4 * W + x), 4);
        CHECK(v == want[x / 2], "%s: pixel %u is %08X, want %08X", what, x, v, want[x / 2]);
    }
}

int main(int argc, char **argv)
{
    static const float uv[4][4] = { { 0, 0, 0, 1 }, { 4, 0, 0, 1 }, { 4, 4, 0, 1 }, { 0, 4, 0, 1 } };
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    int off = argc > 1 && !strcmp(argv[1], "off");
    uint32_t i, v;

    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
    m(0x0210, SURF); m(0x0214, ZETA);
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);                  /* composite: positions are pixels */
    m(0x1720, POS); m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, COL); m(0x176C, 0 | (4 << 4) | (4 << 8));
    for (i = 0; i < 2; i++) {
        m(0x1744 + 4 * i, TC);                     /* attributes 9 and 10: float4 */
        m(0x1784 + 4 * i, 2 | (4 << 4) | (16 << 8));
    }
    memcpy(s_mem + TC, uv, sizeof uv);
    for (i = 0; i < 16; i++)
        memcpy(s_mem + TEX + 4 * i, &k_texel[i % 4], 4);
    m(0x0208, 0x0028); m(0x020C, (W * 4u) << 16 | W * 4u);
    m(0x0358, 0x01010101u);
    m(0x1D8C, 0xFFFFFF00u);
    m(0x1E70, 1);                                  /* stage 0: 2D_PROJECTIVE */
    combiner(0);

    texture(0, 0x12, 0, KEY);                      /* A8R8G8B8, rows */
    check("no mode", KEY, 0xFF112233u, 0x00445566u, 0xFF778899u);
    if (off) {
        texture(0, 0x12, 3 | 4, KEY);
        check("off", KEY, 0xFF112233u, 0x00445566u, 0xFF778899u);
    } else {
        texture(0, 0x12, 1, KEY);
        check("key: alpha", 0x00112233u, 0xFF112233u, 0x00445566u, 0xFF778899u);
        texture(0, 0x12, 2, KEY);
        check("key: colour", 0x00000000u, 0xFF112233u, 0x00445566u, 0xFF778899u);
        texture(0, 0x12, 3, KEY);
        check("key: kill", BACK, 0xFF112233u, 0x00445566u, 0xFF778899u);
        texture(0, 0x12, 4, KEY);
        check("alpha kill", KEY, 0xFF112233u, BACK, 0xFF778899u);
        texture(0, 0x12, 4 | 1, KEY);              /* alpha kill looks at the texture's alpha */
        check("alpha kill and key", 0x00112233u, 0xFF112233u, BACK, 0xFF778899u);
        texture(0, 0x1E, 3, KEY);
        check("no alpha in the texture", BACK, BACK, 0xFF445566u, 0xFF778899u);

        combiner(1);
        texture(0, 0x12, 3, KEY);
        check("kill, alpha 1", BACK, 0xFF112233u, 0xFF445566u, 0xFF778899u);
        texture(0, 0x12, 1, KEY);
        check("alpha, alpha 1", 0xFF112233u, 0xFF112233u, 0xFF445566u, 0xFF778899u);

        /* A dropped pixel has no depth: what is drawn behind it shows. */
        texture(0, 0x12, 3, KEY);
        m(0x030C, 1); m(0x0354, 0x201); m(0x035C, 1);
        check("with depth", BACK, 0xFF112233u, 0xFF445566u, 0xFF778899u);
        texture(0, 0x12, 0, KEY);
        rect(0, 0, W, H, 5000, 0xFFFFFFFFu);
        memcpy(&v, s_mem + SURF + 4 * (4 * W), 4);
        CHECK(v == 0xFF112233u, "a dropped pixel left its depth: %08X", v);

        /* Nor in a pass that writes depth alone, as a shadow map's does. */
        texture(0, 0x12, 4, KEY);
        m(0x1D90, BACK); m(0x1D94, 0xF3); m(0x0358, 0);
        rect(0, 0, W, H, 1000, 0xFFFFFFFFu);
        m(0x0358, 0x01010101u);
        texture(0, 0x12, 0, KEY);
        rect(0, 0, W, H, 5000, 0xFFFFFFFFu);
        memcpy(&v, s_mem + SURF + 4 * (4 * W), 4);
        CHECK(v == BACK, "depth alone, a pixel that stays: %08X", v);
        memcpy(&v, s_mem + SURF + 4 * (4 * W + 4), 4);
        CHECK(v == 0xFF445566u, "depth alone, a dropped pixel: %08X", v);
        m(0x030C, 0); m(0x035C, 0);

        /* Stage 1 reads the same texture, no combiner uses it, and it drops. */
        m(0x1E70, 1 | 1 << 5);
        texture(1, 0x12, 3, 0xFF778899u);
        check("unused stage", 0xFF112233u, 0xFF112233u, 0xFF445566u, BACK);
        m(0x1E70, 1);                              /* and off it does not */
        check("stage off", 0xFF112233u, 0xFF112233u, 0xFF445566u, 0xFF778899u);
    }
    if (!s_fail)
        printf("nv2a texel kill%s: ok\n", off ? " off" : "");
    return s_fail ? 1 : 0;
}
