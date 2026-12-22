/* The layout of an inline array: vertices written straight into the
 * pushbuffer, one attribute after the other as their formats say.
 *
 * Each attribute takes its own size rounded up to a dword. The executor used
 * to give every format but D3DCOLOR, float and normalised bytes four bytes a
 * component, so a vertex with signed shorts (three are 6 bytes, 8 with the
 * padding, and it took 12) was read with the wrong stride: too few vertices,
 * and everything after the attribute from the wrong place.
 *
 * Here such an attribute stands between the position and the colour. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nv2a_backend.h"
#include "nv2a_backend_fixture.h"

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
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s (line %d): %s\n", s_what, __LINE__, #c); s_fail = 1; } } while (0)
static int near_(float a, float b) { return fabsf(a - b) < 1e-3f; }

static const char *s_what;
static Nv2aBackendFixture s_be;

/* A triangle: float2 position, `dwords` dwords of the attribute `format`
 * describes, D3DCOLOR diffuse. */
static void triangle(const char *what, uint32_t format, uint32_t dwords)
{
    static const float at[3][2] = { { 10, 20 }, { 110, 20 }, { 10, 220 } };
    static const uint32_t color[3] = { 0xFF102030u, 0xFF405060u, 0xFF708090u };
    int draws = s_be.draws;
    uint32_t i, k;

    s_what = what;
    m(0x1760 + 4 * 2, format);
    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    for (i = 0; i < 3; i++) {
        mf(0x1818, at[i][0]);                      /* INLINE_ARRAY */
        mf(0x1818, at[i][1]);
        for (k = 0; k < dwords; k++)
            m(0x1818, 0x7FFF7FFFu);
        m(0x1818, color[i]);
    }
    m(0x17FC, 0);
    CHECK(s_be.draws == draws + 1 && s_be.count == 3);
    for (i = 0; i < 3; i++) {
        CHECK(near_(s_be.v[i].x, at[i][0]) && near_(s_be.v[i].y, at[i][1]));
        CHECK(s_be.v[i].diffuse == color[i]);
    }
}

int main(void)
{
    uint32_t i;

    nv2a_backend_fixture_init(&s_be);
    nv2a_backend_register(nv2a_backend_fixture_bind(&s_be));

    m(0x0208, 0x0008);                             /* SET_SURFACE_FORMAT: A8R8G8B8 */
    m(0x0200, 640u << 16);
    m(0x0204, 480u << 16);
    m(0x020C, 2560);
    m(0x0210, 0x8000);
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);      /* composite: identity */
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1760, 2 | (2 << 4));                       /* position: float2 */
    m(0x1760 + 4 * 3, 0 | (4 << 4));               /* diffuse: D3DCOLOR */

    triangle("no attribute between", 2, 0);
    triangle("float3",                2 | (3 << 4), 3);
    triangle("one signed short",      1 | (1 << 4), 1);
    triangle("two signed shorts",     1 | (2 << 4), 1);
    triangle("three signed shorts",   1 | (3 << 4), 2);
    triangle("four signed shorts",    1 | (4 << 4), 2);
    triangle("three integer shorts",  5 | (3 << 4), 2);
    triangle("three bytes",           4 | (3 << 4), 1);
    triangle("packed normal",         6 | (1 << 4), 1);

    if (!s_fail)
        printf("nv2a inline array layout: ok\n");
    return s_fail;
}
