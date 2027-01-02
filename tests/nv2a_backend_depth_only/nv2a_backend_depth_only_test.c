/* A pass with no colour surface (a light's shadow map) on a back end.
 *
 * The title points SET_SURFACE_COLOR_OFFSET at 0 and draws depth alone. A back
 * end has to be told that there is no colour surface, rather than be given one
 * at whatever memory offset 0 resolves to; it has to get the clear of the
 * depth buffer too; and the flip still shows the last picture, not the map. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
#define COLOR_AT  0x8000u
#define NEXT_AT   0x8800u
#define ZETA_AT   0xA000u
#define MAP_AT    0xC000u

static uint8_t s_mem[MEM_BYTES];
static uint32_t s_shown;
static int s_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); s_fail = 1; } } while (0)

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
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
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
/* Offset 0 is contiguous memory, as in a title: it resolves to something. */
uint32_t xbox_ContiguousAllocatedBytes(void) { return 1; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)pitch; s_shown = va; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }

static void clip(uint32_t w, uint32_t h)
{
    method(0x0200, w << 16);
    method(0x0204, h << 16);
}

static void clear(uint32_t what)
{
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D90, 0xFF102030u);
    method(0x1D94, what);
}

static void draw(void)
{
    method(0x17FC, 5);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
}

int main(void)
{
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    static const float corner[9] = { 0, 0, 5, 8, 0, 5, 0, 8, 5 };
    Nv2aBackendFixture f;
    const Nv2aBackendFixtureEvent *e;
    unsigned i;

    for (i = 0; i < 16; i++) {
        uint32_t bits;
        memcpy(&bits, &identity[i], 4);
        method(0x0680 + 4 * i, bits);
    }
    memcpy(s_mem + 0x2000, corner, sizeof corner);
    method(0x1E94, 0);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
    nv2a_backend_fixture_init(&f);
    nv2a_backend_register(nv2a_backend_fixture_bind(&f));

    /* The picture: 16x8, colour and depth. */
    method(0x0208, 0x0028);                        /* A8R8G8B8, Z24S8 */
    method(0x020C, 128u << 16 | 64);
    method(0x0210, COLOR_AT);
    method(0x0214, ZETA_AT);
    clip(16, 8);
    clear(0xF3);
    draw();
    CHECK(f.clears == 1 && f.draws == 1);
    for (i = 0; i < 2; i++) {
        CHECK(f.events[i].surface.color_va == COLOR_AT);
        CHECK(f.events[i].surface.pitch == 64 && f.events[i].surface.bytes_per_pixel == 4);
        CHECK(f.events[i].state.zeta_va == ZETA_AT);
    }
    CHECK(f.events[0].clear_flags == 0xF3);

    /* The map, larger than the picture, with and without a colour format and a
     * colour pitch left over: neither means anything without the surface. */
    for (i = 0; i < 2; i++) {
        nv2a_backend_fixture_reset(&f);
        method(0x0208, i ? 0x0020 : 0x0028);
        method(0x020C, 256u << 16 | (i ? 0 : 64));
        method(0x0210, 0);
        method(0x0214, MAP_AT);
        clip(32, 32);
        clear(0xF3);
        draw();
        CHECK(f.clears == 1 && f.draws == 1 && f.event_count == 2);
        for (e = f.events; e < f.events + f.event_count; e++) {
            CHECK(e->surface.color_va == 0);
            CHECK(e->surface.pitch == 256 && e->surface.bytes_per_pixel == 0);
            CHECK(e->surface.width == 32 && e->surface.height == 32);
            CHECK(e->state.zeta_va == MAP_AT);
        }
        CHECK(f.events[0].clear_flags == 3 && f.events[0].clear_zstencil == 0xFFFFFF00u);
        CHECK(f.events[1].count == 3 && f.events[1].vertices[0].z == 5.0f);
        clear(0xF0);                               /* there is no colour to clear */
        CHECK(f.clears == 1);
    }

    /* No surface at all: nothing to hand over. */
    nv2a_backend_fixture_reset(&f);
    method(0x0214, 0);
    clear(0xF3);
    draw();
    CHECK(f.event_count == 0);

    /* The title moves on to its next buffer; the flip shows the picture. */
    method(0x020C, 128u << 16 | 64);
    method(0x0210, NEXT_AT);
    method(0x0214, ZETA_AT);
    method(0x0130, 0);
    CHECK(s_shown == COLOR_AT);
    CHECK(f.flips == 1);
    nv2a_backend_register(NULL);

    if (!s_fail)
        puts("NV2A back-end depth-only passes: ok");
    return s_fail;
}
