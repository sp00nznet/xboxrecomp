/* The fixed function's lighting unit, and the colours of a triangle's back.
 *
 * First the terms of one vertex, d0 diffuse and d1 specular, with the
 * executor's source included to read them: highlights and their curve, a local
 * eye, colours from the vertex, the normals' matrix, spot cones. Then pixels
 * drawn by the CPU rasteriser, with the combiners showing one colour or the
 * other: which side of a triangle shows, for each kind of batch, for one that
 * reaches behind the eye, and for a vertex program's own back colours. */
#include "../../src/kernel/nv2a_pb_exec.c"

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
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static void m3(uint32_t method, float x, float y, float z)
{
    mf(method, x); mf(method + 4, y); mf(method + 8, z);
}

static int s_fail;
static Nv2aVshOutput s_out;

static int is4(const float *v, float x, float y, float z, float w)
{
    return fabsf(v[0] - x) < 1e-3f && fabsf(v[1] - y) < 1e-3f
        && fabsf(v[2] - z) < 1e-3f && fabsf(v[3] - w) < 1e-3f;
}
/* Transform the first vertex; its d0 and d1 are these. */
#define LIT(what, r, g, b, a, r1, g1, b1, a1) do { \
        if (!ffp_vertex(0, &s_out) || !is4(s_out.d0, r, g, b, a) \
            || !is4(s_out.d1, r1, g1, b1, a1)) { \
            printf("FAIL line %d, %s: d0 %g %g %g %g, d1 %g %g %g %g\n", __LINE__, what, \
                   s_out.d0[0], s_out.d0[1], s_out.d0[2], s_out.d0[3], \
                   s_out.d1[0], s_out.d1[1], s_out.d1[2], s_out.d1[3]); \
            s_fail = 1; \
        } \
    } while (0)

/* The vertex is at (-1, -1, 0) and its normal is +z. Its diffuse colour is
 * 0x804020 and its specular one (0, 1, 0), alpha 0x80. */
static void terms(void)
{
    const float r = 128 / 255.0f, g = 64 / 255.0f, b = 32 / 255.0f;
    uint32_t i;

    put32(0x2000, 0xBF800000u); put32(0x2004, 0xBF800000u); putf(0x2008, 0);
    putf(0x2100, 0); putf(0x2104, 0); putf(0x2108, 1);
    put32(0x2200, 0xFF804020u); put32(0x2300, 0x8000FF00u);
    m(0x1720, 0x2000); m(0x1760, 2 | (3 << 4) | (12 << 8));     /* position: float3 */
    m(0x1728, 0x2100); m(0x1768, 2 | (3 << 4) | (12 << 8));     /* normal: float3 */
    m(0x172C, 0x2200); m(0x176C, 0 | (4 << 4) | (4 << 8));      /* diffuse: D3DCOLOR */
    m(0x1730, 0x2300); m(0x1770, 0 | (4 << 4) | (4 << 8));      /* specular: D3DCOLOR */
    for (i = 0; i < 16; i++) {
        mf(0x0480 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);           /* model-view */
        mf(0x0680 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);           /* composite */
    }

    LIT("unlit", r, g, b, 1,  0, 0, 0, 1);
    m(0x03B8, 1);                                  /* SET_SPECULAR_ENABLE */
    LIT("unlit, the vertex's specular colour", r, g, b, 1,  0, 1, 0, 1);
    m(0x1770, 2);                                  /* no specular array: */
    m3(0x1A40, 0.25f, 0.5f, 0.75f); mf(0x1A4C, 1); /* the current value, SET_VERTEX_DATA4F */
    LIT("the current specular colour", r, g, b, 1,  0.25f, 0.5f, 0.75f, 1);
    m(0x1770, 0 | (4 << 4) | (4 << 8));
    m(0x03B8, 0);

    m(0x0314, 1);                                  /* SET_LIGHTING_ENABLE */
    m(0x03BC, 1);                                  /* light 0: infinite */
    mf(0x03B4, 1);                                 /* material alpha */
    m3(0x1018, 1, 0, 0);                           /* its specular colour */
    m3(0x1034, 0, 0, 1);                           /* its direction */
    m3(0x1028, 0, 0, 0.5f);                        /* its half vector */
    m3(0x09E0, 0, 0, 1);                           /* the curve: (x + 0) / (0 x + 1) */
    LIT("highlights off", 0, 0, 0, 1,  0, 0, 0, 1);
    m(0x03B8, 1);
    LIT("in the diffuse sum", 0.5f, 0, 0, 1,  0, 1, 0, 1);
    m(0x0294, 1);                                  /* SET_LIGHT_CONTROL: separate */
    LIT("on their own", 0, 0, 0, 1,  0.5f, 0, 0, 1);
    m(0x0294, 1 | 0x20000);
    LIT("with the vertex's alpha", 0, 0, 0, 1,  0.5f, 0, 0, r);

    m3(0x09E0, -0.5f, -1, 1.5f);                   /* (x - 0.5) / (1.5 - x) */
    LIT("the curve's foot", 0, 0, 0, 1,  0, 0, 0, r);
    mf(0x1030, 0.75f);
    LIT("on the curve", 0, 0, 0, 1,  0.25f / 0.75f, 0, 0, r);
    m3(0x09E0, 0, -1, 0.5f);
    LIT("a denominator below 0", 0, 0, 0, 1,  0, 0, 0, r);
    m3(0x09E0, 0, 0, 0);
    LIT("a denominator of 0", 0, 0, 0, 1,  1, 0, 0, r);
    mf(0x103C, -1);
    LIT("a light behind the surface", 0, 0, 0, 1,  0, 0, 0, r);

    /* A local eye at (-1, -1, 4), given as twice that over w = 2: the half
     * vector of (0, 0, 1) and the light's (0, 0.6, 0.8). */
    m3(0x09E0, 0, 0, 1);
    m3(0x1034, 0, 0.6f, 0.8f);
    m3(0x0A50, -2, -2, 8); mf(0x0A5C, 2);          /* SET_EYE_POSITION */
    m(0x0294, 1 | 0x10000);
    LIT("a local eye", 0, 0, 0, 1,  1.8f / sqrtf(0.36f + 3.24f), 0, 0, 1);
    m(0x0298, 1u << 6);                            /* SET_COLOR_MATERIAL: specular */
    m3(0x1018, 1, 1, 1);
    m3(0x1034, 0, 0, 1);
    LIT("highlights by the vertex's diffuse", 0, 0, 0, 1,  r, g, b, 1);
    m(0x0294, 0); m(0x03B8, 0); m3(0x1018, 0, 0, 0);

    m(0x0298, 2u << 4);
    m3(0x100C, 1, 0.5f, 1);                        /* diffuse colour */
    LIT("diffuse by the vertex's specular", 0, 0.5f, 0, r,  0, 0, 0, 1);
    m3(0x100C, 0, 0, 0);
    m3(0x0A10, 0.25f, 0.25f, 0.25f);               /* scene ambient */
    m3(0x03A8, 0.5f, 0.5f, 0.5f);                  /* what a vertex's ambient is by */
    m(0x0298, 2u << 2);
    LIT("ambient from the vertex", 0.25f, 0.75f, 0.25f, 1,  0, 0, 0, 1);
    m(0x0298, 1 | (2u << 2));
    LIT("emission too: no scene ambient", r, g + 0.5f, b, 1,  0, 0, 0, 1);
    m(0x0298, 0); m3(0x0A10, 0, 0, 0); m3(0x03A8, 0, 0, 0);

    /* The normal goes through the inverse model-view matrix, and is as long as
     * that makes it unless the title asks for a unit vector. */
    m3(0x100C, 1, 0, 0);
    for (i = 0; i < 16; i++)
        mf(0x0580 + 4 * i, i % 5 == 0 ? 0.5f : 0.0f);
    LIT("a scaled normal", 0.5f, 0, 0, 1,  0, 0, 0, 1);
    m(0x03A4, 1);                                  /* SET_NORMALIZATION_ENABLE */
    LIT("made a unit vector", 1, 0, 0, 1,  0, 0, 0, 1);
    m(0x03A4, 0);
    for (i = 0; i < 16; i++)
        mf(0x0580 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);

    /* A local light at (-1, -1, 2) with attenuation 1 / d. The matrix sees the
     * vertex at (-2, -2, 0) over w = 2: the same place. */
    m(0x03BC, 2);
    m3(0x105C, -1, -1, 2); mf(0x1024, 10);         /* position, range */
    m3(0x1068, 0, 1, 0);
    LIT("a local light", 0.5f, 0, 0, 1,  0, 0, 0, 1);
    mf(0x0480, 2); mf(0x0494, 2); mf(0x04BC, 2);
    LIT("seen through w", 0.5f, 0, 0, 1,  0, 0, 0, 1);
    mf(0x0480, 1); mf(0x0494, 1); mf(0x04BC, 1);

    /* A spot light there. s = direction . L + w is 0 and below outside, 1 and
     * above inside, and goes through the curve between. */
    m(0x03BC, 3);
    m3(0x1068, 1, 0, 0);
    m3(0x104C, 0, 0, 1); mf(0x1058, -0.5f);
    m3(0x1040, -0.25f, -1, 1.5f);                  /* (s - 0.25) / (1.5 - s) */
    LIT("between the cones", 0.25f, 0, 0, 1,  0, 0, 0, 1);
    m3(0x1040, -0.75f, -1, 1.5f);                  /* below the curve's foot: never */
    m3(0x0A10, 0.5f, 0, 0);                        /* less light than none */
    LIT("under the curve", 0.5f, 0, 0, 1,  0, 0, 0, 1);
    m3(0x0A10, 0, 0, 0);
    mf(0x1058, 0);
    LIT("inside", 1, 0, 0, 1,  0, 0, 0, 1);
    mf(0x1058, -1);
    m3(0x1040, 1, 0, 1);
    LIT("outside", 0, 0, 0, 1,  0, 0, 0, 1);

    m(0x0314, 0); m(0x03BC, 0);
    m3(0x100C, 0, 0, 0);
}

#define W 16
#define COLOR_AT 0x8000u
#define FRONT0 0x330000u      /* d0 and d1 of each side */
#define FRONT1 0x000000u
#define BACK0  0x009900u
#define BACK1  0x0000FFu

static uint32_t s_n;

static void at(float x, float y, float w)
{
    putf(0x2000 + 12 * s_n, x * w); putf(0x2004 + 12 * s_n, y * w); putf(0x2008 + 12 * s_n, w);
    s_n++;
}

/* Draw the vertices given with at(), twice, showing d0 and then d1, and expect
 * the pixel at (x, y) to be of the front or the back. */
static void shows(const char *what, uint32_t prim, int x, int y, int back)
{
    const uint32_t want[2] = { back ? BACK0 : FRONT0, back ? BACK1 : FRONT1 };
    uint32_t k, i, p;

    for (k = 0; k < 2; k++) {
        memset(s_mem + COLOR_AT, 0x77, W * W * 4);
        m(0x0288, 4 + k);                          /* the final combiner: v0, v1 */
        m(0x17FC, prim);
        m(0x1810, (s_n - 1) << 24);
        m(0x17FC, 0);
        memcpy(&p, s_mem + COLOR_AT + 4 * (y * W + x), 4);
        for (i = 0; i < 24; i += 8)
            if (abs((int)((p >> i) & 0xFF) - (int)((want[k] >> i) & 0xFF)) > 1) {
                printf("FAIL %s: d%u at (%d, %d) is %06X, want %06X\n", what, k, x, y,
                       p & 0xFFFFFF, want[k]);
                s_fail = 1;
                break;
            }
    }
}

static void sides(void)
{
    uint32_t i;

    m(0x0208, 0x0028);                             /* SURFACE_FORMAT: A8R8G8B8, Z24S8 */
    m(0x0200, W << 16);
    m(0x0204, W << 16);
    m(0x020C, ((W * 4u) << 16) | (W * 4u));
    m(0x0210, COLOR_AT);
    m(0x0358, 0x01010101u);                        /* SET_COLOR_MASK: all */
    m(0x030C, 0);                                  /* no depth test, no depth write */
    m(0x035C, 0);
    m(0x1E60, 1);                                  /* one combiner stage */
    m(0x028C, 0x00001C80u);                        /* the final combiner's alpha */
    /* (x w, y w, w) in, the pixel out; z is 1 / w. */
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, i == 0 || i == 5 || i == 11 || i == 14 ? 1.0f : 0.0f);
    for (i = 0; i < 8; i++) {
        putf(0x2100 + 12 * i, 0); putf(0x2104 + 12 * i, 0); putf(0x2108 + 12 * i, 1);
    }
    m(0x1728, 0x2100);
    m(0x176C, 2); m(0x1770, 2);

    /* Light from behind (-z): the front has its scene ambient, the back its own
     * and a highlight. */
    m(0x0314, 1); m(0x03BC, 1); m(0x03B8, 1); m(0x0294, 1);
    m3(0x1034, 0, 0, -1); m3(0x1028, 0, 0, -1);
    m3(0x0A10, 0.2f, 0, 0);
    m3(0x17A0, 0, 0.6f, 0); mf(0x17AC, 1);         /* the back's scene ambient, alpha */
    m3(0x0C18, 0, 0, 1);                           /* light 0's back specular colour */
    m3(0x1E28, 0, 0, 1);                           /* the back's curve: x */
    m3(0x09E0, -1, 0, 1);                          /* the front's: 0 up to 1 */

    s_n = 0; at(1, 1, 1); at(15, 1, 1); at(1, 15, 1);           /* clockwise */
    m(0x03A0, 0x901);                              /* SET_FRONT_FACE: CCW */
    shows("one-sided", 5, 4, 4, 0);
    m(0x17C4, 1);                                  /* SET_TWO_SIDE_LIGHT_EN */
    shows("a clockwise back", 5, 4, 4, 1);
    m(0x03A0, 0x900);
    shows("a clockwise front", 5, 4, 4, 0);
    s_n = 0; at(1, 1, 1); at(1, 15, 1); at(15, 1, 1);
    shows("a counter-clockwise back", 5, 4, 4, 1);

    /* Every triangle of a clockwise batch faces the same way. */
    m(0x03A0, 0x901);
    s_n = 0; at(1, 1, 1); at(15, 1, 1); at(1, 15, 1); at(15, 15, 1);
    shows("a strip's first", 6, 3, 3, 1);
    shows("a strip's second", 6, 12, 12, 1);
    shows("a quad strip's first", 9, 12, 3, 1);
    shows("a quad strip's second", 9, 3, 12, 1);
    s_n = 0; at(1, 1, 1); at(15, 1, 1); at(15, 15, 1); at(1, 15, 1);
    shows("a fan's first", 7, 12, 3, 1);
    shows("a fan's second", 7, 3, 12, 1);
    shows("a quad's first", 8, 12, 3, 1);
    shows("a quad's second", 8, 3, 12, 1);

    /* The third vertex is behind the eye, and projects below the edge between
     * the others; what is seen lies above it, counter-clockwise. */
    s_n = 0; at(2, 14, 1); at(14, 14, 1); at(8, 26, -1);
    shows("behind the eye, a front", 5, 8, 10, 0);
    m(0x03A0, 0x900);
    shows("behind the eye, a back", 5, 8, 10, 1);
}

/* A program with colours of its own: oPos = v0, oD0 = c[0], oD1 = c[1],
 * oB0 = c[2], oB1 = c[3], then one that leaves the back's unwritten. */
static void program(void)
{
    static const float c[4][4] = { { 0.2f, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0.6f, 0, 1 },
                                   { 0, -3, 7, 1 } };            /* held to 0..1 */
    static const uint32_t out[5] = { 0, 3, 4, 7, 8 };
    uint32_t i, k, ins[4];
    Nv2aVshOutput o;
    float in[NV2A_VSH_INPUTS][4] = { { 0 } };

    for (i = 0; i < 4; i++)
        nv2a_vsh_set_constant(i, c[i]);
    for (k = 5; k >= 3; k -= 2) {
        for (i = 0; i < k; i++) {
            ins[0] = 0;
            ins[1] = (1u << 21) | (i ? (i - 1) << 13 : 0) | 0x1B;                /* MOV */
            ins[2] = (i ? 3u : 2u) << 26;                         /* a constant, or v0 */
            ins[3] = (0xFu << 12) | (1u << 11) | (out[i] << 3) | (i + 1 == k);
            nv2a_vsh_set_instruction(i, ins);
        }
        m(0x1E94, 2);                              /* TRANSFORM_EXECUTION_MODE: program */
        m(0x1760, 2 | (3 << 4) | (12 << 8));
        s_n = 0; at(1, 1, 1); at(15, 1, 1); at(1, 15, 1);
        if (k == 5) {
            m(0x03A0, 0x900);
            shows("a program's front", 5, 4, 4, 0);
            m(0x03A0, 0x901);
            shows("a program's back", 5, 4, 4, 1);
        }
        if (!nv2a_vsh_run((const float (*)[4])in, &o)
            || !is4(o.b0, 0, k == 5 ? 0.6f : 0, 0, 1) || !is4(o.b1, 0, 0, k == 5, 1)) {
            printf("FAIL the back colours of a program that %s them\n", k == 5 ? "sets" : "omits");
            s_fail = 1;
        }
    }
}

int main(void)
{
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    terms();
    sides();
    program();
    if (!s_fail)
        printf("nv2a fixed-function lighting: ok\n");
    return s_fail;
}
