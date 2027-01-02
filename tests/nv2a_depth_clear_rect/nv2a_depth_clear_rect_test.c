/* Depth clears of a part of the buffer (RECOMP_DEPTH_CLEAR_RECT=1).
 *
 * Something near is drawn over the whole surface, a part of the depth is
 * cleared, and something further away is drawn: it has to show in that part and
 * nowhere else. With one rectangle inside the surface, one that reaches past the
 * surface clip and the buffer, and on an anti-aliased surface, whose buffer has
 * two pixels for each of the title's. Run as "off", with
 * RECOMP_DEPTH_CLEAR_RECT=0, it shows everywhere, as without the switch. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 64, H = 32, SURF = 0x10000, ZETA = 0x20000, POS = 0x1000, COL = 0x3000 };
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

#define RED  0xFFFF0000u
#define BLUE 0xFF0000FFu

static void clear(uint32_t flags, int x0, int y0, int x1, int y1)      /* far sides included */
{
    m(0x1D98, (uint32_t)x1 << 16 | (uint32_t)x0);
    m(0x1D9C, (uint32_t)y1 << 16 | (uint32_t)y0);
    m(0x1D94, flags);
}

/* The rectangle cleared between the two draws, and what has to be blue: in
 * surface pixels, `across` to one of the title's. */
static void scene(const char *what, int x0, int y0, int x1, int y1, int across, int off)
{
    int x, y, bad = 0;

    clear(0xF3, 0, 0, W - 1, H - 1);
    rect(0, 0, W, H, 1000, RED);
    clear(0x01, x0, y0, x1, y1);
    rect(0, 0, W, H, 5000, BLUE);
    for (y = 0; y < H; y++)
        for (x = 0; x < W * across; x++) {
            int in = off || (x >= x0 * across && x < (x1 + 1) * across && y >= y0 && y <= y1);
            uint32_t v;
            memcpy(&v, s_mem + SURF + 4 * (y * W * across + x), 4);
            if (v != (in ? BLUE : RED) && !bad++)
                CHECK(0, "%s: (%d,%d) is %08X, want %s", what, x, y, v, in ? "blue" : "red");
        }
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

    m(0x0358, 0x01010101u);
    m(0x1D8C, 0xFFFFFF00u); m(0x1D90, 0);          /* clear values: furthest, black */
    m(0x030C, 1); m(0x0354, 0x201); m(0x035C, 1);  /* depth test LESS, writes on */
    m(0x0208, 0x0028); m(0x020C, (W * 4u) << 16 | W * 4u);
    scene("right half", W / 2, 0, W - 1, H - 1, 1, off);
    scene("inside", 3, 5, 20, 9, 1, off);
    scene("one pixel", 7, 7, 7, 7, 1, off);
    scene("past the edges", 40, 10, 0xFFFF, 0xFFFF, 1, off);
    m(0x0208, 0x1028); m(0x020C, (W * 8u) << 16 | W * 8u);     /* two samples across */
    m(0x0214, ZETA + 0x8000);
    scene("anti-aliased", 3, 5, 20, 9, 2, off);
    if (!s_fail)
        printf("nv2a depth clear rect%s: ok\n", off ? " off" : "");
    return s_fail ? 1 : 0;
}
