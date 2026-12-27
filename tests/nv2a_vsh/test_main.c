/*
 * nv2a_vsh - the CPU vertex program interpreter against hand-encoded programs.
 *
 * The encoder below writes fields at the positions xemu's vsh.c reads them
 * from, independently of the interpreter's decoder, so a field that the
 * decoder reads from the wrong bits fails here rather than as a scrambled
 * frame. The programs are the shapes XDK D3D actually emits: a 4x4 transform
 * by dp4 against four constants, then the viewport epilogue XDK appends to
 * every program (mul/rcc/mad against c[58] and c[59]).
 *
 *   cc -I src/kernel tests/nv2a_vsh/test_main.c src/kernel/nv2a_vsh_cpu.c -lm
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_vsh_cpu.h"

static int failures;
#define CHECK_F(name, got, want) \
    do { float g_ = (got), w_ = (want); \
         if (fabsf(g_ - w_) <= 1e-4f * (1.0f + fabsf(w_))) {} else { \
            printf("FAIL: %s (got %g, want %g)\n", name, g_, w_); failures++; } \
    } while (0)

static void put(uint32_t *w, int word, int shift, int bits, uint32_t v)
{
    w[word] &= ~(((1u << bits) - 1u) << shift);
    w[word] |= (v & ((1u << bits) - 1u)) << shift;
}

enum { R = 1, V = 2, C = 3 };
#define SWZ_XYZW 0x1B   /* x=0 y=1 z=2 w=3, two bits each from the top */
#define SWZ_X    0x00
#define SWZ_W    0xFF

static void src(uint32_t *w, int which, int mux, int reg, int swz, int neg)
{
    int sx = (swz >> 6) & 3, sy = (swz >> 4) & 3, sz = (swz >> 2) & 3, sw = swz & 3;
    switch (which) {
    case 0:
        put(w, 1, 8, 1, neg); put(w, 1, 6, 2, sx); put(w, 1, 4, 2, sy);
        put(w, 1, 2, 2, sz); put(w, 1, 0, 2, sw);
        put(w, 2, 26, 2, mux);
        if (mux == R) put(w, 2, 28, 4, reg);
        break;
    case 1:
        put(w, 2, 25, 1, neg); put(w, 2, 23, 2, sx); put(w, 2, 21, 2, sy);
        put(w, 2, 19, 2, sz); put(w, 2, 17, 2, sw);
        put(w, 2, 11, 2, mux);
        if (mux == R) put(w, 2, 13, 4, reg);
        break;
    default:
        put(w, 2, 10, 1, neg); put(w, 2, 8, 2, sx); put(w, 2, 6, 2, sy);
        put(w, 2, 4, 2, sz); put(w, 2, 2, 2, sw);
        put(w, 3, 28, 2, mux);
        if (mux == R) { put(w, 2, 0, 2, reg >> 2); put(w, 3, 30, 2, reg & 3); }
        break;
    }
    if (mux == V) put(w, 1, 9, 4, reg);
    if (mux == C) put(w, 1, 13, 8, reg);
}

/* mac op, temp dest (mask 0 = none), output dest (orb=1 -> o reg) */
static void mac(uint32_t *w, int op, int r, int rmask, int oaddr, int omask)
{
    put(w, 1, 21, 4, op);
    put(w, 3, 20, 4, r); put(w, 3, 24, 4, rmask);
    if (omask) {
        put(w, 3, 12, 4, omask); put(w, 3, 11, 1, 1);
        put(w, 3, 3, 8, oaddr); put(w, 3, 2, 1, 0);
    }
}

static void ilu(uint32_t *w, int op, int r, int rmask)
{
    put(w, 1, 25, 3, op);
    put(w, 3, 20, 4, r); put(w, 3, 16, 4, rmask);
}

static uint32_t prog[NV2A_VSH_SLOTS][4];
static float cst[NV2A_VSH_CONSTANTS][4];
static float in[NV2A_VSH_INPUTS][4];

int main(void)
{
    Nv2aVshOut o;
    char buf[128];
    int i, n = 0;

    /* dp4 R12.x/y/z/w, v0, c[96..99]: a projection that scales x by 2, y by 3,
     * leaves z, and puts z into w (so w = 4 for z = 4). */
    for (i = 0; i < 4; i++) {
        memset(prog[n], 0, 16);
        src(prog[n], 0, V, 0, SWZ_XYZW, 0);
        src(prog[n], 1, C, 96 + i, SWZ_XYZW, 0);
        mac(prog[n], 7 /*dp4*/, 12, 8 >> i, 0, 0);
        n++;
    }
    /* mov oD0, v3 and mov oT0, v9 */
    memset(prog[n], 0, 16);
    src(prog[n], 0, V, 3, SWZ_XYZW, 0);
    mac(prog[n], 1, 0, 0, 3 /*oD0*/, 0xF);
    n++;
    memset(prog[n], 0, 16);
    src(prog[n], 0, V, 9, SWZ_XYZW, 0);
    mac(prog[n], 1, 0, 0, 9 /*oT0*/, 0xF);
    n++;
    /* XDK epilogue */
    memset(prog[n], 0, 16);                    /* mul oPos.xyz, R12, c58 + rcc R1.x, R12.w */
    src(prog[n], 0, R, 12, SWZ_XYZW, 0);
    src(prog[n], 1, C, 58, SWZ_XYZW, 0);
    src(prog[n], 2, R, 12, SWZ_W, 0);
    mac(prog[n], 2, 0, 0, 0, 0xE);
    ilu(prog[n], 3 /*rcc*/, 0, 0x8);
    n++;
    memset(prog[n], 0, 16);                    /* mad oPos.xyz, R12, R1.x, c59 */
    src(prog[n], 0, R, 12, SWZ_XYZW, 0);
    src(prog[n], 1, R, 1, SWZ_X, 0);
    src(prog[n], 2, C, 59, SWZ_XYZW, 0);
    mac(prog[n], 4, 0, 0, 0, 0xE);
    put(prog[n], 3, 0, 1, 1);                  /* final */
    n++;

    memset(cst, 0, sizeof cst);
    cst[96][0] = 2;                             /* row x */
    cst[97][1] = 3;                             /* row y */
    cst[98][2] = 1;                             /* row z */
    cst[99][2] = 1;                             /* row w = z */
    cst[58][0] = 320; cst[58][1] = -240; cst[58][2] = 16777215.0f;
    cst[59][0] = 320; cst[59][1] = 240;  cst[59][2] = 0;

    memset(in, 0, sizeof in);
    in[0][0] = 1; in[0][1] = 2; in[0][2] = 4; in[0][3] = 1;
    in[3][0] = 0.25f; in[3][1] = 0.5f; in[3][2] = 0.75f; in[3][3] = 1;
    in[9][0] = 0.125f; in[9][1] = 0.875f;

    for (i = 0; i < n; i++)
        printf("  %2d: %08X %08X %08X  %s\n", i, prog[i][1], prog[i][2], prog[i][3],
               nv2a_vsh_disasm(prog[i], buf, sizeof buf));

    nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                 (const float (*)[4])in, &o);
    if (!o.ok) { printf("FAIL: no final instruction reached\n"); failures++; }
    if (o.steps != n) { printf("FAIL: steps %d want %d\n", o.steps, n); failures++; }
    /* clip = (2, 6, 4, 4); screen = clip.xyz/w * scale + offset */
    CHECK_F("oPos.x", o.o[NV2A_VSH_O_POS][0], 2.0f / 4 * 320 + 320);
    CHECK_F("oPos.y", o.o[NV2A_VSH_O_POS][1], 6.0f / 4 * -240 + 240);
    CHECK_F("oPos.z", o.o[NV2A_VSH_O_POS][2], 4.0f / 4 * 16777215.0f);
    CHECK_F("oPos.w", o.o[NV2A_VSH_O_POS][3], 4.0f);
    CHECK_F("oD0.y", o.o[NV2A_VSH_O_D0][1], 0.5f);
    CHECK_F("oD0.w", o.o[NV2A_VSH_O_D0][3], 1.0f);
    CHECK_F("oT0.x", o.o[NV2A_VSH_O_T0][0], 0.125f);
    CHECK_F("oT0.y", o.o[NV2A_VSH_O_T0][1], 0.875f);

    /* The oPos slice (nv2a_vsh_slice_pos, nv2a_vsh_pos_prog): the oD0 and
     * oT0 moves go, the transform and the epilogue stay, and oPos comes out
     * bit for bit. The cache hands the same slice back for the same words,
     * a new one when a word changes, live or dead, and holds no result, so
     * new constants reach oPos at once. */
    {
        static uint32_t sl[NV2A_VSH_SLOTS][4];
        const uint32_t (*p1)[4], (*p2)[4];
        uint32_t st, n_sl = nv2a_vsh_slice_pos((const uint32_t (*)[4])prog, 0, sl);
        uint64_t hits, misses;
        Nv2aVshOut so;

        if (n_sl != 6) { printf("FAIL: slice kept %u, want 6\n", n_sl); failures++; }
        nv2a_vsh_run((const uint32_t (*)[4])sl, 0, cst, 0, (const float (*)[4])in, &so);
        if (!so.ok || memcmp(so.o[NV2A_VSH_O_POS], o.o[NV2A_VSH_O_POS], 16)) {
            printf("FAIL: slice oPos differs\n"); failures++;
        }
        nv2a_vsh_slice_clear();
        hits = nv2a_vsh_slice_hits;
        misses = nv2a_vsh_slice_misses;
        st = 0;
        p1 = nv2a_vsh_pos_prog((const uint32_t (*)[4])prog, &st);
        if (st != 0 || p1 == (const uint32_t (*)[4])prog || memcmp(p1, sl, (size_t)n_sl * 16u)) {
            printf("FAIL: pos_prog is not the slice\n"); failures++;
        }
        st = 0;
        p2 = nv2a_vsh_pos_prog((const uint32_t (*)[4])prog, &st);
        if (p2 != p1 || nv2a_vsh_slice_hits != hits + 1 || nv2a_vsh_slice_misses != misses + 1) {
            printf("FAIL: pos_prog did not hit\n"); failures++;
        }
        /* new constants, same slice: the run sees them */
        cst[96][0] = 4;
        nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0, (const float (*)[4])in, &o);
        st = 0;
        p2 = nv2a_vsh_pos_prog((const uint32_t (*)[4])prog, &st);
        nv2a_vsh_run(p2, st, cst, 0, (const float (*)[4])in, &so);
        if (memcmp(so.o[NV2A_VSH_O_POS], o.o[NV2A_VSH_O_POS], 16)) {
            printf("FAIL: slice missed new constants\n"); failures++;
        }
        CHECK_F("oPos.x c96=4", so.o[NV2A_VSH_O_POS][0], 4.0f / 4 * 320 + 320);
        cst[96][0] = 2;
        /* a dead word changes (oD0 from v4): a miss, the same answer */
        misses = nv2a_vsh_slice_misses;
        put(prog[4], 1, 9, 4, 4);
        st = 0;
        p2 = nv2a_vsh_pos_prog((const uint32_t (*)[4])prog, &st);
        if (nv2a_vsh_slice_misses != misses + 1) {
            printf("FAIL: dead word change kept the slice\n"); failures++;
        }
        put(prog[4], 1, 9, 4, 3);
        /* a live word changes (the x row from c[100]): a miss, the new answer */
        misses = nv2a_vsh_slice_misses;
        put(prog[0], 1, 13, 8, 100);
        cst[100][0] = 1;
        nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0, (const float (*)[4])in, &o);
        st = 0;
        p2 = nv2a_vsh_pos_prog((const uint32_t (*)[4])prog, &st);
        nv2a_vsh_run(p2, st, cst, 0, (const float (*)[4])in, &so);
        if (nv2a_vsh_slice_misses != misses + 1
            || memcmp(so.o[NV2A_VSH_O_POS], o.o[NV2A_VSH_O_POS], 16)) {
            printf("FAIL: live word change\n"); failures++;
        }
        CHECK_F("oPos.x c100", so.o[NV2A_VSH_O_POS][0], 1.0f / 4 * 320 + 320);
        put(prog[0], 1, 13, 8, 96);
        cst[100][0] = 0;
        /* the same words from another start slot: the same slice */
        {
            static uint32_t moved[NV2A_VSH_SLOTS][4];
            memcpy(moved[3], prog[0], (size_t)n * 16u);
            st = 3;
            p2 = nv2a_vsh_pos_prog((const uint32_t (*)[4])moved, &st);
            nv2a_vsh_run(p2, st, cst, 0, (const float (*)[4])in, &so);
            nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0, (const float (*)[4])in, &o);
            if (st != 0 || memcmp(so.o[NV2A_VSH_O_POS], o.o[NV2A_VSH_O_POS], 16)) {
                printf("FAIL: moved program\n"); failures++;
            }
        }
        /* no FINAL: the program itself, start kept */
        {
            static uint32_t nofinal[NV2A_VSH_SLOTS][4];
            st = 2;
            if (nv2a_vsh_pos_prog((const uint32_t (*)[4])nofinal, &st)
                    != (const uint32_t (*)[4])nofinal || st != 2) {
                printf("FAIL: no-FINAL program sliced\n"); failures++;
            }
        }
    }

    /* ARL + relative constant read, negate and swizzle. */
    memset(prog, 0, sizeof prog);
    n = 0;
    src(prog[n], 0, V, 1, SWZ_X, 0);           /* arl a0, v1.x */
    put(prog[n], 1, 21, 4, 13);
    n++;
    src(prog[n], 0, C, 10, 0xE4 /* wzyx */, 1); /* mov oT1, -c[a0+10].wzyx */
    put(prog[n], 3, 1, 1, 1);
    mac(prog[n], 1, 0, 0, 10, 0xF);
    put(prog[n], 3, 0, 1, 1);
    n++;
    in[1][0] = 2.0f;
    cst[12][0] = 1; cst[12][1] = 2; cst[12][2] = 3; cst[12][3] = 4;
    nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                 (const float (*)[4])in, &o);
    for (i = 0; i < n; i++)
        printf("  %2d: %s\n", i, nv2a_vsh_disasm(prog[i], buf, sizeof buf));
    CHECK_F("rel x", o.o[NV2A_VSH_O_T0 + 1][0], -4);
    CHECK_F("rel y", o.o[NV2A_VSH_O_T0 + 1][1], -3);
    CHECK_F("rel w", o.o[NV2A_VSH_O_T0 + 1][3], -1);
    /* No oPos write: the slice is the FINAL instruction alone (the arl
     * goes), and oPos stays (0, 0, 0, 1) either way. */
    {
        static uint32_t sl[NV2A_VSH_SLOTS][4];
        Nv2aVshOut so;
        uint32_t n_sl = nv2a_vsh_slice_pos((const uint32_t (*)[4])prog, 0, sl);
        nv2a_vsh_run((const uint32_t (*)[4])sl, 0, cst, 0, (const float (*)[4])in, &so);
        if (n_sl != 1 || memcmp(sl[0], prog[1], 16) || !so.ok
            || memcmp(so.o[NV2A_VSH_O_POS], o.o[NV2A_VSH_O_POS], 16)) {
            printf("FAIL: slice of a program without oPos (%u kept)\n", n_sl);
            failures++;
        }
    }

    /* x * 0 is 0 even for x = inf, in MUL and MAD (xemu's _MUL): an unused
     * point light's attenuation RCPs a zero dot to inf, then multiplies by
     * a zero colour. IEEE's NaN there lit faces black in patches.
     *   rcp R1.x, c[100].x (0) ; mul oT0, R1.x, c[101] (0) ;
     *   mad oD0, R1.x, c[101], v4 (one constant per instruction) */
    n = 0;
    memset(prog, 0, sizeof prog);
    src(prog[n], 2, C, 100, SWZ_X, 0);
    ilu(prog[n], 2 /*rcp*/, 1, 0x8);
    n++;
    src(prog[n], 0, R, 1, SWZ_X, 0);
    src(prog[n], 1, C, 101, SWZ_XYZW, 0);
    mac(prog[n], 2 /*mul*/, 0, 0, 9 /*oT0*/, 0xF);
    n++;
    src(prog[n], 0, R, 1, SWZ_X, 0);
    src(prog[n], 1, C, 101, SWZ_XYZW, 0);
    src(prog[n], 2, V, 4, SWZ_XYZW, 0);
    mac(prog[n], 4 /*mad*/, 0, 0, 3 /*oD0*/, 0xF);
    n++;
    /* NaN * 0 and -0 operands also give +0 (xemu tests sign(NaNToOne(x)),
     * so NaN is nonzero but its partner's zero still wins), and MAD's zero
     * case is 0 + c, so c = -0 gives +0:
     *   mov R2, v6 ; mul oT1, v5, c[102] ; mad oD1, v5, c[102], R2
     * (one input register per instruction, so v6 goes through R2) */
    src(prog[n], 0, V, 6, SWZ_XYZW, 0);
    mac(prog[n], 1 /*mov*/, 2, 0xF, 0, 0);
    n++;
    src(prog[n], 0, V, 5, SWZ_XYZW, 0);
    src(prog[n], 1, C, 102, SWZ_XYZW, 0);
    mac(prog[n], 2 /*mul*/, 0, 0, 10 /*oT1*/, 0xF);
    n++;
    src(prog[n], 0, V, 5, SWZ_XYZW, 0);
    src(prog[n], 1, C, 102, SWZ_XYZW, 0);
    src(prog[n], 2, R, 2, SWZ_XYZW, 0);
    mac(prog[n], 4 /*mad*/, 0, 0, 4 /*oD1*/, 0xF);
    put(prog[n], 3, 0, 1, 1);
    n++;
    memset(cst, 0, sizeof cst);
    cst[101][3] = 2.0f;                         /* w: inf * 2 stays inf */
    in[4][0] = 0.25f; in[4][1] = 0.5f; in[4][2] = 0.75f; in[4][3] = 1.0f;
    in[5][0] = NAN;   in[5][1] = -0.0f;     in[5][2] = INFINITY; in[5][3] = 2.0f;
    cst[102][0] = 0.0f; cst[102][1] = INFINITY; cst[102][2] = -0.0f; cst[102][3] = 3.0f;
    in[6][0] = -0.0f; in[6][1] = -0.0f; in[6][2] = 1.0f; in[6][3] = 1.0f;
    nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0, (const float (*)[4])in, &o);
    for (i = 0; i < n; i++)
        printf("  %2d: %s\n", i, nv2a_vsh_disasm(prog[i], buf, sizeof buf));
    CHECK_F("inf*0 mul x", o.o[NV2A_VSH_O_T0][0], 0.0f);
    CHECK_F("inf*0 mul z", o.o[NV2A_VSH_O_T0][2], 0.0f);
    if (!isinf(o.o[NV2A_VSH_O_T0][3])) {
        printf("FAIL: inf*2 mul w (got %g)\n", o.o[NV2A_VSH_O_T0][3]); failures++;
    }
    CHECK_F("inf*0 mad x", o.o[NV2A_VSH_O_D0][0], 0.25f);
    CHECK_F("inf*0 mad z", o.o[NV2A_VSH_O_D0][2], 0.75f);
    for (i = 0; i < 3; i++) {
        static const char *const nm[3] = { "nan*0", "-0*inf", "inf*-0" };
        float m = o.o[NV2A_VSH_O_T0 + 1][i], d = o.o[NV2A_VSH_O_D1][i];
        if (m != 0.0f || signbit(m)) {
            printf("FAIL: %s mul (got %g, want +0)\n", nm[i], m); failures++;
        }
        if (i < 2 && (d != 0.0f || signbit(d))) {
            printf("FAIL: %s mad + -0 (got %g, want +0)\n", nm[i], d); failures++;
        }
    }
    CHECK_F("2*3 mul w", o.o[NV2A_VSH_O_T0 + 1][3], 6.0f);
    CHECK_F("inf*-0 mad z", o.o[NV2A_VSH_O_D1][2], 1.0f);
    CHECK_F("2*3 mad w", o.o[NV2A_VSH_O_D1][3], 7.0f);

    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("nv2a_vsh: all passed\n");
    return 0;
}
