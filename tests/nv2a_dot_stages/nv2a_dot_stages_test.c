/* The dot-product and dependent texture stages on the CPU rasteriser.
 *
 * Stage 0 reads a map whose texels are normals, one for each column. The later
 * stages multiply them by their coordinates and read a texture there, and the
 * final combiner shows the last one. Every texture names its own texels, so a
 * pixel's colour says where it was read. The expected texel is worked out here
 * in doubles, from the formulas of OpenGL's NV_texture_shader. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define W 16
#define H 8
#define COLOR_AT  0x10000u
#define NORMAL_AT 0x20000u
#define FLAT_AT   0x21000u
#define CUBE_AT   0x30000u
#define OTHER_AT  0x40000u
#define POS_AT    0x50000u
#define DIFF_AT   0x51000u
#define TC_AT     0x52000u
#define WHITE_AT  0x53000u
#define MEM_BYTES 0x60000u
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

enum { NONE = 0, TEX2D = 1, DOT_ST = 0x09, DOT_ZW = 0x0A, RFLCT_DIFF = 0x0B, RFLCT_SPEC = 0x0C,
       STR_3D = 0x0D, STR_CUBE = 0x0E, AR = 0x0F, GB = 0x10, DOT = 0x11, RFLCT_CONST = 0x12 };

/* ---- textures ------------------------------------------------------------ */

static uint32_t morton(uint32_t x, uint32_t y)
{
    uint32_t i, at = 0;
    for (i = 0; i < 4; i++)
        at |= ((x >> i) & 1u) << (2 * i) | ((y >> i) & 1u) << (2 * i + 1);
    return at;
}

/* The normal in column x, as the bytes a, r, g, b. */
static uint32_t normal(int x)
{
    static const uint32_t k[W] = {
        0x80FF8080u, 0x4080FF80u, 0xC08080FFu, 0x20C0C0C0u, 0xE0204060u, 0x60A0F010u,
        0xA01090D0u, 0x10F0E030u, 0xF07F8081u, 0x3001FE7Fu, 0x90500A95u, 0x70B4C8DCu,
        0xB00300FCu, 0x50FA0580u, 0xD0807F01u, 0x0060A0E0u };
    return k[x];
}

static void textures(void)
{
    uint32_t x, y, f;

    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) {
            uint32_t c = 0xFF000000u | x << 20 | y << 12, o = 0xFF000000u | y << 20 | x << 12 | 0x55u;
            memcpy(s_mem + FLAT_AT + 4 * morton(x, y), &c, 4);
            memcpy(s_mem + OTHER_AT + 4 * morton(x, y), &o, 4);
            c = normal((int)x);
            memcpy(s_mem + NORMAL_AT + 4 * morton(x, y), &c, 4);
            for (f = 0; f < 6; f++) {              /* the face in blue */
                c = 0xFF000000u | x << 20 | y << 12 | (f + 1) * 16;
                memcpy(s_mem + CUBE_AT + 4 * (256 * f + morton(x, y)), &c, 4);
            }
        }
}

static void stage(int st, uint32_t at, int cube)   /* A8R8G8B8, 16x16, nearest */
{
    uint32_t r = 0x1B00 + 0x40 * (uint32_t)st;

    m(r, at);
    m(r + 4, 0x600u | (1u << 16) | (4u << 20) | (4u << 24) | (2u << 4) | (cube ? 4u : 0));
    m(r + 8, 1u | (1u << 8));                      /* wrap: a coordinate shows whole */
    m(r + 0x14, (1u << 24) | (1u << 16));
}

/* ---- the picture that is expected ----------------------------------------- */

static float s_tc[4][4];                           /* per stage, the same at every pixel */
static uint32_t s_map;                             /* SET_DOT_RGBMAPPING */
static float s_eye[3];

static double mapped(uint32_t byte, uint32_t map)
{
    int sb = byte >= 128 ? (int)byte - 256 : (int)byte;
    switch (map) {
    case 0:  return byte / 255.0;
    case 1:  return ((int)byte - 128) / 127.0;
    case 2:  return (2 * sb + 1) / 255.0;
    default: return sb / 127.0;
    }
}

static double dot(int st, uint32_t color)
{
    uint32_t map = (s_map >> (4 * (st - 1))) & 7;
    if (map == 4 || map == 7) {                    /* HILO: alpha and red, green and blue */
        int32_t hi = (int32_t)(color >> 24 << 8 | ((color >> 16) & 0xFF)), lo = (int32_t)(color & 0xFFFF);
        double h = hi / 65535.0, l = lo / 65535.0, z = 1;
        if (map == 7) {
            h = (hi > 32767 ? hi - 65536 : hi) / 32767.0;
            l = (lo > 32767 ? lo - 65536 : lo) / 32767.0;
            z = sqrt(fmax(0, 1 - h * h - l * l));
        }
        return s_tc[st][0] * h + s_tc[st][1] * l + s_tc[st][2] * z;
    }
    return s_tc[st][0] * mapped((color >> 16) & 0xFF, map)
         + s_tc[st][1] * mapped((color >> 8) & 0xFF, map)
         + s_tc[st][2] * mapped(color & 0xFF, map);
}

static uint32_t flat(double u, double v)
{
    uint32_t x = (uint32_t)(int32_t)floor(u * 16) & 15, y = (uint32_t)(int32_t)floor(v * 16) & 15;
    return x << 20 | y << 12;
}

static uint32_t cube(double x, double y, double z)
{
    double ax = fabs(x), ay = fabs(y), az = fabs(z), ma, s, t;
    uint32_t face, px, py;

    if (ax >= ay && ax >= az) { face = x > 0 ? 0 : 1; ma = ax; s = x > 0 ? -z : z; t = -y; }
    else if (ay >= az)        { face = y > 0 ? 2 : 3; ma = ay; s = x; t = y > 0 ? z : -z; }
    else                      { face = z > 0 ? 4 : 5; ma = az; s = z > 0 ? x : -x; t = -y; }
    px = (uint32_t)(int32_t)floor((s / ma + 1) * 8) & 15;
    py = (uint32_t)(int32_t)floor((t / ma + 1) * 8) & 15;
    return px << 20 | py << 12 | (face + 1) * 16;
}

static uint32_t reflected(const double n[3], const double e[3])
{
    double k = 2 * (n[0] * e[0] + n[1] * e[1] + n[2] * e[2]) / (n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    return cube(k * n[0] - e[0], k * n[1] - e[1], k * n[2] - e[2]);
}

/* ---- drawing ---------------------------------------------------------------- */

static void draw(uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3, uint32_t inputs, int show)
{
    static const float c[6][2] = { {0, 0}, {W, 0}, {W, H}, {0, 0}, {W, H}, {0, H} };
    uint32_t i, st, white = 0xFFFFFFFFu;

    memset(s_mem + COLOR_AT, 0x77, 4u * W * H);
    for (i = 0; i < 6; i++) {
        float p[3] = { c[i][0], c[i][1], 0 }, t0[4] = { c[i][0] / 16, c[i][1] / 16, 0, 1 };
        memcpy(s_mem + POS_AT + 12 * i, p, 12);
        memcpy(s_mem + DIFF_AT + 4 * i, &white, 4);
        memcpy(s_mem + TC_AT + 16 * i, t0, 16);
        for (st = 1; st < 4; st++)
            memcpy(s_mem + TC_AT + 0x100 * st + 16 * i, s_tc[st], 16);
    }
    m(0x1E70, p0 | p1 << 5 | p2 << 10 | p3 << 15);
    m(0x1E78, inputs);
    m(0x1E74, s_map);
    for (i = 0; i < 3; i++)
        mf(0x181C + 4 * i, s_eye[i]);
    m(0x0288, 8u + (uint32_t)show);                /* final: D = that stage */
    m(0x17FC, 5); m(0x1810, 5u << 24); m(0x17FC, 0);
}

/* Each pixel against want[x]: the 24 colour bits. */
static void check(const char *what, const uint32_t want[W])
{
    int x, y, bad = 0;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t v;
            memcpy(&v, s_mem + COLOR_AT + 4u * (uint32_t)(y * W + x), 4);
            if ((v & 0xFFFFFFu) != want[x] && !bad++)
                printf("FAIL %s: (%d,%d) is %06X, want %06X\n", what, x, y, v & 0xFFFFFFu, want[x]);
        }
    s_fail += bad != 0;
}

static void coords(int st, float s, float t, float r, float q)
{
    s_tc[st][0] = s; s_tc[st][1] = t; s_tc[st][2] = r; s_tc[st][3] = q;
}

/* What a console draws, read off the pictures published with nxdk_pgraph_tests
 * ("DotSTRCubeZeroVector", "DotReflectDiffuseZeroVector", "DotReflectSpec..." and
 * "DotReflectSpecConstZeroVector"), every case in every mode it means something in:
 * the three products are `n`, the eye is `e`. */
static void console(void)
{
    static const struct { float n[3], e[3]; int spec_only; uint32_t face, middle; } k[] = {
        { {0, 0, 0}, {0, 0, 0}, 0, 0, 0 },      { {0, 0, 0}, {1, 1, 1}, 0, 0, 0 },
        { {0, 0, 0}, {-1, 0.5f, 2}, 0, 0, 0 },  { {0, 0, 0}, {1, 0, 0}, 0, 0, 0 },
        { {0, 0, 0}, {0, 0, 1}, 0, 0, 0 },      { {1, 1, 0}, {0, 1, 0}, 1, 0, 1 },
        { {1, 0, 0}, {1, 0, 0}, 0, 0, 1 },      { {1, 0, 0}, {-1, 0, 0}, 1, 1, 1 },
        { {0, 1, 0}, {0, 1, 0}, 0, 2, 1 },      { {0, 1, 0}, {0, -1, 0}, 1, 3, 1 },
        { {0, 0, 1}, {0, 0, 1}, 0, 4, 1 },      { {0, 0, 1}, {0, 0, -1}, 1, 5, 1 },
        { {-1, 0, 0}, {0, 0, 0}, 2, 1, 1 },     { {0, -1, 0}, {0, 0, 0}, 2, 3, 1 },
        { {0, 0, -1}, {0, 0, 0}, 2, 5, 1 } };
    static const struct { uint32_t p2, p3, show, spec; const char *name; } mode[] = {
        { DOT, STR_CUBE, 3, 0, "DOT_STR_CUBE" }, { RFLCT_DIFF, RFLCT_SPEC, 2, 0, "DOT_RFLCT_DIFF" },
        { DOT, RFLCT_SPEC, 3, 1, "DOT_RFLCT_SPEC" }, { DOT, RFLCT_CONST, 3, 1, "DOT_RFLCT_SPEC_CONST" } };
    uint32_t want[W], i, j, x;
    char what[80];

    memset(s_mem + WHITE_AT, 0xFF, 1024);
    stage(0, WHITE_AT, 0);
    stage(2, CUBE_AT, 1);
    stage(3, CUBE_AT, 1);
    s_map = 0;
    for (j = 0; j < sizeof mode / sizeof mode[0]; j++)
        for (i = 0; i < sizeof k / sizeof k[0]; i++) {
            if (k[i].spec_only == (mode[j].spec ? 2 : 1))
                continue;
            for (x = 1; x < 4; x++) {
                coords((int)x, k[i].n[x - 1], 0, 0, mode[j].p3 == RFLCT_CONST ? 1.0f : k[i].e[x - 1]);
                s_eye[x - 1] = mode[j].p3 == RFLCT_CONST ? k[i].e[x - 1] : 0.0f;
            }
            for (x = 0; x < W; x++)
                want[x] = (k[i].middle ? 8u << 20 | 8u << 12 : 0) | (k[i].face + 1) * 16;
            draw(TEX2D, DOT, mode[j].p2, mode[j].p3, 0, (int)mode[j].show);
            snprintf(what, sizeof what, "%s on a console, case %u", mode[j].name, i);
            check(what, want);
        }
}

#define EACH(expr) do { int x; for (x = 0; x < W; x++) { uint32_t c = normal(x); (void)c; want[x] = (expr); } } while (0)

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    uint32_t want[W], k;

    m(0x0200, (uint32_t)W << 16); m(0x0204, (uint32_t)H << 16);
    m(0x0208, 0x0028); m(0x020C, W * 4u); m(0x0210, COLOR_AT);
    m(0x0358, 0x01010101u);
    for (k = 0; k < 16; k++)
        mf(0x0680 + 4 * k, I[k]);
    m(0x1E94, 0);
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));
    for (k = 0; k < 4; k++) {
        m(0x1744 + 4 * k, TC_AT + 0x100 * k);
        m(0x1784 + 4 * k, 2 | (4 << 4) | (16 << 8));
    }
    m(0x1E60, 0);
    m(0x028C, 0x20u << 8);
    textures();
    stage(0, NORMAL_AT, 0);
    coords(1, 0.61f, 0.33f, -0.27f, 0.4f);
    coords(2, -0.23f, 0.71f, 0.42f, -0.7f);
    coords(3, 0.37f, -0.18f, 0.83f, 0.9f);
    s_eye[0] = -0.5f; s_eye[1] = 0.3f; s_eye[2] = 0.8f;

    /* Two rows and a 2D texture, with each mapping, another for each row. */
    stage(2, FLAT_AT, 0);
    for (k = 0; k < 4; k++) {
        s_map = k | ((k + 1) & 3) << 4;
        draw(TEX2D, DOT, DOT_ST, NONE, 0, 2);
        EACH(flat(dot(1, c), dot(2, c)));
        check("DOT_ST", want);
    }
    for (k = 0; k < 2; k++) {
        s_map = k ? 0x147 : 0x174;
        draw(TEX2D, DOT, DOT_ST, NONE, 0, 2);
        EACH(flat(dot(1, c), dot(2, c)));
        check("DOT_ST, 16-bit normals", want);
    }
    s_map = 0x111;
    draw(TEX2D, DOT, DOT_ST, NONE, 0, 1);
    EACH(0u);
    check("the row before it reads zero", want);
    draw(TEX2D, TEX2D, DOT_ST, NONE, 0, 2);
    check("DOT_ST with no row before it", want);
    s_map = 0x115;
    draw(TEX2D, DOT, DOT_ST, NONE, 0, 2);
    check("mapping 5", want);
    s_map = 0x116;
    draw(TEX2D, DOT, DOT_ST, NONE, 0, 2);
    check("mapping 6", want);
    s_map = 0x111;
    draw(TEX2D, DOT, DOT_ST, NONE, 2u << 16, 2);
    check("DOT_ST on itself", want);
    draw(DOT_ST, NONE, NONE, NONE, 0, 0);
    check("a dot product in stage 0", want);
    draw(TEX2D, DOT, DOT_ZW, NONE, 0, 2);
    check("DOT_ZW", want);

    /* Three rows: a direction, or a point. */
    stage(3, CUBE_AT, 1);
    draw(TEX2D, DOT, DOT, STR_CUBE, 0, 3);
    EACH(cube(dot(1, c), dot(2, c), dot(3, c)));
    check("DOT_STR_CUBE", want);
    s_map = 0x213;
    draw(TEX2D, DOT, DOT, STR_CUBE, 0, 3);
    EACH(cube(dot(1, c), dot(2, c), dot(3, c)));
    check("DOT_STR_CUBE, a mapping for each row", want);
    for (k = 0; k < 2; k++) {
        s_map = k ? 0x777 : 0x444;
        draw(TEX2D, DOT, DOT, STR_CUBE, 0, 3);
        EACH(cube(dot(1, c), dot(2, c), dot(3, c)));
        check("DOT_STR_CUBE, 16-bit normals", want);
    }
    s_map = 0x111;
    draw(TEX2D, TEX2D, DOT, STR_CUBE, 0, 3);
    EACH(0u);
    check("DOT_STR_CUBE without its first row", want);
    draw(TEX2D, DOT, TEX2D, STR_CUBE, 0, 3);
    check("DOT_STR_CUBE without its second row", want);
    stage(3, FLAT_AT, 0);
    draw(TEX2D, DOT, DOT, STR_3D, 0, 3);
    EACH(flat(dot(1, c), dot(2, c)));
    check("DOT_STR_3D", want);

    stage(3, CUBE_AT, 1);
    EACH(0u);
    draw(TEX2D, DOT, DOT, DOT_ZW, 0, 3);
    check("DOT_ZW after two rows", want);
    draw(TEX2D, DOT, DOT, DOT, 0, 3);
    check("DOT_PRODUCT after two rows", want);
    draw(TEX2D, DOT, DOT, STR_CUBE, 2u << 16, 3);
    check("DOT_STR_CUBE, its second row on itself", want);
    draw(TEX2D, DOT, TEX2D, RFLCT_SPEC, 0, 3);
    check("DOT_RFLCT_SPEC without its second row", want);
    stage(3, FLAT_AT, 0);
    draw(TEX2D, DOT, DOT_ST, DOT_ST, 0, 3);
    check("DOT_ST after DOT_ST", want);
    stage(3, CUBE_AT, 1);
    s_map = 0x115;
    draw(TEX2D, DOT, DOT, STR_CUBE, 0, 3);
    check("DOT_STR_CUBE, no mapping for its first row", want);
    s_map = 0x151;
    draw(TEX2D, DOT, DOT, STR_CUBE, 0, 3);
    check("DOT_STR_CUBE, no mapping for its second row", want);
    s_map = 0x111;

    /* The eye reflected, from the coordinates' q and from the constant, and the
     * normal's own light beside it. */
    stage(3, CUBE_AT, 1);
    draw(TEX2D, DOT, DOT, RFLCT_SPEC, 0, 3);
    EACH(reflected((double[3]){ dot(1, c), dot(2, c), dot(3, c) },
                   (double[3]){ s_tc[1][3], s_tc[2][3], s_tc[3][3] }));
    check("DOT_RFLCT_SPEC", want);
    draw(TEX2D, DOT, DOT, RFLCT_CONST, 0, 3);
    EACH(reflected((double[3]){ dot(1, c), dot(2, c), dot(3, c) },
                   (double[3]){ s_eye[0], s_eye[1], s_eye[2] }));
    check("DOT_RFLCT_SPEC_CONST", want);
    stage(2, CUBE_AT, 1);
    draw(TEX2D, DOT, RFLCT_DIFF, RFLCT_CONST, 0, 3);
    check("DOT_RFLCT_SPEC_CONST after DOT_RFLCT_DIFF", want);
    draw(TEX2D, DOT, RFLCT_DIFF, RFLCT_SPEC, 0, 2);
    EACH(cube(dot(1, c), dot(2, c), dot(3, c)));
    check("DOT_RFLCT_DIFF", want);
    draw(TEX2D, DOT, RFLCT_DIFF, RFLCT_CONST, 0, 2);
    check("DOT_RFLCT_DIFF before the constant eye", want);
    draw(TEX2D, DOT, RFLCT_DIFF, STR_CUBE, 0, 2);
    EACH(0u);
    check("DOT_RFLCT_DIFF with no reflection after it", want);
    draw(TEX2D, DOT, RFLCT_DIFF, STR_CUBE, 0, 3);
    check("DOT_STR_CUBE after DOT_RFLCT_DIFF", want);

    /* Two channels as coordinates. */
    stage(1, FLAT_AT, 0);
    draw(TEX2D, AR, NONE, NONE, 0, 1);
    EACH(flat((c >> 24) / 255.0, ((c >> 16) & 0xFF) / 255.0));
    check("DPNDNT_AR", want);
    draw(TEX2D, GB, NONE, NONE, 0, 1);
    EACH(flat(((c >> 8) & 0xFF) / 255.0, (c & 0xFF) / 255.0));
    check("DPNDNT_GB", want);

    /* Which stage a later one works on: stage 1 has the 2D texture's texel at
     * its own coordinates there, the same for every pixel. */
    stage(2, OTHER_AT, 0);
    stage(3, OTHER_AT, 0);
    draw(TEX2D, TEX2D, GB, NONE, 0, 2);
    EACH(flat((c & 0xFF) / 255.0, ((c >> 8) & 0xFF) / 255.0) | 0x55u);
    check("stage 2 on stage 0", want);
    draw(TEX2D, TEX2D, GB, NONE, 1u << 16, 2);
    k = flat(s_tc[1][0] / s_tc[1][3], s_tc[1][1] / s_tc[1][3]);
    EACH(flat((k & 0xFF) / 255.0, ((k >> 8) & 0xFF) / 255.0) | 0x55u);
    check("stage 2 on stage 1", want);
    draw(TEX2D, TEX2D, NONE, GB, 1u << 20, 3);
    check("stage 3 on stage 1", want);
    draw(TEX2D, TEX2D, NONE, GB, 1u << 16, 3);
    EACH(flat((c & 0xFF) / 255.0, ((c >> 8) & 0xFF) / 255.0) | 0x55u);
    check("stage 3 on stage 0", want);
    draw(TEX2D, TEX2D, GB, NONE, 2u << 16, 2);
    EACH(0u);
    check("a stage on itself", want);
    stage(2, FLAT_AT, 0);
    draw(TEX2D, DOT, DOT_ST, NONE, 0, 2);
    EACH(flat(dot(1, c), dot(2, c)));
    check("DOT_ST once more", want);

    console();

    if (!s_fail)
        printf("nv2a dot stages: ok\n");
    return s_fail ? 1 : 0;
}
