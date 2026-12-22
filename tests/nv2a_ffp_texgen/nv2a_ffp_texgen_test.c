/* Texture coordinates the fixed function makes itself: SET_TEXGEN_S, T, R and
 * Q in each of the four stages.
 *
 * nv2a_ffp_backend has the modes a normal and the view direction feed, for the
 * stage a back end sees. Here are the linear modes, a plane against the
 * position in eye space or the vertex's own, for all four coordinates and
 * stages, and the infinite viewer. The executor's source is included, to read
 * the transformed vertex itself. */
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

static int s_fail;
static const char *s_what = "";
static Nv2aVshOutput s_out;

static void vertex(const char *what)
{
    s_what = what;
    if (!ffp_vertex(0, &s_out)) {
        printf("FAIL %s: no vertex\n", what);
        s_fail = 1;
    }
}

static void coord(uint32_t st, float s, float t, float r, float q)
{
    const float want[4] = { s, t, r, q };
    int i;

    for (i = 0; i < 4; i++)
        if (!(fabsf(s_out.tex[st][i] - want[i]) < 1e-4f)) {
            printf("FAIL %s: stage %u's %c is %g, want %g\n", s_what, st, "STRQ"[i],
                   s_out.tex[st][i], want[i]);
            s_fail = 1;
        }
}

static void modes(uint32_t st, uint32_t s, uint32_t t, uint32_t r, uint32_t q)
{
    m(0x03C0 + 0x10 * st, s);
    m(0x03C4 + 0x10 * st, t);
    m(0x03C8 + 0x10 * st, r);
    m(0x03CC + 0x10 * st, q);
}

int main(void)
{
    /* Eye space is the vertex's own turned a quarter about z, 2 to the right,
     * and 3 as far for w: (1, 2, 5, 1) is seen at (0, 1, 5, 3). */
    static const float mv[16] = { 0, -1, 0, 2,   1, 0, 0, 0,   0, 0, 1, 0,   0, 0, 0, 3 };
    static const float pos[3] = { 1, 2, 5 }, nor[3] = { 0, 0.6f, 0.8f };
    uint32_t st, i, k;

    for (i = 0; i < 16; i++) {
        mf(0x0480 + 4 * i, mv[i]);
        mf(0x0580 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);
        mf(0x0680 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);
    }
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    for (i = 0; i < 3; i++)
        putf(0x2000 + 4 * i, pos[i]);
    m(0x1720, 0x2000); m(0x1760, 2 | (3 << 4) | (12 << 8));     /* position: float3 */
    for (st = 0; st < 4; st++) {                   /* the stream's: 10 * stage + 1..4 */
        for (i = 0; i < 4; i++)
            putf(0x3000 + 16 * st + 4 * i, (float)(10 * st + i + 1));
        m(0x1720 + 4 * (9 + st), 0x3000 + 16 * st);
        m(0x1760 + 4 * (9 + st), 2 | (4 << 4) | (16 << 8));
        /* Coordinate i's plane: (1, 10, 100, 1000) * (i + 1), and stage + 1
         * more in x, so that no two planes are the same. */
        for (i = 0; i < 4; i++)
            for (k = 0; k < 4; k++) {
                static const float by[4] = { 1, 10, 100, 1000 };
                mf(0x0840 + 0x40 * st + 0x10 * i + 4 * k,
                   by[k] * (float)(i + 1) + (k ? 0 : (float)(st + 1)));
            }
    }

    vertex("off");
    for (st = 0; st < 4; st++)
        coord(st, 10.0f * st + 1, 10.0f * st + 2, 10.0f * st + 3, 10.0f * st + 4);

    /* The vertex's own position: (i + 1) (1 + 20 + 500 + 1000) + stage + 1. */
    for (st = 0; st < 4; st++)
        modes(st, 0x2401, 0x2401, 0x2401, 0x2401);
    vertex("object linear");
    for (st = 0; st < 4; st++)
        coord(st, 1522.0f + st, 3043.0f + st, 4564.0f + st, 6085.0f + st);

    /* In eye space, x is 0: (i + 1) (10 + 500 + 3000). There is no normal, which
     * the linear modes do without; a mode that needs one keeps the stream's. */
    for (st = 0; st < 4; st++)
        modes(st, 0x2400, 0x8511, 0x2400, 0x2400);
    modes(3, 0, 0x2400, 0, 0);
    vertex("eye linear, no normal");
    for (st = 0; st < 3; st++)
        coord(st, 3510, 10.0f * st + 2, 10530, 14040);
    coord(3, 31, 7020, 33, 34);

    /* Q has no normal, reflection or sphere map, and R no sphere map. */
    m(0x1728, 0x2100); m(0x1768, 2 | (3 << 4) | (12 << 8));     /* normal: float3 */
    for (i = 0; i < 3; i++)
        putf(0x2100 + 4 * i, nor[i]);
    modes(0, 0x8511, 0x8511, 0x8511, 0x8511);
    modes(1, 0x2401, 0x8511, 0x2402, 0x2402);
    modes(2, 0, 0, 0, 0x8512);
    modes(3, 0, 0, 0, 0);
    vertex("what Q and R do not have");
    coord(0, 0, 0.6f, 0.8f, 4);
    coord(1, 1523, 0.6f, 13, 14);
    coord(2, 21, 22, 23, 24);

    /* The view direction from the eye, (0, 1, 5) / sqrt(26), and that of an
     * infinite viewer, (0, 0, 1), reflected about the normal. */
    modes(0, 0x8512, 0x8512, 0x8512, 0);
    modes(1, 0, 0, 0, 0);
    vertex("a local viewer");
    coord(0, 0, (1 - 9.2f * 0.6f) / sqrtf(26), (5 - 9.2f * 0.8f) / sqrtf(26), 4);
    m(0x09CC, 1);                                  /* SET_TEXGEN_VIEW_MODEL */
    vertex("an infinite viewer");
    coord(0, 0, -0.96f, -0.28f, 4);
    m(0x09CC, 0);

    /* The texture matrix takes a coordinate made here as any other. */
    modes(0, 0x2401, 0, 0, 0);
    for (i = 0; i < 16; i++)
        mf(0x06C0 + 4 * i, i % 5 == 0 ? 2.0f : 0.0f);
    m(0x0420, 1);
    vertex("through the texture matrix");
    coord(0, 3044, 4, 6, 8);

    if (!s_fail)
        printf("nv2a texture coordinate generation: ok\n");
    return s_fail;
}
