/* A vertex an indexed batch names more than once is transformed once
 * (transform_vertex in nv2a_pb_exec.c), and the picture is the one every
 * index transformed on its own would draw.
 *
 * Each case draws the same triangles twice into a cleared surface: once
 * indexed, with vertices shared, and once from an expanded copy of the
 * vertices where every index is a vertex of its own (nothing to reuse). The
 * two surfaces must match byte for byte, and the executor's counts say how
 * many vertices it copied rather than ran:
 *
 *   - a fixed-function grid: 81 vertices, 384 indices -> 303 copies, also
 *     with _PROGRAM_CXT_WRITE_EN left on (it only concerns programs);
 *   - a fixed-function batch with a vertex at w = 0 is still dropped whole;
 *   - the same grid through a vertex program;
 *   - the program again with new constants: a later batch must not reuse
 *     the outputs of an earlier one;
 *   - two grids in one batch whose indices are 1024 and 4096 apart, so they
 *     share table slots: an index must match, not just its slot;
 *   - a program that writes c[] (_PROGRAM_CXT_WRITE_EN), each vertex moving
 *     the next: nothing may be reused there.
 *
 * Harness as tests/nv2a_raster_batch: no back end, the software path draws. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define W 256
#define H 256
#define COLOR_AT  0x10000u
#define POS_AT    0x60000u     /* compact vertices: indices up to 5200 */
#define DIFF_AT   0x80000u
#define OFS_AT    0x88000u     /* v1 for the c[]-writing program */
#define XPOS_AT   0x90000u     /* expanded vertices: one per index */
#define XDIFF_AT  0xA0000u
#define XOFS_AT   0xA8000u
#define MEM_BYTES 0xB0000u
static uint8_t s_mem[MEM_BYTES];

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
extern void nv2a_vertex_reuse_counts(uint64_t *asked, uint64_t *reused);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

static int s_fail;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        s_fail = 1;
}

/* ---- vertices and indices ----------------------------------------------- */

#define MAX_IDX 1024
static uint32_t s_idx[MAX_IDX];
static uint32_t s_nidx;

static void put_vertex(uint32_t pos_at, uint32_t diff_at, uint32_t n,
                       float x, float y, uint32_t c)
{
    float p[3] = { x, y, 0.5f };
    memcpy(s_mem + pos_at + 12u * n, p, 12);
    memcpy(s_mem + diff_at + 4u * n, &c, 4);
}

/* A g x g grid of vertices at indices base + j * g + i, spanning x0..x0+span,
 * coloured by position so a wrong vertex changes the shading; then its
 * (g-1)^2 quads as two triangles each into s_idx. */
static void grid(uint32_t base, int g, float x0, float y0, float span, uint32_t tint)
{
    int i, j;
    for (j = 0; j < g; j++)
        for (i = 0; i < g; i++) {
            uint32_t r = (uint32_t)(i * 255 / (g - 1)), gg = (uint32_t)(j * 255 / (g - 1));
            uint32_t c = 0xFF000000u | (r << 16) | (gg << 8) | tint;
            /* Off the integer grid, so no pixel centre sits on an edge. */
            float x = x0 + span * (float)i / (float)(g - 1) + 0.25f * (float)((i * 7 + j * 3) % 4);
            float y = y0 + span * (float)j / (float)(g - 1) + 0.25f * (float)((i * 5 + j) % 4);
            put_vertex(POS_AT, DIFF_AT, base + (uint32_t)(j * g + i), x, y, c);
        }
    for (j = 0; j + 1 < g; j++)
        for (i = 0; i + 1 < g; i++) {
            uint32_t a = base + (uint32_t)(j * g + i), b = a + 1;
            uint32_t c = a + (uint32_t)g, d = c + 1;
            s_idx[s_nidx++] = a; s_idx[s_nidx++] = b; s_idx[s_nidx++] = d;
            s_idx[s_nidx++] = a; s_idx[s_nidx++] = d; s_idx[s_nidx++] = c;
        }
}

/* The vertex arrays: attribute 0 float3 positions, 3 D3DCOLOR, 1 float2. */
static void arrays(uint32_t pos_at, uint32_t diff_at, uint32_t ofs_at)
{
    m(0x1720, pos_at);  m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, diff_at); m(0x176C, 0 | (4 << 4) | (4 << 8));
    m(0x1724, ofs_at);  m(0x1764, 2 | (2 << 4) | (8 << 8));
}

static void draw(const uint32_t *idx, uint32_t n)
{
    uint32_t i;
    m(0x17FC, 5);                            /* BEGIN_END: triangles */
    for (i = 0; i < n; i++)
        m(0x1808, idx[i]);                   /* ARRAY_ELEMENT32 */
    m(0x17FC, 0);
}

static uint8_t s_indexed[W * H * 4];

/* Draw s_idx indexed and expanded; 1 if both pictures match and something
 * was drawn. *copied receives the vertices the indexed draw copied. */
static int indexed_vs_expanded(const char *what, uint64_t *copied)
{
    static uint32_t seq[MAX_IDX];
    uint64_t a0, r0, a1, r1, a2, r2;
    uint32_t i, drawn = 0, diff = 0;

    memset(s_mem + COLOR_AT, 0, (size_t)W * H * 4);
    arrays(POS_AT, DIFF_AT, OFS_AT);
    nv2a_vertex_reuse_counts(&a0, &r0);
    draw(s_idx, s_nidx);
    nv2a_vertex_reuse_counts(&a1, &r1);
    memcpy(s_indexed, s_mem + COLOR_AT, sizeof s_indexed);

    for (i = 0; i < s_nidx; i++) {           /* every index a vertex of its own */
        memcpy(s_mem + XPOS_AT + 12u * i, s_mem + POS_AT + 12u * s_idx[i], 12);
        memcpy(s_mem + XDIFF_AT + 4u * i, s_mem + DIFF_AT + 4u * s_idx[i], 4);
        memcpy(s_mem + XOFS_AT + 8u * i, s_mem + OFS_AT + 8u * s_idx[i], 8);
        seq[i] = i;
    }
    memset(s_mem + COLOR_AT, 0, (size_t)W * H * 4);
    arrays(XPOS_AT, XDIFF_AT, XOFS_AT);
    draw(seq, s_nidx);
    nv2a_vertex_reuse_counts(&a2, &r2);

    for (i = 0; i < W * H; i++) {
        uint32_t want, got;
        memcpy(&want, s_mem + COLOR_AT + 4u * i, 4);
        memcpy(&got, s_indexed + 4u * i, 4);
        if (want)
            drawn++;
        if (want != got && diff++ < 4)
            printf("  %s: pixel %u,%u indexed %08X expanded %08X\n", what,
                   i % W, i / W, got, want);
    }
    printf("  %s: %u indices, %u pixels drawn, %u differ; indexed draw copied"
           " %llu of %llu vertices, expanded %llu of %llu\n", what, s_nidx,
           drawn, diff, (unsigned long long)(r1 - r0),
           (unsigned long long)(a1 - a0), (unsigned long long)(r2 - r1),
           (unsigned long long)(a2 - a1));
    *copied = r1 - r0;
    return drawn > 1000 && diff == 0 && a1 - a0 == s_nidx && r2 == r1;
}

/* ---- vertex programs ------------------------------------------------------ */

enum { MUX_TEMP = 1, MUX_INPUT = 2, MUX_CONST = 3 };
#define SWZ_XYZW 0x1B
#define MAC_MOV 1
#define MAC_ADD 3
#define MAC_MAD 4

typedef struct { int mux, reg; } Src;

/* One instruction in the layout nv2a_vsh_interp.c documents. A read of an
 * input or a constant takes its index from the shared fields (vin, cidx).
 * to_o: 1 writes o[oaddr] (0 = oPos, 3 = oD0), 0 writes c[oaddr]. */
static void ins(uint32_t w[4], int mac, Src a, Src b, Src c, int vin, int cidx,
                int to_o, int oaddr, int final)
{
    w[0] = 0;
    w[1] = (uint32_t)mac << 21 | (uint32_t)cidx << 13 | (uint32_t)vin << 9 | SWZ_XYZW;
    w[2] = (uint32_t)a.reg << 28 | (uint32_t)a.mux << 26 | SWZ_XYZW << 17
         | (uint32_t)b.reg << 13 | (uint32_t)b.mux << 11 | SWZ_XYZW << 2
         | (uint32_t)(c.reg >> 2);
    w[3] = (uint32_t)(c.reg & 3) << 30 | (uint32_t)c.mux << 28
         | 0xFu << 12 | (uint32_t)to_o << 11 | (uint32_t)oaddr << 3 | (uint32_t)final;
}

static void load_program(const uint32_t (*p)[4], int n)
{
    int i, k;
    m(0x1E9C, 0);                            /* _PROGRAM_LOAD: slot 0 */
    for (i = 0; i < n; i++)
        for (k = 0; k < 4; k++)
            m(0x0B00 + 4u * (uint32_t)k, p[i][k]);
    m(0x1EA0, 0);                            /* _PROGRAM_START */
}

static void set_constant(uint32_t c, float x, float y, float z, float w)
{
    m(0x1EA4, c);                            /* _CONSTANT_LOAD */
    mf(0x0B80, x); mf(0x0B84, y); mf(0x0B88, z); mf(0x0B8C, w);
}

int main(void)
{
    static const float M[16] = { 0.9f, 0.1f, 0, 6.0f,  -0.05f, 0.95f, 0, 9.0f,
                                 0, 0, 1, 0,  0, 0, 0, 1 };
    static const Src none = { 0, 0 };
    const Src v_in = { MUX_INPUT, 0 }, c_in = { MUX_CONST, 0 };
    uint32_t prog[3][4], prog_w[3][4];
    uint64_t copied;
    int i;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=1");
#else
    setenv("RECOMP_RASTER_THREADS", "1", 1);
#endif
    m(0x0208, 0x0008);                       /* SET_SURFACE_FORMAT: A8R8G8B8, no AA */
    m(0x0200, (uint32_t)W << 16);            /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);            /* CLIP_VERTICAL */
    m(0x020C, W * 4);                        /* SET_SURFACE_PITCH */
    m(0x0210, COLOR_AT);                     /* SET_SURFACE_COLOR_OFFSET */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4u * (uint32_t)i, M[i]); /* composite: a slight turn and shift */

    /* ── fixed function ───────────────────────────────────────────────── */
    m(0x1E94, 0);                            /* TRANSFORM_EXECUTION_MODE: fixed */
    s_nidx = 0;
    grid(0, 9, 12.0f, 10.0f, 220.0f, 0x40);
    check(indexed_vs_expanded("fixed function", &copied) && copied == 384 - 81,
          "a fixed-function grid draws the same picture with 303 of 384 vertices copied");

    /* _PROGRAM_CXT_WRITE_EN only matters to programs: a title that leaves it
     * on still shares fixed-function vertices. */
    m(0x1E98, 1);
    check(indexed_vs_expanded("fixed function, c[] writes on", &copied) && copied == 384 - 81,
          "c[] writes left on do not stop a fixed-function batch sharing vertices");
    m(0x1E98, 0);

    /* A vertex at w = 0 has no image, and the executor drops its batch; a
     * shared vertex must not change that. Positions as float4, one w = 0. */
    {
        float p[4] = { 0, 0, 0.5f, 1.0f };
        uint32_t k, drawn = 0;
        for (k = 0; k < 81; k++) {
            memcpy(p, s_mem + POS_AT + 12u * k, 12);
            p[2] = 0.5f;
            p[3] = k == 40 ? 0.0f : 1.0f;
            memcpy(s_mem + XPOS_AT + 16u * k, p, 16);
        }
        memset(s_mem + COLOR_AT, 0, (size_t)W * H * 4);
        arrays(XPOS_AT, DIFF_AT, OFS_AT);
        m(0x1760, 2 | (4 << 4) | (16 << 8));   /* attribute 0: float4 */
        draw(s_idx, s_nidx);
        for (k = 0; k < W * H; k++)
            drawn += s_mem[COLOR_AT + 4u * k] | s_mem[COLOR_AT + 4u * k + 1];
        check(drawn == 0, "a batch with a vertex at w = 0 still draws nothing");
    }

    /* ── a vertex program: oPos = v0 * c[96] + c[97], oD0 = v3 ─────────── */
    {
        Src a = { MUX_INPUT, 0 }, b = { MUX_CONST, 0 }, c = { MUX_CONST, 0 };
        ins(prog[0], MAC_MAD, a, b, c, 0, 96, 1, 0, 0);   /* c[] reads share index 96 */
        ins(prog[1], MAC_ADD, (Src){ MUX_TEMP, 12 }, none, (Src){ MUX_CONST, 0 }, 0, 97, 1, 0, 0);
        ins(prog[2], MAC_MOV, (Src){ MUX_INPUT, 0 }, none, none, 3, 0, 1, 3, 1);
    }
    load_program((const uint32_t (*)[4])prog, 3);
    set_constant(96, 0.95f, 1.02f, 1.0f, 1.0f);
    set_constant(97, 0.0f, 0.0f, 0.0f, 0.0f);
    m(0x1E94, 2);                            /* TRANSFORM_EXECUTION_MODE: program */
    check(indexed_vs_expanded("program", &copied) && copied == 384 - 81,
          "the grid through a vertex program: same picture, 303 copied");

    /* ── the next batch, other constants ──────────────────────────────── */
    set_constant(97, 9.0f, -4.0f, 0.0f, 0.0f);
    check(indexed_vs_expanded("program, moved", &copied) && copied == 384 - 81,
          "a later batch transforms again: the moved grid is drawn where it moved to");

    /* ── two grids whose indices share table slots ─────────────────────── */
    s_nidx = 0;
    grid(1024, 5, 8.0f, 8.0f, 110.0f, 0x80);
    grid(4096, 5, 130.0f, 120.0f, 110.0f, 0xC0);
    grid(0, 5, 20.0f, 140.0f, 100.0f, 0x20);
    for (i = 0; i < (int)s_nidx / 2; i += 3) {   /* interleave: slots alternate owners */
        uint32_t t[3];
        memcpy(t, &s_idx[i], sizeof t);
        memmove(&s_idx[i], &s_idx[s_nidx - 3 - (uint32_t)i], sizeof t);
        memcpy(&s_idx[s_nidx - 3 - (uint32_t)i], t, sizeof t);
    }
    set_constant(97, 0.0f, 0.0f, 0.0f, 0.0f);
    check(indexed_vs_expanded("colliding slots", &copied) && copied == 3 * (96 - 25),
          "indices 1024 and 4096 apart in one batch keep their own vertices");

    /* ── a program that writes c[]: c[100] += v1; oPos = v0 + c[100] ───── */
    ins(prog_w[0], MAC_ADD, (Src){ MUX_CONST, 0 }, none, (Src){ MUX_INPUT, 0 }, 1, 100, 0, 100, 0);
    ins(prog_w[1], MAC_ADD, v_in, none, c_in, 0, 100, 1, 0, 0);
    ins(prog_w[2], MAC_MOV, (Src){ MUX_INPUT, 0 }, none, none, 3, 0, 1, 3, 1);
    load_program((const uint32_t (*)[4])prog_w, 3);
    s_nidx = 0;
    grid(0, 4, 8.0f, 8.0f, 60.0f, 0x60);
    for (i = 0; i < 16; i++) {
        float d[2] = { 3.0f, 2.0f };
        memcpy(s_mem + OFS_AT + 8u * (uint32_t)i, d, 8);
    }
    m(0x1E98, 1);                            /* _PROGRAM_CXT_WRITE_EN */
    set_constant(100, 0.0f, 0.0f, 0.0f, 0.0f);
    {
        /* indexed_vs_expanded draws twice; c[100] has to start from 0 both
         * times, so the expanded draw gets its own reset. Done by hand here. */
        static uint32_t seq[MAX_IDX];
        uint64_t a0, r0, a1, r1;
        uint32_t k, diff = 0, drawn = 0;

        memset(s_mem + COLOR_AT, 0, (size_t)W * H * 4);
        arrays(POS_AT, DIFF_AT, OFS_AT);
        nv2a_vertex_reuse_counts(&a0, &r0);
        draw(s_idx, s_nidx);
        nv2a_vertex_reuse_counts(&a1, &r1);
        memcpy(s_indexed, s_mem + COLOR_AT, sizeof s_indexed);
        for (k = 0; k < s_nidx; k++) {
            memcpy(s_mem + XPOS_AT + 12u * k, s_mem + POS_AT + 12u * s_idx[k], 12);
            memcpy(s_mem + XDIFF_AT + 4u * k, s_mem + DIFF_AT + 4u * s_idx[k], 4);
            memcpy(s_mem + XOFS_AT + 8u * k, s_mem + OFS_AT + 8u * s_idx[k], 8);
            seq[k] = k;
        }
        set_constant(100, 0.0f, 0.0f, 0.0f, 0.0f);
        memset(s_mem + COLOR_AT, 0, (size_t)W * H * 4);
        arrays(XPOS_AT, XDIFF_AT, XOFS_AT);
        draw(seq, s_nidx);
        for (k = 0; k < W * H; k++) {
            uint32_t want, got;
            memcpy(&want, s_mem + COLOR_AT + 4u * k, 4);
            memcpy(&got, s_indexed + 4u * k, 4);
            drawn += want != 0;
            diff += want != got;
        }
        printf("  c[] written: %u indices, %u pixels drawn, %u differ; %llu of"
               " %llu vertices copied\n", s_nidx, drawn, diff,
               (unsigned long long)(r1 - r0), (unsigned long long)(a1 - a0));
        check(drawn > 1000 && diff == 0 && r1 == r0 && a1 - a0 == s_nidx,
              "a program writing c[] runs every index: nothing copied, same picture");
    }
    m(0x1E98, 0);

    printf(s_fail ? "FAIL\n" : "PASS\n");
    return s_fail;
}
