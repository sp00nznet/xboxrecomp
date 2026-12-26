/**
 * NV2A register combiners -> MSL fragment function (see d3d8_msl.h). Line
 * for line d3d8_combiners_hlsl.c; only the syntax differs (textures and
 * constants are function parameters, sample(), discard_fragment()).
 */

#include "d3d8_msl.h"
#include "nv2a_hex_tile.h"
#include <stdio.h>
#include <string.h>

/* ================================================================
 * MSL Code Generation
 *
 * The shader mirrors nv2a_rc_eval_regs (src/kernel/nv2a_combiner.c), so
 * the GPU and CPU paths agree:
 *   - registers x0..x15 by register code: 0 zero, 1 C0, 2 C1, 3 fog,
 *     4 V0, 5 V1, 8-11 T0-T3, 12 R0 (alpha starts as T0's), 13 R1,
 *     14 V1+R0 and 15 E*F (final combiner)
 *   - in each stage all inputs are read before any output is written;
 *     the RGB writes go AB, CD, sum, then alpha AB, CD, sum, then the
 *     blue-to-alpha copies
 *   - outputs are mapped, then clamped to [-1, 1]
 *   - the final combiner computes A*B + (1-A)*C + D with clamped,
 *     optionally inverted inputs, and alpha G
 *   - the alpha test compares 8-bit values
 * ================================================================ */

#define EMIT(fmt, ...) do { \
    int _n = snprintf(buf + off, bufsize - off, fmt, ##__VA_ARGS__); \
    if (_n < 0 || off + _n >= bufsize) return -1; \
    off += _n; \
} while (0)

/* An input as float3 (RGB portion) or float (alpha portion), before
 * mapping. */
static void input_src(const NV2ACombinerInput *in, int alpha_portion,
                      char *out, size_t n)
{
    int reg = (int)in->reg & 0xF;
    if (alpha_portion)
        snprintf(out, n, "x%d.%s", reg, in->alpha_rep ? "a" : "b");
    else
        snprintf(out, n, "x%d.%s", reg, in->alpha_rep ? "aaa" : "rgb");
}

/* As the HLSL: a bump or dot stage reads a signed stage's stock bytes. */
#define IN_REG(state, in) (nv2a_signed_on((state), (in)) ? "xr" : "x")

/* The texture shader's dot-product family, as xemu's psh.c: the input
 * texel as a vector by SET_DOT_RGBMAPPING (1 is D3D's (x - 128) / 127, 2
 * GL's, 3 two's complement; 0 and the HILO mappings read it unsigned), and
 * remapCubeTo2D, which a cube-reading mode over a 2D texture samples at. */
static const char s_dot_helpers[] =
    "float3 nv2a_dotmap(float4 c, int m) {\n"
    "    float3 x = c.rgb * 255.0;\n"
    "    if (m == 1) return (x - 128.0) / 127.0;\n"
    "    if (m == 2) return select((x + 0.5) / 127.5, (x - 255.5) / 127.5, x >= 128.0);\n"
    "    if (m == 3) return select(x / 127.0, (x - 256.0) / 127.0, x >= 128.0);\n"
    "    return c.rgb;\n"
    "}\n"
    "float2 nv2a_cube_2d(float3 c) {\n"
    "    float3 a = abs(c);\n"
    "    if (a.x > a.y && a.x > a.z) return float2(c.x > 0.0 ? -c.z : c.z, c.y) / a.x;\n"
    "    if (a.y > a.x && a.y > a.z) return float2(c.x, c.y > 0.0 ? -c.z : c.z) / a.y;\n"
    "    return float2(c.z > 0.0 ? c.x : -c.x, c.y) / a.z;\n"
    "}\n";

/* Stage i's texel at the 2D coordinate `uv`, scaled as a 2D stage's (no
 * snap: a dependent read's coordinate is no rectangle's). */
static int emit_dot_2d(const NV2ACombinerState *state, int i, const char *uv,
                       char *buf, int bufsize, int off)
{
    if (state->rt_offset)
        EMIT("        x%d = tex%d.sample(samp%d, (%s) * pc.tex_scale[%d].xy"
             " + float2(pc.tex_scale[%d].w, pc.tex_oy[%d]), bias(pc.tex_bias[%d]));\n",
             8 + i, i, i, uv, i, i, i, i);
    else
        EMIT("        x%d = tex%d.sample(samp%d, (%s) * pc.tex_scale[%d].xy,"
             " bias(pc.tex_bias[%d]));\n", 8 + i, i, i, uv, i, i);
    return off;
}

/* Stage i's texel at the 3D vector `v`: the cube map, or its 2D stand-in. */
static int emit_dot_cube(const NV2ACombinerState *state, int i, const char *v,
                         char *buf, int bufsize, int off)
{
    char uv[64];
    if (state->tex_cube[i]) {
        EMIT("        x%d = tex%d.sample(samp%d, %s, bias(pc.tex_bias[%d]));\n",
             8 + i, i, i, v, i);
        return off;
    }
    snprintf(uv, sizeof uv, "nv2a_cube_2d(%s)", v);
    return emit_dot_2d(state, i, uv, buf, bufsize, off);
}

/* A dot-product stage (mode 8 and up), as xemu's psh.c. Each one but BRDF,
 * DPNDNT and SPEC_CONST makes dp<i>, its coordinate dotted with its input
 * texel; the last stage of the chain reads at the vector the dots make. */
static int emit_dot_stage(const NV2ACombinerState *state, int i, int m,
                          char *buf, int bufsize, int off)
{
    int in = state->tex_input[i];
    if (m != NV2A_TEXMODE_BRDF && m != NV2A_TEXMODE_DPNDNT_AR && m != NV2A_TEXMODE_DPNDNT_GB
            && m != NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST)
        EMIT("    dp%d = dot(i.t%d.xyz, nv2a_dotmap(%s%d, %d));\n",
             i, i, IN_REG(state, in), 8 + in, state->dot_map[i]);
    if (!nv2a_texmode_samples(m)) {
        EMIT("    x%d = float4(0.0);\n", 8 + i);
        return off;
    }
    EMIT("    {\n");
    switch (m) {
    case NV2A_TEXMODE_DOT_ST:
        off = emit_dot_2d(state, i, i == 2 ? "float2(dp1, dp2)" : "float2(dp2, dp3)",
                          buf, bufsize, off);
        break;
    case NV2A_TEXMODE_DOT_RFLCT_DIFF:
        /* the normal's third component is stage 3's dot, by its own input
         * and mapping */
        EMIT("        float3 nrm = float3(dp1, dp2, dot(i.t3.xyz, nv2a_dotmap(%s%d, %d)));\n",
             IN_REG(state, state->tex_input[3]), 8 + state->tex_input[3], state->dot_map[3]);
        off = emit_dot_cube(state, i, "nrm", buf, bufsize, off);
        break;
    case NV2A_TEXMODE_DOT_RFLCT_SPEC:
        /* the eye vector is the q of stages 1-3, reflected about the normal */
        EMIT("        float3 nrm = float3(dp1, dp2, dp3);\n"
             "        float3 eye = float3(i.t1.w, i.t2.w, i.t3.w);\n"
             "        float3 rv = 2.0 * nrm * dot(nrm, eye) / dot(nrm, nrm) - eye;\n");
        off = emit_dot_cube(state, i, "rv", buf, bufsize, off);
        break;
    case NV2A_TEXMODE_DOT_STR_3D:
        /* volume textures are bound as their first slice */
        off = emit_dot_2d(state, i, "float2(dp1, dp2)", buf, bufsize, off);
        break;
    case NV2A_TEXMODE_DOT_STR_CUBE:
        off = emit_dot_cube(state, i, "float3(dp1, dp2, dp3)", buf, bufsize, off);
        break;
    case NV2A_TEXMODE_DPNDNT_AR:
    case NV2A_TEXMODE_DPNDNT_GB: {
        char uv[16];
        snprintf(uv, sizeof uv, "%s%d.%s", IN_REG(state, in), 8 + in,
                 m == NV2A_TEXMODE_DPNDNT_AR ? "ar" : "gb");
        off = emit_dot_2d(state, i, uv, buf, bufsize, off);
        break;
    }
    default:
        break;
    }
    if (off < 0)
        return off;
    EMIT("    }\n");
    return off;
}

static const char s_rc_helpers[] =
    "float rc_map(float x, int m) {\n"
    "    if (m == 0) return max(x, 0.0);\n"
    "    if (m == 1) return 1.0 - saturate(x);\n"
    "    if (m == 2) return 2.0 * max(x, 0.0) - 1.0;\n"
    "    if (m == 3) return 1.0 - 2.0 * max(x, 0.0);\n"
    "    if (m == 4) return max(x, 0.0) - 0.5;\n"
    "    if (m == 5) return 0.5 - max(x, 0.0);\n"
    "    if (m == 6) return x;\n"
    "    return -x;\n"
    "}\n"
    "float3 rc_map3(float3 x, int m) {\n"
    "    return float3(rc_map(x.r, m), rc_map(x.g, m), rc_map(x.b, m));\n"
    "}\n"
    "float rc_op(float x, int op) {\n"
    "    if (op == 1) x -= 0.5;\n"
    "    else if (op == 2) x *= 2.0;\n"
    "    else if (op == 3) x = (x - 0.5) * 2.0;\n"
    "    else if (op == 4) x *= 4.0;\n"
    "    else if (op == 6) x *= 0.5;\n"
    "    return clamp(x, -1.0, 1.0);\n"
    "}\n"
    "float3 rc_op3(float3 x, int op) {\n"
    "    return float3(rc_op(x.r, op), rc_op(x.g, op), rc_op(x.b, op));\n"
    "}\n";

/* occ_grid's alpha_lo (NV2ACombinerState.alpha_lo): the texture fetches
 * and combiners run again, first, with every stage's LOD log2 n coarser,
 * for the alpha test's alpha. alo_pro opens that run, s_alo_reps are its
 * rewrites. */
/* A 2D-snapped stage's gradients (nv2a_snap_grad, .xyxy * exp2(bias)) are
 * the 1x render's already, so they keep the stage's own bias. */
static const char *const s_alo_reps[] = {
    ".xyxy * exp2(pc.tex_bias", ".xyxy * exp2(pc.tex_bias",
    "pc.tex_bias", "occ_tb", NULL
};

static void alo_pro(char *pro, size_t n, unsigned scale)
{
    snprintf(pro, n,
             "    float occ_a;\n"
             "    {\n"
             "    float4 occ_tb = pc.tex_bias + log2(%d.0);\n", scale);
}

/* The alpha_lo variant of the backend's basic fragment shader text. */
int d3d8_alo_basic_msl(const char *stock, unsigned scale, char *out, int cap)
{
    char pro[160];
    alo_pro(pro, sizeof pro, scale);
    return d3d8_alo_from_text(stock, "    float4 c = i.d0;\n", "    if (nv2a_clip_kills(", "saturate(c.a)", "saturate(occ_a)",
                              pro, "    occ_a = c.a;\n    }\n", s_alo_reps, 0, out, cap);
}

int d3d8_combiners_generate_msl(const NV2ACombinerState *state,
                                char *buf, int bufsize)
{
    static const char *const in_name[4] = { "A", "B", "C", "D" };
    char src[32];
    int off = 0;
    int i, s, k;
    unsigned spans = 0;   /* tex_mag: the stages whose repeat span is taken */
    /* occ_grid's alpha_lo (not with the tex_mag trace: its atomics would
     * run twice) */
    int alo = state->alpha_lo > 1 && !state->tex_mag;

    EMIT("/* Auto-generated NV2A register combiners (MSL) */\n"
         "#include <metal_stdlib>\n"
         "using namespace metal;\n");
    EMIT("%s", D3D8_MSL_PSCONSTS);
    if (state->w_depth)
        EMIT("%s", D3D8_MSL_VOUT_W D3D8_MSL_WDEPTH);
    else
        EMIT("%s", D3D8_MSL_VOUT);
    EMIT("%s", s_rc_helpers);
    if (state->csc)
        EMIT("%s", D3D8_MSL_CSC);
    if (state->rect_snap)
        EMIT("%s", D3D8_MSL_SNAP_UV);
    if (state->rect_snap && state->snap_2d)
        EMIT("%s", D3D8_MSL_SNAP_2D);
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if ((int)state->tex_mode[i] == NV2A_TEXMODE_CLIPPLANE) {
            EMIT("%s", D3D8_MSL_CLIP_KILLS);
            break;
        }
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if (NV2A_TEXMODE_DOT_ON(state, i)) {
            EMIT("%s", s_dot_helpers);
            break;
        }

    if (state->tex_mag)
        EMIT("static inline void mag_put(device atomic_uint *mag, uint slot, float lod) {\n"
             "    float m = 32.0 - lod;\n"
             "    uint v = 0u;\n"
             "    if (m > 0.0 && m < 64.0) v = uint(m * 1024.0);\n"
             "    atomic_fetch_max_explicit(mag + slot, v, memory_order_relaxed);\n"
             "}\n"
             /* As the HLSL's mag_span: the slots after the draw's 4. */
             "static inline void mag_span(device atomic_uint *mag, uint stage, float2 t) {\n"
             "    if (!(abs(t.x) < 262144.0 && abs(t.y) < 262144.0)) return;\n"
             "    uint2 q = uint2(int2(floor(t * 64.0)) + 16777216);\n"
             "    device atomic_uint *o = mag + 4u + stage * 4u;\n"
             "    atomic_fetch_max_explicit(o, q.x + 1u, memory_order_relaxed);\n"
             "    atomic_fetch_max_explicit(o + 1u, 33554432u - q.x, memory_order_relaxed);\n"
             "    atomic_fetch_max_explicit(o + 2u, q.y + 1u, memory_order_relaxed);\n"
             "    atomic_fetch_max_explicit(o + 3u, 33554432u - q.y, memory_order_relaxed);\n"
             "}\n");
    if (state->hex_tile)
        EMIT("%s", D3D8_MSL_HEX);
    EMIT("fragment %s fs_main(VOut i [[stage_in]],\n"
         "                        constant PsConsts &pc [[buffer(0)]]",
         state->w_depth ? "FOut" : "float4");
    if (state->w_depth)
        EMIT(",\n                        constant WDepth &wd [[buffer(1)]]");
    if (state->tex_mag)
        EMIT(",\n                        device atomic_uint *mag [[buffer(2)]]");
    if (state->hex_tile)
        EMIT(",\n                        constant uint4 &tex_detile [[buffer(3)]]");
    for (i = 0; i < NV2A_MAX_TEXTURES; i++) {
        int m = (int)state->tex_mode[i];
        if (m == NV2A_TEXMODE_NONE || m == NV2A_TEXMODE_PASSTHRU
                || m == NV2A_TEXMODE_CLIPPLANE
                || (NV2A_TEXMODE_DOT_ON(state, i) && !nv2a_texmode_samples(m)))
            continue;
        EMIT(",\n                        %s tex%d [[texture(%d)]], sampler samp%d [[sampler(%d)]]",
             nv2a_depth_stage(state, i) ? "depth2d<float>" :   /* a shadow map */
             m == NV2A_TEXMODE_3D ? "texture3d<float>" :
             nv2a_texmode_cube_decl(m, state->bump_on && state->tex_cube[i])
                 ? "texturecube<float>" : "texture2d<float>",
             i, i, i, i);
    }
    EMIT(") {\n");
    /* Before anything can discard: the slope's derivatives need the whole
     * quad. */
    if (state->w_depth)
        EMIT("%s", D3D8_MSL_WDEPTH_BEGIN);
    if (alo)
        EMIT("%s", D3D8_ALO_BEGIN);
    for (k = 0; k < 16; k++)
        EMIT("    float4 x%d = float4(0.0);\n", k);
    if (state->tex_mag)
        EMIT("    float mag_lod[4] = { 64.0, 64.0, 64.0, 64.0 };\n"
             "    float2 mag_uv[4] = { float2(0.0), float2(0.0), float2(0.0), float2(0.0) };\n");
    if (state->fog_input)
        EMIT("    x3 = float4(pc.fog_color.rgb, saturate(i.fog));\n");
    else
        EMIT("    x3 = pc.fog_color;\n");
    EMIT("    x4 = i.d0;\n");
    EMIT("    x5 = i.d1;\n");
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if (NV2A_TEXMODE_DOT_ON(state, i)) {
            EMIT("    float dp1 = 0.0, dp2 = 0.0, dp3 = 0.0;\n");
            break;
        }

    /* ---- Texture stages ---- */
    for (i = 0; i < NV2A_MAX_TEXTURES; i++) {
        int m = (int)state->tex_mode[i];
        if (m == NV2A_TEXMODE_NONE) {
            /* (0, 0, 0, 1), as xemu: see NV2ATextureMode */
            EMIT("    x%d = float4(0.0, 0.0, 0.0, 1.0);\n", 8 + i);
            continue;
        }
        if (m == NV2A_TEXMODE_CLIPPLANE)
            continue;
        if (m == NV2A_TEXMODE_PASSTHRU) {
            EMIT("    x%d = saturate(i.t%d);\n", 8 + i, i);
            continue;
        }
        if (NV2A_TEXMODE_DOT_ON(state, i)) {
            if ((off = emit_dot_stage(state, i, m, buf, bufsize, off)) < 0)
                return -1;
        } else if (m == NV2A_TEXMODE_3D || m == NV2A_TEXMODE_CUBEMAP) {
            EMIT("    x%d = tex%d.sample(samp%d, i.t%d.xyz, bias(pc.tex_bias[%d]));\n",
                 8 + i, i, i, i, i);
        } else if (state->bump_on && (m == NV2A_TEXMODE_BUMPENVMAP
                                      || m == NV2A_TEXMODE_BUMPENVMAP_LUM)) {
            /* As the HLSL: the input's blue and green as signed bytes over
             * 128, as the NV2A decodes them (the pgraph Bump_map hardware
             * goldens; xemu's sign3 divides by 127), the matrix as the
             * slots hold it (00 01 11 10), the offset in the coordinate's
             * own units before tex_scale; mode 7 scales the whole texel by
             * the input's red. */
            int in = state->tex_input[i];
            EMIT("    {\n");
            EMIT("        float2 ds = round(%s%d.bg * 255.0);\n", IN_REG(state, in), 8 + in);
            EMIT("        ds = select(ds, ds - 256.0, ds >= 128.0) / 128.0;\n");
            EMIT("        ds = float2(dot(ds, pc.bump[%d].xw), dot(ds, pc.bump[%d].yz));\n",
                 i, i);
            if (state->rt_offset)
                EMIT("        x%d = tex%d.sample(samp%d, (i.t%d.xy + ds) * pc.tex_scale[%d].xy"
                     " + float2(pc.tex_scale[%d].w, pc.tex_oy[%d]), bias(pc.tex_bias[%d]));\n",
                     8 + i, i, i, i, i, i, i, i);
            else
                EMIT("        x%d = tex%d.sample(samp%d, (i.t%d.xy + ds) * pc.tex_scale[%d].xy,"
                     " bias(pc.tex_bias[%d]));\n", 8 + i, i, i, i, i, i);
            if (m == NV2A_TEXMODE_BUMPENVMAP_LUM)
                EMIT("        x%d *= %s%d.r * pc.bumpls[%d].x + pc.bumpls[%d].y;\n",
                     8 + i, IN_REG(state, in), 8 + in, i, i);
            EMIT("    }\n");
        } else if (nv2a_depth_stage(state, i)) {
            /* As the HLSL: a shadow-map read, the sampler's compare
             * function doing the test (sample_compare). */
            EMIT("    {\n");
            EMIT("        float4 tc = i.t%d;\n", i);
            EMIT("        float2 uv = tc.xy;\n");
            EMIT("        float ref = 0.0;\n");
            EMIT("        if (pc.tex_mode[%d] == 2u) { if (tc.w != 0.0) { uv /= tc.w;"
                 " ref = tc.z / tc.w; } }\n", i);
            EMIT("        else if (tc.w != 0.0 && tc.w != 1.0) uv /= tc.w;\n");
            EMIT("        ref = saturate(ref * (1.0 / %s));\n",
                 state->tex_depth[i] == 24 ? "16777215.0" : "65535.0");
            if (state->rt_offset)
                EMIT("        uv = uv * pc.tex_scale[%d].xy"
                     " + float2(pc.tex_scale[%d].w, pc.tex_oy[%d]);\n",
                     i, i, i);
            else
                EMIT("        uv *= pc.tex_scale[%d].xy;\n", i);
            EMIT("        x%d = float4(tex%d.sample_compare(samp%d, uv, ref));\n", 8 + i, i, i);
            EMIT("    }\n");
        } else {
            /* As the HLSL: only a stage declared texture2d. */
            int hex = state->hex_tile
                      && !nv2a_texmode_cube_decl(m, state->bump_on && state->tex_cube[i]);
            EMIT("    {\n");
            EMIT("        float2 uv = i.t%d.xy;\n", i);
            if (m == NV2A_TEXMODE_2D)
                /* As the HLSL: only true 2D stages divide by q. */
                EMIT("        if (pc.tex_mode[%d] == 1u && i.t%d.w != 0.0 && i.t%d.w != 1.0)"
                     " uv /= i.t%d.w;\n", i, i, i, i);
            /* As the HLSL: before the snap. */
            if (state->tex_mag) {
                EMIT("        mag_uv[%d] = uv * pc.tex_scale[%d].xy;\n"
                     "        mag_lod[%d] = tex%d.calculate_unclamped_lod(samp%d,"
                     " mag_uv[%d]);\n", i, i, i, i, i, i);
                spans |= 1u << i;
            }
            /* As the HLSL, with the stage's LOD bias in the gradients as
             * the snap's (gradient2d takes no bias()). */
            if (hex)
                EMIT("        float2 hex_t = uv * pc.tex_scale[%d].xy;\n"
                     "        float2 hex_dx = dfdx(hex_t) * exp2(pc.tex_bias[%d]),"
                     " hex_dy = dfdy(hex_t) * exp2(pc.tex_bias[%d]);\n", i, i, i);
            if (state->rect_snap && state->snap_2d) {
                /* As the HLSL: a .z < 0 stage samples with the 1x
                 * gradients. gradient2d takes no bias(), so the stage's
                 * LOD bias scales the gradients by 2^bias instead. */
                EMIT("        float4 g = nv2a_snap_grad(uv, pc.tex_scale[%d]) * pc.tex_scale[%d].xyxy"
                     " * exp2(pc.tex_bias[%d]);\n", i, i, i);
                EMIT("        uv = nv2a_snap_uv2d(uv, i.pos.xy - pc.occ_sh.xy,"
                     " pc.tex_scale[%d]);\n", i);
                if (state->rt_offset)
                    EMIT("        uv = uv * pc.tex_scale[%d].xy"
                         " + float2(pc.tex_scale[%d].w, pc.tex_oy[%d]);\n",
                         i, i, i);
                else
                    EMIT("        uv *= pc.tex_scale[%d].xy;\n", i);
                EMIT("        if (pc.tex_scale[%d].z < 0.0)"
                     " x%d = tex%d.sample(samp%d, uv, gradient2d(g.xy, g.zw));\n",
                     i, 8 + i, i, i);
                if (hex)
                    EMIT("        else if (tex_detile[%d] != 0u)"
                         " x%d = nv2a_hex(tex%d, samp%d, hex_t, hex_dx, hex_dy);\n",
                         i, 8 + i, i, i);
                EMIT("        else x%d = tex%d.sample(samp%d, uv, bias(pc.tex_bias[%d]));\n",
                     8 + i, i, i, i);
            } else {
                if (state->rect_snap)
                    EMIT("        uv = nv2a_snap_uv(uv, i.pos.xy - pc.occ_sh.xy,"
                         " pc.tex_scale[%d]);\n", i);
                if (hex)
                    EMIT("        if (tex_detile[%d] != 0u)"
                         " x%d = nv2a_hex(tex%d, samp%d, hex_t, hex_dx, hex_dy);\n"
                         "        else\n", i, 8 + i, i, i);
                if (state->rt_offset)
                    /* hor+: tex_scale.w moves a centred batch's read into the
                     * guest columns of a padded render target (0 elsewhere). */
                    EMIT("        x%d = tex%d.sample(samp%d, uv * pc.tex_scale[%d].xy"
                         " + float2(pc.tex_scale[%d].w, pc.tex_oy[%d]), bias(pc.tex_bias[%d]));\n",
                         8 + i, i, i, i, i, i, i);
                else
                    EMIT("        x%d = tex%d.sample(samp%d, uv * pc.tex_scale[%d].xy,"
                         " bias(pc.tex_bias[%d]));\n", 8 + i, i, i, i, i);
            }
            EMIT("    }\n");
        }
        /* A dot stage that reads no texture (DOTPRODUCT, DOT_ZW, BRDF,
         * SPEC_CONST) holds 0, not a texel: no format fix-up applies. */
        if (!NV2A_TEXMODE_DOT_ON(state, i) || nv2a_texmode_samples(m))
            EMIT("    if (pc.alpha_only[%d] == 2u) x%d.a = 1.0;\n"
                 "    else if (pc.alpha_only[%d] != 0u) x%d.rgb = float3(1.0);\n",
                 i, 8 + i, i, 8 + i);
        /* As the HLSL: the signed channels' bytes are two's complement. */
        if (nv2a_signed_on(state, i)) {
            static const char *const vt[5] = { "", "float", "float2", "float3", "float4" };
            char sw[5];
            nv2a_signed_swizzle(state->tex_signed[i], sw);
            EMIT("    float4 xr%d = x%d;\n", 8 + i, 8 + i);
            if (state->tex_signed[i] & NV2A_TEX_SIGNED_BIASED) {
                EMIT("    xr%d.%s = x%d.%s + (128.0 / 255.0)"
                     " - step(%s(127.5 / 255.0), x%d.%s) * (256.0 / 255.0);\n",
                     8 + i, sw, 8 + i, sw, vt[strlen(sw)], 8 + i, sw);
                EMIT("    x%d.%s = x%d.%s * 2.0 - (256.0 / 255.0);\n", 8 + i, sw, 8 + i, sw);
            } else {
                EMIT("    x%d.%s = x%d.%s * 2.0 - step(%s(127.5 / 255.0), x%d.%s)"
                     " * (512.0 / 255.0);\n", 8 + i, sw, 8 + i, sw, vt[strlen(sw)], 8 + i, sw);
            }
        }
    }
    /* As the HLSL: before anything can discard, one 2x2 quad in each 8x8
     * tile, all four pixels together, so an LOD the compiler sinks into the
     * branch still has its quad's derivatives. */
    if (state->tex_mag) {
        EMIT("    if ((uint(i.pos.x) & 6u) == 0u && (uint(i.pos.y) & 6u) == 0u) {\n"
             "        mag_put(mag, 0u, mag_lod[0]); mag_put(mag, 1u, mag_lod[1]);\n"
             "        mag_put(mag, 2u, mag_lod[2]); mag_put(mag, 3u, mag_lod[3]);\n");
        for (i = 0; i < NV2A_MAX_TEXTURES; i++)
            if (spans & 1u << i)
                EMIT("        mag_span(mag, %du, mag_uv[%d]);\n", i, i);
        EMIT("    }\n");
    }
    EMIT("    x12.a = x8.a;\n");

    /* ---- General combiner stages ---- */
    for (s = 0; s < state->num_stages; s++) {
        const NV2ACombinerStage *st = &state->stages[s];
        const NV2ACombinerOutput *ro = &st->rgb_output, *ao = &st->alpha_output;

        EMIT("    {   /* stage %d */\n", s);
        EMIT("        x1 = pc.c0[%d]; x2 = pc.c1[%d];\n",
             state->uniq_c0 ? s : 0, state->uniq_c1 ? s : 0);
        if (ro->mux_sum || ao->mux_sum) {
            if (state->mux_msb)
                EMIT("        bool sel = x12.a >= 0.5;\n");
            else
                EMIT("        bool sel = (((uint)(saturate(x12.a) * 255.0 + 0.5)) & 1u) != 0u;\n");
        }
        for (k = 0; k < 4; k++) {
            input_src(&st->rgb_input[k], 0, src, sizeof src);
            EMIT("        float3 %s = rc_map3(%s, %d);\n",
                 in_name[k], src, (int)st->rgb_input[k].mapping);
        }
        for (k = 0; k < 4; k++) {
            input_src(&st->alpha_input[k], 1, src, sizeof src);
            EMIT("        float a%s = rc_map(%s, %d);\n",
                 in_name[k], src, (int)st->alpha_input[k].mapping);
        }
        EMIT("        float3 ab = %s;\n", ro->ab_dot ? "float3(dot(A, B))" : "A * B");
        EMIT("        float3 cd = %s;\n", ro->cd_dot ? "float3(dot(C, D))" : "C * D");
        EMIT("        float3 sum = %s;\n", ro->mux_sum ? "sel ? cd : ab" : "ab + cd");
        EMIT("        ab = rc_op3(ab, %d); cd = rc_op3(cd, %d); sum = rc_op3(sum, %d);\n",
             (int)ro->output_map, (int)ro->output_map, (int)ro->output_map);
        EMIT("        float aab = aA * aB, acd = aC * aD;\n");
        EMIT("        float asum = %s;\n", ao->mux_sum ? "sel ? acd : aab" : "aab + acd");
        if (ro->ab_dst)  EMIT("        x%d.rgb = ab;\n",  (int)ro->ab_dst);
        if (ro->cd_dst)  EMIT("        x%d.rgb = cd;\n",  (int)ro->cd_dst);
        if (ro->sum_dst) EMIT("        x%d.rgb = sum;\n", (int)ro->sum_dst);
        if (ao->ab_dst)  EMIT("        x%d.a = rc_op(aab, %d);\n",  (int)ao->ab_dst,  (int)ao->output_map);
        if (ao->cd_dst)  EMIT("        x%d.a = rc_op(acd, %d);\n",  (int)ao->cd_dst,  (int)ao->output_map);
        if (ao->sum_dst) EMIT("        x%d.a = rc_op(asum, %d);\n", (int)ao->sum_dst, (int)ao->output_map);
        if (ro->ab_blue_to_alpha && ro->ab_dst) EMIT("        x%d.a = ab.b;\n", (int)ro->ab_dst);
        if (ro->cd_blue_to_alpha && ro->cd_dst) EMIT("        x%d.a = cd.b;\n", (int)ro->cd_dst);
        EMIT("    }\n");
    }

    /* ---- Final combiner ---- */
    EMIT("    float4 res;\n");
    EMIT("    {   /* final combiner */\n");
    EMIT("        x1 = pc.fc0; x2 = pc.fc1;\n");
    {
        /* E and F first, then the special registers, then A..D and G,
         * which can read them. */
        static const char *const fname[7] = { "A", "B", "C", "D", "E", "F", "G" };
        static const int order[7] = { 4, 5, -1, 0, 1, 2, 3 };
        for (i = 0; i < 7; i++) {
            const NV2ACombinerInput *in;
            k = order[i];
            if (k < 0) {
                /* COMPLEMENT_V1 0x40, COMPLEMENT_R0 0x20 (xemu psh_regs.h). */
                EMIT("        float3 fv1 = %ssaturate(x5.rgb);\n",
                     (state->final_flags & 0x40) ? "1.0 - " : "");
                EMIT("        float3 fr0 = %ssaturate(x12.rgb);\n",
                     (state->final_flags & 0x20) ? "1.0 - " : "");
                EMIT("        x14 = float4(%s(fv1 + fr0), 0.0);\n",
                     (state->final_flags & 0x80) ? "saturate" : "");
                EMIT("        x15 = float4(E * F, 0.0);\n");
                continue;
            }
            in = &state->final_input[k];
            input_src(in, 0, src, sizeof src);
            EMIT("        float3 %s = %ssaturate(%s);\n", fname[k],
                 ((int)in->mapping & 1) ? "1.0 - " : "", src);
        }
        input_src(&state->final_input[6], 1, src, sizeof src);
        EMIT("        float G = %ssaturate(%s);\n",
             ((int)state->final_input[6].mapping & 1) ? "1.0 - " : "", src);
    }
    EMIT("        res = float4(saturate(A * B + (1.0 - A) * C + D), G);\n");
    if (state->csc)
        EMIT("        res.rgb = nv2a_csc(res.rgb);\n");
    EMIT("    }\n");
    if (alo)
        EMIT("%s", D3D8_ALO_END);

    /* ---- CLIPPLANE stages: the coordinate's four plane distances ---- */
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if ((int)state->tex_mode[i] == NV2A_TEXMODE_CLIPPLANE)
            EMIT("    if (nv2a_clip_kills(pc.clip_mode[%d], i.t%d)) discard_fragment();\n", i, i);

    /* ---- Alpha test: D3DCMP numbering on 8-bit values ---- */
    EMIT("    if (pc.atest.z != 0u) {\n"
         "        float ref = as_type<float>(pc.atest.x);\n"
         "        uint a = (uint)(saturate(%s) * 255.0 + 0.5), r = (uint)(ref * 255.0 + 0.5);\n"
         "        bool ok = true;\n"
         "        uint f = pc.atest.y;\n"
         "        if      (f == 1u) ok = false;\n"
         "        else if (f == 2u) ok = a <  r;\n"
         "        else if (f == 3u) ok = a == r;\n"
         "        else if (f == 4u) ok = a <= r;\n"
         "        else if (f == 5u) ok = a >  r;\n"
         "        else if (f == 6u) ok = a != r;\n"
         "        else if (f == 7u) ok = a >= r;\n"
         "        if (!ok) discard_fragment();\n"
         "    }\n", alo ? "occ_a" : "res.a");
    if (state->w_depth)
        EMIT("%s", D3D8_MSL_WDEPTH_END);
    else
        EMIT("    return res;\n");
    EMIT("}\n");
    if (alo) {
        char pro[160];
        alo_pro(pro, sizeof pro, (unsigned)state->alpha_lo);
        off = d3d8_combiners_alo_splice(buf, off, bufsize, pro,
                                        "    occ_a = res.a;\n    }\n", s_alo_reps, 0);
    }
    return off;
}

#undef EMIT
