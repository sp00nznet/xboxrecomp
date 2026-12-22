/* Fog for fixed-function batches (RECOMP_FFP_FOG): the distance each
 * SET_FOG_GEN_MODE makes of a vertex, and the factor that comes of it. Run with
 * "on" and the switch set, or "off" without it: then the distance is 0. The
 * executor's source is included, to read the transformed vertex itself. */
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

static int s_fail, s_on;

/* The first vertex's distance, and its factor with linear fog that is 1 at
 * distance 0 and gone at 1000. */
static void distance(const char *what, float want)
{
    Nv2aVshOutput out;
    float f = s_on ? 1.0f - want / 1000.0f : 1.0f;

    if (!s_on)
        want = 0;
    f = f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
    if (!ffp_vertex(0, &out)) {
        printf("FAIL %s: no vertex\n", what);
        s_fail = 1;
    } else if (!(fabsf(out.fog[0] - want) < 1e-3f)
               || !(fabsf(fog_factor(out.fog[0]) - f) < 1e-4f)) {
        printf("FAIL %s: distance %g, factor %g, want %g, %g\n", what,
               out.fog[0], fog_factor(out.fog[0]), want, f);
        s_fail = 1;
    }
}

int main(int argc, char **argv)
{
    /* Seen from the eye, (1, 2, 5) is at (30, 40, 120) over w = 2. */
    static const float mv[16] = { 0, 0, 0, 30,   0, 20, 0, 0,   0, 0, 24, 0,   0, 0, 0, 2 };
    static const float pos[3] = { 1, 2, 5 };
    uint32_t i;

    s_on = argc > 1 && !strcmp(argv[1], "on");
    for (i = 0; i < 16; i++) {
        mf(0x0480 + 4 * i, mv[i]);
        mf(0x0680 + 4 * i, i % 5 == 0 ? 1.0f : 0.0f);
    }
    m(0x1E94, 0);                                  /* TRANSFORM_EXECUTION_MODE: fixed */
    for (i = 0; i < 3; i++)
        putf(0x2000 + 4 * i, pos[i]);
    m(0x1720, 0x2000); m(0x1760, 2 | (3 << 4) | (12 << 8));     /* position: float3 */
    m(0x02A4, 1);                                  /* SET_FOG_ENABLE */
    m(0x029C, 0x2601);                             /* SET_FOG_MODE: linear */
    mf(0x09C0, 2); mf(0x09C4, -0.001f);            /* factor = 2 + d * -0.001 - 1 */

    m(0x02A0, 1);                                  /* SET_FOG_GEN_MODE */
    distance("radial", 130);

    mf(0x09D0, 1); mf(0x09D4, 0.5f); mf(0x09D8, -1); mf(0x09DC, 10);   /* SET_FOG_PLANE */
    m(0x02A0, 2);
    distance("a plane, behind it", -60);
    m(0x02A0, 3);
    distance("a plane, either side", 60);
    mf(0x09D8, 1);
    distance("a plane, in front of it", 180);

    m(0x02A0, 0);
    distance("specular alpha nobody set", 1);
    mf(0x1A40, 0); mf(0x1A44, 0); mf(0x1A48, 0); mf(0x1A4C, 0.25f);
    distance("specular alpha, the current value", 0.25f);
    s_mem[0x3003] = 51;
    m(0x1730, 0x3000); m(0x1770, 0 | (4 << 4) | (4 << 8));      /* attribute 4: D3DCOLOR */
    distance("specular alpha", 0.2f);

    m(0x02A0, 6);
    mf(0x1A50, 500); mf(0x1A54, 1); mf(0x1A58, 1); mf(0x1A5C, 1);
    distance("the fog coordinate, the current value", 500);
    putf(0x3100, 1500);
    m(0x1734, 0x3100); m(0x1774, 2 | (1 << 4) | (4 << 8));      /* attribute 5: float1 */
    distance("the fog coordinate", 1500);

    /* With the title's fog off there is none, whatever the mode. */
    m(0x02A4, 0);
    s_on = 0;
    distance("fog off", 0);

    if (!s_fail)
        printf("nv2a fixed-function fog, %s: ok\n", argc > 1 ? argv[1] : "off");
    return s_fail;
}
