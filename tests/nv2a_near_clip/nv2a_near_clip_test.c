/* A triangle with one corner far behind the eye, clipped at w = NV_CLIP_W.
 *
 * Two corners sit in front of the eye, at the top right of a 16x16 surface;
 * the third is 1e26 behind it, in the direction that carries the triangle
 * down and to the right. Clipped, the triangle keeps its two corners and
 * gains two far off the surface to the lower right, so nothing left of
 * column 12 is drawn.
 *
 * On the edge from the far corner back to a near one, the clip weight t is a
 * hair under 1 and rounds to 1 in floats. a + (b - a) * t then cancels to 0
 * and the new corner lands at the surface's origin: a wedge from (0, 0) to
 * the triangle, drawn across the left of the surface.
 *
 * A stand-in program moves the position and colour straight through; its
 * oPos is in surface units with w, as D3D's programs leave it. No back end is
 * registered, so the executor rasterises into a buffer here. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nv2a_vsh_interp.h"

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
/* #377's software-method trap: off here. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_sync(void);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

enum { W = 16, H = 16, SURF = 0x8000, PITCH = W * 4 };
enum { V = 2 };                                 /* source mux: input */
#define XYZW 0x1B

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

/* mov o[out].xyzw, v[in] */
static void mov(uint32_t slot, uint32_t out, uint32_t in, int final)
{
    uint32_t w[4] = {0};
    w[1] = (1u << 21) | (in << 9) | XYZW;       /* MAC mov, input index */
    w[2] = (uint32_t)V << 26;                   /* A: input */
    w[3] = (0xFu << 12) | (1u << 11) | (out << 3) | (final ? 1u : 0u);
    nv2a_vsh_set_instruction(slot, w);
}

static int drawn(int x, int y)
{
    uint32_t px;
    memcpy(&px, s_mem + SURF + y * PITCH + x * 4, 4);
    return (px & 0x00FFFFFFu) != 0;
}

int main(void)
{
    /* Surface x, y, z and w. The far corner's clip position is
     * (1.6e27, 1.6e27, 5e25, -1e26): behind the eye, down and right. */
    static const float v[3][4] = {
        { 12.0f,   2.0f,  0.5f, 1.0f },
        { 15.0f,   6.0f,  0.5f, 1.0f },
        { -16.0f, -16.0f, -0.5f, -1e26f },
    };
    int i, x, y, left = 0;

    m(0x0208, 0x0008);                          /* SET_SURFACE_FORMAT: A8R8G8B8 */
    m(0x0200, (uint32_t)W << 16);               /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);               /* CLIP_VERTICAL */
    m(0x020C, PITCH);                           /* SET_SURFACE_PITCH */
    m(0x0210, SURF);                            /* SET_SURFACE_COLOR_OFFSET */

    for (i = 0; i < 3; i++) {
        putf(0x2000 + 16 * i, v[i][0]);
        putf(0x2004 + 16 * i, v[i][1]);
        putf(0x2008 + 16 * i, v[i][2]);
        putf(0x200C + 16 * i, v[i][3]);
        put32(0x3000 + 4 * i, 0xFF0000FFu);     /* blue */
    }
    m(0x1720, 0x2000); m(0x1760, 2 | (4 << 4) | (16 << 8));      /* v0: float4 */
    m(0x172C, 0x3000); m(0x176C, 0 | (4 << 4) | (4 << 8));       /* v3: D3DCOLOR */

    mov(0, 0, 0, 0);                            /* oPos = v0 */
    mov(1, 3, 3, 1);                            /* oD0 = v3, final */
    m(0x1E94, 2);                               /* TRANSFORM_EXECUTION_MODE: program */

    memset(s_mem + SURF, 0, PITCH * H);
    m(0x17FC, 5);                               /* BEGIN_END: triangles */
    m(0x1810, 2u << 24);                        /* DRAW_ARRAYS: start 0, 3 vertices */
    m(0x17FC, 0);
    nv2a_pb_exec_sync();                     /* as the pushbuffer walk does */

    for (y = 0; y < H; y++)
        for (x = 0; x < 11; x++)
            left += drawn(x, y);

    /* The triangle is drawn between its two near corners and the far ones. */
    CHECK(drawn(14, 4));
    /* Nothing reaches back to the origin. */
    CHECK(left == 0);
    if (left)
        printf("  %d pixels drawn left of column 11\n", left);

    if (!s_fail)
        printf("nv2a near clip: ok\n");
    return s_fail;
}
