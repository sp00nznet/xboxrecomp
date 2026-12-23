/* Frame times in the periodic [GPU] report (nv2a_pb_exec_frame_times): the
 * longest host time between two flips since the last report, the frame still
 * open included, and how many frames went past 50, 100 and 250 ms; and the
 * line itself, whose fps is flips over host time.
 *
 * The executor's clock is the test's: each flip (FLIP_INCREMENT_WRITE) is
 * sent at a chosen time, and the counts are read back. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];
static uint64_t s_now;

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
/* Hooks an executor may or may not call; without a call they are unused. */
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
uint64_t xbox_HostNowNs(void) { return s_now; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_frame_times(uint64_t *longest_ns, uint32_t over[3]);
extern void nv2a_pb_exec_report(void);

#define MS 1000000ull
static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

static void flip_at(uint64_t ns)
{
    s_now = ns;
    nv2a_pb_exec_method(0, 0x012C, 0);       /* FLIP_INCREMENT_WRITE */
}

static void read_times(uint64_t *longest, uint32_t over[3])
{
    nv2a_pb_exec_frame_times(longest, over);
}

/* The file has this text in one of its lines. */
static int file_has(const char *path, const char *want)
{
    char line[512];
    int hit = 0;
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof line, f))
        hit |= strstr(line, want) != NULL;
    if (f)
        fclose(f);
    return hit;
}

int main(int argc, char **argv)
{
    uint64_t longest, t;
    uint32_t over[3];
    int i;

    /* Nothing flipped yet: nothing to report. */
    s_now = 1000 * MS;
    read_times(&longest, over);
    CHECK(longest == 0 && over[0] == 0 && over[1] == 0 && over[2] == 0);

    /* Steady 16 ms frames, then one each of 60, 120 and 300 ms. */
    t = 1000 * MS;
    flip_at(t);
    flip_at(t += 16 * MS);
    flip_at(t += 16 * MS);
    flip_at(t += 60 * MS);
    flip_at(t += 120 * MS);
    flip_at(t += 300 * MS);
    read_times(&longest, over);
    CHECK(longest == 300 * MS);
    CHECK(over[0] == 3 && over[1] == 2 && over[2] == 1);

    /* Read again at once: reset, and the frame just begun is 0 ms long. */
    read_times(&longest, over);
    CHECK(longest == 0 && over[0] == 0 && over[1] == 0 && over[2] == 0);

    /* The limits are "past": exactly 50, 100 and 250 ms do not count. */
    flip_at(t += 50 * MS);
    flip_at(t += 100 * MS);
    flip_at(t += 250 * MS);
    read_times(&longest, over);
    CHECK(longest == 250 * MS);
    CHECK(over[0] == 2 && over[1] == 1 && over[2] == 0);
    flip_at(t += 50 * MS + 1);
    read_times(&longest, over);
    CHECK(over[0] == 1 && over[1] == 0 && over[2] == 0);

    /* A stall still going on shows as the longest frame in the report it
     * happens in; it counts past a limit once the flip ends it. */
    flip_at(t += 16 * MS);
    read_times(&longest, over);
    s_now = t + 400 * MS;
    read_times(&longest, over);
    CHECK(longest == 400 * MS);
    CHECK(over[0] == 0 && over[1] == 0 && over[2] == 0);
    flip_at(t += 400 * MS);
    flip_at(t += 16 * MS);
    read_times(&longest, over);
    CHECK(longest == 400 * MS);
    CHECK(over[0] == 1 && over[1] == 1 && over[2] == 1);

    /* A shorter frame later does not lower the longest within a report. */
    flip_at(t += 200 * MS);
    flip_at(t += 10 * MS);
    read_times(&longest, over);
    CHECK(longest == 200 * MS && over[0] == 1 && over[1] == 1 && over[2] == 0);

    /* The line: 30 flips in one second of host time, one of them 100 ms late.
     * The test takes a few ms of CPU time, so a CPU clock reads no such rate. */
    if (argc != 2 || !freopen(argv[1], "w", stderr)) {
        puts("expected a path for the log");
        return 2;
    }
    nv2a_pb_exec_report();
    for (i = 0; i < 29; i++)
        flip_at(t += 30 * MS);
    flip_at(t += 130 * MS);
    nv2a_pb_exec_report();
    fflush(stderr);
    CHECK(file_has(argv[1], "[GPU] 30.00 fps ("));
    CHECK(file_has(argv[1], "; longest frame 130 ms, over 50/100/250 ms: 1/1/0"));

    printf(s_fail ? "FAIL\n" : "PASS\n");
    return s_fail;
}
