/**
 * HLSL emitters for the NV2A vertex programs (d3d8_vsh_hlsl.c) and register
 * combiners (d3d8_combiners_hlsl.c): parsed state in, shader source text out.
 * String building only, no graphics API, so they build and can be tested on
 * every platform; the D3D11 side (d3d8_vsh.c, d3d8_combiners.c,
 * nv2a_pb_d3d11.c) compiles the text. The reference for any other emitter.
 */

#ifndef XBOXRECOMP_D3D8_HLSL_H
#define XBOXRECOMP_D3D8_HLSL_H

#include "d3d8_vsh_parse.h"
#include "d3d8_combiners_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Generate HLSL vertex shader source from parsed program.
 *
 * @param program   Parsed program
 * @param buf       Output buffer for HLSL source
 * @param bufsize   Size of output buffer
 * @return Number of characters written, or -1 on error
 */
int d3d8_vsh_generate_hlsl(const NV2AVshProgram *program,
                            char *buf, int bufsize);

/**
 * oPos arrives in surface pixels with the clip w in .w (what every NV2A
 * program produces: the hardware has no viewport stage, so the XDK appends
 * one to each program). The generated VS converts it back to clip space
 * for D3D11 with a cbuffer at b2:
 *
 *   cbuffer VSH_Viewport : register(b2) { float4 vp_scale; float4 vp_off; }
 *
 *   ndc.xy = oPos.xy * vp_scale.xy + vp_off.xy
 *   ndc.z  = oPos.z  * vp_scale.z
 *   SV_POSITION = float4(ndc * oPos.w, oPos.w)
 *
 * For a W x H surface with depth range zmax: vp_scale = (2/W, -2/H, 1/zmax),
 * vp_off.xy = (-1, 1) (plus any pixel-centre offset, in NDC); vp_off.zw is
 * the tie shift in guest pixels, subtracted before the NDC map from a w 1
 * coordinate on a pixel centre (nv2a_vp_tie_fill), 0 at stock.
 */
#define NV2A_VSH_HLSL_SCREEN_SPACE 0x1

/** d3d8_vsh_generate_hlsl with NV2A_VSH_HLSL_* flags. */
int d3d8_vsh_generate_hlsl_ex(const NV2AVshProgram *program, unsigned flags,
                               char *buf, int bufsize);

/**
 * SET_CONTROL0 CRYCB_TO_RGB (nv2a_csc_mode, NV2ACombinerState.csc): the
 * final combiner's colour is Y, Cb, Cr in r, g, b (nv2a_tex_decode_yuv_raw)
 * and goes to RGB, BT.601 studio range, as nv2a_csc_crycb on the CPU.
 */
#define D3D8_HLSL_CSC \
    "float3 nv2a_csc(float3 c) {\n" \
    "    float y = 1.164383 * (c.r - 16.0 / 255.0);\n" \
    "    float cb = c.g - 128.0 / 255.0, cr = c.b - 128.0 / 255.0;\n" \
    "    return saturate(float3(y + 1.596027 * cr, y - 0.391762 * cb - 0.812968 * cr,\n" \
    "                           y + 2.017232 * cb));\n" \
    "}\n"

/**
 * Guest-rate sampling of a unity rect-texture stage at render scale N > 1
 * (tex_scale[n].z = N, nv2a_uv_snap). uv is the stage's coordinate in
 * texels, pos the host pixel centre (SV_POSITION.xy). When the mapping is
 * screen-aligned and one texel per guest pixel on both axes, uv moves to
 * where the 1x render sampled the guest pixel this host pixel belongs to:
 * the N x N block's centre, by affine extrapolation along the derivatives.
 * Host-rate samples between two texel centres would otherwise blend in the
 * padding texel past a rect texture's picture (a coloured line on the
 * right and bottom edges at scale 2). The derivatives come first: they
 * need uniform control flow. At .z <= 0 uv comes back as it is. The stock
 * text: render.snap_2d's shaders take D3D8_HLSL_SNAP_2D on top of it.
 */
#define D3D8_HLSL_SNAP_UV \
    "float2 nv2a_snap_uv(float2 uv, float2 pos, float4 ts) {\n" \
    "    float2 dx = ddx(uv), dy = ddy(uv);\n" \
    "    float n = ts.z, eps = 1.0 / 64.0;\n" \
    "    if (n > 1.0 && abs(dx.y) <= eps && abs(dy.x) <= eps\n" \
    "            && abs(abs(dx.x) * n - 1.0) <= eps && abs(abs(dy.y) * n - 1.0) <= eps) {\n" \
    "        float2 d = (floor(pos / n) + 0.5) * n - pos;\n" \
    "        uv += dx * d.x + dy * d.y;\n" \
    "    }\n" \
    "    return uv;\n" \
    "}\n"

/**
 * render.snap_2d's sampling (nv2a_snap_2d_on), for the shaders built only
 * while it is on, so the stock ones keep D3D8_HLSL_SNAP_UV's text alone
 * (a stock pixel shader that grew the gradients and a SampleGrad
 * branch moved JSRF's D3D11 loading flips). |tex_scale[n].z| = N:
 *   .z = N (any batch, linear formats): nv2a_snap_uv's unity blit.
 *   .z = -N (a centred 2D batch, nv2a_snap_flat2d): any axis-aligned
 *   mapping, magnified, minified or with a constant u or v (0..1 for a
 *   swizzled format); the batch's affine mapping makes the quad's
 *   derivatives the whole primitive's. Through WRAP a host-rate sample
 *   would blend in a tile's far edge.
 * nv2a_snap_uv2d moves uv as nv2a_snap_uv does where nv2a_snap_ok holds.
 * nv2a_snap_grad gives a .z = -N stage its sampling gradients (ddx, ddy
 * as xy, zw): the 1x derivatives (N times the host ones) where the snap
 * applies, the host ones elsewhere. A snapped uv is constant over each
 * N x N block, so its own derivatives are 0 inside a quad (N = 2) or jump
 * between 0 and N times the 1x ones (N = 3): an implicit-gradient sample
 * would read mip 0 with the mag filter where the 1x render read mip k
 * with the min filter, or switch LOD from quad to quad. The .z = N blits
 * are unity at 1x (LOD 0, the mag filter either way) and keep the
 * implicit sample.
 */
#define D3D8_HLSL_SNAP_2D \
    "bool nv2a_snap_ok(float2 dx, float2 dy, float4 ts) {\n" \
    "    float n = abs(ts.z), eps = 1.0 / 64.0;\n" \
    "    return n > 1.0 && (ts.z < 0.0\n" \
    "        ? abs(dx.y) <= abs(dx.x) * eps && abs(dy.x) <= abs(dy.y) * eps\n" \
    "        : abs(dx.y) <= eps && abs(dy.x) <= eps\n" \
    "          && abs(abs(dx.x) * n - 1.0) <= eps && abs(abs(dy.y) * n - 1.0) <= eps);\n" \
    "}\n" \
    "float2 nv2a_snap_uv2d(float2 uv, float2 pos, float4 ts) {\n" \
    "    float2 dx = ddx(uv), dy = ddy(uv);\n" \
    "    if (nv2a_snap_ok(dx, dy, ts)) {\n" \
    "        float n = abs(ts.z);\n" \
    "        float2 d = (floor(pos / n) + 0.5) * n - pos;\n" \
    "        uv += dx * d.x + dy * d.y;\n" \
    "    }\n" \
    "    return uv;\n" \
    "}\n" \
    "float4 nv2a_snap_grad(float2 uv, float4 ts) {\n" \
    "    float2 dx = ddx(uv), dy = ddy(uv);\n" \
    "    return float4(dx, dy) * (nv2a_snap_ok(dx, dy, ts) ? abs(ts.z) : 1.0);\n" \
    "}\n"

/**
 * The combiners' W variant (NV2ACombinerState.w_depth), as D3D8_MSL_WDEPTH
 * and its BEGIN / END in d3d8_msl.h: xemu's Z_PERSPECTIVE depth from the
 * clip w (oZW), with polygon offset and the clip range, written as w / zmax.
 * The constants are struct nv2a_wdepth_consts at b1. NaN by its bits, as
 * vkd3d's compiler has no isnan (the vertex fog's test does the same).
 */
#define D3D8_HLSL_WDEPTH \
    "cbuffer WDepthCB : register(b1) { float4 wd0; float4 wd1; };\n" \
    "struct PS_OUT { float4 c : SV_Target; float d : SV_Depth; };\n"

#define D3D8_HLSL_WDEPTH_BEGIN \
    "    float zv = i.zw;\n" \
    "    float zs = max(abs(ddx(i.zw)), abs(ddy(i.zw)));\n" \
    "    if (zv > 0.0) zv += wd0.x + wd0.y * zs;\n" \
    "    else zv = asfloat(0x7F7FFFFFu);\n" \
    "    if ((asuint(zv) & 0x7FFFFFFFu) > 0x7F800000u) zv = asfloat(0x7F7FFFFFu);\n" \
    "    bool wkill = wd1.y != 0.0 && (zv < wd0.z || wd0.w < zv);\n" \
    "    zv = clamp(zv, wd0.z, wd0.w);\n"

#define D3D8_HLSL_WDEPTH_END \
    "    if (wkill) discard;\n" \
    "    PS_OUT o;\n" \
    "    o.c = res;\n" \
    "    o.d = saturate(zv * wd1.x);\n" \
    "    return o;\n"

/**
 * nv2a_clip_kills(cm, t): whether a CLIPPLANE (texture-shader mode 5) stage
 * kills the pixel. cm is the stage's nv2a_ps_consts.clip_mode, 0x10 | its
 * nibble of SET_SHADER_CLIP_PLANE_MODE (0 when the stage is not CLIPPLANE),
 * and t its interpolated coordinate, not divided by q: component j is a
 * user clip-plane distance, and the pixel dies at t[j] >= 0 when bit j is
 * set, at t[j] < 0 when it is clear (xemu psh.c; the CPU path's
 * stage_clip_kills). The callers discard at the end, beside the alpha
 * test, so every derivative before it sees the whole quad. The vector
 * ternary is FXC's (D3DCompile); DXC with HLSL 2021 needs select() there.
 */
#define D3D8_HLSL_CLIP_KILLS \
    "bool nv2a_clip_kills(uint cm, float4 t) {\n" \
    "    bool4 ge = ((uint4(cm, cm, cm, cm) >> uint4(0u, 1u, 2u, 3u)) & 1u) != 0u;\n" \
    "    return (cm & 16u) != 0u && any(ge ? t >= 0.0 : t < 0.0);\n" \
    "}\n"

/**
 * Generate HLSL pixel shader source from combiner state.
 *
 * The shader evaluates the combiners the way nv2a_combiner.c's evaluator does
 * on the CPU, operation for operation. Its input struct matches the vertex
 * shader output of d3d8_vsh_hlsl.c (SV_POSITION, COLOR0, COLOR1, TEXCOORD0-3);
 * its constants are NV2APSConstants at b0; stage n samples tN with sN.
 * With state->rect_snap, 2D stages go through D3D8_HLSL_SNAP_UV.
 *
 * @param state   The combiner configuration
 * @param buf     Output buffer for HLSL source
 * @param bufsize Size of output buffer in bytes
 * @return        Number of characters written (excluding null terminator),
 *                or -1 on error
 */
int d3d8_combiners_generate_hlsl(const NV2ACombinerState *state,
                                 char *buf, int bufsize);

/**
 * occ_grid's alpha_lo variant (NV2ACombinerState.alpha_lo) of the basic pixel shader:
 * stock, the whole text the backend compiles; its alpha test then reads the
 * stage 0 sample taken log2 scale coarser. Writes out (cap bytes); returns
 * the length, or -1.
 */
int d3d8_alo_basic_hlsl(const char *stock, unsigned scale, char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_D3D8_HLSL_H */
