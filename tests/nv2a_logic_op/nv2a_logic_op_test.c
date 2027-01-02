/* Logic ops on the software rasteriser (RECOMP_LOGIC_OP=1).
 *
 * All sixteen against a console: the colours are those the "Logic op" suite of
 * abaire's nxdk_pgraph_tests lists for real hardware, source 0xF0CCAA over five
 * destinations, and its "BlendPrecedence" and "NoopDepthStencil" pictures
 * (https://abaire.github.io/nxdk_pgraph_tests_golden_results). Then the alpha
 * channel, the colour mask and a 16-bit surface. Run as "off", with
 * RECOMP_LOGIC_OP=0, it checks that they are ignored, as without the switch. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 16, H = 16, SURF = 0x10000, ZETA = 0x20000, POS = 0x1000, COL = 0x3000 };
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

static int s_bpp;

static void surface(int bpp)
{
    s_bpp = bpp;
    m(0x0208, bpp == 4 ? 0x0028 : 0x0023);         /* A8R8G8B8 or R5G6B5, Z24S8 */
    m(0x020C, (W * 4u) << 16 | (uint32_t)(W * bpp));
}

static void fill(uint32_t v)
{
    uint32_t i;
    for (i = 0; i < W * H; i++)
        memcpy(s_mem + SURF + (size_t)s_bpp * i, &v, (size_t)s_bpp);
}

/* (9,5) is off the diagonal: the rasteriser draws the edge two triangles share with
 * both of them, and twice XOR is nothing. */
static uint32_t pixel(void)
{
    uint32_t v = 0;
    memcpy(&v, s_mem + SURF + (size_t)s_bpp * (5 * W + 9), (size_t)s_bpp);
    return v;
}

static void op(uint32_t on, uint32_t which) { m(0x17BC, on); m(0x17C0, which); }
static void blend(uint32_t on) { m(0x0304, on); m(0x0344, 1); m(0x0348, 1); m(0x0350, 0x8006); }

static uint32_t drawn(uint32_t dst, uint32_t src)
{
    fill(dst);
    rect(0, 0, W, H, 0, src);
    return pixel();
}

static void console(void)
{
    static const uint32_t dst[5] = { 0x000000, 0xFFFFFF, 0x3C0F55, 0x9933CC, 0x202020 };
    static const struct { uint32_t op; const char *name; uint32_t want[5]; } k[16] = {
        { 0x1500, "CLEAR", { 0x000000, 0x000000, 0x000000, 0x000000, 0x000000 } },
        { 0x1501, "AND", { 0x000000, 0xF0CCAA, 0x300C00, 0x900088, 0x200020 } },
        { 0x1502, "AND_REVERSE", { 0xF0CCAA, 0x000000, 0xC0C0AA, 0x60CC22, 0xD0CC8A } },
        { 0x1503, "COPY", { 0xF0CCAA, 0xF0CCAA, 0xF0CCAA, 0xF0CCAA, 0xF0CCAA } },
        { 0x1504, "AND_INVERTED", { 0x000000, 0x0F3355, 0x0C0355, 0x093344, 0x002000 } },
        { 0x1505, "NOOP", { 0x000000, 0xFFFFFF, 0x3C0F55, 0x9933CC, 0x202020 } },
        { 0x1506, "XOR", { 0xF0CCAA, 0x0F3355, 0xCCC3FF, 0x69FF66, 0xD0EC8A } },
        { 0x1507, "OR", { 0xF0CCAA, 0xFFFFFF, 0xFCCFFF, 0xF9FFEE, 0xF0ECAA } },
        { 0x1508, "NOR", { 0x0F3355, 0x000000, 0x033000, 0x060011, 0x0F1355 } },
        { 0x1509, "EQUIV", { 0x0F3355, 0xF0CCAA, 0x333C00, 0x960099, 0x2F1375 } },
        { 0x150A, "INVERT", { 0xFFFFFF, 0x000000, 0xC3F0AA, 0x66CC33, 0xDFDFDF } },
        { 0x150B, "OR_REVERSE", { 0xFFFFFF, 0xF0CCAA, 0xF3FCAA, 0xF6CCBB, 0xFFDFFF } },
        { 0x150C, "COPY_INVERTED", { 0x0F3355, 0x0F3355, 0x0F3355, 0x0F3355, 0x0F3355 } },
        { 0x150D, "OR_INVERTED", { 0x0F3355, 0xFFFFFF, 0x3F3F55, 0x9F33DD, 0x2F3375 } },
        { 0x150E, "NAND", { 0xFFFFFF, 0x0F3355, 0xCFF3FF, 0x6FFF77, 0xDFFFDF } },
        { 0x150F, "SET", { 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF } },
    };
    int i, j;

    m(0x0358, 0x00010101u);                        /* as the suite: alpha not written */
    for (i = 0; i < 16; i++)
        for (j = 0; j < 5; j++) {
            uint32_t v;
            op(1, k[i].op);
            v = drawn(0x12000000u | dst[j], 0xFFF0CCAAu);
            CHECK(v == (0x12000000u | k[i].want[j]), "%s over %06X is %08X, want 12%06X",
                  k[i].name, dst[j], v, k[i].want[j]);
        }
    /* Blending alone, the logic op alone, and both: the logic op has its way. */
    op(0, 0x1506); blend(1);
    CHECK((drawn(0x3C0F55, 0xFFF0CCAAu) & 0xFFFFFF) == 0xFFDBFF, "blending: %08X", pixel());
    op(1, 0x1506); blend(0);
    CHECK((drawn(0x3C0F55, 0xFFF0CCAAu) & 0xFFFFFF) == 0xCCC3FF, "XOR: %08X", pixel());
    blend(1);
    CHECK((drawn(0x3C0F55, 0xFFF0CCAAu) & 0xFFFFFF) == 0xCCC3FF, "XOR and blending: %08X", pixel());
    blend(0);
}

static void rest(void)
{
    /* NOOP leaves the colour, and its depth. */
    m(0x0358, 0x01010101u);
    m(0x1D8C, 0xFFFFFF00u); m(0x1D94, 1);
    m(0x030C, 1); m(0x0354, 0x207); m(0x035C, 1);
    op(1, 0x1505);
    fill(0xFF202020u); rect(0, 0, W, H, 1000, 0xFFFF0000u);
    CHECK(pixel() == 0xFF202020u, "NOOP: %08X", pixel());
    op(0, 0x1505); m(0x0354, 0x201);
    rect(0, 0, W, H, 1000, 0xFF0000FFu);
    CHECK(pixel() == 0xFF202020u, "the NOOP left no depth: %08X", pixel());
    m(0x030C, 0); m(0x035C, 0);

    op(1, 0x1506);
    CHECK(drawn(0x0F123456u, 0xF0FFFFFFu) == 0xFFEDCBA9u, "alpha: %08X", pixel());
    m(0x0358, 0x00000100u);                        /* green alone */
    CHECK(drawn(0x0F123456u, 0xF0FFFFFFu) == 0x0F12CB56u, "mask: %08X", pixel());
    m(0x0358, 0x01010101u);
    surface(2);
    CHECK(drawn(0x1234u, 0xFFFFFFFFu) == 0xEDCBu, "16 bits: %04X", pixel());
    op(1, 0x150A);
    CHECK(drawn(0xF00Fu, 0xFF123456u) == 0x0FF0u, "16 bits, INVERT: %04X", pixel());
}

int main(int argc, char **argv)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    int off = argc > 1 && !strcmp(argv[1], "off");
    uint32_t i;

    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
    m(0x0210, SURF); m(0x0214, ZETA);
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);                  /* composite: positions are pixels */
    m(0x1720, POS); m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, COL); m(0x176C, 0 | (4 << 4) | (4 << 8));

    surface(4);
    if (off) {
        m(0x0358, 0x01010101u);
        op(1, 0x1506);
        CHECK(drawn(0xFF3C0F55u, 0xFFF0CCAAu) == 0xFFF0CCAAu, "off: %08X", pixel());
    } else {
        console();
        rest();
    }
    if (!s_fail)
        printf("nv2a logic op%s: ok\n", off ? " off" : "");
    return s_fail ? 1 : 0;
}
