/* The 2D engine's copy (NV_CONTEXT_SURFACES_2D on subchannel 3, NV_IMAGE_BLIT
 * on subchannel 2), which is what D3D's CopyRects sends.
 *
 * A title copies its finished scene, draws an effect from the copy and paints
 * the result over the screen: with the copy never made, the effect reads
 * black and the whole scene is gone.
 *
 * Each scene makes a source, copies it and draws the copy as a texture into
 * the surface the flip shows, where it has to be what the scene says. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define W 64
#define H 64
#define PITCH     (W * 4u)
#define SHOW_AT   0x10000u
#define SRC_AT    0x20000u
#define DST_AT    0x30000u
#define POS_AT    0x40000u
#define TC_AT     0x41000u
/* Never drawn into: what a title's CPU writes, and a texture. */
#define CPU_AT    0x50000u
#define TEX_AT    0x60000u
#define MEM_BYTES 0x70000u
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
uint32_t xbox_D3dSemaphoreVa(void) { return 0; }
int xbox_D3dCaughtUpFillEnabled(void) { return 0; }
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

/* ---- what a title sends ------------------------------------------------- */

enum { A8R8G8B8 = 0x0A, R5G6B5 = 0x04 };

static void blit(uint32_t fmt, uint32_t src, uint32_t sp, uint32_t sx, uint32_t sy,
                 uint32_t dst, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    nv2a_pb_exec_method(3, 0x0308, src);           /* SET_OFFSET_SOURCE */
    nv2a_pb_exec_method(3, 0x030C, dst);           /* SET_OFFSET_DESTIN */
    nv2a_pb_exec_method(3, 0x0300, fmt);           /* SET_COLOR_FORMAT */
    nv2a_pb_exec_method(3, 0x0304, dp << 16 | sp); /* SET_PITCH */
    nv2a_pb_exec_method(2, 0x0300, sy << 16 | sx); /* CONTROL_POINT_IN */
    nv2a_pb_exec_method(2, 0x0304, dy << 16 | dx); /* CONTROL_POINT_OUT */
    nv2a_pb_exec_method(2, 0x0308, h << 16 | w);   /* SIZE: does it */
}

static void target(uint32_t at, uint32_t bpp)
{
    m(0x0208, bpp == 2 ? 0x0023 : 0x0028);         /* R5G6B5 or A8R8G8B8, Z24S8 */
    m(0x020C, PITCH << 16 | W * bpp);
    m(0x0210, at);
}

/* A rectangle of one colour, drawn by the GPU. */
static void fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb)
{
    m(0x0200, w << 16 | x);
    m(0x0204, h << 16 | y);
    m(0x1D90, argb);
    m(0x1D94, 0xF0);
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
}

static uint32_t quadrant(uint32_t x, uint32_t y)
{
    return x < 32 ? (y < 32 ? 0xFFFF0000u : 0xFF00FF00u) : (y < 32 ? 0xFF0000FFu : 0xFFFFFFFFu);
}

static void quadrants(uint32_t at, uint32_t bpp)
{
    uint32_t k;
    target(at, bpp);
    for (k = 0; k < 4; k++)
        fill((k & 1) * 32, (k >> 1) * 32, 32, 32, quadrant((k & 1) * 32, (k >> 1) * 32));
}

/* Every pixel its own colour, written by the title's CPU. */
static uint32_t cpu_texel(uint32_t x, uint32_t y) { return 0xFF000000u | x << 18 | y << 10 | 0x55u; }
static void cpu_fill(uint32_t at)
{
    uint32_t x, y;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t c = cpu_texel(x, y);
            memcpy(s_mem + at + y * PITCH + 4 * x, &c, 4);
        }
}

/* The linear texture at `at` over the whole surface at SHOW_AT. */
static void show(uint32_t at, uint32_t bpp)
{
    static const float c[6][2] = { {0, 0}, {W, 0}, {W, H}, {0, 0}, {W, H}, {0, H} };
    uint32_t i;

    for (i = 0; i < 6; i++) {
        float p[4] = { c[i][0], c[i][1], 0, 1 }, t[4] = { c[i][0], c[i][1], 0, 1 };
        memcpy(s_mem + POS_AT + 16 * i, p, 16);
        memcpy(s_mem + TC_AT + 16 * i, t, 16);
    }
    target(SHOW_AT, 4);
    m(0x1B00, at);
    m(0x1B04, (bpp == 2 ? 0x11u : 0x12u) << 8 | 2u << 4 | 1u << 16);
    m(0x1B08, 3u | 3u << 8);
    m(0x1B10, W * bpp << 16);
    m(0x1B14, 1u << 24 | 1u << 16);                /* nearest */
    m(0x1B1C, (uint32_t)W << 16 | H);
    m(0x1B0C, 1u << 30);
    m(0x17FC, 5); m(0x1810, 5u << 24); m(0x17FC, 0);
    m(0x1B0C, 0);
}

static uint32_t shown(uint32_t x, uint32_t y)
{
    uint32_t v;
    memcpy(&v, s_mem + SHOW_AT + y * PITCH + 4 * x, 4);
    return v & 0xFFFFFFu;
}

static void state(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t k;

    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
    m(0x0358, 0x01010101u);
    mf(0x0394, 0); mf(0x0398, 16777215.0f);
    for (k = 0; k < 16; k++) {
        mf(0x0480 + 4 * k, I[k]);
        mf(0x0680 + 4 * k, I[k]);
    }
    m(0x1720, POS_AT); m(0x1760, 2 | (4 << 4) | (16 << 8));
    m(0x1744, TC_AT);  m(0x1784, 2 | (4 << 4) | (16 << 8));
    m(0x0288, 0x08u);                              /* final: D = texture 0 */
    m(0x028C, 0x18u << 8);
    m(0x1E60, 0);
    m(0x1E70, 1);                                  /* stage 0: 2D */
}

/* ---- the scenes ---------------------------------------------------------- */

enum { WHOLE, PART, CPU_SOURCE, AFTER_READ, TO_TARGET, OVERLAP, BITS16, TWICE, NOT_MEMORY, SCENES };
static const char *const k_name[SCENES] = {
    "a drawn surface, copied whole", "a part, to another place", "a source the CPU wrote",
    "a copy over a texture read before in the frame", "a copy over a drawn surface",
    "a copy inside one surface, over itself", "16 bits a pixel", "a copy made again each frame",
    "a copy from and to no memory" };

static uint32_t want(int n, uint32_t x, uint32_t y)
{
    switch (n) {
    case PART:                                     /* (24,24) 16x16 to (8,40) */
        return x >= 8 && x < 24 && y >= 40 && y < 56 ? quadrant(x + 16, y - 16) : 0xFF404040u;
    case CPU_SOURCE: case AFTER_READ:
        return cpu_texel(x, y);
    case TO_TARGET:                                /* the right half only */
        return x >= 32 ? cpu_texel(x, y) : 0xFF404040u;
    case OVERLAP:                                  /* rows 0..47 eight down, four right */
        return y >= 8 && y < 56 && x >= 4 ? cpu_texel(x - 4, y - 8) : cpu_texel(x, y);
    case TWICE:
        return 0xFF00FFFFu;
    default:
        return quadrant(x, y);
    }
}

static void scene(int n)
{
    uint32_t bpp = n == BITS16 ? 2 : 4;
    uint32_t at = DST_AT;

    memset(s_mem, 0, sizeof s_mem);
    switch (n) {
    case WHOLE: case BITS16:
        quadrants(SRC_AT, bpp);
        blit(bpp == 2 ? R5G6B5 : A8R8G8B8, SRC_AT, W * bpp, 0, 0, DST_AT, W * bpp, 0, 0, W, H);
        target(SRC_AT, bpp);
        fill(0, 0, W, H, 0xFF123456u);             /* the copy is not the source */
        break;
    case PART:
        quadrants(SRC_AT, 4);
        target(DST_AT, 4);
        fill(0, 0, W, H, 0xFF404040u);
        blit(A8R8G8B8, SRC_AT, PITCH, 24, 24, DST_AT, PITCH, 8, 40, 16, 16);
        break;
    case CPU_SOURCE:
        cpu_fill(CPU_AT);
        blit(A8R8G8B8, CPU_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
        break;
    case AFTER_READ:
        at = TEX_AT;
        show(at, 4);
        cpu_fill(CPU_AT);
        blit(A8R8G8B8, CPU_AT, PITCH, 0, 0, at, PITCH, 0, 0, W, H);
        break;
    case TO_TARGET:
        target(DST_AT, 4);
        fill(0, 0, W, H, 0xFF404040u);
        cpu_fill(CPU_AT);
        blit(A8R8G8B8, CPU_AT, PITCH, 32, 0, DST_AT, PITCH, 32, 0, 32, H);
        break;
    case OVERLAP:
        at = CPU_AT;
        cpu_fill(at);
        blit(A8R8G8B8, at, PITCH, 0, 0, at, PITCH, 4, 8, W - 4, 48);
        break;
    case TWICE:
        quadrants(SRC_AT, 4);
        blit(A8R8G8B8, SRC_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
        show(DST_AT, 4);
        m(0x0130, 0);
        target(SRC_AT, 4);
        fill(0, 0, W, H, 0xFF00FFFFu);
        blit(A8R8G8B8, SRC_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
        break;
    case NOT_MEMORY:                               /* must not touch anything */
        quadrants(SRC_AT, 4);
        blit(A8R8G8B8, SRC_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
        blit(A8R8G8B8, SRC_AT, PITCH, 0, 0, 0xC0000000u, PITCH, 0, 0, W, H);
        blit(A8R8G8B8, 0xC0000000u, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
        blit(0x3F, SRC_AT, PITCH, 0, 0, DST_AT, PITCH, 32, 32, 8, 8);
        blit(A8R8G8B8, SRC_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, 0, 0);
        break;
    }
    show(at, bpp);
    m(0x0130, 0);                                  /* FLIP_STALL: into guest memory */
}

static void run(void)
{
    int n;
    uint32_t x, y;

    for (n = 0; n < SCENES; n++) {
        uint32_t bad = 0;
        scene(n);
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++)
                if (shown(x, y) != (want(n, x, y) & 0xFFFFFFu) && !bad++)
                    printf("FAIL %s: (%u,%u) is %06X, not %06X\n", k_name[n], x, y,
                           shown(x, y), want(n, x, y) & 0xFFFFFFu);
        s_fail += bad != 0;
    }
}

/* A back end keeps what it drew: present_sync puts it into guest memory, and
 * the copy has to ask for it first. */
static uint32_t s_syncs;
static void sync_source(void)
{
    s_syncs++;
    cpu_fill(CPU_AT);
}

static void with_back_end(void)
{
    static const Nv2aBackend none;
    uint32_t v;

    memset(s_mem, 0, sizeof s_mem);
    nv2a_backend_register_with_present_sync(&none, sync_source);
    blit(A8R8G8B8, CPU_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
    nv2a_backend_register(NULL);
    memcpy(&v, s_mem + DST_AT + 5 * PITCH + 4 * 7, 4);
    if (s_syncs != 1 || v != cpu_texel(7, 5)) {
        printf("FAIL a surface a back end holds: %u syncs, %08X\n", s_syncs, v);
        s_fail++;
    }
}

/* Without the switch no copy is made. */
static void switched_off(void)
{
    uint32_t i, n = 0;

    memset(s_mem, 0, sizeof s_mem);
    cpu_fill(CPU_AT);
    blit(A8R8G8B8, CPU_AT, PITCH, 0, 0, DST_AT, PITCH, 0, 0, W, H);
    for (i = 0; i < H * PITCH; i++)
        n += s_mem[DST_AT + i] != 0;
    if (n) {
        printf("FAIL switched off: %u bytes were copied\n", n);
        s_fail++;
    }
}

int main(int argc, char **argv)
{
    state();
    if (argc > 1 && !strcmp(argv[1], "off")) {
        switched_off();
    } else {
        run();
        with_back_end();
    }
    printf(s_fail ? "%d scene(s) failed\n" : "image blit: ok\n", s_fail);
    return s_fail ? 1 : 0;
}
