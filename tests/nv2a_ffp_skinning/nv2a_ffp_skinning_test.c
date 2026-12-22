/* Vertex blending in the fixed function: SET_SKIN_MODE and the weights of
 * attribute 1 blend up to four model-view matrices for each vertex, and the
 * composite matrix is the projection alone.
 *
 * The four matrices move a point by (0.5, 0), (2, 0), (0, 4) and (1, 1), so a
 * vertex p with weights w lands at W p + sum of w[i] * move[i], W their sum.
 * Every place below is worked out by hand from that. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nv2a_backend.h"
#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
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
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

static int s_fail;
static const char *s_what = "";
#define CHECK(c) do { if (!(c)) { printf("FAIL %s (line %d): %s\n", s_what, __LINE__, #c); s_fail = 1; } } while (0)
static int near_(float a, float b) { return fabsf(a - b) < 1e-2f; }

static Nv2aBackendFixture s_be;

static void draw(void)
{
    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    m(0x1810, 2u << 24);                           /* DRAW_ARRAYS: 3 from 0 */
    m(0x17FC, 0);
}

/* Draw, and expect the three vertices at these eye-space (x, y, w). */
static void places(const char *what, const float e[3][3])
{
    int draws = s_be.draws, i;

    s_what = what;
    draw();
    CHECK(s_be.draws == draws + 1 && s_be.count == 3);
    for (i = 0; i < 3; i++) {
        float x = 320 * e[i][0] / e[i][2] + 320, y = -240 * e[i][1] / e[i][2] + 240;

        if (!near_(s_be.v[i].x, x) || !near_(s_be.v[i].y, y)
            || !near_(s_be.v[i].rhw, 1 / e[i][2])) {
            printf("FAIL %s: vertex %d at (%g, %g) 1/w %g, want (%g, %g) %g\n", what, i,
                   s_be.v[i].x, s_be.v[i].y, s_be.v[i].rhw, x, y, 1 / e[i][2]);
            s_fail = 1;
        }
    }
}

int main(void)
{
    static const float move[4][2] = { { 0.5f, 0 }, { 2, 0 }, { 0, 4 }, { 1, 1 } };
    static const float P[16] = { 320, 0, 0, 320,   0, -240, 0, 240,   0, 0, 1, 2,   0, 0, 0, 1 };
    static const float at[3][3] = { { -1, -1, 0 }, { 1, -1, 0 }, { 0, 1, 0 } };
    static const float w[3][4] = { { 0.25f, 0.5f, 0.125f, 0.5f }, { 0.5f, 0.25f, 0.25f, 0.25f },
                                   { 1, 0, 0, 0 } };
    static const float mode[8][3][3] = {
        { { -1, -1, 1 },                  { 1, -1, 1 },              { 0, 1, 1 } },
        { { 0.625f, -1, 1 },              { 2.25f, -1, 1 },          { 0.5f, 1, 1 } },
        { { 0.375f, -0.75f, 0.75f },      { 1.5f, -0.75f, 0.75f },   { 0.5f, 1, 1 } },
        { { 0.125f, 0, 1 },               { 1.75f, 0, 1 },           { 0.5f, 1, 1 } },
        { { 0.25f, -0.375f, 0.875f },     { 1.75f, 0, 1 },           { 0.5f, 1, 1 } },
        { { 0.25f, -0.375f, 1 },          { 1.75f, 0, 1 },           { 0.5f, 1, 1 } },
        { { 0.25f, -0.375f, 1.375f },     { 2.25f, 0, 1.25f },       { 0.5f, 1, 1 } },
        { { -0.5f, -1, 1 },               { 1.5f, -1, 1 },           { 0.5f, 1, 1 } },
    };
    static const char *const name[8] = { "off", "x, 1-x", "x y", "x y, the rest", "x y z",
                                         "x y z, the rest", "x y z w", "mode 7: the first matrix" };
    uint32_t i, k;

    nv2a_backend_fixture_init(&s_be);
    nv2a_backend_register(nv2a_backend_fixture_bind(&s_be));

    m(0x0208, 0x0008);                             /* SET_SURFACE_FORMAT: A8R8G8B8 */
    m(0x0200, 640u << 16);
    m(0x0204, 480u << 16);
    m(0x020C, 2560);
    m(0x0210, 0x8000);
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, P[i]);                  /* composite: the projection */
    for (k = 0; k < 4; k++)                        /* model-view 0..3 */
        for (i = 0; i < 16; i++)
            mf(0x0480 + 0x40 * k + 4 * i, i % 5 == 0 ? 1.0f : i == 3 ? move[k][0]
                                        : i == 7 ? move[k][1] : 0.0f);
    for (i = 0; i < 3; i++)
        for (k = 0; k < 4; k++) {
            if (k < 3)
                putf(0x2000 + 12 * i + 4 * k, at[i][k]);
            putf(0x3000 + 16 * i + 4 * k, w[i][k]);
        }
    m(0x1720, 0x2000); m(0x1760, 2 | (3 << 4) | (12 << 8));     /* position: float3 */
    m(0x1724, 0x3000); m(0x1764, 2 | (4 << 4) | (16 << 8));     /* weights: float4 */

    for (k = 0; k < 8; k++) {
        m(0x0328, k);                              /* SET_SKIN_MODE */
        places(name[k], mode[k]);
    }
    m(0x0328, 0);
    places("off again", mode[0]);

    /* Weights as unsigned bytes and as signed shorts: the second matrix alone,
     * then a half of each of the first two. */
    {
        static const float second[3][3] = { { 1, -1, 1 }, { 3, -1, 1 }, { 2, 1, 1 } };
        static const uint8_t bytes[4] = { 0, 255, 0, 0 };
        static const int16_t shorts[2] = { 0, 1 };

        for (i = 0; i < 3; i++) {
            memcpy(s_mem + 0x3100 + 4 * i, bytes, 4);
            memcpy(s_mem + 0x3200 + 4 * i, shorts, 4);
        }
        m(0x0328, 4);
        m(0x1724, 0x3100); m(0x1764, 4 | (4 << 4) | (4 << 8));
        places("unsigned bytes", second);
        m(0x0328, 2);
        m(0x1724, 0x3200); m(0x1764, 5 | (2 << 4) | (4 << 8));
        places("integer shorts", second);
    }

    /* No array: attribute 1's current value is every vertex's, here x = 0.25. */
    {
        static const float quarter[3][3] = { { 0.625f, -1, 1 }, { 2.625f, -1, 1 }, { 1.625f, 1, 1 } };

        m(0x1764, 2);
        mf(0x1A10, 0.25f); mf(0x1A14, 0); mf(0x1A18, 0); mf(0x1A1C, 1);
        m(0x0328, 1);
        places("the current value", quarter);
    }
    /* An array that cannot be read: the first matrix. */
    m(0x1724, 0); m(0x1764, 2 | (4 << 4) | (16 << 8));
    m(0x0328, 6);
    places("no address", mode[7]);
    m(0x1724, 0x3000); m(0x1764, 2 | (4 << 4));
    places("no stride", mode[7]);

    /* Lighting and texture generation see the blended normal. It is (0, 1, 0),
     * and the second matrix, for positions and for normals, turns that to
     * (0, 0, 1); a light shines along z. With x and 1 - x of 0.25, 0.5 and 1
     * the unit normals are (0, 0.316, 0.949), (0, 0.707, 0.707) and (0, 1, 0). */
    {
        static const float turn[16] = { 1, 0, 0, 0,   0, 0, -1, 0,   0, 1, 0, 0,   0, 0, 0, 1 };
        static const float ny[3] = { 0.31623f, 0.70711f, 1 }, nz[3] = { 0.94868f, 0.70711f, 0 };

        s_what = "the blended normal";
        m(0x1764, 2 | (4 << 4) | (16 << 8));
        for (i = 0; i < 16; i++) {
            mf(0x04C0 + 4 * i, turn[i]);
            mf(0x0580 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);
            mf(0x05C0 + 4 * i, turn[i]);
        }
        for (i = 0; i < 3; i++)
            for (k = 0; k < 3; k++)
                putf(0x4000 + 12 * i + 4 * k, k == 1 ? 1.0f : 0.0f);
        m(0x1728, 0x4000); m(0x1768, 2 | (3 << 4) | (12 << 8));     /* normal: float3 */
        m(0x03A4, 1);                              /* SET_NORMALIZATION_ENABLE */
        m(0x0314, 1);                              /* SET_LIGHTING_ENABLE */
        m(0x03BC, 1);                              /* light 0: infinite */
        mf(0x100C, 1);                             /* its diffuse red */
        mf(0x103C, 1);                             /* its direction: z */
        mf(0x03B4, 1);                             /* material alpha */
        m(0x1B04, 2u << 4 | 6u << 8 | 1u << 16);   /* stage 0: a 1x1 texture */
        m(0x03C0, 0x8511); m(0x03C4, 0x8511);      /* SET_TEXGEN_S, T: the normal */
        m(0x0328, 1);
        draw();
        for (i = 0; i < 3; i++) {
            CHECK(near_(s_be.v[i].u, 0) && near_(s_be.v[i].v, ny[i]));
            CHECK(fabsf((float)((s_be.v[i].diffuse >> 16) & 0xFF) - 255 * nz[i]) <= 1);
        }

        /* The title's own matrices are as it left them. */
        s_what = "unskinned after skinned";
        m(0x0328, 0);
        draw();
        for (i = 0; i < 3; i++)
            CHECK(near_(s_be.v[i].v, 1) && (s_be.v[i].diffuse & 0xFFFFFF) == 0);
    }

    if (!s_fail)
        printf("nv2a fixed-function vertex blending: ok\n");
    return s_fail;
}
