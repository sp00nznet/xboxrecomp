/* The executor's fixed-function path, seen through a render back end.
 *
 * Methods go in as a title's pushbuffer would deliver them, a fake back end
 * records what the executor hands it, and the numbers are checked by hand:
 *
 *   - a composite matrix and viewport offset put a triangle where the
 *     transform says, scaled by the surface's anti-aliasing factor;
 *   - fixed-function lighting replaces the vertex colour with the light sum;
 *   - the fixed function places a vertex on the same bits as a program that
 *     ends as D3D's do (DP4s, RCC, MAD), for passes drawn with depth EQUAL;
 *   - the render state carries the stencil registers, with the hardware's
 *     reset values until the title writes them;
 *   - the semaphore release lands where the title said, method 0x0310 on
 *     subchannel 5 is latched into PGRAPH 0x400B10, and clears and flips reach
 *     the back end.
 *
 * Guest memory is a buffer, addressed by the offsets the title would use
 * (the executor treats a DMA offset below the image as a plain address when
 * the image bounds are 0). */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "nv2a_backend_fixture.h"
#include "nv2a_vsh_interp.h"

#define MEM_BYTES 0x10000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;   /* #189 made the stack placement runtime state */
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
static int s_dma_walk = 1;
static uint32_t s_d3d_sem_va;                         /* D3D's semaphore, if any */
static uint32_t d3d_sem_va(void) { return s_d3d_sem_va; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
static uint32_t s_fence_va;                           /* the mirrored fence word, if any */
uint32_t xbox_Nv2aFenceWordVa(void) { return s_fence_va; }
int nv2a_pb_dma_walk(void) { return s_dma_walk; }    /* RECOMP_PB_WALK=dma: 0x0310 is latched */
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

/* ---- the fake back end ------------------------------------------------- */
static Nv2aBackendFixture s_be;

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static uint32_t get32(uint32_t at) { uint32_t v; memcpy(&v, s_mem + at, 4); return v; }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

/* A vertex program instruction's source `which` (A, B, C): mux 1 temp, 2 input,
 * 3 constant; register; swizzle. */
static void vsh_src(uint32_t w[4], int which, uint32_t mux, uint32_t reg, uint32_t swz)
{
    if (which == 0) { w[1] |= swz; w[2] |= (mux << 26) | (reg << 28); }
    else if (which == 1) { w[2] |= (swz << 17) | (mux << 11) | (reg << 13); }
    else { w[2] |= (swz << 2) | (reg >> 2); w[3] |= (mux << 28) | ((reg & 3) << 30); }
}

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)
static int near_(float a, float b) { return fabsf(a - b) < 1e-3f; }

int main(void)
{
    uint32_t i;

    nv2a_backend_fixture_init(&s_be);
    nv2a_backend_register(nv2a_backend_fixture_bind(&s_be));

    /* The flip hold is opt-in: unset, RECOMP_FLIP_PACING leaves every flip
     * completing at once and method 0x100 an unhandled no-op, as before. */
    if (!getenv("RECOMP_FLIP_PACING")) {
        extern int nv2a_pb_exec_flip_pacing(void);
        CHECK(nv2a_pb_exec_flip_pacing() == 0);
    }

    /* A 640x480 surface at 2x2 anti-aliasing: SET_SURFACE_CLIP is in logical
     * pixels, the real surface is 1280x960 with a 5120-byte pitch. */
    m(0x0208, 0x2008);                       /* SET_SURFACE_FORMAT: A8R8G8B8, AA 2x2 */
    m(0x0200, 640u << 16);                   /* CLIP_HORIZONTAL: x 0, width 640 */
    m(0x0204, 480u << 16);                   /* CLIP_VERTICAL */
    m(0x020C, 5120);                         /* SET_SURFACE_PITCH */
    m(0x0210, 0x8000);                       /* SET_SURFACE_COLOR_OFFSET */

    /* Composite matrix: viewport scale for a 640x480 logical surface, y down.
     * clip = (320 x + 320, -240 y + 240, z, 1). */
    {
        const float M[16] = { 320, 0, 0, 320,
                              0, -240, 0, 240,
                              0, 0, 1, 0,
                              0, 0, 0, 1 };
        for (i = 0; i < 16; i++)
            mf(0x0680 + 4 * i, M[i]);
    }
    m(0x1E94, 0);                            /* TRANSFORM_EXECUTION_MODE: fixed */

    /* One triangle: float3 positions, D3DCOLOR diffuse, float3 normal. */
    putf(0x2000, -1); putf(0x2004, -1); putf(0x2008, 0);
    putf(0x200C,  1); putf(0x2010, -1); putf(0x2014, 0);
    putf(0x2018,  0); putf(0x201C,  1); putf(0x2020, 0);
    for (i = 0; i < 3; i++) {
        put32(0x3000 + 4 * i, 0xFF804020u);
        putf(0x4000 + 12 * i, 0); putf(0x4004 + 12 * i, 0); putf(0x4008 + 12 * i, 1);
    }
    m(0x1720, 0x2000); m(0x1760, 2 | (3 << 4) | (12 << 8));        /* attr 0: float3 */
    m(0x172C, 0x3000); m(0x176C, 0 | (4 << 4) | (4 << 8));         /* attr 3: D3DCOLOR */
    m(0x1728, 0x4000); m(0x1768, 2 | (3 << 4) | (12 << 8));        /* attr 2: float3 */

    /* Stencil: untouched, the hardware's reset values reach the back end. */
    m(0x17FC, 5);                            /* BEGIN_END: triangles */
    m(0x1810, 2u << 24);                     /* DRAW_ARRAYS: start 0, 3 vertices */
    m(0x17FC, 0);

    CHECK(s_be.draws == 1);
    CHECK(s_be.count == 3);
    CHECK(s_be.surf.aa_sx == 2 && s_be.surf.aa_sy == 2);
    CHECK(s_be.surf.width == 1280 && s_be.surf.height == 960);
    CHECK(s_be.surf.pitch == 5120 && s_be.surf.bytes_per_pixel == 4);
    CHECK(!s_be.textured);
    /* (-1,-1) -> (0, 480) -> x2 = (0, 960); (1,-1) -> (640, 480) -> (1280, 960);
     * (0, 1) -> (320, 0) -> (640, 0). */
    CHECK(near_(s_be.v[0].x, 0)    && near_(s_be.v[0].y, 960));
    CHECK(near_(s_be.v[1].x, 1280) && near_(s_be.v[1].y, 960));
    CHECK(near_(s_be.v[2].x, 640)  && near_(s_be.v[2].y, 0));
    CHECK(near_(s_be.v[0].rhw, 1.0f));
    CHECK(s_be.v[0].diffuse == 0xFF804020u);          /* the vertex colour, unlit */
    CHECK(s_be.rs.stencil_func == 0x207 && s_be.rs.stencil_func_mask == 0xFF);
    CHECK(s_be.rs.stencil_write_mask == 0xFF);
    CHECK(s_be.rs.stencil_fail == 0x1E00 && s_be.rs.stencil_zfail == 0x1E00
       && s_be.rs.stencil_zpass == 0x1E00);
    CHECK(s_be.rs.stencil_enable == 0);

    /* The viewport offset (c[59]) is added after the divide, then scaled. */
    mf(0x0A20, 10.0f);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.draws == 2);
    CHECK(near_(s_be.v[0].x, 20.0f));                 /* (0 + 10) * 2 */
    mf(0x0A20, 0.0f);

    /* Stencil state written by the title arrives as written. */
    m(0x032C, 1);                                     /* SET_STENCIL_TEST_ENABLE */
    m(0x0364, 0x206);                                 /* FUNC: GL_GEQUAL */
    m(0x0368, 5);                                     /* FUNC_REF */
    m(0x0378, 0x1E02);                                /* OP_ZPASS: GL_INCR */
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.rs.stencil_enable == 1 && s_be.rs.stencil_func == 0x206);
    CHECK(s_be.rs.stencil_ref == 5 && s_be.rs.stencil_zpass == 0x1E02);

    /* Lighting. The triangle's normal is +z and the model-view matrix is the
     * identity, so vertex 0, at (-1, -1, 0), sees both lights head on (N.L = 1).
     * Every term stays below 1, so none of them hides in the clamp:
     *   light 0, infinite, diffuse r 0.5, with scene ambient r 0.1: r = 0.6;
     *   light 1, local at (-1, -1, 2), distance 2, diffuse g 0.8, attenuation
     *   1 / (1 + 0.25 d^2) = 1/2: g = 0.4;
     * alpha comes from the material. */
    {
        const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        for (i = 0; i < 16; i++)
            mf(0x0480 + 4 * i, I[i]);                 /* model-view */
    }
    m(0x0314, 1);                                     /* SET_LIGHTING_ENABLE */
    m(0x03BC, 1 | (2u << 2));                         /* light 0 infinite, light 1 local */
    mf(0x1000 + 0x0C, 0.5f);                          /* light 0 diffuse r */
    mf(0x1000 + 0x34 + 8, 1.0f);                      /* light 0 direction z */
    mf(0x1080 + 0x0C + 4, 0.8f);                      /* light 1 diffuse g */
    mf(0x1080 + 0x24, 10.0f);                         /* light 1 range */
    mf(0x1080 + 0x5C, -1.0f); mf(0x1080 + 0x60, -1.0f); mf(0x1080 + 0x64, 2.0f);
    mf(0x1080 + 0x68, 1.0f);                          /* constant attenuation */
    mf(0x1080 + 0x6C, 0.0f);                          /* linear */
    mf(0x1080 + 0x70, 0.25f);                         /* quadratic */
    mf(0x0A10, 0.1f);                                 /* scene ambient r */
    mf(0x03B4, 1.0f);                                 /* material alpha */
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.v[0].diffuse == 0xFF996600u);          /* (153, 102, 0) = (0.6, 0.4, 0) */
    mf(0x0A10, 0.0f);                                 /* without the ambient ... */
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.v[0].diffuse != 0xFF996600u);         /* ... the colour moves */
    mf(0x1080 + 0x24, 1.0f);                          /* light 1 out of range: only light 0 */
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK((s_be.v[0].diffuse & 0x0000FF00u) == 0);

    /* Emission from the vertex, whose colour is 0x804020: added as SET_MATERIAL_EMISSION
     * says (1, as D3D sets it), to the scene's ambient and the lights; likewise ambient,
     * with the global one there. Without COLOR_MATERIAL the register is not read. */
    m(0x03BC, 1);
    mf(0x1000 + 0x0C, 0.2f);
    mf(0x0A10, 0.2f);
    for (i = 0; i < 3; i++)
        mf(0x03A8 + 4 * i, 1.0f);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.v[0].diffuse == 0xFF660000u);          /* 0.2 + 0.2 */
    m(0x0298, 1);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.v[0].diffuse == 0xFFE64020u);          /* and 0x80 / 255, ... */
    for (i = 0; i < 3; i++)
        mf(0x03A8 + 4 * i, 0.5f);
    m(0x0298, 1u << 2);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.v[0].diffuse == 0xFFA62010u);
    m(0x0298, 2);                                     /* the specular colour */
    m(0x1730, 0x3100); m(0x1770, 0 | (4 << 4) | (4 << 8));
    for (i = 0; i < 3; i++)
        put32(0x3100 + 4 * i, 0xFF00FF00u);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.v[0].diffuse == 0xFF668000u);
    m(0x1770, 2);
    m(0x0298, 0);
    for (i = 0; i < 3; i++)
        mf(0x03A8 + 4 * i, 0.0f);
    mf(0x0A10, 0.0f);
    m(0x0314, 0);

    /* A texture matrix, row by row, for stage 0 where it is enabled. On a 1x1
     * texture u and v are the coordinates themselves: vertex 1's (3, 4) become
     * (-2 * 4 + 0.5, 3 * 3 + 0.25). */
    {
        static const float tm[16] = { 0, -2, 0, 0.5f,   3, 0, 0, 0.25f,
                                      0, 0, 1, 0,       0, 0, 0, 2 };

        m(0x1B04, 2u << 4 | 6u << 8 | 1u << 16);   /* stage 0: 2D, A8R8G8B8 swizzled, 1x1 */
        for (i = 0; i < 6; i++)
            putf(0x4800 + 4 * i, (float)(i + 1));
        m(0x1720 + 4 * 9, 0x4800); m(0x1760 + 4 * 9, 2 | (2 << 4) | (8 << 8));  /* attr 9: float2 */
        for (i = 0; i < 16; i++)
            mf(0x06C0 + 4 * i, tm[i]);
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 3) && near_(s_be.v[1].v, 4));
        m(0x0420, 1);                                 /* SET_TEXTURE_MATRIX_ENABLE, stage 0 */
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, -7.5f) && near_(s_be.v[1].v, 9.25f));
        m(0x0420, 0);
        m(0x1760 + 4 * 9, 2);
        m(0x1B04, 0);
    }

    /* Stage 0's coordinates from the normal and the view direction, on a 1x1
     * texture. Vertex 1 is at (1, 1, 1) before the eye, its normal at
     * (0, 0.6, -0.8); the stream's coordinates are (7, 8). */
    {
        static const float mv[16] = { 0, -1, 0, 0,   1, 0, 0, 0,   0, 0, 1, 1,   0, 0, 0, 1 };
        static const float inv[16] = { 0, -2, 0, 0,   2, 0, 0, 0,   0, 0, 2, 0 };
        static const float twice[16] = { 2, 0, 0, 0,   0, 2, 0, 0,   0, 0, 2, 0,   0, 0, 0, 1 };
        static const float I[16] = { 1, 0, 0, 0,   0, 1, 0, 0,   0, 0, 1, 0,   0, 0, 0, 1 };

        m(0x1B04, 2u << 4 | 6u << 8 | 1u << 16);
        for (i = 0; i < 3; i++) {
            putf(0x4A00 + 12 * i, 0.6f); putf(0x4A04 + 12 * i, 0); putf(0x4A08 + 12 * i, -0.8f);
            putf(0x4900 + 8 * i, 7); putf(0x4904 + 8 * i, 8);
        }
        m(0x1728, 0x4A00); m(0x1768, 2 | (3 << 4) | (12 << 8));        /* attr 2: float3 */
        m(0x1720 + 4 * 9, 0x4900); m(0x1760 + 4 * 9, 2 | (2 << 4) | (8 << 8));
        for (i = 0; i < 16; i++) {
            mf(0x0480 + 4 * i, mv[i]);
            mf(0x0580 + 4 * i, inv[i]);
            mf(0x06C0 + 4 * i, twice[i]);
        }
        for (i = 0; i < 3; i++)
            m(0x03C0 + 4 * i, 0x8511);               /* the normal, as long as it is */
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 0) && near_(s_be.v[1].v, 1.2f));
        m(0x03A4, 1);                                 /* SET_NORMALIZATION_ENABLE */
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 0) && near_(s_be.v[1].v, 0.6f));
        for (i = 0; i < 3; i++)
            m(0x03C0 + 4 * i, 0x8512);               /* the view direction, reflected */
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 0.57735f) && near_(s_be.v[1].v, 0.71591f));
        m(0x0420, 1);                                 /* through the matrix */
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 1.15470f) && near_(s_be.v[1].v, 1.43183f));
        m(0x0420, 0);
        m(0x03C0, 0);                                 /* each for itself */
        m(0x03C8, 0);
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 7) && near_(s_be.v[1].v, 0.71591f));
        m(0x03C0, 0x2402);                            /* a sphere map */
        m(0x03C4, 0x2402);
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 0.67297f) && near_(s_be.v[1].v, 0.71449f));
        m(0x1768, 2);                                 /* no normal: the stream's */
        m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
        CHECK(near_(s_be.v[1].u, 7) && near_(s_be.v[1].v, 8));

        m(0x03C0, 0);
        m(0x03C4, 0);
        m(0x03A4, 0);
        m(0x1728, 0x4000); m(0x1768, 2 | (3 << 4) | (12 << 8));
        m(0x1760 + 4 * 9, 2);
        m(0x1B04, 0);
        for (i = 0; i < 16; i++)
            mf(0x0480 + 4 * i, I[i]);
    }

    /* Anti-aliasing off: the same transform lands unscaled. */
    m(0x0208, 0x0008);
    m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0);
    CHECK(s_be.surf.aa_sx == 1 && s_be.surf.width == 640);
    CHECK(near_(s_be.v[1].x, 640.0f) && near_(s_be.v[1].y, 480.0f));

    /* The same triangle with its vertices in the pushbuffer: an inline array,
     * packed as the formats above say, then immediate mode. */
    {
        static const float at[3][3] = { { -1, -1, 0 }, { 1, -1, 0 }, { 0, 1, 0 } };
        int draws = s_be.draws, way, k;

        for (way = 0; way < 2; way++) {
            m(0x17FC, 5);
            for (i = 0; i < 3; i++) {
                if (way == 0) {
                    for (k = 0; k < 3; k++)
                        mf(0x1818, at[i][k]);             /* INLINE_ARRAY: position */
                    mf(0x1818, 0); mf(0x1818, 0); mf(0x1818, 1);       /* normal */
                    m(0x1818, 0xFF804020u);                            /* diffuse */
                } else {
                    m(0x1940 + 4 * 3, 0xFF204080u);       /* SET_VERTEX_DATA4UB, diffuse */
                    for (k = 0; k < 3; k++)
                        mf(0x1500 + 4 * k, at[i][k]);     /* SET_VERTEX3F */
                }
            }
            m(0x17FC, 0);
            CHECK(s_be.draws == draws + 1 + way && s_be.count == 3);
            CHECK(near_(s_be.v[0].x, 0)   && near_(s_be.v[0].y, 480));
            CHECK(near_(s_be.v[1].x, 640) && near_(s_be.v[1].y, 480));
            CHECK(near_(s_be.v[2].x, 320) && near_(s_be.v[2].y, 0));
            CHECK(s_be.v[0].diffuse == 0xFF804020u);
        }
    }

    /* A triangle strip of four vertices is two triangles. With
     * RECOMP_STRIP_ALT_WINDING the second one (odd) is emitted with its first two
     * vertices swapped so it winds like the first; without it the strip's order
     * is kept (the test runs once each way). Vertex 3 is at (1, 1). */
    {
        const int alt = getenv("RECOMP_STRIP_ALT_WINDING") != NULL;

        putf(0x2024, 1); putf(0x2028, 1); putf(0x202C, 0);
        put32(0x300C, 0xFF804020u);
        putf(0x4024, 0); putf(0x4028, 0); putf(0x402C, 1);
        m(0x17FC, 6); m(0x1810, 3u << 24); m(0x17FC, 0);       /* TRIANGLE_STRIP, 4 vertices */
        CHECK(s_be.count == 6);
        /* triangle 0 is vertices 0 1 2 either way */
        CHECK(near_(s_be.v[0].x, 0.0f)   && near_(s_be.v[1].x, 640.0f) && near_(s_be.v[2].x, 320.0f));
        if (alt) {                                   /* triangle 1: 2 1 3 */
            CHECK(near_(s_be.v[3].x, 320.0f) && near_(s_be.v[4].x, 640.0f) && near_(s_be.v[5].x, 640.0f));
            CHECK(near_(s_be.v[3].y, 0.0f)   && near_(s_be.v[4].y, 480.0f) && near_(s_be.v[5].y, 0.0f));
        } else {                                     /* triangle 1: 1 2 3 */
            CHECK(near_(s_be.v[3].x, 640.0f) && near_(s_be.v[4].x, 320.0f) && near_(s_be.v[5].x, 640.0f));
            CHECK(near_(s_be.v[3].y, 480.0f) && near_(s_be.v[4].y, 0.0f)   && near_(s_be.v[5].y, 0.0f));
        }
    }

    /* A garbage index (the walk is 32 bits wide now) must not reach outside
     * guest memory: start 0xFFFFFF at a 12-byte stride is 200 MB past the
     * array, and the batch is dropped instead of read. The test buffer is
     * 64 KB, so reading it would fault. */
    {
        int draws = s_be.draws;

        m(0x17FC, 5); m(0x1810, 0xFFFFFFu | (2u << 24)); m(0x17FC, 0);
        CHECK(s_be.draws == draws);
    }

    /* The semaphore release lands where the title said. */
    nv2a_pb_set_semaphore_target(0x5000);
    m(0x1D70, 0x1234);
    {
        uint32_t got;
        memcpy(&got, s_mem + 0x5000, 4);
        CHECK(got == 0x1234);
    }

    /* Method 0x0310 on subchannel 5 is latched into PGRAPH 0x400B10; on the
     * 3D subchannel it is SET_DITHER_ENABLE and is not. */
    nv2a_pb_exec_method(5, 0x0310, 0xABCD1234u);
    CHECK(s_pgraph_400b10 == 0xABCD1234u);
    nv2a_pb_exec_method(0, 0x0310, 7);
    CHECK(s_pgraph_400b10 == 0xABCD1234u);

    /* A project that mirrors the fence (no back end names the semaphore): the
     * latch keeps the marker's address and wrap bits but reports the fence bits
     * (2..6) of the mirrored word, so D3D's compare of the two comes out equal. */
    nv2a_pb_set_semaphore_target(0);
    s_fence_va = 0x6000;
    putf(0x6000, 0);
    put32(0x6000, 0x0002D42Fu);                       /* the mirrored word: low 5 bits 0x0F */
    nv2a_pb_exec_method(5, 0x0310, 0xABCD1234u | 0x7Cu);
    CHECK(((s_pgraph_400b10 >> 2) & 0x1Fu) == 0x0Fu);
    CHECK((s_pgraph_400b10 & ~0x7Cu) == (0xABCD1234u & ~0x7Cu));
    s_fence_va = 0;                                   /* no mirror: the marker as it is */
    nv2a_pb_exec_method(5, 0x0310, 0x11111111u);
    CHECK(s_pgraph_400b10 == 0x11111111u);

    /* RECOMP_D3D_CAUGHT_UP_FILL=1 extends the latch to every walker and to
     * the D3D semaphore, while off keeps the old PB_WALK=dma-only path. */
    s_dma_walk = 0;
    nv2a_pb_exec_method(5, 0x0310, 0x22222222u);
    CHECK(s_pgraph_400b10 == 0x11111111u);
    nv2a_pb_set_d3d_semaphore(d3d_sem_va, 1);
    s_d3d_sem_va = 0x6000;
    put32(0x6000, 0x1234566Fu);                       /* low 5 bits 0x0F */
    nv2a_pb_exec_method(5, 0x0310, 0x22222222u | 0x7Cu);
    CHECK(((s_pgraph_400b10 >> 2) & 0x1Fu) == 0x0Fu);
    CHECK((s_pgraph_400b10 & ~0x7Cu) == (0x22222222u & ~0x7Cu));
    /* With a semaphore target set, the fill path keeps the latch aligned with
     * the word the executor releases into. */
    nv2a_pb_set_semaphore_target(0x5000);
    put32(0x5000, 0x12345669u);                       /* low 5 bits 0x09 */
    nv2a_pb_exec_method(5, 0x0310, 0x33333333u | 0x7Cu);
    CHECK(((s_pgraph_400b10 >> 2) & 0x1Fu) == 0x09u);
    CHECK((s_pgraph_400b10 & ~0x7Cu) == (0x33333333u & ~0x7Cu));

    /* Releases: into the target when there is one, else into D3D's word, else
     * nowhere. */
    nv2a_pb_set_d3d_semaphore(d3d_sem_va, 0);
    put32(0x5000, 0);
    put32(0x6000, 0);
    nv2a_pb_exec_method(0, 0x1D70, 0x51u);
    CHECK(get32(0x5000) == 0x51u && get32(0x6000) == 0);
    nv2a_pb_set_semaphore_target(0);
    nv2a_pb_exec_method(0, 0x1D70, 0x52u);
    CHECK(get32(0x5000) == 0x51u && get32(0x6000) == 0x52u);
    s_d3d_sem_va = 0;                                 /* D3D has not built it yet */
    nv2a_pb_exec_method(0, 0x1D70, 0x53u);
    s_d3d_sem_va = 0x6000;
    nv2a_pb_set_d3d_semaphore(NULL, 0);
    nv2a_pb_exec_method(0, 0x1D70, 0x54u);
    CHECK(get32(0x5000) == 0x51u && get32(0x6000) == 0x52u);
    s_d3d_sem_va = 0;
    s_dma_walk = 1;
    nv2a_pb_set_semaphore_target(0x5000);

    /* The same vertices through the fixed function and through a program as
     * D3D's end, with the same matrix, land on the same bits: a title draws a
     * light's pass with a program and a depth test of EQUAL over a
     * fixed-function pass. Dividing by w, the fixed function's quotient
     * missed the program's product by a bit at some vertices. */
    {
        const float M[16] = { 289.7f, 13.1f, 160.3f, 412.9f,
                              -7.3f, -251.9f, 120.1f, 300.7f,
                              0.0301f, 0.1137f, 0.49731f, 1.7313f,
                              0.0317f, 0.1171f, 1.0133f, 2.3719f };
        Nv2aVertex ffp[15];
        uint32_t ins[5][4], k, n = 15, seed = 12345u;

        for (i = 0; i < n * 3; i++) {
            seed = seed * 1103515245u + 12345u;
            putf(0x2000 + 4 * i, (float)((seed >> 8) & 0xFFFF) / 32768.0f - 1.0f);
        }
        for (i = 0; i < 16; i++)
            mf(0x0680 + 4 * i, M[i]);
        for (i = 0; i < 4; i++)
            nv2a_vsh_set_constant(i, &M[4 * i]);
        mf(0x0A20, 0.53125f); mf(0x0A24, 0.53125f); mf(0x0A28, 0.0f);
        m(0x1E94, 0);                                 /* fixed */
        m(0x17FC, 5); m(0x1810, (n - 1) << 24); m(0x17FC, 0);
        CHECK(s_be.count == n);                       /* none clipped: 0 < z < w */
        memcpy(ffp, s_be.v, sizeof ffp);

        /* dp4 o[0].w, v0, c[3]; dp4 o[0].x/.y/.z, v0, c[0..2], the .y one with
         * rcc R1.x, R12.w; mad o[0].xyz, R12, R1.x, c[59]. */
        memset(ins, 0, sizeof ins);
        for (k = 0; k < 4; k++) {
            static const uint32_t row[4] = { 3, 0, 1, 2 }, mask[4] = { 1, 8, 4, 2 };
            ins[k][1] = (7u << 21) | (row[k] << 13);
            vsh_src(ins[k], 0, 2, 0, 0x1B); vsh_src(ins[k], 1, 3, 0, 0x1B);
            ins[k][3] |= (mask[k] << 12) | (1u << 11);
        }
        ins[2][1] |= 3u << 25;
        vsh_src(ins[2], 2, 1, 12, 0xFF);
        ins[2][3] |= (7u << 20) | (8u << 16);
        ins[4][1] = (4u << 21) | (59u << 13);
        vsh_src(ins[4], 0, 1, 12, 0x1B); vsh_src(ins[4], 1, 1, 1, 0x00);
        vsh_src(ins[4], 2, 3, 0, 0x1B);
        ins[4][3] |= (0xEu << 12) | (1u << 11) | 1u;
        for (k = 0; k < 5; k++)
            nv2a_vsh_set_instruction(k, ins[k]);
        m(0x1E94, 2);                                 /* program */
        m(0x17FC, 5); m(0x1810, (n - 1) << 24); m(0x17FC, 0);
        CHECK(s_be.count == n);
        for (i = 0; i < n; i++)
            CHECK(memcmp(&ffp[i].x, &s_be.v[i].x, 3 * sizeof(float)) == 0);
        m(0x1E94, 0);
        mf(0x0A20, 0.0f); mf(0x0A24, 0.0f);
    }

    /* Clears and flips reach the back end. */
    m(0x1D90, 0xFF102030u);                           /* SET_COLOR_CLEAR_VALUE */
    m(0x1D94, 0xF3);                                  /* CLEAR_SURFACE */
    CHECK(s_be.clears == 1 && s_be.clear_flags == 0xF3 && s_be.clear_argb == 0xFF102030u);
    CHECK(s_be.flips == 0);
    m(0x0130, 0);                                     /* FLIP_STALL */
    CHECK(s_be.flips == 1);
    CHECK(s_be.thread_mismatches == 0 && s_be.dropped_events == 0);

    if (!s_fail)
        printf("nv2a fixed-function path through a back end: ok\n");
    return s_fail;
}
