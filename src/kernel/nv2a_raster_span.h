/**
 * RECOMP_RASTER_SPANS=1: the software rasteriser's pixels, shaded in groups.
 *
 * xf_rows (nv2a_pb_exec.c) takes each pixel through the whole GPU by itself:
 * edge functions, depth, interpolation, up to four textures, up to eight
 * combiner stages, alpha test, blending. Most of that time goes into working
 * out again, pixel after pixel, what is the same for all of them: which format
 * a texture has, how it wraps, what the combiner words say.
 *
 * Here a triangle's visible pixels are gathered first, up to SPAN_MAX of them,
 * and then go through one step after the other together, four at a time. What
 * the state says is read once per group, and the combiner words are turned
 * into a short list of operations once per change (span_decode).
 *
 * The picture stays the same. Every step does xf_rows' arithmetic in xf_rows'
 * order, so a pixel comes out the same to the last bit, which
 * tests/nv2a_raster_span checks. (Only a vertex whose numbers are infinite or
 * not numbers at all may differ: what is multiplied by zero is left out here.)
 * On arm64 that takes -ffp-contract=off, which src/kernel/CMakeLists.txt gives
 * nv2a_pb_exec.c: a multiply and an add that the compiler fuses round once, and
 * it would not fuse the same ones in both.
 *
 * span_rows() returns 0 for a triangle whose state it does not know, before it
 * has drawn any of it, and xf_rows draws that one as ever: the stencil test,
 * texture stages above mode 5, a batch without combiners, and a texture that
 * is the surface or the depth buffer being drawn to.
 *
 * Part of nv2a_pb_exec.c, which includes it once, below what it uses.
 */
#ifndef XBOXRECOMP_NV2A_RASTER_SPAN_H
#define XBOXRECOMP_NV2A_RASTER_SPAN_H

/* ---- four at a time -----------------------------------------------------
 *
 * SSE2 is part of every x86-64. Other processors get the same operations as
 * plain loops, which their compilers turn into their own vectors.
 * f4_min and f4_max answer the second operand when either is not a number,
 * as MINPS does: f4_max(f4(lo), x) is x < lo ? lo : x for every x. */
#if !defined(SPAN_PORTABLE) && (defined(__SSE2__) || defined(_M_X64))
#include <emmintrin.h>
typedef __m128 F4;
typedef __m128i I4;

static inline F4 f4(float v)                 { return _mm_set1_ps(v); }
static inline F4 f4_load(const float *p)     { return _mm_loadu_ps(p); }
static inline void f4_store(float *p, F4 v)  { _mm_storeu_ps(p, v); }
static inline F4 f4_add(F4 a, F4 b)          { return _mm_add_ps(a, b); }
static inline F4 f4_sub(F4 a, F4 b)          { return _mm_sub_ps(a, b); }
static inline F4 f4_mul(F4 a, F4 b)          { return _mm_mul_ps(a, b); }
static inline F4 f4_div(F4 a, F4 b)          { return _mm_div_ps(a, b); }
static inline F4 f4_min(F4 a, F4 b)          { return _mm_min_ps(a, b); }
static inline F4 f4_max(F4 a, F4 b)          { return _mm_max_ps(a, b); }
static inline F4 f4_lt(F4 a, F4 b)           { return _mm_cmplt_ps(a, b); }
static inline F4 f4_le(F4 a, F4 b)           { return _mm_cmple_ps(a, b); }
static inline F4 f4_eq(F4 a, F4 b)           { return _mm_cmpeq_ps(a, b); }
static inline F4 f4_ne(F4 a, F4 b)           { return _mm_cmpneq_ps(a, b); }
static inline F4 f4_and(F4 a, F4 b)          { return _mm_and_ps(a, b); }
static inline F4 f4_or(F4 a, F4 b)           { return _mm_or_ps(a, b); }
static inline F4 f4_pick(F4 m, F4 a, F4 b)   /* m ? a : b */
{
    return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b));
}
static inline int f4_bits(F4 m)              { return _mm_movemask_ps(m); }
static inline I4 i4(int32_t v)               { return _mm_set1_epi32(v); }
static inline I4 i4_set(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    return _mm_set_epi32((int)d, (int)c, (int)b, (int)a);
}
static inline I4 i4_load(const void *p)      { return _mm_loadu_si128((const __m128i *)p); }
static inline void i4_store(void *p, I4 v)   { _mm_storeu_si128((__m128i *)p, v); }
static inline I4 i4_add(I4 a, I4 b)          { return _mm_add_epi32(a, b); }
static inline I4 i4_sub(I4 a, I4 b)          { return _mm_sub_epi32(a, b); }
static inline I4 i4_and(I4 a, I4 b)          { return _mm_and_si128(a, b); }
static inline I4 i4_or(I4 a, I4 b)           { return _mm_or_si128(a, b); }
static inline I4 i4_xor(I4 a, I4 b)          { return _mm_xor_si128(a, b); }
static inline I4 i4_shl(I4 a, int n)         { return _mm_slli_epi32(a, n); }
static inline I4 i4_shr(I4 a, int n)         { return _mm_srli_epi32(a, n); }
static inline I4 i4_gt(I4 a, I4 b)           { return _mm_cmpgt_epi32(a, b); }
static inline I4 i4_pick(I4 m, I4 a, I4 b)
{
    return _mm_or_si128(_mm_and_si128(m, a), _mm_andnot_si128(m, b));
}
static inline I4 i4_mul(I4 a, I4 b)
{
    __m128i even = _mm_mul_epu32(a, b);
    __m128i odd = _mm_mul_epu32(_mm_srli_si128(a, 4), _mm_srli_si128(b, 4));
    return _mm_unpacklo_epi32(_mm_shuffle_epi32(even, _MM_SHUFFLE(0, 0, 2, 0)),
                              _mm_shuffle_epi32(odd, _MM_SHUFFLE(0, 0, 2, 0)));
}
static inline F4 i4_float(I4 a)              { return _mm_cvtepi32_ps(a); }
static inline I4 f4_int(F4 a)                { return _mm_cvttps_epi32(a); }
/* (int32_t)floorf(x), out of range as the processor's own conversion has it */
static inline I4 f4_floor(F4 a)
{
    __m128 x = _mm_max_ps(_mm_set1_ps(-2147483648.0f), a);
    __m128i i = _mm_cvttps_epi32(x);
    return _mm_add_epi32(i, _mm_castps_si128(_mm_cmpgt_ps(_mm_cvtepi32_ps(i), x)));
}
/* d3d8_expand_channel for 5 and 6 bits: v * 255 / 31, v * 255 / 63 */
static inline I4 i4_expand5(I4 v)
{
    return _mm_mulhi_epu16(_mm_slli_epi32(v, 4), _mm_set1_epi32(33693));
}
static inline I4 i4_expand6(I4 v)
{
    return _mm_mulhi_epu16(_mm_slli_epi32(v, 3), _mm_set1_epi32(33159));
}
#else
typedef struct { float f[4]; } F4;
typedef struct { uint32_t i[4]; } I4;

#define SPAN_F(e) { F4 r; int k; for (k = 0; k < 4; k++) r.f[k] = (e); return r; }
#define SPAN_I(e) { I4 r; int k; for (k = 0; k < 4; k++) r.i[k] = (uint32_t)(e); return r; }
static inline float span_mask(int on)
{
    uint32_t u = on ? 0xFFFFFFFFu : 0;
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static inline I4 f4_raw(F4 a)                { I4 r; memcpy(&r, &a, 16); return r; }
static inline F4 i4_raw(I4 a)                { F4 r; memcpy(&r, &a, 16); return r; }
static inline F4 f4(float v)                 SPAN_F(v)
static inline F4 f4_load(const float *p)     SPAN_F(p[k])
static inline void f4_store(float *p, F4 v)  { memcpy(p, &v, 16); }
static inline F4 f4_add(F4 a, F4 b)          SPAN_F(a.f[k] + b.f[k])
static inline F4 f4_sub(F4 a, F4 b)          SPAN_F(a.f[k] - b.f[k])
static inline F4 f4_mul(F4 a, F4 b)          SPAN_F(a.f[k] * b.f[k])
static inline F4 f4_div(F4 a, F4 b)          SPAN_F(a.f[k] / b.f[k])
static inline F4 f4_min(F4 a, F4 b)          SPAN_F(a.f[k] < b.f[k] ? a.f[k] : b.f[k])
static inline F4 f4_max(F4 a, F4 b)          SPAN_F(a.f[k] > b.f[k] ? a.f[k] : b.f[k])
static inline F4 f4_lt(F4 a, F4 b)           SPAN_F(span_mask(a.f[k] < b.f[k]))
static inline F4 f4_le(F4 a, F4 b)           SPAN_F(span_mask(a.f[k] <= b.f[k]))
static inline F4 f4_eq(F4 a, F4 b)           SPAN_F(span_mask(a.f[k] == b.f[k]))
static inline F4 f4_ne(F4 a, F4 b)           SPAN_F(span_mask(a.f[k] != b.f[k]))
static inline I4 i4(int32_t v)               SPAN_I(v)
static inline I4 i4_set(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    I4 r;
    r.i[0] = a; r.i[1] = b; r.i[2] = c; r.i[3] = d;
    return r;
}
static inline I4 i4_load(const void *p)      { I4 r; memcpy(&r, p, 16); return r; }
static inline void i4_store(void *p, I4 v)   { memcpy(p, &v, 16); }
static inline I4 i4_add(I4 a, I4 b)          SPAN_I(a.i[k] + b.i[k])
static inline I4 i4_sub(I4 a, I4 b)          SPAN_I(a.i[k] - b.i[k])
static inline I4 i4_and(I4 a, I4 b)          SPAN_I(a.i[k] & b.i[k])
static inline I4 i4_or(I4 a, I4 b)           SPAN_I(a.i[k] | b.i[k])
static inline I4 i4_xor(I4 a, I4 b)          SPAN_I(a.i[k] ^ b.i[k])
static inline I4 i4_shl(I4 a, int n)         SPAN_I(a.i[k] << n)
static inline I4 i4_shr(I4 a, int n)         SPAN_I(a.i[k] >> n)
static inline I4 i4_gt(I4 a, I4 b)           SPAN_I((int32_t)a.i[k] > (int32_t)b.i[k] ? ~0u : 0u)
static inline I4 i4_mul(I4 a, I4 b)          SPAN_I(a.i[k] * b.i[k])
static inline I4 i4_pick(I4 m, I4 a, I4 b)   SPAN_I((m.i[k] & a.i[k]) | (~m.i[k] & b.i[k]))
static inline F4 f4_and(F4 a, F4 b)          { return i4_raw(i4_and(f4_raw(a), f4_raw(b))); }
static inline F4 f4_or(F4 a, F4 b)           { return i4_raw(i4_or(f4_raw(a), f4_raw(b))); }
static inline F4 f4_pick(F4 m, F4 a, F4 b)   { return i4_raw(i4_pick(f4_raw(m), f4_raw(a), f4_raw(b))); }
static inline int f4_bits(F4 m)
{
    I4 r = f4_raw(m);
    return (int)(r.i[0] >> 31 | r.i[1] >> 31 << 1 | r.i[2] >> 31 << 2 | r.i[3] >> 31 << 3);
}
static inline F4 i4_float(I4 a)              SPAN_F((float)(int32_t)a.i[k])
static inline I4 f4_int(F4 a)                SPAN_I((int32_t)a.f[k])
static inline I4 f4_floor(F4 a)              SPAN_I((int32_t)floorf(a.f[k]))
static inline I4 i4_expand5(I4 v)            SPAN_I(d3d8_expand_channel(v.i[k], 5))
static inline I4 i4_expand6(I4 v)            SPAN_I(d3d8_expand_channel(v.i[k], 6))
#undef SPAN_F
#undef SPAN_I
#endif

static inline F4 f4_clamp(F4 x, float lo, float hi)
{
    return f4_min(f4(hi), f4_max(f4(lo), x));
}

/* x / 255.0f for a whole x from 0 to 255: the same float for all 256 of them,
 * without the division. */
static inline F4 f4_over255(F4 x)
{
    return f4_add(f4_mul(x, f4(1.0f / 256.0f)),
                  f4_mul(x, f4((float)(1.0 / 255.0 - 1.0 / 256.0))));
}

/* One channel of four A8R8G8B8 texels or pixels: 0 r, 1 g, 2 b, 3 a. */
static inline F4 span_channel(I4 argb, int k)
{
    static const int at[4] = {16, 8, 0, 24};
    return f4_over255(i4_float(i4_and(i4_shr(argb, at[k]), i4(255))));
}

/* a <func> b, by the GL number the GPU takes for its depth and alpha tests. */
static inline F4 span_compare(uint32_t func, F4 a, F4 b)
{
    switch (func) {
    case 0x200: return f4_ne(f4(0.0f), f4(0.0f));     /* NEVER    */
    case 0x201: return f4_lt(a, b);                   /* LESS     */
    case 0x202: return f4_eq(a, b);                   /* EQUAL    */
    case 0x203: return f4_le(a, b);                   /* LEQUAL   */
    case 0x204: return f4_lt(b, a);                   /* GREATER  */
    case 0x205: return f4_ne(a, b);                   /* NOTEQUAL */
    case 0x206: return f4_le(b, a);                   /* GEQUAL   */
    default:    return f4_eq(f4(0.0f), f4(0.0f));     /* ALWAYS   */
    }
}

/* ---- what a thread keeps ------------------------------------------------ */

#define SPAN_MAX    64          /* pixels shaded together; a multiple of four */
#define SPAN_TAPS   (SPAN_MAX + 16)     /* and texture taps, 16 for a pixel at most */
#define SPAN_OPS    280         /* eight stages of 30 operations at most and a last of 29 */
#ifndef SPAN_BLOCKS
#define SPAN_BLOCKS 1024        /* decoded DXT blocks remembered; a power of two */
#endif

/* One channel of a register: a float for each pixel, or (each = 0) four copies
 * of the one that all of them share. */
typedef struct { const float *at; uint32_t each, known; } SpanArg;
#define SPAN_POS  1u            /* known: never below 0 */
#define SPAN_UNIT 2u            /* known: within -1..1 */

enum { SPAN_MAP, SPAN_MUL, SPAN_MAD, SPAN_DOT, SPAN_MUX, SPAN_SUM, SPAN_MIX };
typedef struct {
    int kind;
    uint32_t how;               /* MAP: the input mapping; MUX, SUM: their flags */
    uint32_t each, known;       /* of the result, as in SpanArg */
    int fit;                    /* hold the result to -1..1 */
    float bias, scale;          /* after (x + bias) * scale */
    SpanArg in[6];
    float *out;
} SpanOp;

enum { SPAN_OFF, SPAN_OTHER, SPAN_DXT, SPAN_SWIZZLED, SPAN_LINEAR };
enum { SPAN_WRAP, SPAN_MIRROR, SPAN_CLAMP, SPAN_ODD };
typedef struct {
    int mode;                   /* SHADER_STAGE_PROGRAM's, 0 for a stage that is off */
    int kind;                   /* how a texel is found; OTHER: by rc_texel */
    int tent, border;
    int wrap[2];                /* by axis: u, v */
    int shared;                 /* SWIZZLED: address bits that u and v both have */
    uint32_t twin, bytes;       /* format of the texels, and the size of one */
    uint32_t row;               /* DXT: bytes in a row of blocks */
    uint32_t depth_bits;        /* a depth texture, for rc_shadow */
    const uint8_t *img;
    const uint32_t *palette;
} SpanTex;

typedef struct {
    uintptr_t key;              /* address and bytes of the block, as sample_tex checks them */
    uint64_t raw[2];
    uint32_t fmt, px[16];
} SpanBlock;

typedef struct {
    /* The combiner words the operations below were made from. */
    Nv2aCombiner rc;
    int decoded, ops, planes;
    uint32_t need[16];          /* by register: channels of it that are read */
    SpanArg result[4];
    SpanOp op[SPAN_OPS];
    float factor[9][2][4][4];   /* c0 and c1 of each stage and the last */
    float fog[3][4];

    SpanTex tex[4];
    int bilinear, aniso;

    /* The pixels gathered: barycentrics, depth, place. */
    int n;
    float l[3][SPAN_MAX], z[SPAN_MAX];
    int32_t x[SPAN_MAX], y[SPAN_MAX];
    float m[3][SPAN_MAX], w[SPAN_MAX];  /* l times 1 / w, and its sum */
    int plain;                  /* every w is an ordinary number: w / w is 1 */

    float in[16][4][SPAN_MAX];  /* the registers a program starts with */
    float plane[SPAN_OPS][SPAN_MAX];
    SpanBlock block[SPAN_BLOCKS];
} SpanCtx;

/* The state a pixel is drawn with: s_gpu, as in xf_rows. Define RS before the
 * include to draw with a copy of it. */
#ifdef RS
#define SPAN_STATE RS
#else
#define SPAN_STATE s_gpu
#endif

#if defined(_MSC_VER)
#define SPAN_TLS __declspec(thread)
#else
#define SPAN_TLS __thread
#endif

static const float s_span_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
static const float s_span_one[4] = {1.0f, 1.0f, 1.0f, 1.0f};

/* This thread's context, or NULL with the switch off (or no memory for it).
 * Each thread looks the switch up itself, so none waits for another. It is
 * never freed: threads that draw last as long as the process. */
static SpanCtx *span_ctx(void)
{
    static SPAN_TLS SpanCtx *ctx;
    static SPAN_TLS int asked;

    if (!asked) {
        const char *e = getenv("RECOMP_RASTER_SPANS");
        asked = 1;
        if (e && *e && strcmp(e, "0") != 0)
            ctx = (SpanCtx *)calloc(1, sizeof *ctx);
        if (ctx)
            tex_filter_config(&ctx->bilinear, &ctx->aniso);
    }
    return ctx;
}

/* ---- the combiners, as a list of operations ------------------------------
 *
 * What nv2a_rc_eval works out per pixel from the combiner words. A result
 * never overwrites an earlier one (each has a plane of its own), so "both
 * portions read before either writes" needs no care, and what multiplies by
 * zero, goes nowhere or changes nothing is simply left out. */

static SpanArg span_const(const float *four)
{
    SpanArg a;
    a.at = four; a.each = 0; a.known = SPAN_POS | SPAN_UNIT;
    return a;
}

static SpanArg span_plane(const float *each, uint32_t known)
{
    SpanArg a;
    a.at = each; a.each = ~0u; a.known = known;
    return a;
}

static SpanOp *span_op(SpanCtx *C, int kind, uint32_t how, const SpanArg *in, int n)
{
    SpanOp *o = &C->op[C->ops++];
    int i;

    memset(o, 0, sizeof *o);
    o->kind = kind;
    o->how = how;
    o->scale = 1.0f;
    for (i = 0; i < n; i++) {
        o->in[i] = in[i];
        o->each |= in[i].each;
    }
    o->out = C->plane[C->planes++];
    return o;
}

static SpanArg span_made(const SpanOp *o)
{
    SpanArg a;
    a.at = o->out; a.each = o->each; a.known = o->known;
    return a;
}

/* Channel k (3 for the alpha portion) of an input byte, before its mapping. */
static SpanArg span_source(SpanArg (*reg)[4], uint32_t byte, int k)
{
    return reg[byte & 0xF][(byte & 0x10) ? 3 : k < 3 ? k : 2];
}

static int span_is_zero(SpanArg (*reg)[4], uint32_t byte, int k)
{
    uint32_t map = (byte >> 5) & 7;
    return span_source(reg, byte, k).at == s_span_zero && (map == 0 || map >= 6);
}

/* The same with its mapping, and noted in need[] when a texture or an
 * interpolated colour has to be there for it. */
static SpanArg span_input(SpanCtx *C, SpanArg (*reg)[4], uint32_t byte, int k)
{
    SpanArg a = span_source(reg, byte, k);
    uint32_t map = (byte >> 5) & 7;
    SpanOp *o;
    int i;

    if (span_is_zero(reg, byte, k))
        return a;
    if (a.at == s_span_zero && (map == 1 || map == 3))
        return span_const(s_span_one);
    for (i = 0; i < 16 * 4; i++)
        if (a.at == C->in[i / 4][i % 4])
            C->need[i / 4] |= 1u << (i % 4);
    if (map == 6 || (map == 0 && (a.known & SPAN_POS)))
        return a;
    for (i = 0; i < C->ops; i++)              /* read that way before? */
        if (C->op[i].kind == SPAN_MAP && C->op[i].how == map && C->op[i].in[0].at == a.at)
            return span_made(&C->op[i]);
    o = span_op(C, SPAN_MAP, map, &a, 1);
    o->known = map == 1 ? SPAN_POS | SPAN_UNIT
             : map == 0 ? SPAN_POS | (a.known & SPAN_UNIT)
             : map == 7 ? a.known & SPAN_UNIT : 0;
    return span_made(o);
}

/* The two factors of a product; both zero when either is. */
static void span_pair(SpanCtx *C, SpanArg (*reg)[4], uint32_t a, uint32_t b,
                      int k, SpanArg out[2])
{
    out[0] = out[1] = span_const(s_span_zero);
    if (!span_is_zero(reg, a, k) && !span_is_zero(reg, b, k)) {
        out[0] = span_input(C, reg, a, k);
        out[1] = span_input(C, reg, b, k);
    }
}

/* A combiner output: p[0] * p[1] + p[2] * p[3], or with `mux` the second
 * product where it says so and the first elsewhere; then the output mapping
 * and the clamp to -1..1. */
static SpanArg span_output(SpanCtx *C, const SpanArg p[4], uint32_t mapping,
                           const SpanArg *mux, uint32_t how)
{
    int ab = p[0].at != s_span_zero, cd = p[2].at != s_span_zero, i;
    float bias = (mapping & 0x08) && mapping <= 0x18 ? -0.5f : 0.0f;
    float scale = mapping == 0x10 || mapping == 0x18 ? 2.0f
                : mapping == 0x20 ? 4.0f : mapping == 0x30 ? 0.5f : 1.0f;
    uint32_t known = SPAN_POS | SPAN_UNIT;
    SpanArg in[5];
    SpanOp *o;

    if (!ab && !cd && bias == 0.0f)
        return p[0];
    if (mux) {
        memcpy(in, p, 4 * sizeof *p);
        in[4] = *mux;
        o = span_op(C, SPAN_MUX, how, in, 5);
    } else if (ab && cd) {
        o = span_op(C, SPAN_MAD, 0, p, 4);
    } else {
        o = span_op(C, SPAN_MUL, 0, ab ? p : p + 2, 2);
    }
    for (i = 0; i < 4; i++)
        known &= p[i].known;
    o->bias = bias;
    o->scale = scale;
    /* a product of two numbers within -1..1 is within it already */
    o->fit = !(known & SPAN_UNIT) || (o->kind == SPAN_MAD) || scale > 1.0f || bias != 0.0f;
    o->known = SPAN_UNIT | (bias == 0.0f ? known & SPAN_POS : 0);
    return span_made(o);
}

static void span_factors(SpanCtx *C, SpanArg (*reg)[4], int stage, uint32_t c0, uint32_t c1)
{
    float c[2][4];
    int i, j, k;

    nv2a_rc_unpack(c0, c[0]);
    nv2a_rc_unpack(c1, c[1]);
    for (i = 0; i < 2; i++)
        for (k = 0; k < 4; k++) {
            for (j = 0; j < 4; j++)
                C->factor[stage][i][k][j] = c[i][k];
            reg[1 + i][k] = span_const(C->factor[stage][i][k]);
        }
}

static void span_decode(SpanCtx *C)
{
    const Nv2aCombiner *rc = &C->rc;
    const SpanArg zero = span_const(s_span_zero), one = span_const(s_span_one);
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
    SpanArg reg[16][4], p[4];
    int i, j, k;

    C->ops = C->planes = 0;
    memset(C->need, 0, sizeof C->need);
    if (n > 8)
        n = 8;
    for (i = 0; i < 16; i++)
        for (k = 0; k < 4; k++)
            reg[i][k] = zero;
    for (k = 0; k < 4; k++) {
        reg[3][k] = k < 3 ? span_const(C->fog[k]) : span_plane(C->in[3][3], 0);
        reg[4][k] = span_plane(C->in[4][k], 0);
        reg[5][k] = span_plane(C->in[5][k], 0);
        for (i = 0; i < 4; i++)
            if ((rc->stage_program >> (i * 5)) & 0x1F)
                reg[8 + i][k] = span_plane(C->in[8 + i][k], SPAN_POS | SPAN_UNIT);
            else if (k == 3)
                reg[8 + i][k] = one;
    }
    reg[12][3] = reg[8][3];                   /* r0.a: texture 0's alpha, or 1 */

    for (s = 0; s < n; s++) {
        uint32_t icw[2], fl[2], to[2][3];     /* the RGB portion, the alpha portion */
        SpanArg out[3][4], mux;               /* AB, CD, their sum */
        uint32_t mux_how = flags & 1;
        int portion;

        span_factors(C, reg, (int)s, rc->factor0[(flags & 0x010) ? s : 0],
                     rc->factor1[(flags & 0x100) ? s : 0]);
        icw[0] = rc->color_icw[s]; icw[1] = rc->alpha_icw[s];
        for (i = 0; i < 2; i++) {
            uint32_t ocw = i ? rc->alpha_ocw[s] : rc->color_ocw[s];
            fl[i] = ocw >> 12;
            to[i][0] = (ocw >> 4) & 0xF; to[i][1] = ocw & 0xF; to[i][2] = (ocw >> 8) & 0xF;
        }
        for (portion = 0; portion < 2; portion++) {
            uint32_t w = icw[portion], f = fl[portion];
            int first = portion ? 3 : 0, last = portion ? 4 : 3;
            int muxed = (f & 4) && to[portion][2];

            if (muxed)
                mux = span_input(C, reg, 0xDC, 3);           /* r0.a as it is */
            for (k = first; k < last; k++) {
                SpanArg q[4];
                p[0] = p[1] = p[2] = p[3] = zero;
                if (to[portion][0] || to[portion][2])
                    span_pair(C, reg, w >> 24, w >> 16, k, p);
                if (to[portion][1] || to[portion][2])
                    span_pair(C, reg, w >> 8, w, k, p + 2);
                /* A dot product is the same number in all three channels. */
                for (j = 0; j < 2 && !portion; j++)
                    if ((f & (j ? 1u : 2u)) && (to[0][j] || to[0][2])) {
                        if (k == 0) {
                            SpanArg in[6];
                            for (i = 0; i < 3; i++)
                                span_pair(C, reg, w >> (24 - 16 * j), w >> (16 - 16 * j),
                                          i, in + 2 * i);
                            out[j][3] = span_made(span_op(C, SPAN_DOT, 0, in, 6));
                        }
                        p[2 * j] = out[j][3];
                        p[2 * j + 1] = one;
                    }
                q[2] = q[3] = zero;
                q[0] = p[0]; q[1] = p[1];
                if (to[portion][0])
                    out[0][k] = span_output(C, q, f & 0x38, NULL, 0);
                q[0] = p[2]; q[1] = p[3];
                if (to[portion][1])
                    out[1][k] = span_output(C, q, f & 0x38, NULL, 0);
                if (to[portion][2])
                    out[2][k] = span_output(C, p, f & 0x38, muxed ? &mux : NULL, mux_how);
            }
        }
        /* Now they are written: RGB, with blue to alpha, then alpha. A write
         * to register 0 is none; c0 and c1 are loaded anew by whoever is next. */
        for (j = 0; j < 3; j++)
            if (to[0][j]) {
                for (k = 0; k < 3; k++)
                    reg[to[0][j]][k] = out[j][k];
                if (j < 2 && (fl[0] & (j ? 0x40u : 0x80u)))
                    reg[to[0][j]][3] = out[j][2];
            }
        for (j = 0; j < 3; j++)
            if (to[1][j])
                reg[to[1][j]][3] = out[j][3];
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, sum = 0, ef = 0;

        span_factors(C, reg, 8, rc->final_c0, rc->final_c1);
        for (i = 0; i < 4; i++) {
            sum |= ((f0 >> (8 * i)) & 0xF) == 14 || (i && ((f1 >> (8 * i)) & 0xF) == 14);
            ef |= ((f0 >> (8 * i)) & 0xF) == 15 || (i == 1 && ((f1 >> 8) & 0xF) == 15);
        }
        reg[14][3] = zero;
        for (k = 0; k < 3 && sum; k++) {      /* V1R0: v1 + r0 */
            SpanOp *o;
            p[0] = span_input(C, reg, 0xC5, k);
            p[1] = span_input(C, reg, 0xCC, k);
            o = span_op(C, SPAN_SUM, f1 & 0xFF, p, 2);
            o->known = (f1 & 0x80) ? SPAN_POS | SPAN_UNIT : 0;
            reg[14][k] = span_made(o);
        }
        if (ef) {                             /* E * F, not held to anything */
            SpanArg made[3];
            for (k = 0; k < 3; k++) {
                span_pair(C, reg, f1 >> 24, f1 >> 16, k, p);
                made[k] = p[0].at == s_span_zero ? zero
                        : span_made(span_op(C, SPAN_MUL, 0, p, 2));
            }
            for (k = 0; k < 3; k++)
                reg[15][k] = made[k];
            reg[15][3] = zero;
        }
        for (k = 0; k < 4; k++) {             /* D + mix(C, B, A); alpha is G */
            p[0] = p[1] = p[2] = zero;
            if (k < 3) {
                span_pair(C, reg, f0 >> 24, f0 >> 16, k, p);
                if (!span_is_zero(reg, f0 >> 8, k)) {
                    p[0] = span_input(C, reg, f0 >> 24, k);
                    p[2] = span_input(C, reg, f0 >> 8, k);
                }
                p[3] = span_input(C, reg, f0, k);
            } else {
                p[3] = span_input(C, reg, f1 >> 8, 3);
            }
            C->result[k] = p[3];
            if (p[1].at != s_span_zero || p[2].at != s_span_zero
                || p[3].known != (SPAN_POS | SPAN_UNIT))
                C->result[k] = span_made(span_op(C, SPAN_MIX, 0, p, 4));
        }
    } else {
        p[0] = p[1] = p[2] = zero;
        for (k = 0; k < 4; k++) {
            p[3] = span_input(C, reg, 0xCC | (k == 3 ? 0x10u : 0), k);
            C->result[k] = span_made(span_op(C, SPAN_MIX, 0, p, 4));
        }
    }
}

/* The operations, each over every pixel. */
static void span_combine(SpanCtx *C, int pixels)
{
    const SpanOp *o, *end = C->op + C->ops;
    const F4 zero = f4(0.0f), one = f4(1.0f), half = f4(0.5f), two = f4(2.0f);
    int i;

    for (o = C->op; o < end; o++) {
        const SpanArg a = o->in[0], b = o->in[1], c = o->in[2], d = o->in[3];
        const int n = o->each ? pixels : 4, mapped = o->bias != 0.0f || o->scale != 1.0f;
        const F4 bias = f4(o->bias), scale = f4(o->scale);
        const int fit = o->fit;
        float *out = o->out;
#define ARG(r) f4_load((r).at + ((uint32_t)i & (r).each))
#define EACH(e) for (i = 0; i < n; i += 4) { F4 x = (e); f4_store(out + i, x); } break
#define EACH_FIT(e) for (i = 0; i < n; i += 4) { F4 x = (e);                   \
            if (mapped) x = f4_mul(f4_add(x, bias), scale);                    \
            if (fit) x = f4_clamp(x, -1.0f, 1.0f);                             \
            f4_store(out + i, x); } break
        switch (o->kind) {
        case SPAN_MAP:
            switch (o->how) {
            case 0:  EACH(f4_max(zero, ARG(a)));                              /* unsigned identity */
            case 1:  EACH(f4_sub(one, f4_min(one, f4_max(zero, ARG(a)))));    /* unsigned invert   */
            case 2:  EACH(f4_sub(f4_mul(two, f4_max(zero, ARG(a))), one));    /* expand normal     */
            case 3:  EACH(f4_sub(one, f4_mul(two, f4_max(zero, ARG(a)))));    /* expand negate     */
            case 4:  EACH(f4_sub(f4_max(zero, ARG(a)), half));                /* half-bias normal  */
            case 5:  EACH(f4_sub(half, f4_max(zero, ARG(a))));                /* half-bias negate  */
            default: EACH(f4_sub(zero, ARG(a)));                              /* signed negate     */
            }
            break;
        case SPAN_MUL: EACH_FIT(f4_mul(ARG(a), ARG(b)));
        case SPAN_MAD: EACH_FIT(f4_add(f4_mul(ARG(a), ARG(b)), f4_mul(ARG(c), ARG(d))));
        case SPAN_DOT:
            for (i = 0; i < n; i += 4)
                f4_store(out + i, f4_add(f4_add(f4_mul(ARG(a), ARG(b)), f4_mul(ARG(c), ARG(d))),
                                         f4_mul(ARG(o->in[4]), ARG(o->in[5]))));
            break;
        case SPAN_MUX: {                      /* r0.a's top bit picks, or its lowest */
            const SpanArg r = o->in[4];
            EACH_FIT(f4_pick(o->how ? f4_le(half, ARG(r))
                             : f4_ne(zero, i4_float(i4_and(f4_int(f4_mul(ARG(r), f4(255.0f))),
                                                           i4(1)))),
                             f4_mul(ARG(c), ARG(d)), f4_mul(ARG(a), ARG(b))));
        }
        case SPAN_SUM:                        /* 0x40: 1 - v1, 0x20: 1 - r0, 0x80: clamped */
            for (i = 0; i < n; i += 4) {
                F4 v1 = ARG(a), r0 = ARG(b), x;
                if (o->how & 0x40) v1 = f4_sub(one, v1);
                if (o->how & 0x20) r0 = f4_sub(one, r0);
                x = f4_add(v1, r0);
                if (o->how & 0x80) x = f4_clamp(x, 0.0f, 1.0f);
                f4_store(out + i, x);
            }
            break;
        default:                              /* MIX: d + c * (1 - a) + b * a, 0..1 */
            EACH(f4_clamp(f4_add(f4_add(ARG(d), f4_mul(ARG(c), f4_sub(one, ARG(a)))),
                                 f4_mul(ARG(b), ARG(a))), 0.0f, 1.0f));
        }
#undef ARG
#undef EACH
#undef EACH_FIT
    }
}

/* ---- textures ------------------------------------------------------------ */

static int span_log2(uint32_t v)
{
    int n = 0;
    while (v >>= 1)
        n++;
    return n;
}

static int span_wrap_kind(uint32_t size, uint32_t mode)
{
    if (mode != 1 && mode != 2)
        return SPAN_CLAMP;
    if (size & (size - 1))
        return SPAN_ODD;
    return mode == 1 ? SPAN_WRAP : SPAN_MIRROR;
}

/* Reads what the texture stages say. 0 when xf_rows has to draw this one. */
static int span_textures(SpanCtx *C, const XfTri *T)
{
    const uint32_t surface = SPAN_STATE.format;
    uint8_t *target;
    const uint8_t *top, *end;
    size_t size;
    int st, i;

    /* The rows drawn to; all of a swizzled surface. */
    (void)surface_index(0, 0, &target);
    top = target + (size_t)SPAN_STATE.clip_y * SPAN_STATE.pitch;
    end = top + (size_t)SPAN_STATE.clip_h * SPAN_STATE.pitch;
    if (((surface >> 8) & 0xF) == 2) {
        size = (size_t)T->bpp << (((surface >> 16) & 0xF) + ((surface >> 24) & 0xF));
        top = target;
        end = target + size > end ? target + size : end;
    }

    for (st = 0; st < 4; st++) {
        const Texture *t = &SPAN_STATE.texs[st];
        SpanTex *x = &C->tex[st];
        uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
        uint32_t block = d3d8_format_dxt_block_bytes(t->color);
        int swizzled = d3d8_format_is_swizzled(t->color);
        int odd = (t->width & (t->width - 1)) || (t->height & (t->height - 1));

        x->mode = (int)((SPAN_STATE.rc.stage_program >> (st * 5)) & 0x1F);
        x->kind = SPAN_OFF;
        if (x->mode > 5)
            return 0;
        if (!x->mode || x->mode > 3)
            continue;                         /* off, or no texture read */
        x->kind = SPAN_OTHER;
        x->depth_bits = x->mode != 3 ? depth_texel_bits(t->color) : 0;
        if (!t->valid)
            continue;                         /* reads white */
        for (i = 0; i < 4; i++)               /* the depth buffer of an earlier pass? */
            if (s_zbufs[i].z && s_zbufs[i].addr == t->offset) {
                if (s_zbufs[i].z == T->zb && SPAN_STATE.depth_mask)
                    return 0;                 /* of this one */
                if (t->color == 0x12 || t->color == 0x1E)
                    break;                    /* read as colour: by sample_tex */
            }
        x->img = T->mem + t->offset;
        size = block ? (size_t)((t->width + 3) / 4) * ((t->height + 3) / 4) * block
             : swizzled ? (size_t)t->width * t->height * tex_texel_bytes(t->color) * (odd ? 4 : 1)
             : (size_t)t->pitch * t->height;
        if (t->cube)
            size = (size_t)tex_face_stride(t) * 6;
        if (x->img < end && top < x->img + size)
            return 0;                         /* reads what it draws */
        if (i < 4 || x->depth_bits || (swizzled && odd))
            continue;

        x->twin = block ? 0x12 : linear_twin(t->color);
        switch (x->twin) {
        case 0x12: case 0x1E:                       x->bytes = 4; break;
        case 0x10: case 0x1C: case 0x11: case 0x1D: x->bytes = 2; break;
        case 0x13: case 0x1F: case 0x1B:            x->bytes = 1; break;
        case 0x0B:
            if (!t->palette)
                continue;
            x->bytes = 1;
            x->palette = (const uint32_t *)(const void *)(T->mem + t->palette);
            break;
        default:
            continue;                         /* sample_tex knows, or it reads white */
        }
        x->kind = block ? SPAN_DXT : swizzled ? SPAN_SWIZZLED : SPAN_LINEAR;
        x->tent = C->bilinear || mag == 2 || min == 2 || min == 4 || min == 6;
        x->border = t->border_color && (t->addr_u == 4 || t->addr_v == 4);
        x->wrap[0] = span_wrap_kind(t->width, t->addr_u);
        x->wrap[1] = span_wrap_kind(t->height, t->addr_v);
        x->row = block ? ((t->width + 3) >> 2) * block : t->pitch;
        if (block)
            x->bytes = block;
        x->shared = span_log2(t->width < t->height ? t->width : t->height);
    }
    return 1;
}

/* All sixteen texels of a DXT1, DXT3 or DXT5 block: what
 * d3d8_dxt_decode_texel gives for each, worked out once. */
static void span_dxt_decode(const uint8_t *b, uint32_t fmt, uint32_t px[16])
{
    uint32_t c[4], c0, c1, bits, i, sh;

    if (fmt == 0x0E) {                        /* DXT3: four bits of alpha each */
        for (i = 0; i < 16; i++)
            px[i] = ((b[i >> 1] >> (4 * (i & 1))) & 0xFu) * 17u << 24;
        b += 8;
    } else if (fmt == 0x0F) {                 /* DXT5: between two alphas */
        uint32_t a[8], lo = b[2] | (uint32_t)b[3] << 8 | (uint32_t)b[4] << 16;
        uint32_t hi = b[5] | (uint32_t)b[6] << 8 | (uint32_t)b[7] << 16;
        a[0] = b[0]; a[1] = b[1];
        if (a[0] > a[1]) {
            for (i = 1; i < 7; i++)
                a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7;
        } else {
            for (i = 1; i < 5; i++)
                a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5;
            a[6] = 0; a[7] = 255;
        }
        for (i = 0; i < 8; i++) {
            px[i] = a[(lo >> (3 * i)) & 7] << 24;
            px[i + 8] = a[(hi >> (3 * i)) & 7] << 24;
        }
        b += 8;
    } else {
        for (i = 0; i < 16; i++)
            px[i] = 0xFF000000u;
    }
    c0 = b[0] | (uint32_t)b[1] << 8;
    c1 = b[2] | (uint32_t)b[3] << 8;
    c[0] = d3d8_expand_channel(c0 >> 11, 5) << 16
         | d3d8_expand_channel((c0 >> 5) & 0x3F, 6) << 8 | d3d8_expand_channel(c0 & 0x1F, 5);
    c[1] = d3d8_expand_channel(c1 >> 11, 5) << 16
         | d3d8_expand_channel((c1 >> 5) & 0x3F, 6) << 8 | d3d8_expand_channel(c1 & 0x1F, 5);
    c[2] = c[3] = 0;
    for (sh = 0; sh < 24; sh += 8) {
        uint32_t m0 = (c[0] >> sh) & 0xFF, m1 = (c[1] >> sh) & 0xFF;
        if (c0 > c1 || fmt != 0x0C) {
            c[2] |= (2 * m0 + m1) / 3 << sh;
            c[3] |= (m0 + 2 * m1) / 3 << sh;
        } else {
            c[2] |= (m0 + m1) / 2 << sh;
        }
    }
    bits = b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (i = 0; i < 16; i++, bits >>= 2)
        px[i] = (fmt == 0x0C && c0 <= c1 && (bits & 3) == 3) ? 0 : px[i] | c[bits & 3];
}

/* The decoded texels of the block at `b`, remembered as sample_tex does: by
 * its bytes too, so a texture rewritten in place is never read stale. */
static const SpanBlock *span_block(SpanCtx *C, const uint8_t *b, uint32_t fmt, uint32_t bytes)
{
    uintptr_t key = (uintptr_t)b;
    SpanBlock *e = &C->block[((key >> 3) ^ (key >> 13)) & (SPAN_BLOCKS - 1)];
    uint64_t raw[2] = {0, 0};

    memcpy(raw, b, 8);
    if (bytes == 16)
        memcpy(raw + 1, b + 8, 8);
    if (e->key != key || e->fmt != fmt || e->raw[0] != raw[0] || e->raw[1] != raw[1]) {
        span_dxt_decode((const uint8_t *)raw, fmt, e->px);
        e->key = key;
        e->fmt = fmt;
        e->raw[0] = raw[0];
        e->raw[1] = raw[1];
    }
    return e;
}

/* wrap_coord for four columns or rows. */
static inline I4 span_wrap(I4 c, uint32_t size, uint32_t mode, int kind)
{
    const I4 last = i4((int32_t)size - 1);

    if (kind == SPAN_WRAP)
        return i4_and(c, last);
    if (kind == SPAN_MIRROR) {
        const I4 both = i4((int32_t)(2 * size - 1));
        c = i4_and(c, both);
        return i4_xor(c, i4_and(i4_gt(c, last), both));
    }
    if (kind == SPAN_CLAMP) {
        c = i4_pick(i4_gt(i4(0), c), i4(0), c);
        return i4_pick(i4_gt(c, last), last, c);
    }
    {
        uint32_t o[4];
        int k;
        i4_store(o, c);
        for (k = 0; k < 4; k++)
            o[k] = wrap_coord(o[k], size, mode);
        return i4_load(o);
    }
}

/* What a column (axis 0) or row (axis 1) adds to a texel's address, in bytes.
 * Swizzled, the bits u and v share alternate, u's first, and the longer side's
 * others follow: swizzle_offset without its loop. */
static inline I4 span_place(const SpanTex *x, I4 c, int axis)
{
    const int size = x->bytes >> 1;           /* 1, 2, 4 bytes: shift by 0, 1, 2 */

    if (x->kind == SPAN_SWIZZLED) {
        I4 v = i4_and(c, i4((1 << x->shared) - 1));
        v = i4_and(i4_or(v, i4_shl(v, 8)), i4(0x00FF00FF));
        v = i4_and(i4_or(v, i4_shl(v, 4)), i4(0x0F0F0F0F));
        v = i4_and(i4_or(v, i4_shl(v, 2)), i4(0x33333333));
        v = i4_and(i4_or(v, i4_shl(v, 1)), i4(0x55555555));
        v = i4_or(i4_shl(v, axis), i4_shl(i4_shr(c, x->shared), 2 * x->shared));
        return i4_shl(v, size);
    }
    if (x->kind == SPAN_DXT)
        c = i4_shr(c, 2);
    if (axis)
        return i4_mul(c, i4((int32_t)x->row));
    return i4_shl(c, x->kind == SPAN_DXT ? (x->bytes == 8 ? 3 : 4) : size);
}

/* Four texels as A8R8G8B8 from the bits their format keeps them in. */
static inline I4 span_argb(uint32_t twin, I4 t)
{
    const I4 opaque = i4((int32_t)0xFF000000u), five = i4(0x1F);

    switch (twin) {
    case 0x1E: return i4_or(t, opaque);                          /* X8R8G8B8 */
    case 0x10:                                                   /* A1R5G5B5 */
    case 0x1C:                                                   /* X1R5G5B5 */
        return i4_or(i4_or(twin == 0x1C ? opaque : i4_sub(i4(0), i4_shl(i4_shr(t, 15), 24)),
                           i4_shl(i4_expand5(i4_and(i4_shr(t, 10), five)), 16)),
                     i4_or(i4_shl(i4_expand5(i4_and(i4_shr(t, 5), five)), 8),
                           i4_expand5(i4_and(t, five))));
    case 0x11:                                                   /* R5G6B5   */
        return i4_or(i4_or(opaque, i4_shl(i4_expand5(i4_shr(t, 11)), 16)),
                     i4_or(i4_shl(i4_expand6(i4_and(i4_shr(t, 5), i4(0x3F))), 8),
                           i4_expand5(i4_and(t, five))));
    case 0x1D: {                                                 /* A4R4G4B4 */
        I4 v = i4_or(i4_or(i4_shl(i4_and(t, i4(0xF000)), 12), i4_shl(i4_and(t, i4(0x0F00)), 8)),
                     i4_or(i4_shl(i4_and(t, i4(0x00F0)), 4), i4_and(t, i4(0x000F))));
        return i4_or(v, i4_shl(v, 4));
    }
    case 0x13:                                                   /* L8       */
        return i4_or(i4_or(opaque, i4_shl(t, 16)), i4_or(i4_shl(t, 8), t));
    case 0x1F:                                                   /* A8       */
        return i4_or(i4_shl(t, 24), i4(0x00FFFFFF));
    case 0x1B:                                                   /* AY8      */
        t = i4_or(t, i4_shl(t, 8));
        return i4_or(t, i4_shl(t, 16));
    default:   return t;                                         /* A8R8G8B8, or looked up */
    }
}

/* rc_texel for n places in one texture: (u, v) in texels, `face` a cube map
 * face's offset for each or NULL. Only the channels in `need` are written. */
static void span_texels(SpanCtx *C, const Texture *t, const SpanTex *x, const float *u,
                        const float *v, const uint32_t *face, int n, uint32_t need,
                        float *const out[4])
{
    const int taps = x->tent ? 4 : 1;
    const F4 half = f4(x->tent ? 0.5f : 0.0f), one = f4(1.0f);
    static const SpanBlock none = {0};
    const SpanBlock *in[4] = {&none, &none, &none, &none};   /* where each tap was last */
    int i, j, k;

    for (i = 0; i < n; i += 4) {
        F4 fu = f4_sub(f4_load(u + i), half), fv = f4_sub(f4_load(v + i), half);
        I4 iu = f4_floor(fu), iv = f4_floor(fv), cu[2], cv[2], pu[2], pv[2], argb[4];

        for (j = 0; j < (taps > 1 ? 2 : 1); j++) {
            cu[j] = span_wrap(i4_add(iu, i4(j)), t->width, t->addr_u, x->wrap[0]);
            cv[j] = span_wrap(i4_add(iv, i4(j)), t->height, t->addr_v, x->wrap[1]);
            pu[j] = span_place(x, cu[j], 0);
            pv[j] = span_place(x, cv[j], 1);
            if (face)
                pv[j] = i4_add(pv[j], i4_load(face + i));
        }
        for (j = 0; j < taps; j++) {
            uint32_t at[4], w[4];
            i4_store(at, i4_add(pu[j & 1], pv[j >> 1]));
            if (x->kind == SPAN_DXT) {
                uint32_t sub[4];
                i4_store(sub, i4_add(i4_and(cu[j & 1], i4(3)),
                                     i4_shl(i4_and(cv[j >> 1], i4(3)), 2)));
                for (k = 0; k < 4; k++) {
                    const uint8_t *b = x->img + at[k];
                    if (in[j]->key != (uintptr_t)b)     /* moved on, or pushed out */
                        in[j] = span_block(C, b, t->color, x->bytes);
                    w[k] = in[j]->px[sub[k]];
                }
            } else if (x->bytes == 4) {
                for (k = 0; k < 4; k++)
                    memcpy(&w[k], x->img + at[k], 4);
            } else if (x->bytes == 2) {
                for (k = 0; k < 4; k++) {
                    uint16_t h;
                    memcpy(&h, x->img + at[k], 2);
                    w[k] = h;
                }
            } else {
                for (k = 0; k < 4; k++)
                    w[k] = x->twin == 0x0B ? x->palette[x->img[at[k]]] : x->img[at[k]];
            }
            argb[j] = span_argb(x->twin, i4_set(w[0], w[1], w[2], w[3]));
            if (x->border) {                  /* outside, on an axis that has one */
                I4 a = i4_add(iu, i4(j & 1)), b = i4_add(iv, i4(j >> 1)), off = i4(0);
                if (t->addr_u == 4)
                    off = i4_or(i4_gt(i4(0), a), i4_gt(a, i4((int32_t)t->width - 1)));
                if (t->addr_v == 4)
                    off = i4_or(off, i4_or(i4_gt(i4(0), b), i4_gt(b, i4((int32_t)t->height - 1))));
                argb[j] = i4_pick(off, i4((int32_t)t->border), argb[j]);
            }
        }
        if (taps == 1) {
            for (k = 0; k < 4; k++)
                if (need & (1u << k))
                    f4_store(out[k] + i, span_channel(argb[0], k));
        } else {
            F4 wu = f4_sub(fu, i4_float(iu)), wv = f4_sub(fv, i4_float(iv));
            F4 lu = f4_sub(one, wu), lv = f4_sub(one, wv);
            for (k = 0; k < 4; k++) {
                F4 top, low;
                if (!(need & (1u << k)))
                    continue;
                top = f4_add(f4_mul(span_channel(argb[0], k), lu), f4_mul(span_channel(argb[1], k), wu));
                low = f4_add(f4_mul(span_channel(argb[2], k), lu), f4_mul(span_channel(argb[3], k), wu));
                f4_store(out[k] + i, f4_add(f4_mul(top, lv), f4_mul(low, wv)));
            }
        }
    }
}

/* (w0 * a + w1 * b + w2 * c) / d for every pixel, w being l or m: a value at
 * the triangle's corners, across it in the eye's space. */
static void span_lerp(const SpanCtx *C, const float (*w)[SPAN_MAX], float a, float b, float c,
                      const float *d, float *out)
{
    const F4 fa = f4(a), fb = f4(b), fc = f4(c);
    int i;

    for (i = 0; i < C->n; i += 4)
        f4_store(out + i, f4_div(f4_add(f4_add(f4_mul(f4_load(w[0] + i), fa),
                                               f4_mul(f4_load(w[1] + i), fb)),
                                        f4_mul(f4_load(w[2] + i), fc)), f4_load(d + i)));
}

/* A vertex colour. White and black, which most are, need no division: the sum
 * above is then w itself, or 0. */
static void span_colour(const SpanCtx *C, float a, float b, float c, float *out)
{
    int i;

    if (C->plain && a == b && b == c && (a == 0.0f || a == 1.0f)) {
        for (i = 0; i < C->n; i += 4)
            f4_store(out + i, f4(a));
        return;
    }
    span_lerp(C, C->m, a, b, c, C->w, out);
}

/* The coordinate pair of stage st, divided by its q, one pixel to the right
 * (axis 0) or down (axis 1): xf_tc_step. */
static void span_tc_step(const SpanCtx *C, const XfTri *T, int st, int axis, float *u, float *v)
{
    int i, j, k;

    for (i = 0; i < C->n; i += 4) {
        F4 m[3], c[4], w, q;
        for (k = 0; k < 3; k++)
            m[k] = f4_add(f4_load(C->l[k] + i), f4(T->dl[k][axis]));
        w = f4_add(f4_add(f4_mul(m[0], f4(T->iw[0])), f4_mul(m[1], f4(T->iw[1]))),
                   f4_mul(m[2], f4(T->iw[2])));
        for (j = 0; j < 4; j++)
            if (j != 2)
                c[j] = f4_div(f4_add(f4_add(f4_mul(m[0], f4(T->stc[0][st][j])),
                                            f4_mul(m[1], f4(T->stc[1][st][j]))),
                                     f4_mul(m[2], f4(T->stc[2][st][j]))), w);
        q = f4_pick(f4_ne(c[3], f4(0.0f)), c[3], f4(1.0f));
        f4_store(u + i, f4_div(c[0], q));
        f4_store(v + i, f4_div(c[1], q));
    }
}

/* RECOMP_TEX_ANISO: up to 16 taps along each pixel's footprint, averaged. */
static void span_aniso(SpanCtx *C, const XfTri *T, int st, float *u, float *v, float *const out[4])
{
    const Texture *t = &SPAN_STATE.texs[st];
    const uint32_t need = C->need[8 + st];
    float ux[SPAN_MAX], vx[SPAN_MAX], uy[SPAN_MAX], vy[SPAN_MAX];
    float tu[SPAN_TAPS + 3], tv[SPAN_TAPS + 3], tap[4][SPAN_TAPS + 3];
    float *const taps[4] = {tap[0], tap[1], tap[2], tap[3]};
    uint32_t count[SPAN_MAX];
    float w = 1.0f, h = 1.0f;
    int i, j, k, n = 0, from = 0;

    span_tc_step(C, T, st, 0, ux, vx);
    span_tc_step(C, T, st, 1, uy, vy);
    if (tex_size_from_format(t->color)) {
        w = (float)t->width;
        h = (float)t->height;
    }
    for (i = 0; i < C->n; i++) {
        float gx[2], gy[2], start[2], step[2];
        gx[0] = (ux[i] - u[i]) * w; gx[1] = (vx[i] - v[i]) * h;
        gy[0] = (uy[i] - u[i]) * w; gy[1] = (vy[i] - v[i]) * h;
        count[i] = aniso_footprint(gx, gy, (uint32_t)C->aniso, start, step);
        for (j = 0; j < (int)count[i]; j++, n++) {
            tu[n] = u[i] * w + start[0] + (float)j * step[0];
            tv[n] = v[i] * h + start[1] + (float)j * step[1];
        }
        if (n > SPAN_TAPS - 16 || i == C->n - 1) {
            int at = 0;
            for (j = n; j & 3; j++) {
                tu[j] = tu[n - 1];
                tv[j] = tv[n - 1];
            }
            span_texels(C, t, &C->tex[st], tu, tv, NULL, n, need, taps);
            for (; from <= i; from++) {
                for (k = 0; k < 4; k++) {
                    float sum = 0.0f;
                    if (!(need & (1u << k)))
                        continue;
                    for (j = 0; j < (int)count[from]; j++)
                        sum += tap[k][at + j];
                    out[k][from] = sum / (float)count[from];
                }
                at += (int)count[from];
            }
            n = 0;
        }
    }
}

/* What stage st reads for every pixel, into its register: rc_stage_fetch.
 * Returns the pixels left of `live`: a clip-plane stage takes some. */
static uint64_t span_stage(SpanCtx *C, const XfTri *T, int st, uint64_t live)
{
    const Texture *t = &SPAN_STATE.texs[st];
    SpanTex *x = &C->tex[st];
    const uint32_t need = C->need[8 + st];
    float tc[4][SPAN_MAX], *const out[4] = {C->in[8 + st][0], C->in[8 + st][1],
                                            C->in[8 + st][2], C->in[8 + st][3]};
    uint32_t face[SPAN_MAX];
    const int flat = C->plain && T->stc[0][st][3] == T->iw[0]
                  && T->stc[1][st][3] == T->iw[1] && T->stc[2][st][3] == T->iw[2];
    const int cube = x->mode == 3 && t->cube;
    int i, j, k;

    if (!x->mode || (!need && x->mode != 5))
        return live;                          /* nobody reads it */
    for (j = 0; j < 4; j++) {
        if (x->mode < 3 && (j == 2 ? !x->depth_bits : j == 3 && flat))
            continue;                         /* r is for depth textures; q is 1 */
        span_lerp(C, C->l, T->stc[0][st][j], T->stc[1][st][j], T->stc[2][st][j], C->w, tc[j]);
    }
    if (x->mode == 4) {                       /* PASSTHRU: the coordinate is the colour */
        for (j = 0; j < 4; j++)
            for (i = 0; i < C->n; i += 4)
                f4_store(out[j] + i, f4_clamp(f4_load(tc[j] + i), 0.0f, 1.0f));
        return live;
    }
    if (x->mode == 5) {                       /* CLIPPLANE: its sign decides */
        for (j = 0; j < 4; j++) {
            int ge = (SPAN_STATE.clip_plane_mode >> (st * 4 + j)) & 1;
            for (i = 0; i < C->n; i += 4) {
                F4 c = f4_load(tc[j] + i), zero = f4(0.0f);
                live &= ~((uint64_t)f4_bits(ge ? f4_le(zero, c) : f4_lt(c, zero)) << i);
                f4_store(out[j] + i, zero);
            }
        }
        return live;
    }
    if (x->mode < 3 && !flat)                 /* PROJECT2D, PROJECT3D: by q */
        for (i = 0; i < C->n; i += 4) {
            F4 q = f4_load(tc[3] + i);
            q = f4_pick(f4_ne(q, f4(0.0f)), q, f4(1.0f));
            for (j = 0; j < (x->depth_bits ? 3 : 2); j++)
                f4_store(tc[j] + i, f4_div(f4_load(tc[j] + i), q));
        }
    if (cube) {                               /* CUBEMAP: the side it points at */
        const uint32_t stride = tex_face_stride(t);
        for (i = 0; i < ((C->n + 3) & ~3); i++) {       /* whole fours, as below */
            float a = tc[0][i], b = tc[1][i], c = tc[2][i], ma, sc, tcoord;
            float ax = fabsf(a), ay = fabsf(b), az = fabsf(c);
            uint32_t f;
            if (ax >= ay && ax >= az) {
                f = a > 0 ? 0 : 1; ma = ax; sc = a > 0 ? -c : c; tcoord = -b;
            } else if (ay >= az) {
                f = b > 0 ? 2 : 3; ma = ay; sc = a; tcoord = b > 0 ? c : -c;
            } else {
                f = c > 0 ? 4 : 5; ma = az; sc = c > 0 ? a : -a; tcoord = -b;
            }
            if (ma == 0.0f)
                ma = 1.0f;
            face[i] = f * stride;
            tc[0][i] = (sc / ma + 1.0f) * 0.5f;
            tc[1][i] = (tcoord / ma + 1.0f) * 0.5f;
        }
    }

    if (x->kind == SPAN_OTHER) {
        /* One at a time, by the functions xf_rows uses. */
        float gx[2][SPAN_MAX], gy[2][SPAN_MAX];
        const int graded = C->aniso && x->mode < 3 && !x->depth_bits;
        if (graded) {
            span_tc_step(C, T, st, 0, gx[0], gx[1]);
            span_tc_step(C, T, st, 1, gy[0], gy[1]);
        }
        for (i = 0; i < C->n; i++) {
            float c[4], g[4];
            if (x->depth_bits && t->valid) {
                rc_shadow(t, tc[0][i], tc[1][i], tc[2][i], x->depth_bits, c);
            } else {
                if (graded) {
                    g[0] = gx[0][i] - tc[0][i]; g[1] = gx[1][i] - tc[1][i];
                    g[2] = gy[0][i] - tc[0][i]; g[3] = gy[1][i] - tc[1][i];
                }
                rc_texel(t, cube ? face[i] : 0, tc[0][i], tc[1][i], graded ? g : NULL, c);
            }
            for (k = 0; k < 4; k++)
                out[k][i] = c[k];
        }
        return live;
    }
    if (C->aniso && x->mode < 3) {
        span_aniso(C, T, st, tc[0], tc[1], out);
        return live;
    }
    if (tex_size_from_format(t->color)) {
        const F4 w = f4((float)t->width), h = f4((float)t->height);
        for (i = 0; i < C->n; i += 4) {
            f4_store(tc[0] + i, f4_mul(f4_load(tc[0] + i), w));
            f4_store(tc[1] + i, f4_mul(f4_load(tc[1] + i), h));
        }
    }
    span_texels(C, t, x, tc[0], tc[1], cube ? face : NULL, C->n, need, out);
    return live;
}

/* ---- the surface --------------------------------------------------------- */

/* pack_color for four pixels of r, g, b, a. */
static inline I4 span_pack(const F4 c[4])
{
    I4 b[4];
    int k;

    for (k = 0; k < 4; k++)
        b[k] = i4_and(f4_int(f4_add(f4_mul(f4_clamp(c[k], 0.0f, 1.0f), f4(255.0f)), f4(0.5f))),
                      i4(255));
    return i4_or(i4_or(i4_shl(b[3], 24), i4_shl(b[0], 16)), i4_or(i4_shl(b[1], 8), b[2]));
}

/* Channel k of a blend factor: blend_factor. */
static inline F4 span_factor(uint32_t f, int k, const F4 s[4], const F4 d[4], uint32_t constant)
{
    const F4 one = f4(1.0f);

    switch (f) {
    case 0x0000: return f4(0.0f);                          /* ZERO                 */
    case 0x0001: return one;                               /* ONE                  */
    case 0x0300: return s[k];                              /* SRC_COLOR            */
    case 0x0301: return f4_sub(one, s[k]);
    case 0x0302: return s[3];                              /* SRC_ALPHA            */
    case 0x0303: return f4_sub(one, s[3]);
    case 0x0304: return d[3];                              /* DST_ALPHA            */
    case 0x0305: return f4_sub(one, d[3]);
    case 0x0306: return d[k];                              /* DST_COLOR            */
    case 0x0307: return f4_sub(one, d[k]);
    case 0x0308: return k == 3 ? one : f4_min(s[3], f4_sub(one, d[3]));
    case 0x8001: return span_channel(i4((int32_t)constant), k);       /* CONSTANT_COLOR */
    case 0x8002: return f4_sub(one, span_channel(i4((int32_t)constant), k));
    case 0x8003: return span_channel(i4((int32_t)constant), 3);       /* CONSTANT_ALPHA */
    case 0x8004: return f4_sub(one, span_channel(i4((int32_t)constant), 3));
    default:     return one;
    }
}

/* What put_pixel makes of four colours and the four the surface has. */
static inline I4 span_blend(I4 argb, I4 old, int blend, uint32_t keep)
{
    if (blend) {
        F4 s[4], d[4], o[4];
        int k;
        for (k = 0; k < 4; k++) {
            s[k] = span_channel(argb, k);
            d[k] = span_channel(old, k);
        }
        for (k = 0; k < 4; k++) {
            F4 a = f4_mul(s[k], span_factor(SPAN_STATE.blend_sfactor, k, s, d, SPAN_STATE.blend_color));
            F4 b = f4_mul(d[k], span_factor(SPAN_STATE.blend_dfactor, k, s, d, SPAN_STATE.blend_color));
            switch (SPAN_STATE.blend_equation) {
            case 0x800A: o[k] = f4_sub(a, b); break;            /* SUBTRACT     */
            case 0x800B: o[k] = f4_sub(b, a); break;            /* REV_SUBTRACT */
            case 0x8007: o[k] = f4_min(s[k], d[k]); break;      /* MIN          */
            case 0x8008: o[k] = f4_max(s[k], d[k]); break;      /* MAX          */
            default:     o[k] = f4_add(a, b); break;            /* ADD          */
            }
        }
        argb = span_pack(o);
    }
    return i4_pick(i4((int32_t)keep), old, argb);
}

/* The colours, where `live` has a pixel, into the surface: put_pixel. */
static void span_write(const SpanCtx *C, const XfTri *T, uint32_t *argb, uint64_t live)
{
    const uint32_t mask = SPAN_STATE.color_mask;
    const int blend = SPAN_STATE.blend_enable
                   && !(SPAN_STATE.blend_sfactor == 1 && SPAN_STATE.blend_dfactor == 0);
    const uint32_t keep = (mask & 0x01000000u ? 0 : 0xFF000000u) | (mask & 0x00010000u ? 0 : 0x00FF0000u)
                        | (mask & 0x00000100u ? 0 : 0x0000FF00u) | (mask & 0x00000001u ? 0 : 0x000000FFu);
    const int n = C->n;
    uint32_t old[SPAN_MAX], most = 0;
    uint8_t *at[SPAN_MAX], *base;
    int i, drawn = 0;

    if (((SPAN_STATE.format >> 8) & 0xF) == 2) {          /* swizzled: its own bounds and order */
        for (i = 0; i < n; i++)
            if ((live >> i) & 1)
                put_pixel(T->mem, T->bpp, C->x[i], C->y[i], argb[i]);
        return;
    }
    (void)surface_index(0, 0, &base);
    for (i = 0; i < n; i++) {
        at[i] = base + (size_t)C->y[i] * SPAN_STATE.pitch + (size_t)C->x[i] * T->bpp;
        if ((live >> i) & 1) {
            if ((argb[i] & 0x00FFFFFFu) > (most & 0x00FFFFFFu))
                most = argb[i];
            drawn++;
        }
    }
    s_gpu.pixels += (uint32_t)drawn;
    if ((most & 0x00FFFFFFu) > (s_gpu.pixel_max & 0x00FFFFFFu))
        s_gpu.pixel_max = most;

    if (blend || keep) {
        for (i = 0; i < n; i++) {
            if (T->bpp == 4) {
                memcpy(&old[i], at[i], 4);
            } else {
                uint32_t t = *(const uint16_t *)(const void *)at[i];
                old[i] = 0xFF000000u | ((t & 0xF800u) << 8) | ((t & 0x07E0u) << 5) | ((t & 0x001Fu) << 3);
            }
        }
        for (; i & 3; i++)
            old[i] = 0;
        for (i = 0; i < n; i += 4)
            i4_store(argb + i, span_blend(i4_load(argb + i), i4_load(old + i), blend, keep));
    }
    if (T->bpp == 4) {
        for (i = 0; i < n; i++)
            if ((live >> i) & 1)
                memcpy(at[i], &argb[i], 4);
    } else {
        for (i = 0; i < n; i++)
            if ((live >> i) & 1)
                *(uint16_t *)(void *)at[i] = (uint16_t)(((argb[i] >> 8) & 0xF800)
                                                      | ((argb[i] >> 5) & 0x07E0)
                                                      | ((argb[i] >> 3) & 0x001F));
    }
}

/* ---- a triangle ---------------------------------------------------------- */

static int span_count(uint64_t live)
{
    int n = 0;
    for (; live; live &= live - 1)
        n++;
    return n;
}

/* The gathered pixels: interpolated, textured, combined, tested, written. */
static void span_shade(SpanCtx *C, const XfTri *T, XfCount *cnt)
{
    uint64_t live = C->n < 64 ? ((uint64_t)1 << C->n) - 1 : ~(uint64_t)0;
    uint32_t argb[SPAN_MAX];
    int i, k, st, drawn;

    for (i = C->n; i & 3; i++) {              /* the last four are all pixels */
        for (k = 0; k < 3; k++)
            C->l[k][i] = C->l[k][C->n - 1];
    }
    C->plain = 1;
    for (i = 0; i < C->n; i += 4) {
        F4 m0 = f4_mul(f4_load(C->l[0] + i), f4(T->iw[0]));
        F4 m1 = f4_mul(f4_load(C->l[1] + i), f4(T->iw[1]));
        F4 m2 = f4_mul(f4_load(C->l[2] + i), f4(T->iw[2]));
        F4 w = f4_add(f4_add(m0, m1), m2);
        f4_store(C->m[0] + i, m0);
        f4_store(C->m[1] + i, m1);
        f4_store(C->m[2] + i, m2);
        f4_store(C->w + i, w);
        if (f4_bits(f4_and(f4_lt(f4(1e-30f), w), f4_lt(w, f4(1e30f)))) != 15)
            C->plain = 0;
    }
    for (k = 0; k < 4; k++) {
        if (C->need[4] & (1u << k))
            span_colour(C, T->va->d0[k], T->vb->d0[k], T->vc->d0[k], C->in[4][k]);
        if (C->need[5] & (1u << k))
            span_colour(C, T->va->d1[k], T->vb->d1[k], T->vc->d1[k], C->in[5][k]);
    }
    if (C->need[3] & 8)
        span_colour(C, T->vfog[0], T->vfog[1], T->vfog[2], C->in[3][3]);
    for (k = 0; k < 3; k++)
        f4_store(C->fog[k], f4(T->fogc[k]));
    for (st = 0; st < 4 && live; st++)
        live = span_stage(C, T, st, live);
    if (!live)
        return;
    span_combine(C, C->n);

    for (i = 0; i < C->n; i += 4) {
        F4 c[4];
        for (k = 0; k < 4; k++)
            c[k] = f4_load(C->result[k].at + ((uint32_t)i & C->result[k].each));
        i4_store(argb + i, span_pack(c));
    }
    if (SPAN_STATE.alpha_test) {              /* on the eight bits that pack_color made of it */
        const F4 ref = f4((float)(SPAN_STATE.alpha_ref & 0xFF));
        for (i = 0; i < C->n; i += 4) {
            int pass = f4_bits(span_compare(SPAN_STATE.alpha_func,
                                            i4_float(i4_shr(i4_load(argb + i), 24)), ref));
            live &= ~((uint64_t)(~pass & 15) << i);
        }
    }
    drawn = span_count(live);
    if (T->zb && SPAN_STATE.depth_mask)
        for (i = 0; i < C->n; i++)
            if ((live >> i) & 1)
                T->zb[(size_t)C->y[i] * NV_ZBUF_W + C->x[i]] = C->z[i];
    if (SPAN_STATE.zpass_enable)
        cnt->zpass += (uint32_t)drawn;
    if (!(SPAN_STATE.color_mask & 0x01010101u))
        return;                               /* alpha-tested depth only */
    cnt->pixels += (uint32_t)drawn;
    span_write(C, T, argb, live);
}

/* The columns of the row through py where the triangle can have pixels: from
 * one edge's crossing of the row to another's, and more than their rounding on
 * top. An edge that is level, or crosses too far away to be exact to a pixel,
 * narrows nothing. */
static void span_reach(const XfTri *T, float py, int *from, int *to)
{
    const float *corner[4];
    int i;

    corner[0] = corner[3] = T->a; corner[1] = T->b; corner[2] = T->c;
    for (i = 0; i < 3; i++) {
        const float *p = corner[i], *q = corner[i + 1], rise = q[1] - p[1];
        const float run = (q[0] - p[0]) * (py - p[1]) / rise, x = p[0] + run;
        if (!(fabsf(run) < 65536.0f && fabsf(x) < 65536.0f))
            continue;
        if ((rise > 0.0f) != (T->inv_area > 0.0f))
            *from = (int)x - 2 > *from ? (int)x - 2 : *from;
        else
            *to = (int)x + 2 < *to ? (int)x + 2 : *to;
    }
}

/* Whether span_reach is worth it and right for a triangle: wide enough, and
 * not so thin that the edge functions of a point in its box are all rounding. */
static int span_reaches(const XfTri *T)
{
    const float *a = T->a, *b = T->b, *c = T->c;
    float w = fmaxf(fabsf(b[0] - a[0]), fmaxf(fabsf(c[0] - a[0]), fabsf(c[0] - b[0])));
    float h = fmaxf(fabsf(b[1] - a[1]), fmaxf(fabsf(c[1] - a[1]), fabsf(c[1] - b[1])));

    return T->maxx - T->minx > 16 && w * h * fabsf(T->inv_area) < 262144.0f;
}

/* xf_rows for triangle T, or 0 when it is not for here. */
static int span_rows(const XfTri *T, int y0, int step, XfCount *cnt)
{
    static const float in_group[4] = {0.5f, 1.5f, 2.5f, 3.5f};
    static const uint8_t ones[16] = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
    SpanCtx *C = span_ctx();
    const int shade = (SPAN_STATE.color_mask & 0x01010101u) || SPAN_STATE.alpha_test;
    const float *a = T->a, *b = T->b, *c = T->c;
    const F4 zero = f4(0.0f), middle = f4_load(in_group);
    F4 kx[3], x0[3];
    int x, y, k, first, reaches;

    if (!C)
        return 0;
    if (y0 >= T->maxy)
        return 1;
    if (!T->use_rc || (s_reg[0x032C / 4] & 1))    /* SET_STENCIL_TEST_ENABLE */
        return 0;
    if (shade) {
        if (!span_textures(C, T))
            return 0;
        if (!C->decoded || memcmp(&C->rc, &SPAN_STATE.rc, sizeof C->rc) != 0) {
            memcpy(&C->rc, &SPAN_STATE.rc, sizeof C->rc);
            span_decode(C);
            C->decoded = 1;
        }
    }
    kx[0] = f4(b[1] - a[1]); kx[1] = f4(c[1] - b[1]); kx[2] = f4(a[1] - c[1]);
    x0[0] = f4(a[0]); x0[1] = f4(b[0]); x0[2] = f4(c[0]);
    reaches = span_reaches(T);
    C->n = 0;
    for (y = y0; y < T->maxy; y += step) {
        const float py = (float)y + 0.5f;
        const F4 e0 = f4((b[0] - a[0]) * (py - a[1]));
        const F4 e1 = f4((c[0] - b[0]) * (py - b[1]));
        const F4 e2 = f4((a[0] - c[0]) * (py - c[1]));
        float *row = T->zb ? &T->zb[(size_t)y * NV_ZBUF_W] : NULL;
        int end = T->maxx;

        x = T->minx;
        if (reaches)
            span_reach(T, py, &x, &end);
        for (; x < end; x += 4) {
            const F4 px = f4_add(f4((float)x), middle);
            const F4 w0 = f4_sub(e0, f4_mul(kx[0], f4_sub(px, x0[0])));
            const F4 w1 = f4_sub(e1, f4_mul(kx[1], f4_sub(px, x0[1])));
            const F4 w2 = f4_sub(e2, f4_mul(kx[2], f4_sub(px, x0[2])));
            F4 l0, l1, l2, z;
            int in = f4_bits(f4_or(f4_and(f4_and(f4_le(zero, w0), f4_le(zero, w1)), f4_le(zero, w2)),
                                   f4_and(f4_and(f4_le(w0, zero), f4_le(w1, zero)), f4_le(w2, zero))));
            if (end - x < 4)
                in &= (1 << (end - x)) - 1;
            if (!in)
                continue;
            l0 = f4_mul(w1, f4(T->inv_area));
            l1 = f4_mul(w2, f4(T->inv_area));
            l2 = f4_mul(w0, f4(T->inv_area));
            z = f4_add(f4_add(f4_mul(l0, f4(a[2])), f4_mul(l1, f4(b[2]))), f4_mul(l2, f4(c[2])));
            z = f4_clamp(z, T->zlo, T->zhi);
            if (T->zoff != 0.0f)
                z = f4_clamp(f4_add(z, f4(T->zoff)), 0.0f, T->zmax);
            if (row && SPAN_STATE.depth_test) {
                float last[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                const float *old = row + x;
                int pass;
                if (x + 4 > NV_ZBUF_W) {      /* the buffer may end here */
                    memcpy(last, old, (size_t)(NV_ZBUF_W - x) * sizeof *old);
                    old = last;
                }
                pass = in & f4_bits(span_compare(SPAN_STATE.depth_func, z, f4_load(old)));
                cnt->depth_fail += ones[in ^ pass];
                in = pass;
                if (!in)
                    continue;
            }
            if (!shade) {                     /* depth only, as a shadow map is drawn */
                if (row && SPAN_STATE.depth_mask) {
                    float to[4];
                    f4_store(to, z);
                    for (k = 0; k < 4; k++)
                        if ((in >> k) & 1)
                            row[x + k] = to[k];
                }
                if (SPAN_STATE.zpass_enable)
                    cnt->zpass += ones[in];
                continue;
            }
            first = C->n;
            f4_store(C->l[0] + first, l0);
            f4_store(C->l[1] + first, l1);
            f4_store(C->l[2] + first, l2);
            f4_store(C->z + first, z);
            if (in == 15) {
                for (k = 0; k < 4; k++) {
                    C->x[first + k] = x + k;
                    C->y[first + k] = y;
                }
                C->n += 4;
            } else {                          /* close the gaps */
                for (k = 0; k < 4; k++)
                    if ((in >> k) & 1) {
                        const int from = first + k, to = C->n++;
                        C->l[0][to] = C->l[0][from];
                        C->l[1][to] = C->l[1][from];
                        C->l[2][to] = C->l[2][from];
                        C->z[to] = C->z[from];
                        C->x[to] = x + k;
                        C->y[to] = y;
                    }
            }
            if (C->n > SPAN_MAX - 4) {
                span_shade(C, T, cnt);
                C->n = 0;
            }
        }
    }
    if (C->n)
        span_shade(C, T, cnt);
    return 1;
}

#endif
