/* The executor's time breakdown in the periodic [GPU] report: draws, and in
 * them the vertex transform and the pixel runs (on the executor alone or
 * shared with the raster workers), and clears.
 *
 * The clock here is a counter that moves 1000 ns each time it is read, so
 * every timed stage that runs takes at least that long and one that does not
 * run takes nothing. Three steps, each checked against the totals before it:
 *
 *   a clear              clear time, nothing else;
 *   a big batch          a draw with vertex time, a pooled pixel run (four
 *                        raster threads, well over the threshold), and no
 *                        run on the executor alone;
 *   a small batch        one run on the executor alone, the pooled total
 *                        unchanged.
 *
 * A draw holds its vertex and pixel time, so draw >= vertex + pixels.
 * Harness as tests/nv2a_raster_batch: no back end, so the software path
 * draws. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif
#include "nv2a_backend.h"

#define W 256
#define H 256
#define COLOR_AT 0x10000u
#define POS_AT   0x60000u
#define DIFF_AT  0x70000u
#define MEM_BYTES 0x80000u
static uint8_t s_mem[MEM_BYTES];
static uint64_t s_clock;

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
/* The D3D semaphore hooks: an executor that tracks the title's GPU
 * semaphore calls them, one that does not leaves them unused. */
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
/* Read on the executor thread only (this one): the workers never time. */
static uint64_t s_step = 1000;
uint64_t xbox_HostNowNs(void) { return s_clock += s_step; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_gpu_time(uint64_t ns[5], uint32_t runs[2]);
extern void nv2a_gpu_time_walk(uint64_t ns[3]);
extern void nv2a_pb_exec_walk_time(uint64_t walk_ns, uint64_t report_ns);
extern void nv2a_pb_exec_report(void);
extern int nv2a_raster_pool_size(void);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }
static void pause_10ms(void)
{
#if defined(_WIN32)
    Sleep(10);
#else
    struct timespec ts = { 0, 10000000L };
    nanosleep(&ts, NULL);
#endif
}

enum { DRAW, VERTEX, PX_EXEC, PX_POOL, CLEAR };
static uint64_t ns[5];
static uint32_t runs[2];
static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void put_vertex(uint32_t n, float x, float y)
{
    float p[3] = { x, y, 0.0f };
    uint32_t c = 0xFF808080u;
    memcpy(s_mem + POS_AT + 12u * n, p, 12);
    memcpy(s_mem + DIFF_AT + 4u * n, &c, 4);
}

/* One batch: a quad (x0, y0)-(x1, y1), two triangles. */
static void draw_quad(float x0, float y0, float x1, float y1)
{
    put_vertex(0, x0, y0); put_vertex(1, x1, y0); put_vertex(2, x1, y1);
    put_vertex(3, x0, y0); put_vertex(4, x1, y1); put_vertex(5, x0, y1);
    m(0x17FC, 5);                            /* BEGIN_END: triangles */
    m(0x1810, (6u - 1u) << 24);              /* DRAW_ARRAYS: 6 from 0 */
    m(0x17FC, 0);
}

static void show(const char *step)
{
    nv2a_gpu_time(ns, runs);
    printf("%-12s draw %llu vertex %llu px exec %llu (%u runs) pooled %llu (%u) clear %llu\n",
           step, (unsigned long long)ns[DRAW], (unsigned long long)ns[VERTEX],
           (unsigned long long)ns[PX_EXEC], runs[0],
           (unsigned long long)ns[PX_POOL], runs[1], (unsigned long long)ns[CLEAR]);
    CHECK(ns[DRAW] >= ns[VERTEX] + ns[PX_EXEC] + ns[PX_POOL],
          "%s: draw %llu is less than vertices and pixels", step,
          (unsigned long long)ns[DRAW]);
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint64_t before[5];
    uint32_t before_runs[2];
    int i;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=4");
#else
    setenv("RECOMP_RASTER_THREADS", "4", 1);
#endif

    m(0x0208, 0x0008);                       /* SET_SURFACE_FORMAT: A8R8G8B8, no AA */
    m(0x0200, (uint32_t)W << 16);            /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);            /* CLIP_VERTICAL */
    m(0x020C, W * 4);                        /* SET_SURFACE_PITCH */
    m(0x0210, COLOR_AT);                     /* SET_SURFACE_COLOR_OFFSET */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * (uint32_t)i, I[i]);  /* composite: positions are pixels */
    m(0x1E94, 0);                            /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));       /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));        /* attr 3: D3DCOLOR */

    nv2a_gpu_time(before, before_runs);

    m(0x1D90, 0xFF000000u);                  /* SET_COLOR_CLEAR_VALUE */
    m(0x1D94, 0xF1u);                        /* CLEAR_SURFACE: colour and Z */
    show("clear");
    CHECK(ns[CLEAR] > before[CLEAR], "a clear took no time");
    CHECK(ns[DRAW] == before[DRAW], "a clear counted as a draw");

    memcpy(before, ns, sizeof before); memcpy(before_runs, runs, sizeof before_runs);
    draw_quad(0, 0, 200, 200);               /* 40000 px, over the threshold */
    show("big batch");
    CHECK(nv2a_raster_pool_size() == 4, "asked for 4 raster threads, got %d",
          nv2a_raster_pool_size());
    CHECK(ns[DRAW] > before[DRAW], "a batch took no draw time");
    CHECK(ns[VERTEX] > before[VERTEX], "a batch took no vertex time");
    CHECK(runs[1] == before_runs[1] + 1 && ns[PX_POOL] > before[PX_POOL],
          "a big batch was not one pooled run");
    CHECK(runs[0] == before_runs[0] && ns[PX_EXEC] == before[PX_EXEC],
          "a big batch counted a run on the executor alone");
    CHECK(ns[CLEAR] == before[CLEAR], "a draw counted as a clear");

    memcpy(before, ns, sizeof before); memcpy(before_runs, runs, sizeof before_runs);
    draw_quad(8, 8, 40, 40);                 /* 1024 px, under it */
    show("small batch");
    CHECK(runs[0] == before_runs[0] + 1 && ns[PX_EXEC] > before[PX_EXEC],
          "a small batch was not one run on the executor");
    CHECK(runs[1] == before_runs[1] && ns[PX_POOL] == before[PX_POOL],
          "a small batch counted as pooled");

    /* A flip: its own time, not a draw's or a clear's. */
    {
        uint64_t w0[3], w1[3];
        memcpy(before, ns, sizeof before);
        nv2a_gpu_time_walk(w0);
        m(0x0130, 0);                        /* FLIP_STALL */
        show("flip");
        nv2a_gpu_time_walk(w1);
        CHECK(w1[0] > w0[0], "a flip took no flip time");
        CHECK(ns[DRAW] == before[DRAW] && ns[CLEAR] == before[CLEAR],
              "a flip counted as a draw or a clear");

        /* The driving thread's walks and reports add up as given. */
        nv2a_pb_exec_walk_time(50000, 0);
        nv2a_pb_exec_walk_time(0, 3000);
        nv2a_gpu_time_walk(w0);
        CHECK(w0[0] == w1[0] && w0[1] == w1[1] + 50000 && w0[2] == w1[2] + 3000,
              "walk/report times: flip %llu walk %llu report %llu",
              (unsigned long long)w0[0], (unsigned long long)w0[1],
              (unsigned long long)w0[2]);
    }

    /* The line: walks of 2000 ms, a last report of 500 ms and a clear of
     * about 100 ms (the clock steps 100 ms a read while it runs) leave the
     * walks less the clear, about 1900 ms, as methods, and the wall time
     * (5 s and the clear's reads) less walks and report as waiting. */
    {
        FILE *f;
        char line[512];
        double wall = -1, fl = -1, me = -1, re = -1, wa = -1, cl;
        int found = 0, tries;

        if (!freopen("gpu_time_line.txt", "w", stderr)) {
            printf("FAIL: cannot redirect stderr\n");
            return 1;
        }
        nv2a_pb_exec_report();               /* starts a period */
        nv2a_pb_exec_walk_time(2000000000ull, 0);
        nv2a_pb_exec_walk_time(0, 500000000ull);
        s_step = 100000000ull;
        m(0x1D94, 0xF1u);                    /* CLEAR_SURFACE */
        s_step = 1000;
        nv2a_gpu_time(ns, runs);
        cl = ns[CLEAR] / 1e6;
        s_clock += 5000000000ull;
        nv2a_pb_exec_report();
        fflush(stderr);
        /* The report may reach stderr a moment after the call returns (a
         * build can write it from another thread), so read until the whole
         * line is there, for up to 5 s. */
        for (tries = 0; tries < 500; tries++) {
            int whole = 0;
            found = 0;
            f = fopen("gpu_time_line.txt", "r");
            while (f && fgets(line, sizeof line, f)) {
                const char *p = strstr(line, "[GPU] time ");
                const char *q = p ? strstr(p, "(flips ") : NULL;
                if (!p)
                    continue;
                found++;
                sscanf(p, "[GPU] time %lf ms", &wall);
                if (q && strchr(q, '\n') &&
                    sscanf(q, "(flips %lf, methods %lf, last report %lf,"
                              " waiting for the title %lf)", &fl, &me, &re, &wa) == 4) {
                    printf("line: %s", line);
                    whole = 1;
                }
            }
            if (f)
                fclose(f);
            if (whole)
                break;
            pause_10ms();
        }
        printf("clear %.1f ms, wall %.1f ms\n", cl, wall);
        CHECK(found == 1, "%d [GPU] time lines, wanted 1", found);
        CHECK(cl >= 99, "the clear took %.1f ms, wanted 100 or more", cl);
        CHECK(wall >= 5000 + cl, "wall %.1f ms, wanted 5 s and the clear", wall);
        CHECK(fl >= 0 && fl < 1, "flips %.1f ms, wanted under 1", fl);
        CHECK(me > 2000 - cl - 2 && me < 2000 - cl + 2,
              "methods %.1f ms, wanted %.1f", me, 2000 - cl);
        CHECK(re == 500, "last report %.1f ms, wanted 500", re);
        CHECK(wa > wall - 2500 - 2 && wa < wall - 2500 + 2,
              "waiting %.1f ms, wanted %.1f", wa, wall - 2500);
    }

    printf("%s\n", s_fail ? "FAIL" : "PASS");
    return s_fail ? 1 : 0;
}
