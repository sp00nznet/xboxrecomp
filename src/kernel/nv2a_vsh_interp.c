/**
 * NV2A vertex program interpreter. See nv2a_vsh_interp.h for why it exists.
 *
 * Encoding. An instruction is four dwords; dword 0 is unused. Fields, as
 * (dword, lowest bit, width):
 *
 *   ILU op        1 25 3      MAC op        1 21 4
 *   const index   1 13 8      input index   1  9 4   (shared by A, B, C)
 *   A negate      1  8 1      A swizzle     1  0 8   (x y z w, 2 bits each,
 *   A temp        2 28 4      A mux         2 26 2    x highest)
 *   B negate      2 25 1      B swizzle     2 17 8
 *   B temp        2 13 4      B mux         2 11 2
 *   C negate      2 10 1      C swizzle     2  2 8
 *   C temp        2 0 2 (high) : 3 30 2 (low)          C mux 3 28 2
 *   MAC temp mask 3 24 4      temp dest     3 20 4
 *   ILU temp mask 3 16 4      out mask      3 12 4
 *   out to o[]    3 11 1      out address   3  3 8   (0: to c[])
 *   out from ILU  3  2 1      a0.x relative 3  1 1   final 3 0 1
 *
 * Masks are x=8 y=4 z=2 w=1. A source mux of 1 reads a temp, 2 an input,
 * 3 a constant. Temp 12 is oPos. When an instruction carries both a MAC and
 * an ILU op, the ILU's temp write goes to R1 whatever the temp field says,
 * and both units read their sources before either writes.
 *
 * The layout is checked against real programs rather than taken on trust:
 * RECOMP_VSH_DUMP disassembles each program the title uploads, and an Xbox
 * D3D program is recognisable -- DP4s against the matrix constants, ending in
 * the runtime's screen-space epilogue (RCC of R12.w, then a MAD into oPos).
 */
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t s_program[NV2A_VSH_SLOTS][4];
static float    s_const[NV2A_VSH_CONSTANTS][4];
static uint32_t s_load_slot, s_load_word, s_start_slot;
static uint32_t s_const_load, s_const_word;
static uint32_t s_cxt_write;
static int      s_const_trace = -1;      /* RECOMP_VSH_DUMP: constant traffic */
/* Changes whenever the program memory or the start slot does, so the decoded
 * copy below knows when to decode again. */
static uint32_t s_program_revision;

static int vsh_dump_enabled(void)
{
    if (s_const_trace < 0)
        s_const_trace = getenv("RECOMP_VSH_DUMP") != NULL;
    return s_const_trace;
}

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* ---- uploads ------------------------------------------------------------ */

void nv2a_vsh_set_load_slot(uint32_t slot)
{
    s_load_slot = slot;
    s_load_word = 0;
}

void nv2a_vsh_program_word(uint32_t word)
{
    if (s_load_slot < NV2A_VSH_SLOTS) {
        s_program[s_load_slot][s_load_word] = word;
        s_program_revision++;
    }
    if (++s_load_word == 4) {
        s_load_word = 0;
        s_load_slot++;
    }
}

void nv2a_vsh_set_start_slot(uint32_t slot)
{
    if (s_start_slot != slot) {
        s_start_slot = slot;
        s_program_revision++;
    }
}
void nv2a_vsh_set_cxt_write(uint32_t enable) { s_cxt_write = enable; }

void nv2a_vsh_set_constant_load(uint32_t index)
{
    s_const_load = index;
    s_const_word = 0;
    if (vsh_dump_enabled())
        fprintf(stderr, "  [VSH] constant load -> c[%u]\n", index);
}

void nv2a_vsh_constant_word(uint32_t word)
{
    if (s_const_load < NV2A_VSH_CONSTANTS)
        memcpy(&s_const[s_const_load][s_const_word], &word, 4);
    else if (vsh_dump_enabled()) {
        static int warned;
        if (warned++ < 8)
            fprintf(stderr, "  [VSH] constant write DROPPED (c[%u] >= %u)\n",
                    s_const_load, NV2A_VSH_CONSTANTS);
    }
    if (vsh_dump_enabled() && s_const_word == 3 && s_const_load >= 64) {
        static int shown;
        if (shown++ < 96)
            fprintf(stderr, "  [VSH] c[%u] = %.6g %.6g %.6g %.6g\n",
                    s_const_load, s_const[s_const_load][0],
                    s_const[s_const_load][1], s_const[s_const_load][2],
                    s_const[s_const_load][3]);
    }
    if (++s_const_word == 4) {
        s_const_word = 0;
        s_const_load++;
    }
}

void nv2a_vsh_set_constant(uint32_t index, const float v[4])
{
    if (index < NV2A_VSH_CONSTANTS)
        memcpy(s_const[index], v, sizeof s_const[index]);
}

void nv2a_vsh_set_instruction(uint32_t slot, const uint32_t words[4])
{
    if (slot < NV2A_VSH_SLOTS) {
        memcpy(s_program[slot], words, sizeof s_program[slot]);
        s_program_revision++;
    }
}

/* ---- disassembly (RECOMP_VSH_DUMP) --------------------------------------- */

static const char *const k_mac[16] = {
    "nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
    "dst", "min", "max", "slt", "sge", "arl", "mac14", "mac15"
};
static const char *const k_ilu[8] = {
    "nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"
};

static void dis_src(char *b, size_t n, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (mux == 1)
        snprintf(b, n, "%sR%u", neg ? "-" : "", reg);
    else if (mux == 2)
        snprintf(b, n, "%sv%u", neg ? "-" : "", field(ins, 1, 9, 4));
    else
        snprintf(b, n, "%sc[%s%u]", neg ? "-" : "",
                 field(ins, 3, 1, 1) ? "a0.x+" : "", field(ins, 1, 13, 8));
    {
        size_t l = strlen(b);
        if (l + 6 < n)
            snprintf(b + l, n - l, ".%c%c%c%c", sw[(swz >> 6) & 3],
                     sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
    }
}

static void dump_program(uint32_t start)
{
    uint32_t s;
    fprintf(stderr, "  [VSH] program at slot %u:\n", start);
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        char a[40], bb[40], c[40];
        dis_src(a, sizeof a, ins, 0);
        dis_src(bb, sizeof bb, ins, 1);
        dis_src(c, sizeof c, ins, 2);
        fprintf(stderr, "  [VSH] %3u %-4s %-4s A=%s B=%s C=%s  R%u mac%X ilu%X"
                " out%s%u m%X%s%s\n", s,
                k_mac[field(ins, 1, 21, 4)], k_ilu[field(ins, 1, 25, 3)],
                a, bb, c, field(ins, 3, 20, 4), field(ins, 3, 24, 4),
                field(ins, 3, 16, 4), field(ins, 3, 11, 1) ? "o" : "c",
                field(ins, 3, 3, 8), field(ins, 3, 12, 4),
                field(ins, 3, 2, 1) ? " ilu" : " mac",
                field(ins, 3, 0, 1) ? " FINAL" : "");
        if (field(ins, 3, 0, 1))
            break;
    }
    fflush(stderr);
}

const float *nv2a_vsh_constant(uint32_t index)
{
    return s_const[index < NV2A_VSH_CONSTANTS ? index : 0];
}

void nv2a_vsh_constant_component(uint32_t index, uint32_t comp, uint32_t word)
{
    if (index < NV2A_VSH_CONSTANTS && comp < 4)
        memcpy(&s_const[index][comp], &word, 4);
}

/* ---- execution ----------------------------------------------------------- */

typedef struct { float v[4]; } vec4;

static vec4 read_src(const uint32_t *ins, int which,
                     const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *temp, const vec4 *opos, int a0)
{
    uint32_t neg, swz, mux, reg;
    const float *s;
    vec4 r;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }

    if (mux == 1)
        s = (reg == 12) ? opos->v : (reg < 12 ? temp[reg].v : temp[0].v);
    else if (mux == 2)
        s = in[field(ins, 1, 9, 4)];
    else {
        int ci = (int)field(ins, 1, 13, 8);
        if (field(ins, 3, 1, 1))
            ci += a0;
        if (ci < 0 || ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        s = s_const[ci];
    }
    r.v[0] = s[(swz >> 6) & 3];
    r.v[1] = s[(swz >> 4) & 3];
    r.v[2] = s[(swz >> 2) & 3];
    r.v[3] = s[swz & 3];
    if (neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static void write_masked(float *dst, const vec4 *src, uint32_t mask)
{
    if (mask & 8) dst[0] = src->v[0];
    if (mask & 4) dst[1] = src->v[1];
    if (mask & 2) dst[2] = src->v[2];
    if (mask & 1) dst[3] = src->v[3];
}

static vec4 splat(float f)
{
    vec4 r;
    r.v[0] = r.v[1] = r.v[2] = r.v[3] = f;
    return r;
}

static vec4 run_mac(uint32_t op, vec4 a, vec4 b, vec4 c, int *a0)
{
    vec4 r = a;
    int i;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i]; break;
    case 3: for (i = 0; i < 4; i++) r.v[i] = a.v[i] + c.v[i]; break;
    case 4: for (i = 0; i < 4; i++) r.v[i] = a.v[i] * b.v[i] + c.v[i]; break;
    case 5: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]); break;
    case 6: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + b.v[3]); break;                        /* dph */
    case 7: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + a.v[3]*b.v[3]); break;
    case 8: r.v[0] = 1.0f; r.v[1] = a.v[1] * b.v[1];            /* dst */
            r.v[2] = a.v[2]; r.v[3] = b.v[3]; break;
    case 9: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? a.v[i] : b.v[i]; break;
    case 10: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? a.v[i] : b.v[i]; break;
    case 11: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? 1.0f : 0.0f; break;
    case 12: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? 1.0f : 0.0f; break;
    case 13: *a0 = (int)floorf(a.v[0] + 0.001f); break;         /* arl */
    default: break;
    }
    return r;
}

float nv2a_vsh_rcc(float x)
{
    float f = 1.0f / x;

    if (fabsf(f) < 5.42101e-20f) f = f < 0 ? -5.42101e-20f : 5.42101e-20f;
    if (fabsf(f) > 1.884467e19f) f = f < 0 ? -1.884467e19f : 1.884467e19f;
    return f;
}

static vec4 run_ilu(uint32_t op, vec4 c)
{
    float x = c.v[0];
    vec4 r = c;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: r = splat(x == 0.0f ? INFINITY : 1.0f / x); break;  /* rcp */
    case 3: r = splat(nv2a_vsh_rcc(x)); break;                /* rcc */
    case 4: r = splat(1.0f / sqrtf(fabsf(x))); break;           /* rsq */
    case 5: {                                                  /* exp */
        float fl = floorf(x);
        r.v[0] = exp2f(fl); r.v[1] = x - fl; r.v[2] = exp2f(x); r.v[3] = 1.0f;
        break;
    }
    case 6: {                                                  /* log */
        float ax = fabsf(x);
        if (ax == 0.0f) {
            r.v[0] = r.v[2] = -INFINITY; r.v[1] = 1.0f;
        } else {
            float e = floorf(log2f(ax));
            r.v[0] = e; r.v[1] = ax / exp2f(e); r.v[2] = log2f(ax);
        }
        r.v[3] = 1.0f;
        break;
    }
    case 7: {                                                  /* lit */
        float nl = c.v[0] > 0.0f ? c.v[0] : 0.0f;
        float nh = c.v[1] > 0.0f ? c.v[1] : 0.0f;
        float p = c.v[3] < -127.9961f ? -127.9961f
                : (c.v[3] > 127.9961f ? 127.9961f : c.v[3]);
        r.v[0] = 1.0f; r.v[1] = nl;
        r.v[2] = c.v[0] > 0.0f ? powf(nh, p) : 0.0f; r.v[3] = 1.0f;
        break;
    }
    default: break;
    }
    return r;
}

static void vsh_finish(Nv2aVshOutput *out, const vec4 *opos,
                       float outregs[13][4])
{
    memcpy(out->pos, opos->v, sizeof out->pos);
    /* The NV2A clamps the colour outputs to 0..1 before they are
     * interpolated, as the fixed-function path already does here.
     * Lighting programs push them well above 1 (SSX 3's riders), and
     * unclamped every lit model came out washed out. */
    for (int k = 0; k < 4; k++) {
        float c0 = outregs[3][k], c1 = outregs[4][k];
        out->d0[k] = c0 > 1.0f ? 1.0f : (c0 >= 0.0f ? c0 : 0.0f);
        out->d1[k] = c1 > 1.0f ? 1.0f : (c1 >= 0.0f ? c1 : 0.0f);
    }
    memcpy(out->fog, outregs[5], sizeof out->fog);
    memcpy(out->tex[0], outregs[9], sizeof out->tex[0]);
    memcpy(out->tex[1], outregs[10], sizeof out->tex[1]);
    memcpy(out->tex[2], outregs[11], sizeof out->tex[2]);
    memcpy(out->tex[3], outregs[12], sizeof out->tex[3]);
}

static void vsh_init_regs(vec4 temp[12], vec4 *opos, float outregs[13][4])
{
    memset(temp, 0, 12 * sizeof *temp);
    memset(opos, 0, sizeof *opos);
    opos->v[3] = 1.0f;      /* a program may write x and y alone, then divide by w */
    memset(outregs, 0, 13 * sizeof *outregs);
    outregs[3][3] = outregs[4][3] = 1.0f;      /* colours default opaque */
    /* Unwritten texture coordinates are (0,0,0,1), as xemu initialises them:
     * a projective stage divides by q, and q = 0 would put every texel of an
     * unwritten stage at infinity. */
    outregs[9][3] = outregs[10][3] = outregs[11][3] = outregs[12][3] = 1.0f;
}

/* ---- the same execution from decoded instructions ------------------------ *
 *
 * vsh_run_fields below pulls every field of every instruction out of the
 * packed words with field() -- about thirty shifts and masks an instruction --
 * and does it again for every vertex, although the program only changes when
 * the title uploads one. Here the program is decoded once per revision, from
 * the start slot to its FINAL instruction, into plain structs, and each vertex
 * runs from those with the same read, write and output rules and the same
 * run_mac/run_ilu arithmetic, so the results are identical.
 *
 * RECOMP_VSH_DECODED=0 runs the field() loop instead. RECOMP_VSH_CHECK=1 runs
 * both on every vertex and reports any output that differs. RECOMP_VSH_DUMP
 * uses the field() loop, which owns the disassembly. */
/* What decoding settles ahead of time, beyond the fields themselves:
 *  - which sources the instruction's ops read (MOV reads A; ADD reads A and
 *    C; the ILU reads C; ...). The field() loop reads all three for every
 *    instruction; reads have no side effects, so skipping the unused ones
 *    changes nothing.
 *  - a constant read without a0 is a fixed row of c[]; its pointer is kept.
 *  - the swizzle .xyzw is a plain copy.
 * Temps and oPos share one array here, oPos at index 12, so a temp source or
 * destination is one index (the field() loop maps 13..15 to R0 on reads and
 * drops them on writes; so does this). */
enum { DEC_TEMP = 1, DEC_INPUT = 2, DEC_CONST = 3 };

typedef struct {
    const float *cptr;        /* DEC_CONST without a0: the row */
    uint8_t mux, idx, neg, rel, ident;
    uint8_t sw[4];
    uint8_t c;
} DecSrc;

typedef struct {
    uint8_t mac, ilu, mac_mask, ilu_mask, mac_dst, ilu_dst, omask, oaddr;
    uint8_t to_o, from_ilu, final, reads;     /* reads: bit k = source k */
    DecSrc  src[3];
} DecIns;

#define DEC_NO_DST 0xFF

static DecIns   s_dec[NV2A_VSH_SLOTS];
static uint32_t s_dec_count;                /* decoded instructions */
static uint32_t s_dec_rev;
static int      s_dec_valid;

static void dec_src(const uint32_t *ins, int which, DecSrc *d)
{
    uint32_t swz, reg;

    if (which == 0) {
        d->neg = (uint8_t)field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        d->mux = (uint8_t)field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        d->neg = (uint8_t)field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        d->mux = (uint8_t)field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        d->neg = (uint8_t)field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        d->mux = (uint8_t)field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    d->sw[0] = (uint8_t)((swz >> 6) & 3);
    d->sw[1] = (uint8_t)((swz >> 4) & 3);
    d->sw[2] = (uint8_t)((swz >> 2) & 3);
    d->sw[3] = (uint8_t)(swz & 3);
    d->ident = swz == 0x1B;
    d->c = (uint8_t)field(ins, 1, 13, 8);
    d->rel = (uint8_t)field(ins, 3, 1, 1);
    d->cptr = NULL;
    if (d->mux == DEC_TEMP) {
        d->idx = (uint8_t)(reg <= 12 ? reg : 0);  /* 12 is oPos; 13..15 read R0 */
    } else if (d->mux == DEC_INPUT) {
        d->idx = (uint8_t)field(ins, 1, 9, 4);
    } else {
        d->mux = DEC_CONST;                       /* mux 0 reads c[] too */
        d->idx = 0;
        if (!d->rel)
            d->cptr = s_const[d->c < NV2A_VSH_CONSTANTS ? d->c : 0];
    }
}

/* The sources run_mac and run_ilu read for an op pair. */
static uint8_t dec_reads(uint32_t mac, uint32_t ilu)
{
    uint8_t r = 0;

    if (mac)
        r |= 1;                                   /* every MAC op reads A */
    if (mac == 2 || (mac >= 4 && mac <= 12))
        r |= 2;                                   /* MUL, MAD, DP*, DST, MIN.. SGE */
    if (mac == 3 || mac == 4 || ilu)
        r |= 4;                                   /* ADD, MAD, every ILU op */
    return r;
}

static void dec_program(void)
{
    uint32_t s, n = 0;

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        DecIns *d = &s_dec[n++];
        uint32_t tdst = field(ins, 3, 20, 4), it;
        int k;

        d->mac = (uint8_t)field(ins, 1, 21, 4);
        d->ilu = (uint8_t)field(ins, 1, 25, 3);
        d->mac_mask = (uint8_t)field(ins, 3, 24, 4);
        d->ilu_mask = (uint8_t)field(ins, 3, 16, 4);
        /* Paired with any MAC op, the ILU writes R1; see vsh_run_fields. */
        it = d->mac ? 1u : tdst;
        d->mac_dst = (uint8_t)(tdst <= 12 ? tdst : DEC_NO_DST);
        d->ilu_dst = (uint8_t)(it <= 12 ? it : DEC_NO_DST);
        if (!d->mac || d->mac == 13)              /* ARL writes only a0 */
            d->mac_mask = 0;
        if (!d->ilu)
            d->ilu_mask = 0;
        d->omask = (uint8_t)field(ins, 3, 12, 4);
        d->oaddr = (uint8_t)field(ins, 3, 3, 8);
        d->to_o = (uint8_t)field(ins, 3, 11, 1);
        d->from_ilu = (uint8_t)field(ins, 3, 2, 1);
        d->final = (uint8_t)field(ins, 3, 0, 1);
        d->reads = dec_reads(d->mac, d->ilu);
        for (k = 0; k < 3; k++)
            dec_src(ins, k, &d->src[k]);
        if (d->final)
            break;
    }
    s_dec_count = n;
    s_dec_rev = s_program_revision;
    s_dec_valid = 1;
}

static vec4 dec_read(const DecSrc *d, const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *regs, int a0)
{
    const float *s;
    vec4 r;

    if (d->mux == DEC_TEMP)
        s = regs[d->idx].v;
    else if (d->mux == DEC_INPUT)
        s = in[d->idx];
    else if (d->cptr)
        s = d->cptr;
    else {
        int ci = (int)d->c + a0;
        if (ci < 0 || ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        s = s_const[ci];
    }
    if (d->ident) {
        memcpy(r.v, s, sizeof r.v);
    } else {
        r.v[0] = s[d->sw[0]];
        r.v[1] = s[d->sw[1]];
        r.v[2] = s[d->sw[2]];
        r.v[3] = s[d->sw[3]];
    }
    if (d->neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static int vsh_run_decoded(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    vec4 regs[13];                                /* R0..R11, then oPos */
    float outregs[13][4];
    int a0 = 0;
    uint32_t i;

    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    vsh_init_regs(regs, &regs[12], outregs);

    for (i = 0; i < s_dec_count; i++) {
        const DecIns *d = &s_dec[i];
        vec4 a = {{0, 0, 0, 0}}, b = a, c = a;
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (d->reads & 1) a = dec_read(&d->src[0], in, regs, a0);
        if (d->reads & 2) b = dec_read(&d->src[1], in, regs, a0);
        if (d->reads & 4) c = dec_read(&d->src[2], in, regs, a0);
        if (d->mac)
            mres = run_mac(d->mac, a, b, c, &a0);
        if (d->ilu)
            ires = run_ilu(d->ilu, c);
        if (d->mac_mask && d->mac_dst != DEC_NO_DST)
            write_masked(regs[d->mac_dst].v, &mres, d->mac_mask);
        if (d->ilu_mask && d->ilu_dst != DEC_NO_DST)
            write_masked(regs[d->ilu_dst].v, &ires, d->ilu_mask);
        if (d->omask) {
            const vec4 *src = d->from_ilu ? &ires : &mres;
            if (!d->to_o) {                               /* to c[] */
                if (s_cxt_write && d->oaddr < NV2A_VSH_CONSTANTS)
                    write_masked(s_const[d->oaddr], src, d->omask);
            } else if (d->oaddr == 0) {
                write_masked(regs[12].v, src, d->omask);
            } else if (d->oaddr < 13) {
                write_masked(outregs[d->oaddr], src, d->omask);
            }
        }
        if (d->final) {
            vsh_finish(out, &regs[12], outregs);
            return 1;
        }
    }
    return 0;
}

/* ---- the same execution, many vertices at once (RECOMP_VSH_BATCH) -------- *
 *
 * Every vertex of a batch runs the same instructions, yet the loops above work
 * out what each one says again for every vertex. Here an instruction is done
 * for NV2A_VSH_GROUP vertices before the next one starts.
 *
 * group_program turns the decoded program into a list of operations on single
 * channels. Each has a row of its own to write, a float for every vertex, and
 * no row is written twice. So a swizzle, a write mask and a MOV only settle
 * which row a register's channel is, "both units read before either writes"
 * needs no care, and what no output depends on is left out. The arithmetic is
 * run_mac's and run_ilu's, in their order: the results are the same.
 *
 * The one thing a program can do that this cannot is write c[], where a
 * vertex sees what the ones before it left. Such a batch is not for here. */
enum {
    GR_NEG, GR_MUL, GR_ADD, GR_MAD, GR_DP3, GR_DPH, GR_DP4, GR_MIN, GR_MAX,
    GR_SLT, GR_SGE, GR_ARL, GR_READ, GR_RCP, GR_RCC, GR_RSQ,
    GR_EXP, GR_FRAC, GR_EXP2, GR_LOGE, GR_LOGM, GR_LOG2, GR_LITD, GR_LITS
};

typedef struct {
    uint8_t  op, c, chan;                     /* READ: c[c + a0], its channel */
    uint16_t out, in[8];                      /* rows */
} GroupOp;

/* Rows: the inputs, 0, 1, the constants a program reads, its results. */
#define GR_ZERO   (NV2A_VSH_INPUTS * 4)
#define GR_ONE    (GR_ZERO + 1)
#define GR_CONST  (GR_ZERO + 2)
#define GR_RESULT (GR_CONST + NV2A_VSH_CONSTANTS * 4)
/* An instruction makes 24 at most: 4 reads through a0 (its sources share one
 * constant index), 12 negations, 4 results of the MAC, 3 of the ILU, and a0. */
#define GR_OPS    (NV2A_VSH_SLOTS * 24)
#define GR_NONE   0xFFFFu

typedef struct { float o[13][4]; vec4 pos; } GroupOut;      /* what vsh_finish takes */

static struct {
    float    row[GR_RESULT + GR_OPS][NV2A_VSH_GROUP];
    GroupOut out[NV2A_VSH_GROUP];
    GroupOp  op[GR_OPS];
    uint32_t ops, rev, inputs;
    int      valid, runs;                     /* runs: it has a FINAL */
    /* By c[] * 4 + channel: its row, and the last READ (c may be 255 there). */
    uint16_t const_row[NV2A_VSH_CONSTANTS * 4], read[256 * 4];
    uint16_t consts[NV2A_VSH_CONSTANTS * 4];      /* those with a row */
    uint32_t nconst;
    struct { uint16_t row, at; } to[14 * 4];      /* where in GroupOut it goes */
    uint32_t nto;
} s_group;

static uint16_t group_op(int op, uint32_t n, const uint16_t *in)
{
    GroupOp *o = &s_group.op[s_group.ops];
    uint32_t i;

    o->op = (uint8_t)op;
    for (i = 0; i < 8; i++)
        o->in[i] = i < n ? in[i] : GR_ZERO;
    o->out = (uint16_t)(GR_RESULT + s_group.ops++);
    return o->out;
}

/* The row of channel k of a source, as dec_read reads it. `first`: the
 * instruction's first operation, to negate the same row only once. */
static uint16_t group_src(const DecSrc *d, int k, uint16_t (*reg)[4], uint16_t a0,
                          uint32_t first)
{
    uint32_t ch = d->sw[k], i;
    uint16_t r;

    if (d->mux == DEC_TEMP) {
        r = reg[d->idx][ch];
    } else if (d->mux == DEC_INPUT) {
        r = (uint16_t)(d->idx * 4 + ch);
    } else if (d->cptr) {
        i = (uint32_t)(d->cptr - s_const[0]) + ch;
        if (s_group.const_row[i] == GR_NONE) {
            s_group.const_row[i] = (uint16_t)(GR_CONST + s_group.nconst);
            s_group.consts[s_group.nconst++] = (uint16_t)i;
        }
        r = s_group.const_row[i];
    } else {
        const GroupOp *o;

        i = s_group.read[d->c * 4 + ch];
        o = &s_group.op[i];
        if (i < s_group.ops && o->op == GR_READ && o->c == d->c && o->chan == ch
            && o->in[0] == a0) {
            r = o->out;                       /* read before, and a0 is the same */
        } else {
            s_group.read[d->c * 4 + ch] = (uint16_t)s_group.ops;
            r = group_op(GR_READ, 1, &a0);
            s_group.op[s_group.ops - 1].c = d->c;
            s_group.op[s_group.ops - 1].chan = (uint8_t)ch;
        }
    }
    if (!d->neg)
        return r;
    for (i = first; i < s_group.ops; i++)
        if (s_group.op[i].op == GR_NEG && s_group.op[i].in[0] == r)
            return s_group.op[i].out;
    return group_op(GR_NEG, 1, &r);
}

static void group_program(void)
{
    uint16_t reg[13][4], o[13][4], a0 = GR_ZERO;
    uint8_t used[GR_RESULT + GR_OPS];
    uint32_t i, j, n;
    int k;

    if (!s_dec_valid || s_dec_rev != s_program_revision)
        dec_program();
    s_group.rev = s_program_revision;
    s_group.valid = 1;
    s_group.runs = s_dec_count && s_dec[s_dec_count - 1].final;
    s_group.ops = s_group.nconst = s_group.nto = s_group.inputs = 0;
    memset(s_group.const_row, 0xFF, sizeof s_group.const_row);
    memset(o, 0xFF, sizeof o);                /* unwritten: vsh_init_regs' values */
    for (i = 0; i < 13; i++)
        for (k = 0; k < 4; k++)
            reg[i][k] = i == 12 && k == 3 ? GR_ONE : GR_ZERO;

    for (i = 0; i < s_dec_count; i++) {
        const DecIns *d = &s_dec[i];
        const uint32_t first = s_group.ops;
        const uint32_t out = d->to_o && d->oaddr < 13 ? d->omask : 0;
        const uint32_t mm = d->mac ? (d->mac_dst != DEC_NO_DST ? d->mac_mask : 0)
                                     | (d->from_ilu ? 0 : out) : 0;
        const uint32_t im = d->ilu ? (d->ilu_dst != DEC_NO_DST ? d->ilu_mask : 0)
                                     | (d->from_ilu ? out : 0) : 0;
        uint16_t m[4] = {GR_ZERO, GR_ZERO, GR_ZERO, GR_ZERO};
        uint16_t l[4] = {GR_ZERO, GR_ZERO, GR_ZERO, GR_ZERO}, a1 = a0, in[8];
#define SRC(s, k) group_src(&d->src[s], k, reg, a0, first)
        if (d->mac >= 5 && d->mac <= 7 && mm) {               /* dp3, dph, dp4 */
            static const uint8_t terms[3] = {3, 3, 4};
            n = 0;
            for (k = 0; k < terms[d->mac - 5]; k++) {
                in[n++] = SRC(0, k);
                in[n++] = SRC(1, k);
            }
            if (d->mac == 6)
                in[n++] = SRC(1, 3);
            m[0] = m[1] = m[2] = m[3] = group_op(GR_DP3 + d->mac - 5, n, in);
        } else {
            for (k = 0; k < 4; k++) {
                if (!(mm & (8u >> k)))
                    continue;
                in[0] = d->mac == 8 && k == 0 ? GR_ONE
                      : d->mac == 8 && k == 3 ? SRC(1, 3) : SRC(0, k);
                switch (d->mac) {
                case 2: in[1] = SRC(1, k); m[k] = group_op(GR_MUL, 2, in); break;
                case 3: in[1] = SRC(2, k); m[k] = group_op(GR_ADD, 2, in); break;
                case 4: in[1] = SRC(1, k); in[2] = SRC(2, k);
                        m[k] = group_op(GR_MAD, 3, in); break;
                case 8: m[k] = in[0];                         /* dst: 1, a * b, a, b */
                        if (k == 1) {
                            in[1] = SRC(1, 1);
                            m[k] = group_op(GR_MUL, 2, in);
                        }
                        break;
                case 9: case 10: case 11: case 12:
                        in[1] = SRC(1, k);
                        m[k] = group_op(GR_MIN + d->mac - 9, 2, in); break;
                default: m[k] = in[0]; break;                 /* mov; arl hands on a */
                }
            }
        }
        if (d->mac == 13) {
            in[0] = SRC(0, 0);
            a1 = group_op(GR_ARL, 1, in);
        }
        if (im) {
            in[0] = SRC(2, 0);
            switch (d->ilu) {
            case 2: case 3: case 4:
                l[0] = l[1] = l[2] = l[3] = group_op(GR_RCP + d->ilu - 2, 1, in);
                break;
            case 5: case 6:
                for (k = 0; k < 3; k++)
                    if (im & (8u >> k))
                        l[k] = group_op((d->ilu == 5 ? GR_EXP : GR_LOGE) + k, 1, in);
                l[3] = GR_ONE;
                break;
            case 7:
                l[0] = l[3] = GR_ONE;
                in[1] = SRC(2, 1); in[2] = SRC(2, 3);
                l[1] = group_op(GR_LITD, 1, in);
                l[2] = group_op(GR_LITS, 3, in);
                break;
            default:
                for (k = 0; k < 4; k++)
                    if (im & (8u >> k))
                        l[k] = SRC(2, k);
            }
        }
#undef SRC
        for (k = 0; k < 4; k++) {             /* only now the writes, in their order */
            const uint32_t bit = 8u >> k;
            if (d->mac_dst != DEC_NO_DST && (d->mac_mask & bit))
                reg[d->mac_dst][k] = m[k];
            if (d->ilu_dst != DEC_NO_DST && (d->ilu_mask & bit))
                reg[d->ilu_dst][k] = l[k];
            if (out & bit)
                *(d->oaddr ? &o[d->oaddr][k] : &reg[12][k]) = d->from_ilu ? l[k] : m[k];
        }
        a0 = a1;
    }

    /* What the outputs need, from the last operation back; the rest goes. */
    memset(used, 0, GR_RESULT + s_group.ops);
    for (i = 1; i < 14; i++)
        for (k = 0; k < 4; k++) {
            const uint16_t r = i == 13 ? reg[12][k] : o[i][k];
            if (r == GR_NONE)
                continue;
            used[r] = 1;
            s_group.to[s_group.nto].row = r;
            s_group.to[s_group.nto++].at = (uint16_t)(i * 4 + k);
        }
    for (i = s_group.ops; i-- > 0;)
        if (used[s_group.op[i].out])
            for (j = 0; j < 8; j++)
                used[s_group.op[i].in[j]] = 1;
    for (i = n = 0; i < s_group.ops; i++)
        if (used[s_group.op[i].out])
            s_group.op[n++] = s_group.op[i];
    s_group.ops = n;
    for (i = 0; i < NV2A_VSH_INPUTS * 4; i++)
        if (used[i])
            s_group.inputs |= 1u << (i / 4);
    for (j = 0; j < NV2A_VSH_GROUP; j++) {
        vec4 temp[12];
        s_group.row[GR_ZERO][j] = 0.0f;
        s_group.row[GR_ONE][j] = 1.0f;
        vsh_init_regs(temp, &s_group.out[j].pos, s_group.out[j].o);
    }
}

int nv2a_vsh_group_begin(uint32_t n, uint32_t *inputs)
{
    static uint32_t rev, seen;
    static int off = -1;
    uint32_t i, j;

    if (off < 0) {                            /* these look at single vertices */
        const char *d = getenv("RECOMP_VSH_DECODED"), *c = getenv("RECOMP_VSH_CHECK");
        off = (d && d[0] == '0') || (c && c[0] == '1') || getenv("RECOMP_VSH_DUMP");
    }
    if (off || s_cxt_write)
        return 0;
    if (!s_group.valid || s_group.rev != s_program_revision) {
        /* Reading a program costs as much as running it for a few vertices:
         * not worth it for one that is gone after a single quad.
         * ponytail: only the current program is kept. A title that goes back
         * and forth between programs pays 1 to 2 us for each change; keep the
         * last few if that ever shows. */
        if (rev != s_program_revision) {
            rev = s_program_revision;
            seen = 0;
        }
        seen += n;
        if (seen < NV2A_VSH_GROUP)
            return 0;
        group_program();
    }
    if (!s_group.runs)
        return 0;
    for (i = 0; i < s_group.nconst; i++) {
        const float c = s_const[s_group.consts[i] / 4][s_group.consts[i] % 4];
        for (j = 0; j < NV2A_VSH_GROUP; j++)
            s_group.row[GR_CONST + i][j] = c;
    }
    *inputs = s_group.inputs;
    return 1;
}

float (*nv2a_vsh_group_input(uint32_t input))[NV2A_VSH_GROUP]
{
    return &s_group.row[input * 4];
}

/* One operation for the whole group: r[i] = x, x in terms of a[i], b[i] ... */
#define EACH(x) for (i = 0; i < NV2A_VSH_GROUP; i++) r[i] = (x); break

static void group_run_op(const GroupOp *g, float *__restrict r, const float *a,
                         const float *b, const float *c)
{
    const float *d = s_group.row[g->in[3]], *e = s_group.row[g->in[4]];
    const float *f = s_group.row[g->in[5]], *p = s_group.row[g->in[6]];
    const float *q = s_group.row[g->in[7]];
    int i;

    switch (g->op) {
    case GR_NEG: EACH(-a[i]);
    case GR_MUL: EACH(a[i] * b[i]);
    case GR_ADD: EACH(a[i] + b[i]);
    case GR_MAD: EACH(a[i] * b[i] + c[i]);
    case GR_DP3: EACH(a[i] * b[i] + c[i] * d[i] + e[i] * f[i]);
    case GR_DPH: EACH(a[i] * b[i] + c[i] * d[i] + e[i] * f[i] + p[i]);
    case GR_DP4: EACH(a[i] * b[i] + c[i] * d[i] + e[i] * f[i] + p[i] * q[i]);
    case GR_MIN: EACH(a[i] < b[i] ? a[i] : b[i]);
    case GR_MAX: EACH(a[i] >= b[i] ? a[i] : b[i]);
    case GR_SLT: EACH(a[i] < b[i] ? 1.0f : 0.0f);
    case GR_SGE: EACH(a[i] >= b[i] ? 1.0f : 0.0f);
    case GR_ARL:                              /* an int in a float's place */
        for (i = 0; i < NV2A_VSH_GROUP; i++) {
            const int32_t a0 = (int)floorf(a[i] + 0.001f);
            memcpy(&r[i], &a0, 4);
        }
        break;
    case GR_READ:
        for (i = 0; i < NV2A_VSH_GROUP; i++) {
            uint32_t ci;                      /* below 0: a large one here */
            memcpy(&ci, &a[i], 4);
            ci += g->c;
            r[i] = s_const[ci < NV2A_VSH_CONSTANTS ? ci : 0][g->chan];
        }
        break;
    case GR_RCP: EACH(a[i] == 0.0f ? INFINITY : 1.0f / a[i]);
    case GR_RCC: EACH(nv2a_vsh_rcc(a[i]));
    case GR_RSQ: EACH(1.0f / sqrtf(fabsf(a[i])));
    case GR_EXP: EACH(exp2f(floorf(a[i])));
    case GR_FRAC: EACH(a[i] - floorf(a[i]));
    case GR_EXP2: EACH(exp2f(a[i]));
    default: {
        /* log and lit, a channel each, from run_ilu itself. */
        static const uint8_t from[5][2] = {{6, 0}, {6, 1}, {6, 2}, {7, 1}, {7, 2}};
        const uint8_t *w = from[g->op - GR_LOGE];
        for (i = 0; i < NV2A_VSH_GROUP; i++) {
            const vec4 s = {{a[i], b[i], 0.0f, c[i]}}, o = run_ilu(w[0], s);
            r[i] = o.v[w[1]];
        }
    }
    }
}
#undef EACH

void nv2a_vsh_group_run(uint32_t n, Nv2aVshOutput *const *out)
{
    const GroupOp *g, *end = s_group.op + s_group.ops;
    uint32_t i, v;

    for (g = s_group.op; g < end; g++)
        group_run_op(g, s_group.row[g->out], s_group.row[g->in[0]],
                     s_group.row[g->in[1]], s_group.row[g->in[2]]);
    for (i = 0; i < s_group.nto; i++)
        for (v = 0; v < NV2A_VSH_GROUP; v++)
            ((float *)&s_group.out[v])[s_group.to[i].at] = s_group.row[s_group.to[i].row][v];
    for (v = 0; v < n; v++)
        vsh_finish(out[v], &s_group.out[v].pos, s_group.out[v].o);
}

static int vsh_run_fields(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out);

int nv2a_vsh_run(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    static int mode = -1;            /* 0 fields, 1 decoded, 2 both, compared */

    if (mode < 0) {
        const char *d = getenv("RECOMP_VSH_DECODED");
        const char *c = getenv("RECOMP_VSH_CHECK");
        mode = (d && d[0] == '0') ? 0 : 1;
        if (c && c[0] == '1')
            mode = 2;
        if (getenv("RECOMP_VSH_DUMP"))
            mode = 0;
    }
    if (mode == 1)
        return vsh_run_decoded(in, out);
    if (mode == 2 && !s_cxt_write) {
        /* A program that writes c[] would write it twice; those run once. */
        static unsigned long long checked;
        static unsigned told;
        Nv2aVshOutput ref;
        int r1 = vsh_run_fields(in, &ref);
        int r2 = vsh_run_decoded(in, out);

        if (r1 != r2 || (r1 && memcmp(&ref, out, sizeof ref) != 0)) {
            if (told++ < 16)
                fprintf(stderr, "[VSH-CHECK] decoded run differs (fields %d,"
                        " decoded %d): pos %g %g %g %g vs %g %g %g %g\n",
                        r1, r2, ref.pos[0], ref.pos[1], ref.pos[2], ref.pos[3],
                        out->pos[0], out->pos[1], out->pos[2], out->pos[3]);
            *out = ref;
            return r1;
        }
        ++checked;
        if ((checked & (checked - 1)) == 0 && checked >= 1024)
            fprintf(stderr, "[VSH-CHECK] %llu runs identical\n", checked);
        return r2;
    }
    return vsh_run_fields(in, out);
}

static int vsh_run_fields(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    static int dump = -1;
    static uint32_t dumped[16];
    static int ndumped;
    vec4 temp[12], opos;
    float outregs[13][4];
    int a0 = 0;
    uint32_t s;

    if (dump < 0)
        dump = getenv("RECOMP_VSH_DUMP") != NULL;
    if (dump && ndumped < 16) {
        /* By content: titles reload different programs into the same slot. */
        uint32_t h = 2166136261u, t;
        int i, seen = 0;
        for (t = s_start_slot; t < NV2A_VSH_SLOTS; t++) {
            for (i = 0; i < 4; i++)
                h = (h ^ s_program[t][i]) * 16777619u;
            if (field(s_program[t], 3, 0, 1))
                break;
        }
        for (i = 0; i < ndumped; i++)
            if (dumped[i] == h) seen = 1;
        if (!seen) {
            dumped[ndumped++] = h;
            dump_program(s_start_slot);
        }
    }

    vsh_init_regs(temp, &opos, outregs);

    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
        uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
        uint32_t tdst = field(ins, 3, 20, 4);
        uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
        vec4 a = read_src(ins, 0, in, temp, &opos, a0);
        vec4 b = read_src(ins, 1, in, temp, &opos, a0);
        vec4 c = read_src(ins, 2, in, temp, &opos, a0);
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (mac)
            mres = run_mac(mac, a, b, c, &a0);
        if (ilu)
            ires = run_ilu(ilu, c);

        if (mac && mac != 13 && mac_mask) {
            float *d = tdst == 12 ? opos.v : (tdst < 12 ? temp[tdst].v : NULL);
            if (d) write_masked(d, &mres, mac_mask);
        }
        if (ilu && ilu_mask) {
            /* Paired with any MAC op, the ILU can only write R1 -- even when
             * the MAC half writes no temp at all. The D3D epilogue is exactly
             * that: `mul o[0].xyz` beside `rcc R1.x`, then `mad` with R1.x.
             * Sending the rcc to the temp field (R7 there) left R1.x at 0 and
             * put every vertex of every 3D batch at c[59]. */
            uint32_t it = mac ? 1u : tdst;
            float *d = it == 12 ? opos.v : (it < 12 ? temp[it].v : NULL);
            if (d) write_masked(d, &ires, ilu_mask);
        }
        if (omask) {
            const vec4 *src = field(ins, 3, 2, 1) ? &ires : &mres;
            if (!field(ins, 3, 11, 1)) {                  /* to c[] */
                if (s_cxt_write && oaddr < NV2A_VSH_CONSTANTS)
                    write_masked(s_const[oaddr], src, omask);
            } else if (oaddr == 0) {
                write_masked(opos.v, src, omask);
            } else if (oaddr < 13) {
                write_masked(outregs[oaddr], src, omask);
            }
        }
        if (field(ins, 3, 0, 1)) {
            vsh_finish(out, &opos, outregs);
            return 1;
        }
    }
    return 0;
}
