/**
 * GLSL ES emitters for NV2A vertex programs (d3d8_vsh_glsl.c) and register
 * combiners (d3d8_combiners_glsl.c), statement for statement d3d8_msl.h and
 * its emitters (gles-backend design D7). The same parsed state goes in
 * (d3d8_vsh_parse.h, d3d8_combiners_parse.h) and GLSL ES 3.00 text comes
 * out. They build strings only and use no graphics API, so they build and
 * can be tested on every host; the GLES backend compiles the text at run
 * time.
 *
 * Every stage opens with D3D8_GLSL_PROLOGUE: `#version 300 es` (the
 * backend's GLES 3.0 floor, D2) and highp for floats, ints and every sampler
 * type. Mali's mediump is real fp16 and would move pixels.
 *
 * The program interface (what the backend binds; GLES 3.0 has no
 * layout(binding), so blocks and samplers are bound by name):
 *   - vertex inputs: `layout(location = N) in vec4 vN` for each register N
 *     the program reads; the backend's interleaved float4 attributes;
 *   - uniform blocks, std140, each the shared C struct as it is:
 *     `VshC` (c[192]), `VpConsts` (vp: nv2a_vp_consts), `PsConsts` (pc:
 *     nv2a_ps_consts then tex_bias, as Metal's), `WDepth` (wd:
 *     nv2a_wdepth_consts);
 *   - samplers tex0..tex3 on units 0..3;
 *   - varyings D3D8_GLSL_VARYINGS, the same in every program, so any vertex
 *     text links with any fragment text;
 *   - fragment output o_c at location 0, written .bgra: targets are RGBA8
 *     storage holding the guest's BGRA bytes (D4).
 *
 * Targets are drawn upside down (D5): the vertex epilogue negates clip y,
 * so FBO row 0 is guest row 0 and gl_FragCoord.y counts guest rows, as
 * Metal's [[position]] does; dFdy keeps Metal's sign.
 */

#ifndef XBOXRECOMP_D3D8_GLSL_H
#define XBOXRECOMP_D3D8_GLSL_H

#include "d3d8_vsh_parse.h"
#include "d3d8_combiners_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

#define D3D8_GLSL_VERSION "#version 300 es\n"

/* Clip-space z (D6): with EXT_clip_control the backend sets
 * glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE) and the text defines
 * NV2A_GLSL_CLIP01, so the epilogue leaves Metal's [0, 1] z alone; without
 * it (the phone) z' = 2z - w. A compile-time define, so it is part of the
 * text and of the program cache's key. */
#define D3D8_GLSL_DEF_CLIP01 "#define NV2A_GLSL_CLIP01 1\n"

#define D3D8_GLSL_PRECISION \
    "precision highp float;\n" \
    "precision highp int;\n" \
    "precision highp sampler2D;\n" \
    "precision highp sampler3D;\n" \
    "precision highp samplerCube;\n" \
    "precision highp sampler2DShadow;\n"

/** The prologue of a stage; DEFS is "" or D3D8_GLSL_DEF_CLIP01. */
#define D3D8_GLSL_PROLOGUE(DEFS) D3D8_GLSL_VERSION DEFS D3D8_GLSL_PRECISION

/** The vertex-to-fragment varyings, as QUAL ("out" or "in"): D3D8_MSL_VOUT's
 * members with their [[user()]] names, and zw, which every vertex text
 * writes and only the W variant reads. */
#define D3D8_GLSL_VARYINGS(QUAL) \
    QUAL " vec4 v_d0;\n" \
    QUAL " vec4 v_d1;\n" \
    QUAL " vec4 v_t0;\n" \
    QUAL " vec4 v_t1;\n" \
    QUAL " vec4 v_t2;\n" \
    QUAL " vec4 v_t3;\n" \
    QUAL " float v_fog;\n" \
    QUAL " float v_zw;\n"

/** The VOut struct the bodies read (i.*) and write (o.*), as Metal's: a
 * vertex text copies o into the varyings, a fragment text fills i from
 * them and gl_FragCoord. */
#define D3D8_GLSL_VOUT \
    "struct VOut {\n" \
    "    vec4 pos; vec4 d0; vec4 d1; vec4 t0; vec4 t1; vec4 t2; vec4 t3;\n" \
    "    float fog; float zw; float psize;\n" \
    "};\n"

/** The fragment side: fills i. pos is the pixel centre, rows counted from
 * guest row 0 (D5), as Metal's [[position]]. */
#define D3D8_GLSL_VIN \
    "    VOut i;\n" \
    "    i.pos = gl_FragCoord;\n" \
    "    i.d0 = v_d0; i.d1 = v_d1;\n" \
    "    i.t0 = v_t0; i.t1 = v_t1; i.t2 = v_t2; i.t3 = v_t3;\n" \
    "    i.fog = v_fog; i.zw = v_zw; i.psize = 0.0;\n"

/** The vertex side's last statements: o into the varyings, then the clip
 * epilogue (D5, D6): z' = 2z - w unless NV2A_GLSL_CLIP01, and y negated so
 * the target is drawn upside down. */
#define D3D8_GLSL_VOUT_END \
    "    gl_Position = o.pos;\n" \
    "    v_d0 = o.d0; v_d1 = o.d1;\n" \
    "    v_t0 = o.t0; v_t1 = o.t1; v_t2 = o.t2; v_t3 = o.t3;\n" \
    "    v_fog = o.fog; v_zw = o.zw;\n" \
    "    gl_PointSize = o.psize;\n" \
    "#ifndef NV2A_GLSL_CLIP01\n" \
    "    gl_Position.z = 2.0 * gl_Position.z - gl_Position.w;\n" \
    "#endif\n" \
    "    gl_Position.y = -gl_Position.y;\n"

/** The fragment constants: D3D8_MSL_PSCONSTS as a std140 block. */
#define D3D8_GLSL_PSCONSTS \
    "layout(std140) uniform PsConsts {\n" \
    "    vec4 c0[8]; vec4 c1[8]; vec4 fc0; vec4 fc1; vec4 fog_color;\n" \
    "    uvec4 atest; uvec4 alpha_only; vec4 tex_scale[4]; uvec4 tex_mode;\n" \
    "    vec4 bump[4]; vec4 bumpls[4]; uvec4 clip_mode;\n" \
    "    vec4 tex_oy; vec4 occ_sh;\n" \
    "    vec4 tex_bias;\n" \
    "} pc;\n"

/** The fragment output: o_c, the colour as .bgra (D4). */
#define D3D8_GLSL_FOUT "layout(location = 0) out vec4 o_c;\n"

/* D3D8_MSL_WDEPTH: the W variant's constants; its depth is gl_FragDepth. */
#define D3D8_GLSL_WDEPTH \
    "layout(std140) uniform WDepth { vec4 w0; vec4 w1; } wd;\n"

/* D3D8_MSL_WDEPTH_BEGIN, NaN and the float max by their bits. */
#define D3D8_GLSL_WDEPTH_BEGIN \
    "    float zv = i.zw;\n" \
    "    float zs = max(abs(dFdx(i.zw)), abs(dFdy(i.zw)));\n" \
    "    if (zv > 0.0) zv += wd.w0.x + wd.w0.y * zs;\n" \
    "    else zv = uintBitsToFloat(0x7F7FFFFFu);\n" \
    "    if ((floatBitsToUint(zv) & 0x7FFFFFFFu) > 0x7F800000u) zv = uintBitsToFloat(0x7F7FFFFFu);\n" \
    "    bool wkill = wd.w1.y != 0.0 && (zv < wd.w0.z || wd.w0.w < zv);\n" \
    "    zv = clamp(zv, wd.w0.z, wd.w0.w);\n"

#define D3D8_GLSL_WDEPTH_END \
    "    if (wkill) discard;\n" \
    "    o_c = res.bgra;\n" \
    "    gl_FragDepth = clamp(zv * wd.w1.x, 0.0, 1.0);\n"

/** D3D8_MSL_CLIP_KILLS. GLSL ES 3.00 has no mix() over bools, so the
 * select goes through float. */
#define D3D8_GLSL_CLIP_KILLS \
    "bool nv2a_clip_kills(uint cm, vec4 t) {\n" \
    "    bvec4 ge = notEqual((uvec4(cm) >> uvec4(0u, 1u, 2u, 3u)) & 1u, uvec4(0u));\n" \
    "    return (cm & 16u) != 0u && any(notEqual(mix(vec4(lessThan(t, vec4(0.0))),\n" \
    "                                                vec4(greaterThanEqual(t, vec4(0.0))), ge),\n" \
    "                                            vec4(0.0)));\n" \
    "}\n"

/** D3D8_MSL_CSC. */
#define D3D8_GLSL_CSC \
    "vec3 nv2a_csc(vec3 c) {\n" \
    "    float y = 1.164383 * (c.r - 16.0 / 255.0);\n" \
    "    float cb = c.g - 128.0 / 255.0, cr = c.b - 128.0 / 255.0;\n" \
    "    return clamp(vec3(y + 1.596027 * cr, y - 0.391762 * cb - 0.812968 * cr,\n" \
    "                      y + 2.017232 * cb), 0.0, 1.0);\n" \
    "}\n"

/** D3D8_MSL_SNAP_UV; pos is gl_FragCoord.xy. */
#define D3D8_GLSL_SNAP_UV \
    "vec2 nv2a_snap_uv(vec2 uv, vec2 pos, vec4 ts) {\n" \
    "    vec2 dx = dFdx(uv), dy = dFdy(uv);\n" \
    "    float n = ts.z, eps = 1.0 / 64.0;\n" \
    "    if (n > 1.0 && abs(dx.y) <= eps && abs(dy.x) <= eps\n" \
    "            && abs(abs(dx.x) * n - 1.0) <= eps && abs(abs(dy.y) * n - 1.0) <= eps) {\n" \
    "        vec2 d = (floor(pos / n) + 0.5) * n - pos;\n" \
    "        uv += dx * d.x + dy * d.y;\n" \
    "    }\n" \
    "    return uv;\n" \
    "}\n"

/** D3D8_MSL_SNAP_2D. */
#define D3D8_GLSL_SNAP_2D \
    "bool nv2a_snap_ok(vec2 dx, vec2 dy, vec4 ts) {\n" \
    "    float n = abs(ts.z), eps = 1.0 / 64.0;\n" \
    "    return n > 1.0 && (ts.z < 0.0\n" \
    "        ? abs(dx.y) <= abs(dx.x) * eps && abs(dy.x) <= abs(dy.y) * eps\n" \
    "        : abs(dx.y) <= eps && abs(dy.x) <= eps\n" \
    "          && abs(abs(dx.x) * n - 1.0) <= eps && abs(abs(dy.y) * n - 1.0) <= eps);\n" \
    "}\n" \
    "vec2 nv2a_snap_uv2d(vec2 uv, vec2 pos, vec4 ts) {\n" \
    "    vec2 dx = dFdx(uv), dy = dFdy(uv);\n" \
    "    if (nv2a_snap_ok(dx, dy, ts)) {\n" \
    "        float n = abs(ts.z);\n" \
    "        vec2 d = (floor(pos / n) + 0.5) * n - pos;\n" \
    "        uv += dx * d.x + dy * d.y;\n" \
    "    }\n" \
    "    return uv;\n" \
    "}\n" \
    "vec4 nv2a_snap_grad(vec2 uv, vec4 ts) {\n" \
    "    vec2 dx = dFdx(uv), dy = dFdy(uv);\n" \
    "    return vec4(dx, dy) * (nv2a_snap_ok(dx, dy, ts) ? abs(ts.z) : 1.0);\n" \
    "}\n"

/**
 * The vertex text: d3d8_vsh_generate_msl's vs_main as main(), its inputs
 * the attributes above, c[] the VshC block (relative indices clamped to
 * [0, 191]: an out-of-range block index is undefined in GLSL).
 * D3D8_GLSL_SCREEN_SPACE is D3D8_MSL_SCREEN_SPACE; D3D8_GLSL_CLIP01 puts
 * D3D8_GLSL_DEF_CLIP01 in the prologue. D3D8_GLSL_VIN_SWZ adds `uvec4
 * vin_swz` after VpConsts' nv2a_vp_consts and reads input N as .zyxw where
 * bit N of vin_swz.x is set: a D3DCOLOR fetched as its B,G,R,A bytes
 * (NV2A_VFMT_BGRA8N), so the CPU does not swizzle the stream.
 */
#define D3D8_GLSL_SCREEN_SPACE 0x1
#define D3D8_GLSL_CLIP01       0x2
#define D3D8_GLSL_VIN_SWZ      0x4

int d3d8_vsh_generate_glsl(const NV2AVshProgram *program, unsigned flags,
                           char *buf, int bufsize);

/**
 * The fragment text: d3d8_combiners_generate_msl's fs_main as main().
 * Stage n samples texN: sampler2D, sampler3D, samplerCube, or
 * sampler2DShadow for a shadow-map stage (nv2a_depth_stage); the LOD bias is
 * texture()'s bias argument (pc.tex_bias), as Metal's bias().
 *
 * `discard` is emitted only where the program can kill: a CLIPPLANE stage,
 * the W variant's cull, and the alpha test only with D3D8_GLSL_ALPHA_TEST
 * (the backend's key carries SET_ALPHA_TEST_ENABLE). A program without them
 * keeps Mali's early ZS and Forward Pixel Kill.
 *
 * Not on GLES yet (P6; the backend logs "ignored on gles"): hex_tile
 * (textures.detile) and tex_mag (RECOMP_TRACE=tex_mag, which needs SSBO
 * atomics and an LOD query GLSL ES lacks). A state asking for either gets
 * -1, so a backend that forgot to clear them fails loudly.
 */
#define D3D8_GLSL_ALPHA_TEST 0x1

int d3d8_combiners_generate_glsl(const NV2ACombinerState *state, unsigned flags,
                                 char *buf, int bufsize);

/**
 * occ_grid's alpha_lo variant (NV2ACombinerState.alpha_lo) of the basic fragment shader:
 * stock, the whole text the backend compiles; its alpha test then reads the
 * stage 0 sample taken log2 scale coarser. Writes out (cap bytes); returns
 * the length, or -1.
 */
int d3d8_alo_basic_glsl(const char *stock, unsigned scale, char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_D3D8_GLSL_H */
