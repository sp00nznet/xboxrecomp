/* A colour clear of a 16-bit surface on the executor's own (CPU) path: the
 * SET_COLOR_CLEAR_VALUE word is already in the surface's format, so an
 * R5G6B5 surface gets its low 16 bits as they are. Reducing the word from
 * A8R8G8B8 instead turned 0x0000FFFF (white) into 0x07FF (cyan). The fixture
 * is bound without a clear hook, so clears stay on the CPU path. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
#define LINEAR_AT 0x8000u
#define SWIZZLED_AT 0x9000u
#define GUARD 0xA5A5u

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

static uint16_t px16(uint32_t address)
{
    uint16_t v;
    memcpy(&v, s_mem + address, sizeof v);
    return v;
}

static void fill16(uint32_t address, uint32_t count, uint16_t value)
{
    for (uint32_t i = 0; i < count; i++)
        memcpy(s_mem + address + i * 2u, &value, sizeof value);
}

/* 4x4 R5G6B5, pitch 8; the row after it must stay untouched. */
static void clear_linear(uint32_t value, uint16_t want)
{
    fill16(LINEAR_AT, 4 * 4 + 4, GUARD);
    method(0x0208, 0x0103);             /* R5G6B5, pitch layout */
    method(0x0200, 4u << 16);           /* clip x 0, w 4 */
    method(0x0204, 4u << 16);           /* clip y 0, h 4 */
    method(0x020C, 8);                  /* colour pitch */
    method(0x0210, LINEAR_AT);
    method(0x1D90, value);              /* SET_COLOR_CLEAR_VALUE */
    method(0x1D94, 0xF0);               /* CLEAR_SURFACE: colour */
    for (uint32_t i = 0; i < 16; i++)
        CHECK(px16(LINEAR_AT + i * 2u) == want);
    for (uint32_t i = 16; i < 20; i++)
        CHECK(px16(LINEAR_AT + i * 2u) == GUARD);
}

/* 4x4 R5G6B5, swizzled (Morton order): every texel is the same value. */
static void clear_swizzled(uint32_t value, uint16_t want)
{
    fill16(SWIZZLED_AT, 4 * 4 + 4, GUARD);
    method(0x0208, 0x0203 | (2u << 16) | (2u << 24));
    method(0x0200, 4u << 16);
    method(0x0204, 4u << 16);
    method(0x020C, 8);
    method(0x0210, SWIZZLED_AT);
    method(0x1D90, value);
    method(0x1D94, 0xF0);
    for (uint32_t i = 0; i < 16; i++)
        CHECK(px16(SWIZZLED_AT + i * 2u) == want);
    for (uint32_t i = 16; i < 20; i++)
        CHECK(px16(SWIZZLED_AT + i * 2u) == GUARD);
}

int main(void)
{
    Nv2aBackendFixture fixture;

    nv2a_backend_fixture_init(&fixture);
    fixture.backend.clear = NULL;       /* clears stay on the CPU path */
    nv2a_backend_register(nv2a_backend_fixture_bind(&fixture));

    clear_linear(0x0000FFFFu, 0xFFFF);  /* white, not 0x07FF cyan */
    clear_linear(0x0000F800u, 0xF800);  /* red */
    clear_linear(0x000007E0u, 0x07E0);  /* green */
    clear_swizzled(0x0000FFFFu, 0xFFFF);
    clear_swizzled(0x0000001Fu, 0x001F);  /* blue */
    CHECK(fixture.clears == 0);

    nv2a_backend_register(NULL);
    if (!s_fail)
        puts("NV2A 16-bit colour clear: ok");
    return s_fail;
}
