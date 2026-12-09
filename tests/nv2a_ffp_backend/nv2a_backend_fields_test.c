/* What a back end is told about the surface and the texture beyond the
 * basics: a swizzled colour surface's Morton size, the zeta format, and the
 * CLUT of a P8 texture, which nv2a_backend_decode_texture then decodes. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
#define COLOR_AT 0x8000u
#define TEX_AT 0x4000u
#define CLUT_AT 0x4100u
#define COORDS_AT 0x4800u

static uint8_t s_mem[MEM_BYTES];
static int s_fail;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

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
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
/* The software-method trap (RECOMP_PGRAPH_TRAP): never raised here. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }

static void put_float(uint32_t address, float value) { memcpy(s_mem + address, &value, 4); }
static void put_u32(uint32_t address, uint32_t value) { memcpy(s_mem + address, &value, 4); }

static void method_float(uint32_t number, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    method(number, bits);
}

/* A 16x8 surface and one triangle across it, as the contract test sets up. */
static void configure_executor(void)
{
    static const float matrix[16] = {
        8, 0, 0, 8,
        0, -4, 0, 4,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    static const float pos[9] = { -1, -1, 0,  1, -1, 0,  0, 1, 0 };
    unsigned i;

    method(0x0200, 16u << 16);
    method(0x0204, 8u << 16);
    method(0x020C, 64);
    method(0x0210, COLOR_AT);
    for (i = 0; i < 16; i++)
        method_float(0x0680 + 4 * i, matrix[i]);
    method(0x1E94, 0);
    for (i = 0; i < 9; i++)
        put_float(0x2000 + 4 * i, pos[i]);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
}

static void draw_triangle(void)
{
    method(0x17FC, 5);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
}

int main(void)
{
    static const uint32_t clut[4] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0x80FFFFFFu };
    Nv2aBackendFixture fixture;
    Nv2aTexture none;
    uint32_t argb[4];
    unsigned i;

    configure_executor();
    nv2a_backend_fixture_init(&fixture);
    nv2a_backend_register(nv2a_backend_fixture_bind(&fixture));

    /* Pitch surface, Z24S8. */
    method(0x0208, 0x0128);
    draw_triangle();
    CHECK(fixture.draws == 1);
    CHECK(fixture.surf.swizzled == 0);
    CHECK(fixture.rs.zeta_format == 2);

    /* Pitch surface, Z16. */
    method(0x0208, 0x0118);
    draw_triangle();
    CHECK(fixture.rs.zeta_format == 1);

    /* Swizzled 16x8 surface (render-to-texture). */
    method(0x0208, 0x0228 | (4u << 16) | (3u << 24));
    draw_triangle();
    CHECK(fixture.surf.swizzled == 1);
    CHECK(fixture.surf.swz_width == 16 && fixture.surf.swz_height == 8);
    CHECK(fixture.rs.zeta_format == 2);
    method(0x0208, 0x0128);

    /* Stage 0: a swizzled 2x2 P8 texture (SZ_I8_A8R8G8B8) whose indices
     * 0..3 sit in Morton order, so texel (x, y) is entry y * 2 + x. */
    for (i = 0; i < 4; i++) {
        s_mem[TEX_AT + i] = (uint8_t)i;
        put_u32(CLUT_AT + 4 * i, clut[i]);
    }
    for (i = 0; i < 6; i++)
        put_float(COORDS_AT + 4 * i, 0.5f);
    method(0x1B00, TEX_AT);
    method(0x1B04, 2u << 4 | 0x0Bu << 8 | 1u << 16 | 1u << 20 | 1u << 24);
    method(0x1B20, CLUT_AT);
    method(0x1720 + 4 * 9, COORDS_AT);
    method(0x1760 + 4 * 9, 2 | (2 << 4) | (8 << 8));   /* attr 9: float2 */
    draw_triangle();
    CHECK(fixture.textured);
    CHECK(fixture.texture.color == 0x0B);
    CHECK(fixture.texture.width == 2 && fixture.texture.height == 2);
    CHECK(fixture.texture.palette == CLUT_AT);
    memset(argb, 0, sizeof argb);
    CHECK(nv2a_backend_decode_texture(&fixture.texture, argb) == 1);
    for (i = 0; i < 4; i++)
        CHECK(argb[i] == clut[i]);

    /* Without a CLUT a P8 texture still cannot be decoded. */
    none = fixture.texture;
    none.palette = 0;
    CHECK(nv2a_backend_decode_texture(&none, argb) == 0);

    method(0x1760 + 4 * 9, 2);
    method(0x1B04, 0);
    nv2a_backend_register(NULL);
    if (!s_fail)
        puts("NV2A back-end surface/zeta/palette fields: ok");
    return s_fail;
}
