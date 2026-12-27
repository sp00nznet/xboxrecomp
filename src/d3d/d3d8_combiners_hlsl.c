/**
 * NV2A register combiners -> HLSL pixel shader (see d3d8_hlsl.h).
 */

#include "d3d8_hlsl.h"
#include "nv2a_hex_tile.h"
#include <stdio.h>
#include <string.h>

/* ================================================================
 * HLSL Code Generation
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

/* The register a bump or dot stage reads its input stage's texel from: for
 * a stage with signed channels the stock bytes (xr), not their signed
 * remap, since those stages take the bytes as signed themselves. */
#define IN_REG(state, in) (nv2a_signed_on((state), (in)) ? "xr" : "x")

/* The texture shader's dot-product family, as xemu's psh.c: the input
 * texel as a vector by SET_DOT_RGBMAPPING (1 is D3D's (x - 128) / 127, 2
 * GL's, 3 two's complement; 0 and the HILO mappings read it unsigned), and
 * remapCubeTo2D, which a cube-reading mode over a 2D texture samples at. */
static const char s_dot_helpers[] =
    "float3 nv2a_dotmap(float4 c, int m) {\n"
    "    float3 x = c.rgb * 255.0;\n"
    "    if (m == 1) return (x - 128.0) / 127.0;\n"
    "    if (m == 2) return x >= 128.0 ? (x - 255.5) / 127.5 : (x + 0.5) / 127.5;\n"
    "    if (m == 3) return x >= 128.0 ? (x - 256.0) / 127.0 : x / 127.0;\n"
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
        EMIT("        x%d = tex%d.Sample(samp%d, (%s) * tex_scale[%d].xy"
             " + float2(tex_scale[%d].w, tex_oy[%d]));\n", 8 + i, i, i, uv, i, i, i);
    else
        EMIT("        x%d = tex%d.Sample(samp%d, (%s) * tex_scale[%d].xy);\n",
             8 + i, i, i, uv, i);
    return off;
}

/* Stage i's texel at the 3D vector `v`: the cube map, or its 2D stand-in. */
static int emit_dot_cube(const NV2ACombinerState *state, int i, const char *v,
                         char *buf, int bufsize, int off)
{
    char uv[64];
    if (state->tex_cube[i]) {
        EMIT("        x%d = tex%d.Sample(samp%d, %s);\n", 8 + i, i, i, v);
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
        EMIT("    dp%d = dot(i.tc%d.xyz, nv2a_dotmap(%s%d, %d));\n",
             i, i, IN_REG(state, in), 8 + in, state->dot_map[i]);
    if (!nv2a_texmode_samples(m)) {
        EMIT("    x%d = 0;\n", 8 + i);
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
        EMIT("        float3 nrm = float3(dp1, dp2, dot(i.tc3.xyz, nv2a_dotmap(%s%d, %d)));\n",
             IN_REG(state, state->tex_input[3]), 8 + state->tex_input[3], state->dot_map[3]);
        off = emit_dot_cube(state, i, "nrm", buf, bufsize, off);
        break;
    case NV2A_TEXMODE_DOT_RFLCT_SPEC:
        /* the eye vector is the q of stages 1-3, reflected about the normal */
        EMIT("        float3 nrm = float3(dp1, dp2, dp3);\n"
             "        float3 eye = float3(i.tc1.w, i.tc2.w, i.tc3.w);\n"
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
 * and combiners run again, first, log2 n coarser, for the alpha test's
 * alpha (SampleBias over the sampler's MipLODBias; gradients times
 * 2^occ_lo). alo_pro opens that run, s_alo_reps are its rewrites. A
 * 2D-snapped stage's gradients (nv2a_snap_grad, g) are the 1x render's
 * already and stay as they are. */
static const char *const s_alo_reps[] = {
    "ddx(hex_t)", "(ddx(hex_t) * occ_ls)", "ddy(hex_t)", "(ddy(hex_t) * occ_ls)",
    NULL
};

static void alo_pro(char *pro, size_t n, unsigned scale)
{
    snprintf(pro, n,
             "    float occ_a;\n"
             "    {\n"
             "    float occ_lo = log2(%d.0), occ_ls = exp2(occ_lo);\n", scale);
}

/* The alpha_lo variant of the backend's basic fragment shader text. */
int d3d8_alo_basic_hlsl(const char *stock, unsigned scale, char *out, int cap)
{
    char pro[160];
    alo_pro(pro, sizeof pro, scale);
    return d3d8_alo_from_text(stock, "    float4 c = i.oD0;\n", "    if (nv2a_clip_kills(", "saturate(c.a)", "saturate(occ_a)",
                              pro, "    occ_a = c.a;\n    }\n", s_alo_reps, 1, out, cap);
}

int d3d8_combiners_generate_hlsl(const NV2ACombinerState *state,
                                 char *buf, int bufsize)
{
    static const char *const in_name[4] = { "A", "B", "C", "D" };
    char src[32];
    int off = 0;
    int i, s, k;
    unsigned spans = 0;   /* tex_mag: the stages whose repeat span is taken */
    int alo = state->alpha_lo > 1 && !state->tex_mag;   /* as the MSL */

    /* ---- Textures ---- */
    for (i = 0; i < NV2A_MAX_TEXTURES; i++) {
        int m = (int)state->tex_mode[i];
        if (m == NV2A_TEXMODE_NONE || m == NV2A_TEXMODE_PASSTHRU
                || m == NV2A_TEXMODE_CLIPPLANE
                || (NV2A_TEXMODE_DOT_ON(state, i) && !nv2a_texmode_samples(m)))
            continue;
        if (nv2a_depth_stage(state, i)) {
            /* A shadow map: the depth buffer's float view, read through a
             * comparison sampler (the backend's, SET_SHADOW_DEPTH_FUNC). */
            EMIT("Texture2D<float> tex%d : register(t%d);\n", i, i);
            EMIT("SamplerComparisonState samp%d : register(s%d);\n", i, i);
            continue;
        }
        EMIT("%s tex%d : register(t%d);\n",
             m == NV2A_TEXMODE_3D ? "Texture3D" :
             nv2a_texmode_cube_decl(m, state->bump_on && state->tex_cube[i])
                 ? "TextureCube" : "Texture2D", i, i);
        EMIT("SamplerState samp%d : register(s%d);\n", i, i);
    }

    /* ---- Constants: NV2APSConstants ---- */
    EMIT("cbuffer CombinerCB : register(b0) {\n"
         "    float4 c0[8]; float4 c1[8]; float4 fc0; float4 fc1; float4 fog_color;\n"
         "    float alpha_ref; uint alpha_func; uint alpha_test_enable; uint fog_enable;\n"
         "    uint4 alpha_only; float4 tex_scale[4]; uint4 tex_mode;\n"
         "    float4 bump[4]; float4 bumpls[4]; uint4 clip_mode;\n"
         "    float4 tex_oy; float4 occ_sh;\n"
         "};\n");

    /* ---- Input: a prefix of d3d8_vsh.c's VS_OUT ---- */
    EMIT("struct PS_IN {\n"
         "    float4 pos : SV_POSITION;\n"
         "    float4 d0  : COLOR0;\n"
         "    float4 d1  : COLOR1;\n"
         "    float4 tc0 : TEXCOORD0;\n"
         "    float4 tc1 : TEXCOORD1;\n"
         "    float4 tc2 : TEXCOORD2;\n"
         "    float4 tc3 : TEXCOORD3;\n");
    if (state->fog_input || state->w_depth)
        EMIT("    float  fog : FOG;\n");
    /* The W variant reads oZW, so it declares the rest of VS_OUT before it
     * (the stages link by register order). */
    if (state->w_depth)
        EMIT("    float  pts : PSIZE;\n"
             "    float4 b0  : TEXCOORD4;\n"
             "    float4 b1  : TEXCOORD5;\n"
             "    float  zw  : TEXCOORD6;\n");
    EMIT("};\n");
    if (state->w_depth)
        EMIT("%s", D3D8_HLSL_WDEPTH);
    EMIT("%s", s_rc_helpers);
    if (state->csc)
        EMIT("%s", D3D8_HLSL_CSC);
    if (state->tex_mag)
        EMIT("cbuffer TexMag : register(b3) { uint mag_draw; };\n"
             "RWBuffer<uint> mag_buf : register(u7);\n"
             "void mag_put(uint slot, float lod) {\n"
             "    float m = 32.0 - lod;\n"
             "    uint v = 0u, was;\n"
             "    if (m > 0.0 && m < 64.0) v = uint(m * 1024.0);\n"
             "    InterlockedMax(mag_buf[mag_draw * 20u + slot], v, was);\n"
             "}\n"
             /* The repeat span (nv2a_tex_dump.h: NV2A_TEX_SPAN_ONE 64,
              * NV2A_TEX_SPAN_BIAS 2^24, after the draw's 4 LOD slots):
              * the lowest step as a max of 2 * BIAS - q, so every slot is a
              * max and a cleared one is no sample. A far or NaN coordinate
              * fails the test and is not taken. */
             "void mag_span(uint stage, float2 t) {\n"
             "    if (!(abs(t.x) < 262144.0 && abs(t.y) < 262144.0)) return;\n"
             "    uint2 q = uint2(int2(floor(t * 64.0)) + 16777216);\n"
             "    uint o = mag_draw * 20u + 4u + stage * 4u, was;\n"
             "    InterlockedMax(mag_buf[o], q.x + 1u, was);\n"
             "    InterlockedMax(mag_buf[o + 1u], 33554432u - q.x, was);\n"
             "    InterlockedMax(mag_buf[o + 2u], q.y + 1u, was);\n"
             "    InterlockedMax(mag_buf[o + 3u], 33554432u - q.y, was);\n"
             "}\n");
    if (state->hex_tile)
        EMIT("%s", D3D8_HLSL_HEX);
    if (state->rect_snap)
        EMIT("%s", D3D8_HLSL_SNAP_UV);
    if (state->rect_snap && state->snap_2d)
        EMIT("%s", D3D8_HLSL_SNAP_2D);
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if ((int)state->tex_mode[i] == NV2A_TEXMODE_CLIPPLANE) {
            EMIT("%s", D3D8_HLSL_CLIP_KILLS);
            break;
        }
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if (NV2A_TEXMODE_DOT_ON(state, i)) {
            EMIT("%s", s_dot_helpers);
            break;
        }

    if (state->w_depth)
        /* Before anything can discard: the slope's derivatives need the
         * whole quad. */
        EMIT("PS_OUT main(PS_IN i) {\n%s", D3D8_HLSL_WDEPTH_BEGIN);
    else
        EMIT("float4 main(PS_IN i) : SV_Target {\n");
    if (alo)
        EMIT("%s", D3D8_ALO_BEGIN);
    for (k = 0; k < 16; k++)
        EMIT("    float4 x%d = 0;\n", k);
    if (state->tex_mag)
        EMIT("    float mag_lod[4] = { 64.0, 64.0, 64.0, 64.0 };\n"
             "    float2 mag_uv[4] = { (float2)0, (float2)0, (float2)0, (float2)0 };\n");
    if (state->fog_input)
        EMIT("    x3 = float4(fog_color.rgb, saturate(i.fog));\n");
    else
        EMIT("    x3 = fog_color;\n");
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
            EMIT("    x%d = saturate(i.tc%d);\n", 8 + i, i);
            continue;
        }
        if (NV2A_TEXMODE_DOT_ON(state, i)) {
            if ((off = emit_dot_stage(state, i, m, buf, bufsize, off)) < 0)
                return -1;
        } else if (m == NV2A_TEXMODE_3D || m == NV2A_TEXMODE_CUBEMAP) {
            EMIT("    x%d = tex%d.Sample(samp%d, i.tc%d.xyz);\n", 8 + i, i, i, i);
        } else if (state->bump_on && (m == NV2A_TEXMODE_BUMPENVMAP
                                      || m == NV2A_TEXMODE_BUMPENVMAP_LUM)) {
            /* The input stage's blue and green are du and dv as signed
             * bytes: textures arrive as unsigned BGRA8, so the byte is taken
             * back to two's complement and over 128. The NV2A decodes s/128
             * (-1 to 127/128), not xemu's s/127: the nxdk_pgraph_tests
             * Bump_map hardware goldens match /128 and miss with /127. The
             * matrix is bump[] as the slots hold it, 00 01 11 10
             * (nv2a_ps_consts.bump). The offset is added in the
             * coordinate's own units, before tex_scale (texels for a
             * linear-format texture). */
            int in = state->tex_input[i];
            EMIT("    {\n");
            EMIT("        float2 ds = round(%s%d.bg * 255.0);\n", IN_REG(state, in), 8 + in);
            EMIT("        ds = (ds >= 128.0 ? ds - 256.0 : ds) / 128.0;\n");
            EMIT("        ds = float2(dot(ds, bump[%d].xw), dot(ds, bump[%d].yz));\n", i, i);
            if (state->rt_offset)
                EMIT("        x%d = tex%d.Sample(samp%d, (i.tc%d.xy + ds) * tex_scale[%d].xy"
                     " + float2(tex_scale[%d].w, tex_oy[%d]));\n", 8 + i, i, i, i, i, i, i);
            else
                EMIT("        x%d = tex%d.Sample(samp%d, (i.tc%d.xy + ds) * tex_scale[%d].xy);\n",
                     8 + i, i, i, i, i);
            if (m == NV2A_TEXMODE_BUMPENVMAP_LUM)
                /* luminance: the input's unsigned red; it scales the whole
                 * texel, alpha too, as xemu's t = t * lum */
                EMIT("        x%d *= %s%d.r * bumpls[%d].x + bumpls[%d].y;\n",
                     8 + i, IN_REG(state, in), 8 + in, i, i);
            EMIT("    }\n");
        } else if (nv2a_depth_stage(state, i)) {
            /* A shadow-map read, as xemu's psh_append_shadowmap: PROJECT3D
             * clamps the stage's z / w to [0, max_depth] (0xFFFF or
             * 0xFFFFFF, the map's depth units) and tests the texel scaled
             * by max_depth against it; a 2D stage tests the texel against
             * 0. The buffer holds z / zmax, so the same test is made over
             * [0, 1] with the reference divided by the range; the
             * sampler's function already has the sides swapped
             * (nv2a_shadow_func_host). 1 where the compare passes, 0
             * elsewhere, in every channel. */
            EMIT("    {\n");
            EMIT("        float4 tc = i.tc%d;\n", i);
            EMIT("        float2 uv = tc.xy;\n");
            EMIT("        float ref = 0.0;\n");
            EMIT("        if (tex_mode[%d] == 2u) { if (tc.w != 0.0) { uv /= tc.w;"
                 " ref = tc.z / tc.w; } }\n", i);
            EMIT("        else if (tc.w != 0.0 && tc.w != 1.0) uv /= tc.w;\n");
            EMIT("        ref = saturate(ref * (1.0 / %s));\n",
                 state->tex_depth[i] == 24 ? "16777215.0" : "65535.0");
            if (state->rt_offset)
                EMIT("        uv = uv * tex_scale[%d].xy + float2(tex_scale[%d].w, tex_oy[%d]);\n",
                     i, i, i);
            else
                EMIT("        uv *= tex_scale[%d].xy;\n", i);
            EMIT("        x%d = tex%d.SampleCmpLevelZero(samp%d, uv, ref).xxxx;\n", 8 + i, i, i);
            EMIT("    }\n");
        } else {
            /* textures.detile: only a stage declared Texture2D. */
            int hex = state->hex_tile
                      && !nv2a_texmode_cube_decl(m, state->bump_on && state->tex_cube[i]);
            EMIT("    {\n");
            EMIT("        float2 uv = i.tc%d.xy;\n", i);
            if (m == NV2A_TEXMODE_2D)
                /* tex_mode (constant buffer) is the stage's real mode: a
                 * caller that samples other modes as 2D passes them as
                 * NV2A_TEXMODE_2D here, and only true 2D stages divide by q,
                 * as the CPU path's stage_sample does. */
                EMIT("        if (tex_mode[%d] == 1u && i.tc%d.w != 0.0 && i.tc%d.w != 1.0)"
                     " uv /= i.tc%d.w;\n", i, i, i, i);
            /* Before the snap, whose derivatives spike at its steps. */
            if (state->tex_mag) {
                /* The normalised coordinate the sampler wraps: a linear
                 * texture's is in texels until tex_scale. */
                EMIT("        mag_uv[%d] = uv * tex_scale[%d].xy;\n"
                     "        mag_lod[%d] = tex%d.CalculateLevelOfDetailUnclamped(samp%d,"
                     " mag_uv[%d]);\n", i, i, i, i, i, i);
                spans |= 1u << i;
            }
            /* The coordinate nv2a_hex samples and its derivatives, here in
             * uniform flow. The CPU sets tex_detile only where no snap or
             * offset applies (tex_scale .z and .w 0), so it is the one the
             * stock sample reads. */
            if (hex)
                EMIT("        float2 hex_t = uv * tex_scale[%d].xy;\n"
                     "        float2 hex_dx = ddx(hex_t), hex_dy = ddy(hex_t);\n", i);
            if (state->rect_snap && state->snap_2d) {
                /* A 2D-snapped stage (.z < 0) samples with the 1x
                 * gradients, so its mip level and min/mag choice are the
                 * 1x render's (nv2a_snap_grad); the branch is uniform. */
                EMIT("        float4 g = nv2a_snap_grad(uv, tex_scale[%d]) * tex_scale[%d].xyxy;\n",
                     i, i);
                EMIT("        uv = nv2a_snap_uv2d(uv, i.pos.xy - occ_sh.xy, tex_scale[%d]);\n", i);
                if (state->rt_offset)
                    EMIT("        uv = uv * tex_scale[%d].xy"
                         " + float2(tex_scale[%d].w, tex_oy[%d]);\n",
                         i, i, i);
                else
                    EMIT("        uv *= tex_scale[%d].xy;\n", i);
                EMIT("        if (tex_scale[%d].z < 0.0) x%d = tex%d.SampleGrad(samp%d, uv, g.xy, g.zw);\n",
                     i, 8 + i, i, i);
                if (hex)
                    EMIT("        else if (tex_detile[%d] != 0u)"
                         " x%d = nv2a_hex(tex%d, samp%d, hex_t, hex_dx, hex_dy);\n",
                         i, 8 + i, i, i);
                EMIT("        else x%d = tex%d.Sample(samp%d, uv);\n", 8 + i, i, i);
            } else {
                if (state->rect_snap)
                    EMIT("        uv = nv2a_snap_uv(uv, i.pos.xy - occ_sh.xy,"
                         " tex_scale[%d]);\n", i);
                /* A uniform branch, as the snap's on tex_scale.z. */
                if (hex)
                    EMIT("        if (tex_detile[%d] != 0u)"
                         " x%d = nv2a_hex(tex%d, samp%d, hex_t, hex_dx, hex_dy);\n"
                         "        else\n", i, 8 + i, i, i);
                if (state->rt_offset)
                    /* hor+: tex_scale.w moves a centred batch's read into the
                     * guest columns of a padded render target (0 elsewhere). */
                    EMIT("        x%d = tex%d.Sample(samp%d, uv * tex_scale[%d].xy"
                         " + float2(tex_scale[%d].w, tex_oy[%d]));\n", 8 + i, i, i, i, i, i);
                else
                    EMIT("        x%d = tex%d.Sample(samp%d, uv * tex_scale[%d].xy);\n",
                         8 + i, i, i, i);
            }
            EMIT("    }\n");
        }
        /* A dot stage that reads no texture (DOTPRODUCT, DOT_ZW, BRDF,
         * SPEC_CONST) holds 0, not a texel: no format fix-up applies. */
        if (!NV2A_TEXMODE_DOT_ON(state, i) || nv2a_texmode_samples(m))
            EMIT("    if (alpha_only[%d] == 2u) x%d.a = 1.0;\n"
                 "    else if (alpha_only[%d] != 0u) x%d.rgb = 1.0;\n", i, 8 + i, i, 8 + i);
        /* SET_TEXTURE_FILTER's signed channels: the bytes are two's
         * complement, read 2 s / 255 (nv2a_signed_remap). */
        if (nv2a_signed_on(state, i)) {
            char sw[5];
            nv2a_signed_swizzle(state->tex_signed[i], sw);
            EMIT("    float4 xr%d = x%d;\n", 8 + i, 8 + i);
            if (state->tex_signed[i] & NV2A_TEX_SIGNED_BIASED) {
                /* biased up (b ^ 0x80): s = 255 u - 128, linear in u, so a
                 * filtered texel reads the filtered signed value; xr gets
                 * the stock byte back, two's complement */
                EMIT("    xr%d.%s = x%d.%s + (128.0 / 255.0)"
                     " - step(127.5 / 255.0, x%d.%s) * (256.0 / 255.0);\n",
                     8 + i, sw, 8 + i, sw, 8 + i, sw);
                EMIT("    x%d.%s = x%d.%s * 2.0 - (256.0 / 255.0);\n", 8 + i, sw, 8 + i, sw);
            } else {
                EMIT("    x%d.%s = x%d.%s * 2.0 - step(127.5 / 255.0, x%d.%s)"
                     " * (512.0 / 255.0);\n", 8 + i, sw, 8 + i, sw, 8 + i, sw);
            }
        }
    }
    /* Before anything can discard: one 2x2 quad in each 8x8 screen tile.
     * The compiler may sink mag_lod's LOD into this branch, and an LOD (its
     * derivatives) taken where only one pixel of a quad runs reads the
     * others' stale lanes: zero gradients (LOD -32, no figure), or a figure
     * off by the render scale times the texture's width. The quad's four
     * pixels take the branch together, so their derivatives hold. */
    if (state->tex_mag) {
        EMIT("    if ((uint(i.pos.x) & 6u) == 0u && (uint(i.pos.y) & 6u) == 0u) {\n"
             "        mag_put(0u, mag_lod[0]); mag_put(1u, mag_lod[1]);\n"
             "        mag_put(2u, mag_lod[2]); mag_put(3u, mag_lod[3]);\n");
        for (i = 0; i < NV2A_MAX_TEXTURES; i++)
            if (spans & 1u << i)
                EMIT("        mag_span(%du, mag_uv[%d]);\n", i, i);
        EMIT("    }\n");
    }
    EMIT("    x12.a = x8.a;\n");

    /* ---- General combiner stages ---- */
    for (s = 0; s < state->num_stages; s++) {
        const NV2ACombinerStage *st = &state->stages[s];
        const NV2ACombinerOutput *ro = &st->rgb_output, *ao = &st->alpha_output;

        EMIT("    {   /* stage %d */\n", s);
        EMIT("        x1 = c0[%d]; x2 = c1[%d];\n",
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
        EMIT("        float3 ab = %s;\n", ro->ab_dot ? "(float3)dot(A, B)" : "A * B");
        EMIT("        float3 cd = %s;\n", ro->cd_dot ? "(float3)dot(C, D)" : "C * D");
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
    EMIT("        x1 = fc0; x2 = fc1;\n");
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
            EMIT("    if (nv2a_clip_kills(clip_mode[%d], i.tc%d)) discard;\n", i, i);

    /* ---- Alpha test: D3DCMP numbering on 8-bit values ---- */
    EMIT("    if (alpha_test_enable != 0u) {\n"
         "        uint a = (uint)(saturate(%s) * 255.0 + 0.5), r = (uint)(alpha_ref * 255.0 + 0.5);\n"
         "        bool ok = true;\n"
         "        if      (alpha_func == 1u) ok = false;\n"
         "        else if (alpha_func == 2u) ok = a <  r;\n"
         "        else if (alpha_func == 3u) ok = a == r;\n"
         "        else if (alpha_func == 4u) ok = a <= r;\n"
         "        else if (alpha_func == 5u) ok = a >  r;\n"
         "        else if (alpha_func == 6u) ok = a != r;\n"
         "        else if (alpha_func == 7u) ok = a >= r;\n"
         "        if (!ok) discard;\n"
         "    }\n", alo ? "occ_a" : "res.a");
    if (state->w_depth)
        EMIT("%s", D3D8_HLSL_WDEPTH_END);
    else
        EMIT("    return res;\n");
    EMIT("}\n");
    if (alo) {
        char pro[160];
        alo_pro(pro, sizeof pro, (unsigned)state->alpha_lo);
        off = d3d8_combiners_alo_splice(buf, off, bufsize, pro,
                                        "    occ_a = res.a;\n    }\n", s_alo_reps, 1);
    }
    return off;
}

#undef EMIT
