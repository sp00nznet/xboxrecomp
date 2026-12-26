/* nv2a_basic_glsl.h - the GLES backend's basic shaders as GLSL ES text,
 * statement for statement nv2a_basic_msl.h: vs_pass, fs_basic (batches
 * without register combiners), render.snap_2d's fs_basic_snap, and the
 * clears. In a header so that tests/d3d8_glsl_split locks the texts with
 * checksums and the GLSL corpus compiles them.
 *
 * GLSL links one vertex and one fragment text per program, so each is its
 * own text. The interface is d3d8_glsl.h's: the same varyings, PsConsts and
 * tex0, so vs_pass links with a combiner text and a program's vertex text
 * with fs_basic. DEFS is "" or D3D8_GLSL_DEF_CLIP01 (design D6).
 *
 * fs_basic comes with and without its kills (a CLIPPLANE stage 0 and the
 * alpha test): the backend picks the KILL text only for a batch whose stage
 * 0 is CLIPPLANE or whose alpha test is on, so every other basic batch keeps
 * Mali's early ZS and Forward Pixel Kill (D7). */
#ifndef NV2A_BASIC_GLSL_H
#define NV2A_BASIC_GLSL_H

#include "d3d8_glsl.h"

/* Attribute 0 is already in surface pixels (x, y, z, rhw), snapped to the
 * NV2A's 1/16-pixel grid (nv2a_screen_snap); attributes 1-6 are d0, d1,
 * t0-t3. vp.c[0] is (2/w, -2/h, 1/zmax, 0) and vp.c[1] (-1, 1, tie shift x,
 * y in guest pixels, rhw 1 only: nv2a_vp_tie_fill), as Metal's. */
#define NV2A_GLSL_VS_PASS(DEFS) \
    D3D8_GLSL_PROLOGUE(DEFS) \
    "layout(std140) uniform VpConsts { vec4 c[3]; uvec4 u[2]; } vp;\n" \
    D3D8_GLSL_VOUT \
    D3D8_GLSL_VARYINGS("out") \
    "layout(location = 0) in vec4 v0;\n" \
    "layout(location = 1) in vec4 v1;\n" \
    "layout(location = 2) in vec4 v2;\n" \
    "layout(location = 3) in vec4 v3;\n" \
    "layout(location = 4) in vec4 v4;\n" \
    "layout(location = 5) in vec4 v5;\n" \
    "layout(location = 6) in vec4 v6;\n" \
    "void main() {\n" \
    "    VOut o;\n" \
    "    vec2 p = trunc(v0.xy * 16.0) / 16.0;\n" \
    "    p -= vp.c[1].zw * vec2(equal(fract(p), vec2(0.5))) * float(v0.w == 1.0);\n" \
    "    o.pos = vec4(p * vp.c[0].xy + vp.c[1].xy,\n" \
    "                 clamp(v0.z * vp.c[0].z, 0.0, 1.0), 1.0);\n" \
    "    o.d0 = v1; o.d1 = v2;\n" \
    "    o.t0 = v3; o.t1 = v4; o.t2 = v5; o.t3 = v6;\n" \
    "    o.fog = 1.0; o.psize = 1.0; o.zw = 1.0;\n" \
    D3D8_GLSL_VOUT_END \
    "}\n"

/* MSL_FS_BASIC: SAMPLE is stage 0's sample into t, KILL the clip kill and
 * the alpha test or nothing. */
#define GLSL_FS_BASIC(HELPERS, SAMPLE, KILL) \
    D3D8_GLSL_PROLOGUE("") \
    D3D8_GLSL_PSCONSTS \
    D3D8_GLSL_VOUT \
    D3D8_GLSL_VARYINGS("in") \
    D3D8_GLSL_FOUT \
    HELPERS \
    "uniform sampler2D tex0;\n" \
    "void main() {\n" \
    D3D8_GLSL_VIN \
    "    vec4 c = i.d0;\n" \
    "    if (pc.tex_mode.x == 4u) {\n" \
    "        c *= clamp(i.t0, 0.0, 1.0);\n" \
    "    } else if (pc.tex_mode.x != 0u) {\n" \
    "        vec2 uv = i.t0.xy;\n" \
    "        if (pc.tex_mode.x == 1u && i.t0.w != 0.0 && i.t0.w != 1.0) uv /= i.t0.w;\n" \
    SAMPLE \
    /* alpha_only 2: a target read as a format without alpha (nv2a_rt_no_alpha) */ \
    "        if (pc.alpha_only.x == 2u) t.a = 1.0;\n" \
    "        c *= t;\n" \
    "    }\n" \
    KILL \
    "    o_c = c.bgra;\n" \
    "}\n"

#define GLSL_FS_BASIC_KILL \
    "    if (nv2a_clip_kills(pc.clip_mode.x, i.t0)) discard;\n" \
    "    if (pc.atest.z != 0u) {\n" \
    "        float ref = uintBitsToFloat(pc.atest.x);\n" \
    "        uint a = uint(clamp(c.a, 0.0, 1.0) * 255.0 + 0.5), r = uint(ref * 255.0 + 0.5);\n" \
    "        bool ok = true;\n" \
    "        uint f = pc.atest.y;\n" \
    "        if      (f == 1u) ok = false;\n" \
    "        else if (f == 2u) ok = a <  r;\n" \
    "        else if (f == 3u) ok = a == r;\n" \
    "        else if (f == 4u) ok = a <= r;\n" \
    "        else if (f == 5u) ok = a >  r;\n" \
    "        else if (f == 6u) ok = a != r;\n" \
    "        else if (f == 7u) ok = a >= r;\n" \
    "        if (!ok) discard;\n" \
    "    }\n"

/* fs_basic's stage 0 read: nv2a_snap_uv, then tex_scale.w, the hor+
 * offset into a padded target (0 otherwise). */
#define GLSL_FS_BASIC_SAMPLE \
    "        uv = nv2a_snap_uv(uv, i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]);\n" \
    "        vec4 t = texture(tex0, uv * pc.tex_scale[0].xy" \
    " + vec2(pc.tex_scale[0].w, pc.tex_oy.x), pc.tex_bias.x);\n"

/* render.snap_2d's: a 2D-snapped stage (.z < 0) samples with the 1x
 * gradients (nv2a_snap_grad), its LOD bias folded into them, as
 * textureGrad takes no bias. */
#define GLSL_FS_BASIC_SNAP_SAMPLE \
    "        vec4 g = nv2a_snap_grad(uv, pc.tex_scale[0]) * pc.tex_scale[0].xyxy" \
    " * exp2(pc.tex_bias.x);\n" \
    "        uv = nv2a_snap_uv2d(uv, i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]);\n" \
    "        uv = uv * pc.tex_scale[0].xy + vec2(pc.tex_scale[0].w, pc.tex_oy.x);\n" \
    "        vec4 t;\n" \
    "        if (pc.tex_scale[0].z < 0.0) t = textureGrad(tex0, uv, g.xy, g.zw);\n" \
    "        else t = texture(tex0, uv, pc.tex_bias.x);\n"

#define NV2A_GLSL_FS_BASIC \
    GLSL_FS_BASIC(D3D8_GLSL_SNAP_UV, GLSL_FS_BASIC_SAMPLE, "")
#define NV2A_GLSL_FS_BASIC_KILL \
    GLSL_FS_BASIC(D3D8_GLSL_SNAP_UV D3D8_GLSL_CLIP_KILLS, GLSL_FS_BASIC_SAMPLE, \
                  GLSL_FS_BASIC_KILL)
#define NV2A_GLSL_FS_BASIC_SNAP \
    GLSL_FS_BASIC(D3D8_GLSL_SNAP_UV D3D8_GLSL_SNAP_2D, GLSL_FS_BASIC_SNAP_SAMPLE, "")
#define NV2A_GLSL_FS_BASIC_SNAP_KILL \
    GLSL_FS_BASIC(D3D8_GLSL_SNAP_UV D3D8_GLSL_SNAP_2D D3D8_GLSL_CLIP_KILLS, \
                  GLSL_FS_BASIC_SNAP_SAMPLE, GLSL_FS_BASIC_KILL)

/* A colour draw-clear (Metal's metal_on_clear): a full-screen triangle
 * under a scissor. The backend clears with glClearBuffer where it can; this
 * is for a clear a scissored glClearBuffer cannot express. The colour is the
 * clear colour as the guest packs it, so it is written .bgra as every
 * output (D4). */
#define NV2A_GLSL_VS_CLEAR(DEFS) \
    D3D8_GLSL_PROLOGUE(DEFS) \
    "void main() {\n" \
    "    vec2 t = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n" \
    "    gl_Position = vec4(t * vec2(2, -2) + vec2(-1, 1), 0, 1);\n" \
    "#ifndef NV2A_GLSL_CLIP01\n" \
    "    gl_Position.z = 2.0 * gl_Position.z - gl_Position.w;\n" \
    "#endif\n" \
    "    gl_Position.y = -gl_Position.y;\n" \
    "}\n"

#define NV2A_GLSL_FS_CLEAR \
    D3D8_GLSL_PROLOGUE("") \
    "layout(std140) uniform ClearC { vec4 c; } cc;\n" \
    D3D8_GLSL_FOUT \
    "void main() { o_c = cc.c.bgra; }\n"

/* occ_grid (nv2a_backend_common.h): the head of a visibility test's grid
 * text, which keeps only the host pixels at guest pixel centres; the
 * backend appends a main() with its fit's n and centre baked in. */
#define NV2A_GLSL_FS_OCC_GRID_HEAD \
    D3D8_GLSL_PROLOGUE("") \
    D3D8_GLSL_FOUT

#endif
