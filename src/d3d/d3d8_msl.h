/**
 * MSL (Metal Shading Language) emitters for NV2A vertex programs
 * (d3d8_vsh_msl.c) and register combiners (d3d8_combiners_msl.c). They are the
 * Metal counterparts of d3d8_hlsl.h, statement for statement: the same parsed
 * state goes in (d3d8_vsh_parse.h, d3d8_combiners_parse.h) and shader source
 * text comes out. They build strings only and use no graphics API, so they
 * build and can be tested on every host. The Metal backend
 * (nv2a_pb_metal.m) compiles the text at runtime with fast math off.
 *
 * The interface between the stages is D3D8_MSL_VOUT: the vertex function
 * returns it and every fragment function takes it as [[stage_in]]. The
 * members carry [[user(...)]] names, so a vertex function and a fragment
 * function from different libraries still link.
 */

#ifndef XBOXRECOMP_D3D8_MSL_H
#define XBOXRECOMP_D3D8_MSL_H

#include "d3d8_vsh_parse.h"
#include "d3d8_combiners_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The vertex-to-fragment struct, as MSL source. */
#define D3D8_MSL_VOUT \
    "struct VOut {\n" \
    D3D8_MSL_VOUT_MEMBERS \
    "};\n"

/** VOut with zw, the clip w for a W-buffered batch's fragment depth
 * (nv2a_w_depth_on): what vs_main returns and the combiners' W variant
 * takes. A fragment function without it links all the same (by name). */
#define D3D8_MSL_VOUT_W \
    "struct VOut {\n" \
    D3D8_MSL_VOUT_MEMBERS \
    "    float  zw  [[user(zw)]];\n" \
    "};\n"

/* The combiners' W variant (NV2ACombinerState.w_depth): its constants
 * (struct nv2a_wdepth_consts: w0 = bias, factor x render scale, clip min,
 * clip max; w1 = 1/zmax, cull) and its output, colour and depth. */
#define D3D8_MSL_WDEPTH \
    "struct WDepth { float4 w0; float4 w1; };\n" \
    "struct FOut { float4 c [[color(0)]]; float d [[depth(any)]]; };\n"

/* xemu's psh.c for Z_PERSPECTIVE: the depth is the perspective-correct w,
 * plus polygon offset (the slope per guest pixel: the host's times the
 * render scale, folded into w0.y); w <= 0 or NaN goes to the float max.
 * Outside [clip min, clip max] it is culled (ZCLAMP_EN cull) or clamped.
 * NaN by its bits, as fast math may fold isnan away (d3d8_vsh_hlsl.c's fog
 * does the same). BEGIN runs first, in uniform control flow for dfdx/dfdy;
 * END kills, then
 * writes depth as w / zmax, the target's z / zmax units. */
#define D3D8_MSL_WDEPTH_BEGIN \
    "    float zv = i.zw;\n" \
    "    float zs = max(abs(dfdx(i.zw)), abs(dfdy(i.zw)));\n" \
    "    if (zv > 0.0) zv += wd.w0.x + wd.w0.y * zs;\n" \
    "    else zv = as_type<float>(0x7F7FFFFFu);\n" \
    "    if ((as_type<uint>(zv) & 0x7FFFFFFFu) > 0x7F800000u) zv = as_type<float>(0x7F7FFFFFu);\n" \
    "    bool wkill = wd.w1.y != 0.0 && (zv < wd.w0.z || wd.w0.w < zv);\n" \
    "    zv = clamp(zv, wd.w0.z, wd.w0.w);\n"

#define D3D8_MSL_WDEPTH_END \
    "    if (wkill) discard_fragment();\n" \
    "    FOut o;\n" \
    "    o.c = res;\n" \
    "    o.d = saturate(zv * wd.w1.x);\n" \
    "    return o;\n"

#define D3D8_MSL_VOUT_MEMBERS \
    "    float4 pos [[position]];\n" \
    "    float4 d0  [[user(d0)]];\n" \
    "    float4 d1  [[user(d1)]];\n" \
    "    float4 t0  [[user(t0)]];\n" \
    "    float4 t1  [[user(t1)]];\n" \
    "    float4 t2  [[user(t2)]];\n" \
    "    float4 t3  [[user(t3)]];\n" \
    "    float  fog [[user(fog)]];\n" \
    "    float  psize [[point_size]];\n"

/** The fragment constants: struct nv2a_ps_consts (nv2a_backend_common.h)
 * declared in float4/uint4 only, then Metal's own tex_bias (stage k's mip
 * LOD bias, passed to sample() as bias()). atest is (alpha_ref as float
 * bits, alpha_func, alpha_test_enable, fog_enable). */
#define D3D8_MSL_PSCONSTS \
    "struct PsConsts {\n" \
    "    float4 c0[8]; float4 c1[8]; float4 fc0; float4 fc1; float4 fog_color;\n" \
    "    uint4 atest; uint4 alpha_only; float4 tex_scale[4]; uint4 tex_mode;\n" \
    "    float4 bump[4]; float4 bumpls[4]; uint4 clip_mode;\n" \
    "    float4 tex_oy; float4 occ_sh;\n" \
    "    float4 tex_bias;\n" \
    "};\n"

/** D3D8_HLSL_CLIP_KILLS (d3d8_hlsl.h) in MSL. */
#define D3D8_MSL_CLIP_KILLS \
    "bool nv2a_clip_kills(uint cm, float4 t) {\n" \
    "    bool4 ge = ((uint4(cm) >> uint4(0u, 1u, 2u, 3u)) & 1u) != 0u;\n" \
    "    return (cm & 16u) != 0u && any(select(t < 0.0, t >= 0.0, ge));\n" \
    "}\n"

/** D3D8_HLSL_CSC (d3d8_hlsl.h) in MSL: the same text. */
#define D3D8_MSL_CSC \
    "float3 nv2a_csc(float3 c) {\n" \
    "    float y = 1.164383 * (c.r - 16.0 / 255.0);\n" \
    "    float cb = c.g - 128.0 / 255.0, cr = c.b - 128.0 / 255.0;\n" \
    "    return saturate(float3(y + 1.596027 * cr, y - 0.391762 * cb - 0.812968 * cr,\n" \
    "                           y + 2.017232 * cb));\n" \
    "}\n"

/** D3D8_HLSL_SNAP_UV (d3d8_hlsl.h) in MSL; pos is [[position]].xy. */
#define D3D8_MSL_SNAP_UV \
    "float2 nv2a_snap_uv(float2 uv, float2 pos, float4 ts) {\n" \
    "    float2 dx = dfdx(uv), dy = dfdy(uv);\n" \
    "    float n = ts.z, eps = 1.0 / 64.0;\n" \
    "    if (n > 1.0 && abs(dx.y) <= eps && abs(dy.x) <= eps\n" \
    "            && abs(abs(dx.x) * n - 1.0) <= eps && abs(abs(dy.y) * n - 1.0) <= eps) {\n" \
    "        float2 d = (floor(pos / n) + 0.5) * n - pos;\n" \
    "        uv += dx * d.x + dy * d.y;\n" \
    "    }\n" \
    "    return uv;\n" \
    "}\n"

/** D3D8_HLSL_SNAP_2D (d3d8_hlsl.h) in MSL; pos is [[position]].xy. */
#define D3D8_MSL_SNAP_2D \
    "bool nv2a_snap_ok(float2 dx, float2 dy, float4 ts) {\n" \
    "    float n = abs(ts.z), eps = 1.0 / 64.0;\n" \
    "    return n > 1.0 && (ts.z < 0.0\n" \
    "        ? abs(dx.y) <= abs(dx.x) * eps && abs(dy.x) <= abs(dy.y) * eps\n" \
    "        : abs(dx.y) <= eps && abs(dy.x) <= eps\n" \
    "          && abs(abs(dx.x) * n - 1.0) <= eps && abs(abs(dy.y) * n - 1.0) <= eps);\n" \
    "}\n" \
    "float2 nv2a_snap_uv2d(float2 uv, float2 pos, float4 ts) {\n" \
    "    float2 dx = dfdx(uv), dy = dfdy(uv);\n" \
    "    if (nv2a_snap_ok(dx, dy, ts)) {\n" \
    "        float n = abs(ts.z);\n" \
    "        float2 d = (floor(pos / n) + 0.5) * n - pos;\n" \
    "        uv += dx * d.x + dy * d.y;\n" \
    "    }\n" \
    "    return uv;\n" \
    "}\n" \
    "float4 nv2a_snap_grad(float2 uv, float4 ts) {\n" \
    "    float2 dx = dfdx(uv), dy = dfdy(uv);\n" \
    "    return float4(dx, dy) * (nv2a_snap_ok(dx, dy, ts) ? abs(ts.z) : 1.0);\n" \
    "}\n"

/**
 * The vertex function `vs_main`:
 *
 *   vertex VOut vs_main(uint vid [[vertex_id]],
 *                       const device float4 *vb [[buffer(0)]],
 *                       constant float4 *c [[buffer(1)]],      c[192]
 *                       constant VpConsts &vp [[buffer(2)]])   nv2a_vp_consts
 *
 * vb holds, for each vertex, one float4 per input the program reads
 * (program->inputs_read), in ascending register order. Vertex vid's vN is
 * at vb[vid * popcount(inputs_read) + (the number of inputs below N)].
 *
 * With D3D8_MSL_SCREEN_SPACE, the function maps oPos from surface pixels to
 * clip space, and applies fog and specular, as NV2A_VSH_HLSL_SCREEN_SPACE
 * does (see d3d8_hlsl.h; vp_off.zw is the tie shift, nv2a_vp_tie_fill).
 * VpConsts is vp_scale, vp_off, fog_param, then uint4 fog_ctl and uint4
 * spec_ctl (z: depth test off, so no far-plane clip).
 */
#define D3D8_MSL_SCREEN_SPACE 0x1

int d3d8_vsh_generate_msl(const NV2AVshProgram *program, unsigned flags,
                          char *buf, int bufsize);

/**
 * The fragment function `fs_main`. It evaluates the combiners as
 * d3d8_combiners_generate_hlsl does, then runs the alpha test:
 *
 *   fragment float4 fs_main(VOut i [[stage_in]],
 *                           constant PsConsts &pc [[buffer(0)]],
 *                           texture2d<float> tex0 [[texture(0)]], sampler samp0 [[sampler(0)]],
 *                           ...one pair for each stage the state samples)
 *
 * A 3D stage gets texture3d and a cube-map stage texturecube. With
 * state->rect_snap, 2D stages go through D3D8_MSL_SNAP_UV.
 */
int d3d8_combiners_generate_msl(const NV2ACombinerState *state,
                                char *buf, int bufsize);

/**
 * occ_grid's alpha_lo variant (NV2ACombinerState.alpha_lo) of fs_basic:
 * stock, the whole text the backend compiles; its alpha test then reads the
 * stage 0 sample taken log2 scale coarser. Writes out (cap bytes); returns
 * the length, or -1.
 */
int d3d8_alo_basic_msl(const char *stock, unsigned scale, char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_D3D8_MSL_H */
