/* The executor's progress line ("[GPU] draw #N", every 200 draws) belongs to
 * RECOMP_PB_EXEC_VERBOSE. stderr is unbuffered, so at the default a title that
 * draws a thousand batches a frame paid for five writes in each one.
 *
 * Draws 1000 batches with stderr in a file and counts the lines. The argument
 * says how many to expect; CTest runs it with the switch and without. Harness
 * as tests/nv2a_pb_constants. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;   /* #189 made the stack placement runtime state */
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
static uint32_t s_fence_va;                           /* the mirrored fence word, if any */
uint32_t xbox_Nv2aFenceWordVa(void) { return s_fence_va; }
int nv2a_pb_dma_walk(void) { return 1; }             /* RECOMP_PB_WALK=dma: 0x0310 is latched */
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
/* The flip hold (nv2a_flip_hold.c, linked in). No vblank moves here, so the
 * executor never holds a flip; the walk is never inside a pushbuffer CALL. */
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
/* The software-method trap (RECOMP_PGRAPH_TRAP): never raised here. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }

static volatile uint32_t s_pgraph_400b10;
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    return offset == 0x400B10u ? &s_pgraph_400b10 : NULL;
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);

#define DRAWS 1000

int main(int argc, char **argv)
{
    const char *log = argc > 2 ? argv[2] : "nv2a_draw_log.txt";
    int want = argc > 1 ? atoi(argv[1]) : 0, lines = 0, i;
    char line[512];
    FILE *f;

    if (!freopen(log, "w", stderr)) {
        printf("FAIL cannot redirect stderr\n");
        return 1;
    }
    nv2a_pb_exec_method(0, 0x1720, 0x1000);              /* position array */
    nv2a_pb_exec_method(0, 0x1760, (12u << 8) | 0x32u);  /* float3, stride 12 */
    for (i = 0; i < DRAWS; i++) {
        nv2a_pb_exec_method(0, 0x17FC, 5);               /* begin triangles */
        nv2a_pb_exec_method(0, 0x1810, 2u << 24);        /* vertices 0 to 2 */
        nv2a_pb_exec_method(0, 0x17FC, 0);               /* end */
    }
    fflush(stderr);

    f = fopen(log, "r");
    if (!f) {
        printf("FAIL cannot read %s\n", log);
        return 1;
    }
    while (fgets(line, sizeof line, f))
        lines += strstr(line, "[GPU] draw #") != NULL;
    fclose(f);
    printf("%d draws, %d progress lines, expected %d: %s\n", DRAWS, lines, want,
           lines == want ? "ok" : "FAIL");
    return lines != want;
}
