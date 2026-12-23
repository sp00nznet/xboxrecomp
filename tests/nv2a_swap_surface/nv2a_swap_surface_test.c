/* The frame shown at a flip is the framebuffer the title's swap named.
 *
 * A title may render its scene into a target larger than its back buffer (an
 * anti-aliased one) and draw that into the back buffer before the swap. The
 * larger surface is then an intermediate, and showing it instead of the back
 * buffer gave a black window over a correctly drawn race. When the swap names
 * nothing, or something the frame did not draw into, the biggest surface
 * drawn is shown. A frame that draws more surfaces than the executor keeps
 * still shows the one named. */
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
static uint32_t s_shown_va, s_shown_pitch;
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { s_shown_va = va; s_shown_pitch = pitch; }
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
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

enum { W = 16, H = 16, SMALL = 0x4000, BACK = 0x8000, BACK2 = 0x9000, SCENE = 0xA000 };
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

/* One triangle into a w x H surface of 32-bit pixels. */
static void draw_into(uint32_t surf, uint32_t w)
{
    m(0x0200, w << 16);                         /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);               /* CLIP_VERTICAL */
    m(0x020C, w * 4);                           /* SET_SURFACE_PITCH */
    m(0x0210, surf);                            /* SET_SURFACE_COLOR_OFFSET */
    m(0x17FC, 5);                               /* BEGIN_END: triangles */
    m(0x1810, 2u << 24);                        /* DRAW_ARRAYS: 3 vertices */
    m(0x17FC, 0);
}

/* D3D's Swap: NO_OPERATION with software method 1, the framebuffer's
 * physical address and the interval in its payload; 0 names none. */
static void swap(uint32_t framebuffer)
{
    s_shown_va = s_shown_pitch = 0;
    if (framebuffer)
        m(0x0100, ((framebuffer | 1u) << 5) | 1u);
    m(0x012C, 0);                               /* FLIP_INCREMENT_WRITE */
    m(0x0130, 0);                               /* FLIP_STALL */
}

/* `n` small targets, each its own surface, as cube map faces are. */
static void draw_small_targets(int n)
{
    int i;
    for (i = 0; i < n; i++)
        draw_into(SMALL + 0x100u * (uint32_t)i, 4);     /* 4 x H pixels */
}

static int shown(uint32_t surf, uint32_t pitch)
{
    return (s_shown_va & 0x07FFFFFFu) == surf && s_shown_pitch == pitch;
}

int main(void)
{
    static const float v[3][4] = {
        {  2.0f,  2.0f, 0.5f, 1.0f },
        { 14.0f,  2.0f, 0.5f, 1.0f },
        {  2.0f, 14.0f, 0.5f, 1.0f },
    };
    int i;

    m(0x0208, 0x0008);                          /* SET_SURFACE_FORMAT: A8R8G8B8 */
    for (i = 0; i < 3; i++) {
        putf(0x2000 + 16 * i, v[i][0]);
        putf(0x2004 + 16 * i, v[i][1]);
        putf(0x2008 + 16 * i, v[i][2]);
        putf(0x200C + 16 * i, v[i][3]);
        put32(0x3000 + 4 * i, 0xFF0000FFu);
    }
    m(0x1720, 0x2000); m(0x1760, 2 | (4 << 4) | (16 << 8));      /* v0: float4 */
    m(0x172C, 0x3000); m(0x176C, 0 | (4 << 4) | (4 << 8));       /* v3: D3DCOLOR */
    mov(0, 0, 0, 0);                            /* oPos = v0 */
    mov(1, 3, 3, 1);                            /* oD0 = v3, final */
    m(0x1E94, 2);                               /* TRANSFORM_EXECUTION_MODE: program */

    /* The scene in a wider target, then the back buffer the swap names. */
    draw_into(SCENE, W * 2);
    draw_into(BACK, W);
    swap(BACK);
    CHECK(shown(BACK, W * 4));

    /* The other back buffer; the wider target is drawn last. */
    draw_into(BACK2, W);
    draw_into(SCENE, W * 2);
    swap(BACK2);
    CHECK(shown(BACK2, W * 4));

    /* No framebuffer named: the biggest surface, as before. */
    draw_into(SCENE, W * 2);
    draw_into(BACK, W);
    swap(0);
    CHECK(shown(SCENE, W * 2 * 4));

    /* One this frame did not draw into, though the previous one did. */
    draw_into(SCENE, W * 2);
    swap(BACK);
    CHECK(shown(SCENE, W * 2 * 4));

    /* More targets than are kept (16), the back buffer drawn after them. */
    draw_into(SCENE, W * 2);
    draw_small_targets(16);
    draw_into(BACK, W);
    swap(BACK);
    CHECK(shown(BACK, W * 4));

    /* The frame after that starts with an empty list. */
    draw_into(SCENE, W * 2);
    draw_into(BACK2, W);
    swap(BACK2);
    CHECK(shown(BACK2, W * 4));

    /* The back buffer drawn before them. */
    draw_into(BACK, W);
    draw_into(SCENE, W * 2);
    draw_small_targets(20);
    swap(BACK);
    CHECK(shown(BACK, W * 4));

    /* As many, and no framebuffer named: still the biggest surface. */
    draw_into(SCENE, W * 2);
    draw_small_targets(20);
    draw_into(BACK, W);
    swap(0);
    CHECK(shown(SCENE, W * 2 * 4));

    if (!s_fail)
        printf("nv2a swap surface: ok\n");
    return s_fail;
}
