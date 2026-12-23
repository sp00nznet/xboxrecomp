/* A framebuffer dump outside a flip asks a back end for the surface first.
 *
 * A back end that registered present_sync keeps its surfaces on the host GPU
 * until present_sync reads them back. The flip asks before its dump
 * (tests/nv2a_ffp_backend/nv2a_present_sync_test.c); the report's dump and the
 * few dumps just after a draw read the same surface at other times and must
 * ask too, or they write whatever guest memory last held there. The fixture's
 * present_sync stands in for the read back: it writes NEW_PIXEL where the
 * guest still has OLD_PIXEL.
 *
 * Run with RECOMP_FB_DUMP=<prefix> and the prefix as the argument; run with
 * no RECOMP_FB_DUMP and "nodump" to check that a report that writes no dump
 * does not ask (the read back waits for the host GPU). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_backend.h"
#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
#define FB_ADDR 0x8000u
#define OLD_PIXEL 0xFF123456u
#define NEW_PIXEL 0xFFABCDEFu

static uint32_t s_memory[MEM_BYTES / sizeof(uint32_t)];
static uint8_t *const s_mem = (uint8_t *)s_memory;
static int s_fail;
static unsigned s_syncs, s_draws;
static Nv2aBackendFixture s_backend;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stdout, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
/* Hooks an executor may or may not call; without a call they are unused. */
uint32_t xbox_D3dSemaphoreVa(void) { return 0; }
int xbox_D3dCaughtUpFillEnabled(void) { return 0; }
void xbox_Nv2aProgressNotify(void) {}
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

static void write_pixel(uint32_t pixel) { memcpy(s_mem + FB_ADDR, &pixel, sizeof pixel); }

static void observe_backend(Nv2aBackendFixture *fixture,
                            const Nv2aBackendFixtureEvent *backend_event,
                            void *opaque)
{
    (void)fixture;
    (void)opaque;
    if (backend_event->type == NV2A_BACKEND_FIXTURE_PRESENT_SYNC) {
        s_syncs++;
        write_pixel(NEW_PIXEL);
    } else if (backend_event->type == NV2A_BACKEND_FIXTURE_DRAW) {
        s_draws++;
    }
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_report(void);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }
static void write_float(uint32_t address, float value) { memcpy(s_mem + address, &value, 4); }

static void draw(void)
{
    static const float pos[3][3] = {{0, 0, 0}, {16, 0, 0}, {0, 16, 0}};
    unsigned i, j;
    for (i = 0; i < 3; i++)
        for (j = 0; j < 3; j++)
            write_float(0x2000 + i * 12u + j * 4u, pos[i][j]);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
    method(0x17FC, 5);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
}

/* The first pixel of dump <prefix><sequence>.bmp, or 1 if there is none. */
static int dump_pixel(const char *prefix, unsigned sequence, uint32_t *pixel)
{
    char path[512];
    uint8_t bgr[3];
    FILE *f;
    int n = snprintf(path, sizeof path, "%s%05u.bmp", prefix, sequence);
    if (n < 0 || (size_t)n >= sizeof path)
        return 1;
    f = fopen(path, "rb");
    if (!f)
        return 1;
    n = fseek(f, 54, SEEK_SET) == 0 && fread(bgr, 1, 3, f) == 3;
    fclose(f);
    remove(path);
    if (!n)
        return 1;
    *pixel = 0xFF000000u | (uint32_t)bgr[2] << 16 | (uint32_t)bgr[1] << 8 | bgr[0];
    return 0;
}

int main(int argc, char **argv)
{
    const char *prefix = argc == 2 ? argv[1] : NULL;
    int nodump = prefix && strcmp(prefix, "nodump") == 0;
    uint32_t px = 0;

    if (!prefix) {
        fprintf(stderr, "expected the framebuffer dump prefix, or nodump\n");
        return 2;
    }
    nv2a_backend_fixture_init(&s_backend);
    nv2a_backend_fixture_set_observer(&s_backend, observe_backend, NULL);
    nv2a_backend_register_with_present_sync(nv2a_backend_fixture_bind(&s_backend),
                                            nv2a_backend_fixture_present_sync);
    method(0x0208, 0x0008);                      /* SET_SURFACE_FORMAT */
    method(0x0200, 1u << 16);                    /* CLIP_HORIZONTAL */
    method(0x0204, 1u << 16);                    /* CLIP_VERTICAL */
    method(0x020C, 4);                           /* SET_SURFACE_PITCH */
    method(0x0210, FB_ADDR);                     /* SET_SURFACE_COLOR_OFFSET */

    if (nodump) {
        write_pixel(OLD_PIXEL);
        draw();
        CHECK(s_draws == 1);
        nv2a_pb_exec_report();
        CHECK(s_syncs == 0);                     /* no dump, no read back */
        if (!s_fail)
            puts("NV2A dump synchronization (no dump): ok");
        return s_fail;
    }

    /* A dump just after a draw: the drawn surface, read back first. */
    write_pixel(OLD_PIXEL);
    draw();
    CHECK(s_draws == 1);
    CHECK(s_syncs == 1);
    CHECK(dump_pixel(prefix, 0, &px) == 0 && px == NEW_PIXEL);

    /* The report's dump, with nothing drawn since. */
    s_syncs = 0;
    write_pixel(OLD_PIXEL);
    nv2a_pb_exec_report();
    CHECK(s_syncs == 1);
    CHECK(dump_pixel(prefix, 1, &px) == 0 && px == NEW_PIXEL);

    /* A back end without present_sync: guest memory as it is. */
    nv2a_backend_register(nv2a_backend_fixture_bind(&s_backend));
    s_syncs = 0;
    write_pixel(OLD_PIXEL);
    nv2a_pb_exec_report();
    CHECK(s_syncs == 0);
    CHECK(dump_pixel(prefix, 2, &px) == 0 && px == OLD_PIXEL);
    CHECK(s_backend.thread_mismatches == 0 && s_backend.dropped_events == 0);

    if (!s_fail)
        puts("NV2A dump synchronization: ok");
    return s_fail;
}
