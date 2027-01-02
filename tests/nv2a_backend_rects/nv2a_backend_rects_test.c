/* The draw and clear rectangles a back end asks for have to be the pixels the
 * CPU rasteriser touches. Every case clears (and draws) without a back end, finds
 * the changed pixels in guest memory, and then asks from inside the back end's
 * own clear() and draw(). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
#define COLOR_AT  0x8000u
#define SIDE      32u                    /* the surface: 32 x 32, 4 bytes */
#define UNTOUCHED 0x55555555u

static uint32_t s_memory[MEM_BYTES / 4];
static uint8_t *const s_mem = (uint8_t *)s_memory;
static int s_fail;
static Nv2aRect s_clear, s_draw;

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
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }

static void ask(Nv2aBackendFixture *fixture, const Nv2aBackendFixtureEvent *event, void *opaque)
{
    (void)fixture; (void)opaque;
    if (event->type == NV2A_BACKEND_FIXTURE_CLEAR)
        nv2a_backend_clear_rect(&s_clear);
    if (event->type == NV2A_BACKEND_FIXTURE_DRAW)
        nv2a_backend_draw_rect(&s_draw);
}

static uint32_t pixel_at(int swizzled, uint32_t x, uint32_t y)
{
    uint32_t i, at = 0;

    if (!swizzled)
        return y * SIDE + x;
    for (i = 0; i < 5; i++)
        at |= ((x >> i) & 1u) << (2 * i) | ((y >> i) & 1u) << (2 * i + 1);
    return at;
}

/* The changed pixels' rectangle; they have to fill it. */
static Nv2aRect touched(const char *name, int swizzled)
{
    Nv2aRect r = { SIDE, SIDE, 0, 0 };
    uint32_t x, y, n = 0;

    for (y = 0; y < SIDE; y++)
        for (x = 0; x < SIDE; x++) {
            if (s_memory[COLOR_AT / 4 + pixel_at(swizzled, x, y)] == UNTOUCHED)
                continue;
            n++;
            if (x < r.x0) r.x0 = x;
            if (y < r.y0) r.y0 = y;
            if (x >= r.x1) r.x1 = x + 1;
            if (y >= r.y1) r.y1 = y + 1;
        }
    if (!n)
        memset(&r, 0, sizeof r);
    if (n != (r.x1 - r.x0) * (r.y1 - r.y0)) {
        printf("FAIL %s: %u changed pixels are not a rectangle\n", name, n);
        s_fail = 1;
    }
    return r;
}

static void same(const char *name, const char *what, Nv2aRect is, Nv2aRect want)
{
    if (is.x0 == is.x1 || is.y0 == is.y1)          /* nothing, wherever it is */
        memset(&is, 0, sizeof is);
    if (!memcmp(&is, &want, sizeof is))
        return;
    printf("FAIL %s: the %s rect is %u,%u to %u,%u; the rasteriser fills %u,%u to %u,%u\n", name,
           what, is.x0, is.y0, is.x1, is.y1, want.x0, want.y0, want.x1, want.y1);
    s_fail = 1;
}

static void fill(void)
{
    uint32_t i;
    for (i = 0; i < SIDE * SIDE; i++)
        s_memory[COLOR_AT / 4 + i] = UNTOUCHED;
}

static void clear(void) { method(0x1D90, 0xFF102030u); method(0x1D94, 0xF0); }

/* Two triangles over much more than the surface. */
static void draw(void)
{
    static const float at[6][3] = { { -64, -64, 0 }, { 128, -64, 0 }, { 128, 128, 0 },
                                    { -64, -64, 0 }, { 128, 128, 0 }, { -64, 128, 0 } };
    memcpy(s_mem + 0x2000, at, sizeof at);
    method(0x17FC, 5);
    method(0x1810, 5u << 24);
    method(0x17FC, 0);
}

static void check(const char *name, int swizzled)
{
    Nv2aBackendFixture fixture;
    Nv2aRect cleared, drawn;

    fill();
    clear();
    cleared = touched(name, swizzled);
    fill();
    draw();
    drawn = touched(name, swizzled);

    memset(&s_clear, 0xEE, sizeof s_clear);
    memset(&s_draw, 0xEE, sizeof s_draw);
    nv2a_backend_fixture_init(&fixture);
    nv2a_backend_fixture_set_observer(&fixture, ask, NULL);
    nv2a_backend_register(nv2a_backend_fixture_bind(&fixture));
    clear();
    draw();
    nv2a_backend_register(NULL);
    if (fixture.clears != 1 || fixture.draws != 1) {
        printf("FAIL %s: %d clears and %d draws\n", name, fixture.clears, fixture.draws);
        s_fail = 1;
    }
    same(name, "clear", s_clear, cleared);
    same(name, "draw", s_draw, drawn);
}

static void clip(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    method(0x0200, x | w << 16);
    method(0x0204, y | h << 16);
}

/* Inclusive, as SET_CLEAR_RECT has it. */
static void clear_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    method(0x1D98, x0 | x1 << 16);
    method(0x1D9C, y0 | y1 << 16);
}

int main(void)
{
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const char *e = getenv("RECOMP_SWIZZLED_RT");
    int swizzled = !(e && e[0] == '0');
    unsigned i;

    for (i = 0; i < 16; i++) {
        uint32_t bits;
        memcpy(&bits, &identity[i], 4);
        method(0x0680 + 4 * i, bits);
    }
    method(0x1E94, 0);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
    method(0x020C, SIDE * 4);
    method(0x0210, COLOR_AT);

    method(0x0208, 0x0008);                        /* linear A8R8G8B8 */
    clip(0, 0, SIDE, SIDE);
    check("the whole surface", 0);
    clip(5, 9, 12, 7);
    check("a window of it", 0);
    clear_rect(1, 2, 20, 21);
    check("a window of it, with a clear rect", 0);
    method(0x0208, 0x1008);                        /* twice as wide */
    clip(3, 9, 6, 7);
    check("a window of an anti-aliased surface", 0);

    method(0x0208, 0x05050208);                    /* swizzled, 32 x 32 */
    clip(2, 2, 28, 28);
    clear_rect(0, 0, SIDE - 1, SIDE - 1);
    check("a swizzled surface cleared past its clip", swizzled);
    clear_rect(4, 6, 200, 200);
    check("a clear rect past the swizzled surface", swizzled);
    clear_rect(40, 6, 50, 9);
    check("a clear rect beside the swizzled surface", swizzled);

    if (!s_fail)
        puts("NV2A back-end draw and clear rects: ok");
    return s_fail;
}
