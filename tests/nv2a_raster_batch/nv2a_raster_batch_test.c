/* The software rasteriser drawing batches of triangles on its workers.
 *
 * A batch's triangles become a job, drawn by the workers after the executor
 * has moved on; worker k takes rows y % n == k of every triangle in
 * submission order. Three ways that can go wrong, all silent in a game frame:
 *
 *   - a row nobody owns (a wrong first row for some worker): a stripe of
 *     pixels never drawn;
 *   - triangles out of order within a row: where they overlap, an earlier
 *     triangle shows through a later one;
 *   - a job drawn with the state of a later batch rather than its own. A
 *     batch here follows with colour writes off, so a batch that read the
 *     live state instead of its copy comes out with holes. (Every other piece
 *     of state: tests/nv2a_raster_pipeline.)
 *
 * So: many overlapping, pixel-aligned solid quads in one batch, with four
 * raster threads. Pixel centres sit at .5, never on a quad edge, so which quad
 * covers a pixel is exact, and the expected colour of every pixel is that of
 * the last quad drawn over it.
 *
 * Harness as tests/nv2a_ffp_backend, but no back end is registered, so the
 * software path draws. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#define W 256
#define H 256
#define COLOR_AT 0x10000u
#define POS_AT   0x60000u
#define DIFF_AT  0x70000u
#define MEM_BYTES 0x80000u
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
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
/* The flip hold (#192, nv2a_flip_hold.c, linked in): no vblank moves here,
 * so the executor never holds a flip. */
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
/* The software-method trap (RECOMP_PGRAPH_TRAP): never raised here. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_sync(void);
extern int nv2a_raster_pool_size(void);
extern int nv2a_raster_last_workers(void);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

#define QUADS 96
static int qx0[QUADS], qy0[QUADS], qx1[QUADS], qy1[QUADS];
static uint32_t qc[QUADS];

static uint32_t lcg(void)
{
    static uint32_t s = 12345u;
    s = s * 1103515245u + 12345u;
    return s >> 8;
}

/* Channel values 32 apart, so a rounding difference cannot make one quad's
 * colour read as another's. */
static uint32_t colour(int i)
{
    uint32_t r = 32u * (uint32_t)(i % 8) + 16u;
    uint32_t g = 32u * (uint32_t)((i / 8) % 8) + 16u;
    uint32_t b = 32u * (uint32_t)((i / 64) % 8) + 16u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static int close_rgb(uint32_t a, uint32_t b)
{
    int k;
    for (k = 0; k < 24; k += 8) {
        int d = (int)((a >> k) & 0xFF) - (int)((b >> k) & 0xFF);
        if (d < -4 || d > 4)
            return 0;
    }
    return 1;
}

static void put_vertex(uint32_t n, float x, float y, uint32_t c)
{
    float p[3] = { x, y, 0.0f };
    memcpy(s_mem + POS_AT + 12u * n, p, 12);
    memcpy(s_mem + DIFF_AT + 4u * n, &c, 4);
}

/* A deadline, so a pool that never finishes a batch says so.
 *
 * The failure this guards is a deadlock, not a wrong answer: a worker that
 * sleeps without re-checking the job counter misses the wake-up, its own
 * counter never moves on, and the executor waits for it forever. Left to itself the test would hang and report nothing, and the
 * run would only fail by whatever timeout ctest applies. Name the stage it
 * died in instead.
 *
 * Generous on purpose -- the whole test is milliseconds, so seconds of slack
 * cost nothing and a loaded machine will not trip it. */
#define WATCHDOG_SECS 30
static const char *volatile s_stage = "starting up";
static volatile int s_finished;

static void watchdog_fail(void)
{
    fprintf(stderr, "\nFAIL -- timed out after %d s during: %s\n",
            WATCHDOG_SECS, s_stage);
    fprintf(stderr, "        the raster pool never finished a batch; a worker "
                    "that misses the\n        wake-up never counts the job as "
                    "drawn and the executor waits for it\n");
    fflush(stderr);
    _exit(1);
}

#if defined(_WIN32)
static DWORD WINAPI watchdog(LPVOID arg)
{
    int i;
    (void)arg;
    for (i = 0; i < WATCHDOG_SECS * 10 && !s_finished; i++)
        Sleep(100);
    if (!s_finished) watchdog_fail();
    return 0;
}
#else
static void *watchdog(void *arg)
{
    int i;
    (void)arg;
    for (i = 0; i < WATCHDOG_SECS * 10 && !s_finished; i++)
        usleep(100000);
    if (!s_finished) watchdog_fail();
    return NULL;
}
#endif

static void watchdog_start(void)
{
#if defined(_WIN32)
    CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
#else
    pthread_t t;
    if (pthread_create(&t, NULL, watchdog, NULL) == 0)
        pthread_detach(t);
#endif
}

/* The surface, back to "nothing drawn". */
static void clear_surface(void)
{
    memset(s_mem + COLOR_AT, 0, (size_t)W * H * 4);
}

/* Vertices for quads [from, to), two same-wound triangles each, starting at
 * vertex `from * 6` so a batch can draw any run of them. */
static void emit_quads(int from, int to)
{
    uint32_t v = (uint32_t)from * 6u;
    int i;
    for (i = from; i < to; i++) {
        put_vertex(v++, (float)qx0[i], (float)qy0[i], qc[i]);
        put_vertex(v++, (float)qx1[i], (float)qy0[i], qc[i]);
        put_vertex(v++, (float)qx1[i], (float)qy1[i], qc[i]);
        put_vertex(v++, (float)qx0[i], (float)qy0[i], qc[i]);
        put_vertex(v++, (float)qx1[i], (float)qy1[i], qc[i]);
        put_vertex(v++, (float)qx0[i], (float)qy1[i], qc[i]);
    }
}

/* One batch: BEGIN, DRAW_ARRAYS of at most 240 vertices, END. */
static void draw_quads(int from, int to)
{
    uint32_t v0 = (uint32_t)from * 6u, nv = (uint32_t)(to - from) * 6u, start;
    m(0x17FC, 5);                            /* BEGIN_END: triangles */
    for (start = 0; start < nv; start += 240)
        m(0x1810, ((nv - start > 240 ? 240 : nv - start) - 1) << 24
                  | (v0 + start));
    m(0x17FC, 0);
}

/* Every pixel is the colour of the last quad of [0, nq) drawn over it, and
 * nothing is written outside them. Returns wrong pixels; *drawn is coverage. */
static int verify(int nq, int *drawn)
{
    int x, y, i, bad = 0;
    *drawn = 0;
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            uint32_t want = 0, got;
            memcpy(&got, s_mem + COLOR_AT + 4u * (uint32_t)(y * W + x), 4);
            for (i = 0; i < nq; i++)
                if (x >= qx0[i] && x < qx1[i] && y >= qy0[i] && y < qy1[i])
                    want = qc[i];
            if (want)
                (*drawn)++;
            if (want ? !close_rgb(got, want) : (got & 0xFFFFFFu) != 0) {
                if (bad++ < 8)
                    printf("  pixel %d,%d: got %08X want %08X\n", x, y, got, want);
            }
        }
    }
    return bad;
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t n = 0, start;
    int i, x, y, bad = 0, drawn = 0, pool = 0, workers = 0;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=4");
#else
    setenv("RECOMP_RASTER_THREADS", "4", 1);
#endif

    watchdog_start();

    m(0x0208, 0x0008);                       /* SET_SURFACE_FORMAT: A8R8G8B8, no AA */
    m(0x0200, (uint32_t)W << 16);            /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);            /* CLIP_VERTICAL */
    m(0x020C, W * 4);                        /* SET_SURFACE_PITCH */
    m(0x0210, COLOR_AT);                     /* SET_SURFACE_COLOR_OFFSET */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);            /* composite: positions are pixels */
    m(0x1E94, 0);                            /* TRANSFORM_EXECUTION_MODE: fixed */

    /* Quads with integer corners, overlapping heavily, two triangles each,
     * both wound the same way. */
    for (i = 0; i < QUADS; i++) {
        int w = 16 + (int)(lcg() % 80), h = 16 + (int)(lcg() % 80);
        qx0[i] = (int)(lcg() % (W - w)); qy0[i] = (int)(lcg() % (H - h));
        qx1[i] = qx0[i] + w; qy1[i] = qy0[i] + h;
        qc[i] = colour(i);
    }
    emit_quads(0, QUADS);
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));       /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));        /* attr 3: D3DCOLOR */

    /* ── one batch ──────────────────────────────────────────────────── */
    s_stage = "the first batch";
    clear_surface();
    draw_quads(0, QUADS);
    /* No sync: the same quads again with colour writes off, which must draw
     * nothing -- and must not reach the batch above, still being drawn. */
    m(0x0358, 0);                            /* SET_COLOR_MASK: none */
    draw_quads(0, QUADS);
    nv2a_pb_exec_sync();                     /* as the pushbuffer walk does */
    m(0x0358, 0x01010101u);
    pool = nv2a_raster_pool_size();
    workers = nv2a_raster_last_workers();
    bad = verify(QUADS, &drawn);

    printf("%d of %d covered pixels checked, %d wrong\n", drawn, W * H, bad);

    printf("pool of %d, %d worker(s) drew this batch\n", pool, workers);

    if (pool != 4) {
        printf("FAIL -- asked for 4 raster threads, got a pool of %d\n", pool);
        return 1;
    }
    if (pool > 1 && workers < 2) {
        printf("FAIL -- a pool of %d but the batch drew on one worker: the "
               "row ordering was never at risk\n", pool);
        return 1;
    }

    if (bad || drawn < 8192) {
        printf("FAIL\n");
        return 1;
    }

    /* ── the pool, used again ───────────────────────────────────────────
     *
     * Workers wait on a job counter rather than a plain signal, because a
     * batch that is published before a worker reaches its wait would lose one
     * and hang the executor. That only ever matters on a later batch, so one
     * batch proves none of it. The same quads in the same order over three
     * batches must draw the same picture, and the pool must still be splitting
     * rows by the end. */
    s_stage = "three batches over the same pool";
    clear_surface();
    draw_quads(0, QUADS / 3);
    draw_quads(QUADS / 3, 2 * QUADS / 3);
    draw_quads(2 * QUADS / 3, QUADS);
    nv2a_pb_exec_sync();
    workers = nv2a_raster_last_workers();
    bad = verify(QUADS, &drawn);
    printf("three batches: %d covered pixels, %d wrong, %d worker(s)\n",
           drawn, bad, workers);
    if (bad) {
        printf("FAIL -- the pool draws a different picture when reused\n");
        return 1;
    }
    if (pool > 1 && workers < 2) {
        printf("FAIL -- the pool stopped splitting rows after the first "
               "batch\n");
        return 1;
    }

    /* ── small batches ──────────────────────────────────────────────────
     *
     * A real frame is mostly these: hundreds of batches of a few triangles
     * each, many more than the executor may have waiting at once. One quad a
     * batch, with nothing waiting for the workers in between. */
    s_stage = "many small batches";
    clear_surface();
    for (i = 0; i < QUADS; i++)
        draw_quads(i, i + 1);
    nv2a_pb_exec_sync();
    workers = nv2a_raster_last_workers();
    bad = verify(QUADS, &drawn);
    printf("small batches: %d covered pixels, %d wrong, %d worker(s)\n",
           drawn, bad, workers);
    if (bad) {
        printf("FAIL -- small batches draw a different picture\n");
        return 1;
    }
    if (pool > 1 && workers < 2) {
        printf("FAIL -- small batches were drawn on one worker\n");
        return 1;
    }

    s_finished = 1;
    printf("PASS\n");
    return 0;
}
