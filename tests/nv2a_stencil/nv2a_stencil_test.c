/* The stencil test on the software rasteriser: functions, operations, masks,
 * what a failed depth or alpha test does, clears, and that a pixel two
 * triangles share counts once.
 *
 * The stencil is read back as a title can: the D24S8 buffer copied as a
 * LIN_A8R8G8B8 texture has it in the low byte (tests/nv2a_shadow_map). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define W 16
#define H 16
#define COLOR_AT  0x10000u
#define ZETA_AT   0x20000u
#define POS_AT    0x40000u
#define TC_AT     0x41000u
#define DIFF_AT   0x42000u
#define COPY_AT   0x44000u
#define ZETA16_AT 0x48000u
#define MEM_BYTES 0x50000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
/* Memory model 2 is off here. */
int xbox_mem2_phys_to_guest(uint32_t pa, uint32_t *va) { (void)pa; (void)va; return 0; }
int xbox_mem2_arena_has(uint32_t va, uint32_t bytes) { (void)va; (void)bytes; return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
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
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
void xbox_RegisterTitleEvent(uint32_t guest_va) { (void)guest_va; }
void xbox_SetTitleEvent(uint32_t guest_va) { (void)guest_va; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { KEEP = 0x1E00, ZERO = 0, REPLACE = 0x1E01, INCR = 0x1E02, DECR = 0x1E03,
       INVERT = 0x150A, INCR_WRAP = 0x8507, DECR_WRAP = 0x8508 };

static void two_triangles(const float c[6][2], float z, uint32_t argb)
{
    uint32_t i;

    for (i = 0; i < 6; i++) {
        float p[3] = { c[i][0], c[i][1], z }, t[3] = { c[i][0], c[i][1], 0 };
        memcpy(s_mem + POS_AT + 12u * i, p, 12);
        memcpy(s_mem + TC_AT + 12u * i, t, 12);
        memcpy(s_mem + DIFF_AT + 4u * i, &argb, 4);
    }
    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    m(0x1810, 5u << 24);                           /* DRAW_ARRAYS: 6 from 0 */
    m(0x17FC, 0);
}

/* From x0 to x1 over the full height. The edge the two triangles share runs
 * through pixel centres when the quad is square. */
static void quad(float x0, float x1, float z, uint32_t argb)
{
    const float c[6][2] = { {x0, 0}, {x1, 0}, {x1, H}, {x0, 0}, {x1, H}, {x0, H} };
    two_triangles(c, z, argb);
}

static void func(uint32_t f, uint32_t ref, uint32_t mask)
{
    m(0x0364, f); m(0x0368, ref); m(0x036C, mask);
}

static void ops(uint32_t fail, uint32_t zfail, uint32_t zpass)
{
    m(0x0370, fail); m(0x0374, zfail); m(0x0378, zpass);
}

static void clear(uint32_t what, uint32_t stencil)
{
    m(0x1D8C, 0xFFFFFF00u | stencil);              /* ZSTENCIL_CLEAR_VALUE */
    m(0x1D94, what);                               /* CLEAR_SURFACE */
}

static uint32_t word(uint32_t at, uint32_t x, uint32_t y)
{
    uint32_t v;
    memcpy(&v, s_mem + at + 4u * (y * W + x), 4);
    return v;
}

/* The buffer's words into COPY_AT, with every test off. */
static void copy(void)
{
    m(0x032C, 0); m(0x030C, 0); m(0x035C, 0); m(0x0300, 0);
    m(0x0210, COPY_AT);
    m(0x1E70, 1); m(0x0288, 8u); m(0x028C, 0x18u << 8);   /* T0 */
    quad(0, W, 0, 0xFFFFFFFFu);
    m(0x1E70, 0); m(0x0288, 4u); m(0x028C, 0x14u << 8);   /* diffuse */
    m(0x0210, COLOR_AT);
    m(0x032C, 1); m(0x030C, 1); m(0x035C, 1);
}

/* Every pixel's stencil from column x0 to x1 is `want`. */
static void all(uint32_t x0, uint32_t x1, uint32_t want, const char *what)
{
    uint32_t x, y, bad = 0;

    for (y = 0; y < H; y++)
        for (x = x0; x < x1; x++)
            if ((word(COPY_AT, x, y) & 0xFF) != want && !bad++)
                printf("FAIL %s: (%u,%u) is %02X, want %02X\n", what, x, y,
                       word(COPY_AT, x, y) & 0xFF, want);
    s_fail += bad != 0;
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t i, k;

#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=1");
#else
    setenv("RECOMP_RASTER_THREADS", "1", 1);
#endif

    m(0x0208, 0x0128);                             /* SURFACE_FORMAT: linear A8R8G8B8, Z24S8 */
    m(0x0200, (uint32_t)W << 16);                  /* CLIP_HORIZONTAL */
    m(0x0204, (uint32_t)H << 16);                  /* CLIP_VERTICAL */
    m(0x020C, ((W * 4u) << 16) | (W * 4u));        /* SURFACE_PITCH: zeta, colour */
    m(0x0210, COLOR_AT);
    m(0x0214, ZETA_AT);
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));       /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));        /* attr 3: D3DCOLOR */
    m(0x1744, TC_AT);   m(0x1784, 2 | (3 << 4) | (12 << 8));       /* attr 9: float3 */
    m(0x1E60, 0);                                  /* COMBINER_CONTROL: no general stages */
    m(0x1E70, 0); m(0x0288, 4u); m(0x028C, 0x14u << 8);
    m(0x0358, 0x01010101u);                        /* COLOR_MASK */
    m(0x032C, 1);                                  /* STENCIL_TEST_ENABLE */
    m(0x0360, 0xFF);                               /* STENCIL_MASK */

    /* Before a title sends its first matrix, positions are taken for pixels
     * and go through a rasteriser of their own: no depth, but the stencil. */
    clear(3, 0x40);
    func(0x207, 0, 0xFF);
    ops(ZERO, ZERO, INCR);
    quad(0, W, 0, 0xFF0A0B0Cu);
    func(0x200, 0, 0xFF);
    ops(INVERT, ZERO, ZERO);
    quad(0, W / 2 + 1, 0, 0xFF0D0E0Fu);

    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);                  /* composite: positions are pixels */
    m(0x1B00, ZETA_AT);                            /* stage 0: the depth buffer as colour */
    m(0x1B04, (0x12u << 8) | (1u << 16));
    m(0x1B08, 3u | (3u << 8));
    m(0x1B10, (W * 4u) << 16);
    m(0x1B14, (1u << 24) | (1u << 16));
    m(0x1B1C, ((uint32_t)W << 16) | H);
    m(0x030C, 1); m(0x0354, 0x201); m(0x035C, 1);  /* depth test LESS, writes on */
    copy();
    all(0, W / 2 + 1, 0xBE, "screen space, failed");
    all(W / 2 + 1, W, 0x41, "screen space, passed");
    CHECK(word(COLOR_AT, 3, 9) == 0xFF0A0B0Cu, "screen space: %08X", word(COLOR_AT, 3, 9));

    /* Operations on a pixel that passes. The quad is square: a pixel on its
     * diagonal counts once. */
    {
        static const struct { uint32_t op, from, to; } t[] = {
            { KEEP, 0x40, 0x40 }, { ZERO, 0x40, 0 }, { REPLACE, 0x40, 0x0F },
            { INCR, 0x40, 0x41 }, { INCR, 0xFF, 0xFF }, { INCR_WRAP, 0xFF, 0 },
            { INCR_WRAP, 0x40, 0x41 }, { DECR, 0x40, 0x3F }, { DECR, 0, 0 },
            { DECR_WRAP, 0, 0xFF }, { DECR_WRAP, 0x40, 0x3F }, { INVERT, 0x41, 0xBE },
        };
        func(0x207, 0x0F, 0xFF);
        for (i = 0; i < sizeof t / sizeof t[0]; i++) {
            char what[32];
            clear(3, t[i].from);
            ops(ZERO, ZERO, t[i].op);
            quad(0, W, 1000.0f, 0xFFFFFFFFu);
            copy();
            snprintf(what, sizeof what, "op %X on %02X", t[i].op, t[i].from);
            all(0, W, t[i].to, what);
        }
        /* The same with the triangles turned the other way round. */
        clear(3, 0x40);
        ops(ZERO, ZERO, INCR);
        quad(W, 0, 1000.0f, 0xFFFFFFFFu);
        copy();
        all(0, W, 0x41, "turned round");
        /* A level edge through row 8's pixel centres, one triangle above it
         * and one below, wound alike and then not. */
        for (i = 0; i < 2; i++) {
            const float c[6][2] = { {-40, 8.5f}, {8, -90}, {56, 8.5f},
                                    {i ? -40.0f : 56.0f, 8.5f}, {8, 107}, {i ? 56.0f : -40.0f, 8.5f} };
            clear(3, 0x40);
            two_triangles(c, 1000.0f, 0xFFFFFFFFu);
            copy();
            all(0, W, 0x41, i ? "level edge, wound apart" : "level edge, wound alike");
        }
    }

    /* The write mask keeps the other bits; the function mask hides them. */
    clear(3, 0x45);
    m(0x0360, 0x0F);
    ops(KEEP, KEEP, INVERT);
    func(0x202, 0x4A, 0xF0);                       /* EQUAL in the top four bits */
    quad(0, W, 1000.0f, 0xFFFFFFFFu);
    copy();
    all(0, W, 0x4A, "masks");
    m(0x0360, 0xFF);

    /* The functions, reference against stored: below, equal, above. */
    {
        static const uint8_t pass[8][3] = { {0,0,0}, {1,0,0}, {0,1,0}, {1,1,0},
                                            {0,0,1}, {1,0,1}, {0,1,1}, {1,1,1} };
        m(0x030C, 0);
        for (i = 0; i < 8; i++)
            for (k = 0; k < 3; k++) {
                clear(3, 0x40);
                memset(s_mem + COLOR_AT, 0x11, 4u * W * H);
                func(0x200 + i, 0x3F + k, 0xFF);
                ops(KEEP, KEEP, KEEP);
                quad(0, W, 1000.0f, 0xFF223344u);
                CHECK((word(COLOR_AT, 3, 9) == 0xFF223344u) == pass[i][k],
                      "function %X, reference %02X: %08X", 0x200 + i, 0x3F + k,
                      word(COLOR_AT, 3, 9));
            }
        m(0x030C, 1);
    }

    /* Which operation: stencil failed, depth failed, both passed. A failure
     * draws nothing and leaves the depth. */
    for (i = 0; i < 3; i++) {
        static const uint32_t want[3] = { 0x41, 0x3F, 0 };
        clear(3, 0x40);
        func(0x207, 0, 0xFF);
        ops(KEEP, KEEP, KEEP);
        quad(0, W, 1000.0f, 0xFF000000u);
        ops(ZERO, DECR, INCR);
        func(i == 2 ? 0x200 : 0x207, 0, 0xFF);
        quad(0, W, i == 1 ? 2000.0f : 500.0f, 0xFF00FF00u);
        copy();
        all(0, W, want[i], "which operation");
        CHECK(word(COLOR_AT, 3, 9) == (i ? 0xFF000000u : 0xFF00FF00u), "case %u: colour %08X",
              i, word(COLOR_AT, 3, 9));
        CHECK(word(COPY_AT, 3, 9) >> 8 == (i ? 1000u : 500u), "case %u: depth %u", i,
              word(COPY_AT, 3, 9) >> 8);
    }

    /* A pixel the alpha test cuts leaves the stencil alone, also one the
     * depth or the stencil test would have failed. */
    for (i = 0; i < 6; i++) {
        uint32_t alpha = i < 3 ? 0x00u : 0xFFu;
        static const uint32_t want[3] = { 0x41, 0x3F, 0 };
        clear(3, 0x40);
        m(0x030C, 1);
        func(0x207, 0, 0xFF);
        ops(KEEP, KEEP, KEEP);
        quad(0, W, 1000.0f, 0xFF000000u);
        m(0x0300, 1); m(0x033C, 0x204); m(0x0340, 0x7F);   /* alpha > 0x7F */
        ops(ZERO, DECR, INCR);
        func(i % 3 == 2 ? 0x200 : 0x207, 0, 0xFF);
        quad(0, W, i % 3 == 1 ? 2000.0f : 500.0f, alpha << 24);
        copy();
        all(0, W, i < 3 ? 0x40 : want[i % 3], "alpha test");
    }

    /* Clears: depth alone, stencil alone, and only inside the clip. */
    clear(3, 0x40);
    clear(1, 0x77);
    copy();
    all(0, W, 0x40, "depth clear");
    func(0x207, 0, 0xFF);
    ops(KEEP, KEEP, KEEP);
    quad(0, W, 1000.0f, 0xFFFFFFFFu);
    m(0x0200, (uint32_t)(W / 2) << 16);
    clear(2, 0x22);
    m(0x0200, (uint32_t)W << 16);
    copy();
    all(0, W / 2, 0x22, "stencil clear");
    all(W / 2, W, 0x40, "stencil clear outside the clip");
    CHECK(word(COPY_AT, 3, 9) >> 8 == 1000u, "stencil clear: depth %u", word(COPY_AT, 3, 9) >> 8);
    /* A swizzled surface's is CLEAR_RECT, whatever the clip. */
    m(0x0208, 0x04040228);
    m(0x0200, 2u << 16);
    m(0x1D98, (11u << 16) | 4); m(0x1D9C, (uint32_t)(H - 1) << 16);
    clear(2, 0x33);
    m(0x0208, 0x0128);
    m(0x0200, (uint32_t)W << 16);
    copy();
    all(0, 4, 0x22, "swizzled clear, left of it");
    all(4, 12, 0x33, "swizzled clear");
    all(12, W, 0x40, "swizzled clear, right of it");
    clear(2, 0x44);
    copy();
    all(0, W, 0x44, "a linear surface's clear, by the clip");

    /* The test off, and a Z16 surface, which has no stencil: all is drawn. */
    func(0x200, 0, 0xFF);
    ops(ZERO, ZERO, ZERO);
    m(0x032C, 0);
    quad(0, W, 500.0f, 0xFF010203u);
    CHECK(word(COLOR_AT, 3, 9) == 0xFF010203u, "test off: %08X", word(COLOR_AT, 3, 9));
    copy();
    all(0, W, 0x44, "test off");
    m(0x0208, 0x0118);                             /* Z16 */
    m(0x0214, ZETA16_AT);
    m(0x1D8C, 0xFFFF); m(0x1D94, 3);
    quad(0, W, 500.0f, 0xFF040506u);
    CHECK(word(COLOR_AT, 3, 9) == 0xFF040506u, "Z16: %08X", word(COLOR_AT, 3, 9));

    if (!s_fail)
        printf("nv2a stencil: ok\n");
    return s_fail ? 1 : 0;
}
