/*
 * d3d8_glsl_split: the GLSL ES emitters (d3d8_glsl.h) on d3d8_msl_split's
 * inputs -- NPROG pseudo-random vertex programs through d3d8_vsh_parse and
 * d3d8_vsh_generate_glsl (no flags, screen space, screen space with the
 * clip01 define), NCOMB pseudo-random combiner register sets through
 * d3d8_combiners_from_regs and d3d8_combiners_generate_glsl (every other one
 * with the alpha test), and the basic texts (nv2a_basic_glsl.h). Each case's
 * text is hashed (FNV-1a) and compared with expected.h, so an emitter change
 * shows up as a named case. The checks after it are the MSL test's, in GLSL,
 * plus the GLES-only rules of design D7: highp everywhere, discard only
 * where the key asks, the .bgra output and the clip-z define.
 *
 *   GLSL_DUMP=<path>        all the hashed text in one file
 *   GLSL_EXPECT_OUT=<path>  a new expected.h, after an intended change
 *   GLSL_CORPUS=<dir>       every text this test makes as its own file
 *                           (.vert, .frag) plus corpus.txt, the compile and
 *                           link list glslang_corpus.sh and
 *                           `gles_probe --corpus` read
 *   GLSL_CENSUS_KEYS=<file> also the shaders of a RECOMP_TRACE=pb_census=keys
 *                           log (its ps-key and vs-prog lines) into the
 *                           corpus; the file stays outside the repo (it
 *                           holds a game's programs)
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_glsl.h"
#include "nv2a_basic_glsl.h"
#include "nv2a_backend_common.h"   /* nv2a_ps_key_state, for the census keys */

#define NPROG 400
#define NCOMB 400
#define NBASIC 9
#define NCASE (3 * NPROG + NCOMB + NBASIC)
#include "expected.h"   /* EXPECTED_HASH, EXPECTED_CHARS, s_expect[NCASE], or GLSL_NO_EXPECT */
#include "../d3d8_hlsl_split/dot_cases.h"

static uint32_t s_seed = 0x2f6b1d3u;   /* d3d8_msl_split's: the same programs */
static uint32_t rnd(void)
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return s_seed ^ (s_seed >> 15);
}

static uint32_t s_hash = 0x811c9dc5u;
static unsigned long s_chars;
static FILE *s_dump;
static uint32_t s_case[NCASE];
static int s_ncase;
static int s_bad;

/* ---- the corpus (GLSL_CORPUS) ---- */
static const char *s_corpus;
static FILE *s_list;
static int s_nvert, s_nfrag;
static char s_link_vert[128];   /* the screen-space vertex text frags link with */

static void corpus_put(const char *name, const char *ext, const char *text, int n)
{
    char path[1024];
    FILE *f;
    if (!s_corpus || n <= 0)
        return;
    snprintf(path, sizeof path, "%s/%s.%s", s_corpus, name, ext);
    if (!(f = fopen(path, "wb"))) {
        printf("FAIL: cannot write %s\n", path);
        s_bad++;
        return;
    }
    fwrite(text, 1, (size_t)n, f);
    fclose(f);
    if (ext[0] == 'v') {
        fprintf(s_list, "V %s.vert\n", name);
        s_nvert++;
    } else {
        fprintf(s_list, "F %s.frag\n", name);
        s_nfrag++;
        /* Every fragment text links with a screen-space vertex text: the
         * varyings and the program interface are one for all (d3d8_glsl.h). */
        if (s_link_vert[0])
            fprintf(s_list, "L %s %s.frag\n", s_link_vert, name);
    }
}

static void absorb(const char *what, int idx, const char *text, int n)
{
    char head[64];
    uint32_t h = 0x811c9dc5u;
    int i, hn = snprintf(head, sizeof head, "// %s %d: %d\n", what, idx, n);
    for (i = 0; i < hn; i++) {
        s_hash ^= (uint8_t)head[i]; s_hash *= 0x01000193u;
        h ^= (uint8_t)head[i]; h *= 0x01000193u;
    }
    if (s_dump) fputs(head, s_dump);
    for (i = 0; i < n; i++) {
        s_hash ^= (uint8_t)text[i]; s_hash *= 0x01000193u;
        h ^= (uint8_t)text[i]; h *= 0x01000193u;
    }
    if (n > 0) {
        s_chars += (unsigned long)n;
        if (s_dump) { fwrite(text, 1, (size_t)n, s_dump); fputc('\n', s_dump); }
    }
#ifndef GLSL_NO_EXPECT
    if (h != s_expect[s_ncase] && ++s_bad <= 20)
        printf("FAIL: %s %d differs (%d chars, hash %08x, expected %08x)\n",
               what, idx, n, h, s_expect[s_ncase]);
#endif
    s_case[s_ncase++] = h;
}

static int write_expect(const char *path)
{
    FILE *f = fopen(path, "wb");
    int i;
    if (!f)
        return 0;
    fprintf(f, "/* Per-case FNV-1a of d3d8_glsl_split's output: %d vsh, %d vsh"
               " screen-space,\n * %d vsh screen-space clip01, %d combiner sets,"
               " %d basic texts, in run\n * order. Written by GLSL_EXPECT_OUT. */\n",
            NPROG, NPROG, NPROG, NCOMB, NBASIC);
    fprintf(f, "#define EXPECTED_HASH 0x%08xu\n#define EXPECTED_CHARS %luu\n",
            s_hash, s_chars);
    fprintf(f, "static const uint32_t s_expect[%d] = {\n", NCASE);
    for (i = 0; i < NCASE; i++)
        fprintf(f, "%s0x%08xu,%s", i % 6 ? " " : "    ", s_case[i],
                i % 6 == 5 || i == NCASE - 1 ? "\n" : "");
    fprintf(f, "};\n");
    fclose(f);
    return 1;
}

static int has(const char *text, const char *what)
{
    return strstr(text, what) != NULL;
}

/* Every text: the version line first, highp for float, int and every
 * sampler type (Mali's mediump is fp16, D7). */
static int prologue_ok(const char *text)
{
    return !strncmp(text, "#version 300 es\n", 16)
        && has(text, "precision highp float;\n") && has(text, "precision highp int;\n")
        && has(text, "precision highp sampler2D;\n") && has(text, "precision highp sampler3D;\n")
        && has(text, "precision highp samplerCube;\n")
        && has(text, "precision highp sampler2DShadow;\n")
        && !has(text, "mediump") && !has(text, "lowp");
}

static int gen_rc(const NV2ACombinerState *st, unsigned flags, char *text, int size,
                  const char *corpus_name)
{
    int n = d3d8_combiners_generate_glsl(st, flags, text, size);
    if (n > 0)
        corpus_put(corpus_name, "frag", text, n);
    return n;
}

/* As d3d8_msl_split's texmode_check: NONE reads (0, 0, 0, 1), CLIPPLANE
 * reads 0 with no sampler and kills from its clip_mode word. */
static int texmode_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u,
                             1u | 0u << 5 | 5u << 10 | 0u << 15, &st);
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-texmode") <= 0)
        return 1;
    if (!has(text, "x9 = vec4(0.0, 0.0, 0.0, 1.0);") || !has(text, "x11 = vec4(0.0, 0.0, 0.0, 1.0);")) {
        printf("FAIL: a NONE stage does not read (0, 0, 0, 1)\n");
        bad = 1;
    }
    if (has(text, "\n    x10 =") || has(text, "tex2;") || has(text, "texture(tex2")) {
        printf("FAIL: the CLIPPLANE stage is sampled or written\n");
        bad = 1;
    }
    if (!has(text, "bool nv2a_clip_kills(uint cm, vec4 t)")
            || !has(text, "if (nv2a_clip_kills(pc.clip_mode[2], i.t2)) discard;")
            || has(strstr(text, "pc.clip_mode[") + 1, "pc.clip_mode[")) {
        printf("FAIL: the CLIPPLANE stage does not kill, or another stage does\n");
        bad = 1;
    }
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-texmode-2d") <= 0)
        return 1;
    if (has(text, "nv2a_clip_kills")) {
        printf("FAIL: a shader with no CLIPPLANE stage tests clip planes\n");
        bad = 1;
    }
    return bad;
}

/* D7: discard only in a program that can kill. A plain state has none;
 * D3D8_GLSL_ALPHA_TEST adds the alpha test; the output is .bgra (D4). */
static int discard_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-nokill") <= 0)
        return 1;
    if (has(text, "discard") || has(text, "pc.atest")) {
        printf("FAIL: a program without a kill in its key discards\n");
        bad = 1;
    }
    if (!has(text, "    o_c = res.bgra;\n") || !has(text, D3D8_GLSL_FOUT)
            || has(text, "gl_FragDepth") || !prologue_ok(text)) {
        printf("FAIL: the output is not o_c = res.bgra, or the prologue is not highp\n");
        bad = 1;
    }
    if (gen_rc(&st, D3D8_GLSL_ALPHA_TEST, text, (int)sizeof text, "chk-atest") <= 0)
        return 1;
    if (!has(text, "if (pc.atest.z != 0u) {") || !has(text, "        if (!ok) discard;\n")
            || has(text, "nv2a_clip_kills")) {
        printf("FAIL: D3D8_GLSL_ALPHA_TEST does not add the alpha test\n");
        bad = 1;
    }
    /* Not on GLES yet: a state asking for them is refused. */
    st.tex_mag = 1;
    if (d3d8_combiners_generate_glsl(&st, 0, text, (int)sizeof text) != -1) {
        printf("FAIL: tex_mag is not refused\n");
        bad = 1;
    }
    st.tex_mag = 0;
    st.hex_tile = 1;
    if (d3d8_combiners_generate_glsl(&st, 0, text, (int)sizeof text) != -1) {
        printf("FAIL: hex_tile is not refused\n");
        bad = 1;
    }
    return bad;
}

/* As the MSL test's snap_check. */
static int snap_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.rect_snap = 1;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-snap") <= 0)
        return 1;
    if (!has(text, D3D8_GLSL_SNAP_UV) || !has(text, "uv = nv2a_snap_uv(uv, i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]);")) {
        printf("FAIL: rect_snap does not sample stage 0 through nv2a_snap_uv\n");
        bad = 1;
    }
    if (has(text, "nv2a_snap_grad") || has(text, "textureGrad") || has(text, "nv2a_snap_uv2d")) {
        printf("FAIL: rect_snap without snap_2d emits the 2D snap\n");
        bad = 1;
    }
    st.snap_2d = 1;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-snap-2d") <= 0)
        return 1;
    if (!has(text, D3D8_GLSL_SNAP_2D)
            || !has(text, "uv = nv2a_snap_uv2d(uv, i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]);")
            || !has(text, "vec4 g = nv2a_snap_grad(uv, pc.tex_scale[0]) * pc.tex_scale[0].xyxy"
                          " * exp2(pc.tex_bias[0]);")
            || !has(text, "if (pc.tex_scale[0].z < 0.0) x8 = textureGrad(tex0, uv, g.xy, g.zw);\n"
                          "        else x8 = texture(tex0, uv, pc.tex_bias[0]);")) {
        printf("FAIL: snap_2d does not sample a .z < 0 stage 0 with the 1x gradients\n");
        bad = 1;
    }
    st.snap_2d = 0;
    st.rect_snap = 0;
    if (d3d8_combiners_generate_glsl(&st, 0, text, (int)sizeof text) <= 0)
        return 1;
    if (has(text, "nv2a_snap_uv")) {
        printf("FAIL: nv2a_snap_uv without rect_snap\n");
        bad = 1;
    }
    return bad;
}

/* As the MSL test's bump_check. */
static int bump_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u,
                             1u | 6u << 5 | 7u << 10, &st);
    st.fog_input = 1;
    st.tex_input[1] = 0;
    st.tex_input[2] = 1;
    st.bump_on = 1;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-bump") <= 0)
        return 1;
    if (!has(text, "vec2 ds = floor(x8.bg * 255.0 + 0.5);")
            || !has(text, "vec2 ds = floor(x9.bg * 255.0 + 0.5);")
            || !has(text, "ds = mix(ds, ds - 256.0, greaterThanEqual(ds, vec2(128.0))) / 128.0;")
            || !has(text, "ds = vec2(dot(ds, pc.bump[1].xw), dot(ds, pc.bump[1].yz));")
            || !has(text, "x9 = texture(tex1, (i.t1.xy + ds) * pc.tex_scale[1].xy, pc.tex_bias[1]);")) {
        printf("FAIL: the BUMPENVMAP stage 1 text\n");
        bad = 1;
    }
    if (!has(text, "x10 *= x9.r * pc.bumpls[2].x + pc.bumpls[2].y;") || has(text, "x9 *= x8.r")) {
        printf("FAIL: the BUMPENVMAP_LUMINANCE stage 2 text\n");
        bad = 1;
    }
    st.bump_on = 0;
    if (d3d8_combiners_generate_glsl(&st, 0, text, (int)sizeof text) <= 0)
        return 1;
    if (has(text, "ds = ") || has(text, "bumpls[2].x")) {
        printf("FAIL: BUMPENVMAP text without bump_on\n");
        bad = 1;
    }
    return bad;
}

/* As the MSL test's dot_check: every dot case, with and without rt_offset,
 * has dot text and a text of its own. */
static int dot_check(void)
{
    static char text[256 * 1024];
    static char names[DOT_NCASE * 2][64];
    uint32_t seen[DOT_NCASE * 2];
    NV2ACombinerState st;
    int bad = 0, i, k, off, nseen = 0;

    for (i = 0; i < DOT_NCASE; i++)
        for (off = 0; off < 2; off++) {
            int dot = 0;
            dot_case_state(i, off, &st);
            snprintf(names[nseen], sizeof names[nseen], "chk-%s%s", k_dot_cases[i].name,
                     off ? "-off" : "");
            if (gen_rc(&st, 0, text, (int)sizeof text, names[nseen]) <= 0) {
                printf("FAIL: %s: no GLSL\n", k_dot_cases[i].name);
                bad = 1;
                continue;
            }
            for (k = 0; k < NV2A_MAX_TEXTURES; k++)
                dot |= NV2A_TEXMODE_DOT_ON(&st, k);
            if (dot && !has(text, "nv2a_dotmap")) {
                printf("FAIL: %s: no dot-product text\n", k_dot_cases[i].name);
                bad = 1;
            }
            if (dot_text_seen(seen, nseen, dot_text_hash(text))) {
                printf("FAIL: %s%s: the same text as an earlier case\n",
                       k_dot_cases[i].name, off ? " (rt_offset)" : "");
                bad = 1;
            }
            seen[nseen++] = dot_text_hash(text);
        }
    return bad;
}

/* As the MSL test's rt_offset_check. */
static int rt_offset_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u | 6u << 5, &st);
    st.fog_input = 1;
    st.tex_input[1] = 0;
    st.bump_on = 1;
    st.rt_offset = 1;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-rt-offset") <= 0)
        return 1;
    if (!has(text, "x8 = texture(tex0, uv * pc.tex_scale[0].xy + vec2(pc.tex_scale[0].w, pc.tex_oy[0]), pc.tex_bias[0]);")
            || !has(text, "x9 = texture(tex1, (i.t1.xy + ds) * pc.tex_scale[1].xy + vec2(pc.tex_scale[1].w, pc.tex_oy[1]), pc.tex_bias[1]);")) {
        printf("FAIL: rt_offset does not add tex_scale.w on the 2D and bump stages\n");
        bad = 1;
    }
    st.rt_offset = 0;
    if (d3d8_combiners_generate_glsl(&st, 0, text, (int)sizeof text) <= 0)
        return 1;
    if (has(text, "tex_scale[0].w") || has(text, "tex_scale[1].w")) {
        printf("FAIL: tex_scale.w without rt_offset\n");
        bad = 1;
    }
    return bad;
}

/* As the MSL test's wdepth_check, plus the GLES rules: the W variant writes
 * gl_FragDepth after the cull and the alpha test; the vertex epilogue
 * negates y and remaps z unless the clip01 define is in the prologue (D5,
 * D6); CRYCB_TO_RGB goes through nv2a_csc; a shadow-map stage samples a
 * sampler2DShadow. */
static int wdepth_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    static uint32_t prog[4] = {0, 0x0020001Bu, 0x0836106Cu, 0x2070F800u | 1u};
    static NV2AVshProgram parsed;
    NV2ACombinerState st;
    const char *kill, *atest;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.w_depth = 1;
    if (gen_rc(&st, D3D8_GLSL_ALPHA_TEST, text, (int)sizeof text, "chk-wdepth") <= 0)
        return 1;
    kill = strstr(text, "if (wkill) discard;");
    atest = strstr(text, "if (pc.atest.z != 0u)");
    if (!has(text, D3D8_GLSL_WDEPTH) || !has(text, D3D8_GLSL_WDEPTH_BEGIN)
            || !has(text, D3D8_GLSL_WDEPTH_END) || !kill || !atest || kill < atest
            || strstr(text, D3D8_GLSL_WDEPTH_BEGIN) > strstr(text, "vec4 x0 =")) {
        printf("FAIL: the w_depth variant's text\n");
        bad = 1;
    }
    st.w_depth = 0;
    if (d3d8_combiners_generate_glsl(&st, 0, text, (int)sizeof text) <= 0)
        return 1;
    if (has(text, "WDepth") || has(text, "gl_FragDepth") || has(text, "wd.")) {
        printf("FAIL: W text without w_depth\n");
        bad = 1;
    }
    d3d8_vsh_parse(prog, 1, &parsed);
    if (d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE, text, (int)sizeof text) <= 0
            || !has(text, "    o.zw = pw;\n")
            || !has(text, "if (vp.spec_ctl.w != 0u) o.pos.z = 0.5 * o.pos.w;")
            || !has(text, D3D8_GLSL_VOUT_END) || has(text, "#define NV2A_GLSL_CLIP01")
            || !prologue_ok(text)) {
        printf("FAIL: the vertex epilogue's zw, W mode or clip epilogue\n");
        bad = 1;
    }
    if (d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE | D3D8_GLSL_CLIP01, text,
                               (int)sizeof text) <= 0
            || strncmp(text, D3D8_GLSL_VERSION D3D8_GLSL_DEF_CLIP01 "precision",
                       strlen(D3D8_GLSL_VERSION D3D8_GLSL_DEF_CLIP01 "precision"))) {
        printf("FAIL: D3D8_GLSL_CLIP01 does not define NV2A_GLSL_CLIP01 after #version\n");
        bad = 1;
    }
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.csc = 1;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-csc") <= 0
            || !has(text, "res.rgb = nv2a_csc(res.rgb);") || !has(text, D3D8_GLSL_CSC)) {
        printf("FAIL: the csc variant's text\n");
        bad = 1;
    }
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.tex_depth[0] = 24;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-shadow") <= 0
            || !has(text, "uniform sampler2DShadow tex0;")
            || !has(text, "x8 = vec4(texture(tex0, vec3(uv, ref)));")
            || !has(text, "ref = clamp(ref * (1.0 / 16777215.0), 0.0, 1.0);")) {
        printf("FAIL: the shadow-map stage's text\n");
        bad = 1;
    }
    /* Signed channels, biased and not. */
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u | 1u << 5, &st);
    st.fog_input = 1;
    st.tex_signed[0] = 0xF;
    st.tex_signed[1] = 0x3 | NV2A_TEX_SIGNED_BIASED;
    if (gen_rc(&st, 0, text, (int)sizeof text, "chk-signed") <= 0
            || !has(text, "vec4 xr8 = x8;") || !has(text, "vec4 xr9 = x9;")) {
        printf("FAIL: the signed stages' text\n");
        bad = 1;
    }
    return bad;
}

/* The basic texts: hashed, prologue and output rules, the kill only in the
 * KILL texts. */
static int basic_cases(void)
{
    static const struct { const char *name, *ext, *text; int kills; } k[NBASIC] = {
        { "basic-vs-pass", "vert", NV2A_GLSL_VS_PASS(""), 0 },
        { "basic-vs-pass-clip01", "vert", NV2A_GLSL_VS_PASS(D3D8_GLSL_DEF_CLIP01), 0 },
        { "basic-fs", "frag", NV2A_GLSL_FS_BASIC, 0 },
        { "basic-fs-kill", "frag", NV2A_GLSL_FS_BASIC_KILL, 1 },
        { "basic-fs-snap", "frag", NV2A_GLSL_FS_BASIC_SNAP, 0 },
        { "basic-fs-snap-kill", "frag", NV2A_GLSL_FS_BASIC_SNAP_KILL, 1 },
        { "basic-vs-clear", "vert", NV2A_GLSL_VS_CLEAR(""), 0 },
        { "basic-vs-clear-clip01", "vert", NV2A_GLSL_VS_CLEAR(D3D8_GLSL_DEF_CLIP01), 0 },
        { "basic-fs-clear", "frag", NV2A_GLSL_FS_CLEAR, 0 },
    };
    int bad = 0, i;
    for (i = 0; i < NBASIC; i++) {
        int n = (int)strlen(k[i].text);
        absorb(k[i].name, i, k[i].text, n);
        corpus_put(k[i].name, k[i].ext, k[i].text, n);
        if (!strncmp(k[i].text, "#version 300 es\n#define", 23) != !!strstr(k[i].name, "clip01")
                || (strcmp(k[i].ext, "frag") == 0 && !has(k[i].text, ".bgra;"))
                || (has(k[i].text, "discard") != k[i].kills)) {
            printf("FAIL: %s: the define, the .bgra output or the kills\n", k[i].name);
            bad = 1;
        }
        if (strstr(k[i].name, "clip01")) {
            const char *t = k[i].text;
            char stock[16384];
            snprintf(stock, sizeof stock, "#version 300 es\n%s", t + strlen(D3D8_GLSL_VERSION D3D8_GLSL_DEF_CLIP01));
            if (strcmp(stock, k[i - 1].text)) {
                printf("FAIL: %s differs from its stock text beyond the define\n", k[i].name);
                bad = 1;
            }
        }
    }
    if (s_list)
        fprintf(s_list, "L basic-vs-pass.vert basic-fs-kill.frag\n"
                        "L basic-vs-pass-clip01.vert basic-fs-snap.frag\n"
                        "L basic-vs-clear.vert basic-fs-clear.frag\n"
                        "L basic-vs-clear-clip01.vert basic-fs-clear.frag\n");
    return bad;
}

/* ---- the census corpus (GLSL_CENSUS_KEYS) ---- */

static int hexwords(const char *p, uint32_t *w, int max)
{
    int n = 0;
    char *end;
    while (n < max) {
        unsigned long v;
        while (*p == ' ')
            p++;
        if (!*p || *p == '\n')
            break;
        v = strtoul(p, &end, 16);
        if (end == p)
            break;
        w[n++] = (uint32_t)v;
        p = end;
    }
    return n;
}

/* The [PB-CENSUS] key lines (nv2a_census.c): `ps-key <atest> <39 words>`
 * and `vs-prog <hash> <slots> <4 words a slot>`. Each ps key goes through
 * nv2a_ps_key_state as a backend would, with the alpha test as recorded;
 * each program with and without the clip01 define. */
static int census_corpus(const char *path)
{
    static char text[256 * 1024];
    static uint32_t prog[NV2A_VSH_SLOTS * 4];
    static NV2AVshProgram parsed;
    char line[8192], name[64];
    FILE *f = fopen(path, "r");
    int nps = 0, nvs = 0, bad = 0;
    if (!f) {
        printf("FAIL: cannot read %s\n", path);
        return 1;
    }
    while (fgets(line, sizeof line, f)) {
        const char *p;
        uint32_t w[NV2A_PS_KEY_WORDS + 1];
        if ((p = strstr(line, "[PB-CENSUS] ps-key "))) {
            NV2ACombinerState st;
            if (hexwords(p + 19, w, NV2A_PS_KEY_WORDS + 1) != NV2A_PS_KEY_WORDS + 1) {
                printf("FAIL: a short ps-key line: %s", line);
                bad = 1;
                continue;
            }
            nv2a_ps_key_state(w + 1, &st);
            st.tex_mag = 0;    /* as the backend: not on GLES yet */
            st.hex_tile = 0;
            snprintf(name, sizeof name, "census-ps-%03d", nps++);
            if (gen_rc(&st, w[0] ? D3D8_GLSL_ALPHA_TEST : 0, text, (int)sizeof text, name) <= 0) {
                printf("FAIL: %s: no GLSL\n", name);
                bad = 1;
            }
        } else if ((p = strstr(line, "[PB-CENSUS] vs-prog "))) {
            unsigned long slots;
            int n;
            char *q = (char *)p + 20, *e;
            /* the hash in hex, the slot count in decimal (nv2a_census.c) */
            strtoul(q, &e, 16);
            slots = e > q ? strtoul(e, &q, 10) : 0;
            if (q == e || slots < 1 || slots > NV2A_VSH_SLOTS) {
                printf("FAIL: a bad vs-prog line: %s", line);
                bad = 1;
                continue;
            }
            n = hexwords(q, prog, (int)slots * 4);
            if (n != (int)slots * 4) {
                printf("FAIL: a short vs-prog line: %s", line);
                bad = 1;
                continue;
            }
            d3d8_vsh_parse(prog, (int)slots, &parsed);
            snprintf(name, sizeof name, "census-vs-%03d", nvs);
            n = d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE, text, (int)sizeof text);
            corpus_put(name, "vert", text, n);
            snprintf(name, sizeof name, "census-vs-%03d-clip01", nvs++);
            n = d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE | D3D8_GLSL_CLIP01,
                                       text, (int)sizeof text);
            corpus_put(name, "vert", text, n);
            if (n <= 0) {
                printf("FAIL: %s: no GLSL\n", name);
                bad = 1;
            }
            /* A census program and a census key link as the game's batches
             * do; each program with fs_basic at least. */
            fprintf(s_list, "L %s.vert basic-fs.frag\n", name);
        }
    }
    fclose(f);
    printf("glsl_split: census %s: %d combiner keys, %d programs\n", path, nps, nvs);
    if (!nps && !nvs) {
        printf("FAIL: no ps-key or vs-prog lines in %s\n", path);
        bad = 1;
    }
    return bad;
}

/* occ_grid's alpha_lo: random combiner sets with the second
 * run, at scales 2-4 with the snap and W variants mixed in, and the basic
 * shader's variants: each keeps its stock body, and goes in the corpus for
 * glslangValidator. Not hashed: the stock cases are the ones pinned. */
static int alo_check(void)
{
    static char text[256 * 1024];
    static const char basic[] = NV2A_GLSL_FS_BASIC_KILL, basic_snap[] = NV2A_GLSL_FS_BASIC_SNAP_KILL;
    char name[64];
    uint32_t seed = s_seed;
    int i, k, n, bad = 0;

    s_seed = 0x5eed1521u;
    for (i = 0; i < 32; i++) {
        uint32_t cicw[8], aicw[8], cocw[8], aocw[8];
        NV2ACombinerState st;
        for (k = 0; k < 8; k++) {
            cicw[k] = rnd(); aicw[k] = rnd(); cocw[k] = rnd(); aocw[k] = rnd();
        }
        d3d8_combiners_from_regs(cicw, aicw, cocw, aocw, (rnd() & ~0xFFu) | (1 + rnd() % 8),
                                 rnd(), rnd(), rnd(), &st);
        st.fog_input = 1;
        st.rect_snap = (int)(i & 1);
        st.snap_2d = (int)(i >> 1 & 1);
        st.w_depth = (int)(i >> 2 & 1);
        st.alpha_lo = 2 + i % 3;
        n = d3d8_combiners_generate_glsl(&st, D3D8_GLSL_ALPHA_TEST, text, (int)sizeof text);
        if (n <= 0 || !strstr(text, "occ_a = res.a;") || !strstr(text, "clamp(occ_a, 0.0, 1.0)")) {
            printf("FAIL: alpha_lo set %d: no second run\n", i);
            bad = 1;
            continue;
        }
        snprintf(name, sizeof name, "rc-alo-%03d", i);
        corpus_put(name, "frag", text, n);
    }
    for (i = 0; i < 2; i++) {
        n = d3d8_alo_basic_glsl(i ? basic_snap : basic, 2 + i, text, (int)sizeof text);
        if (n <= 0 || !strstr(text, "clamp(occ_a, 0.0, 1.0)")) {
            printf("FAIL: basic alpha_lo %d\n", i);
            bad = 1;
            continue;
        }
        snprintf(name, sizeof name, "basic-alo-%d", i);
        corpus_put(name, "frag", text, n);
    }
    s_seed = seed;
    return bad;
}

int main(void)
{
    static uint32_t prog[NV2A_VS_MAX_INSTRUCTIONS * 4];
    static NV2AVshProgram parsed;
    static char buf[256 * 1024];
    const char *dump = getenv("GLSL_DUMP");
    const char *census = getenv("GLSL_CENSUS_KEYS");
    char name[64];
    int i, k, n, bad = 0;

    if (dump && !(s_dump = fopen(dump, "wb"))) {
        fprintf(stderr, "cannot write %s\n", dump);
        return 2;
    }
    if ((s_corpus = getenv("GLSL_CORPUS")) != NULL) {
        char path[1024];
        snprintf(path, sizeof path, "%s/corpus.txt", s_corpus);
        if (!(s_list = fopen(path, "w"))) {
            fprintf(stderr, "cannot write %s (does the directory exist?)\n", path);
            return 2;
        }
    }

    for (i = 0; i < NPROG; i++) {
        int len = 1 + (int)(rnd() % 40), fin = (int)(rnd() % (uint32_t)len);
        for (k = 0; k < len * 4; k++)
            prog[k] = rnd();
        for (k = 0; k < len; k++)
            prog[k * 4 + 3] &= ~1u;
        prog[fin * 4 + 3] |= 1u;
        d3d8_vsh_parse(prog, len, &parsed);
        n = d3d8_vsh_generate_glsl(&parsed, 0, buf, (int)sizeof buf);
        absorb("vsh", i, buf, n);
        snprintf(name, sizeof name, "vsh-%03d", i);
        corpus_put(name, "vert", buf, n);
        n = d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE, buf, (int)sizeof buf);
        absorb("vsh-ss", i, buf, n);
        snprintf(name, sizeof name, "vsh-ss-%03d", i);
        corpus_put(name, "vert", buf, n);
        if (i == 0)
            snprintf(s_link_vert, sizeof s_link_vert, "%s.vert", name);
        n = d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE | D3D8_GLSL_CLIP01,
                                   buf, (int)sizeof buf);
        absorb("vsh-ss-clip01", i, buf, n);
        snprintf(name, sizeof name, "vsh-ss-clip01-%03d", i);
        corpus_put(name, "vert", buf, n);
        /* each vertex text links with fs_basic */
        if (s_list)
            fprintf(s_list, "L %s.vert basic-fs.frag\n", name);
    }

    for (i = 0; i < NCOMB; i++) {
        uint32_t cicw[8], aicw[8], cocw[8], aocw[8];
        uint32_t control, fcw0, fcw1, modes;
        NV2ACombinerState st;
        for (k = 0; k < 8; k++) {
            cicw[k] = rnd(); aicw[k] = rnd(); cocw[k] = rnd(); aocw[k] = rnd();
        }
        control = (rnd() & ~0xFFu) | (1 + rnd() % 8);
        fcw0 = rnd(); fcw1 = rnd(); modes = rnd();
        d3d8_combiners_from_regs(cicw, aicw, cocw, aocw, control, fcw0, fcw1,
                                 modes, &st);
        st.fog_input = (int)(rnd() & 1);
        n = d3d8_combiners_generate_glsl(&st, (i & 1) ? D3D8_GLSL_ALPHA_TEST : 0,
                                         buf, (int)sizeof buf);
        absorb("rc", i, buf, n);
        snprintf(name, sizeof name, "rc-%03d", i);
        corpus_put(name, "frag", buf, n);
        if (n > 0 && !prologue_ok(buf) && ++bad <= 5)
            printf("FAIL: rc %d: the prologue\n", i);
    }
    bad |= basic_cases();

    if (s_dump)
        fclose(s_dump);
    printf("glsl_split: %d programs (x3), %d combiner sets, %d basic texts, %lu chars,"
           " hash %08x\n", NPROG, NCOMB, NBASIC, s_chars, s_hash);
    if (getenv("GLSL_EXPECT_OUT")) {
        if (!write_expect(getenv("GLSL_EXPECT_OUT"))) {
            fprintf(stderr, "cannot write %s\n", getenv("GLSL_EXPECT_OUT"));
            return 2;
        }
        printf("wrote %s\n", getenv("GLSL_EXPECT_OUT"));
    }
    bad |= texmode_check();
    bad |= discard_check();
    bad |= snap_check();
    bad |= bump_check();
    bad |= rt_offset_check();
    bad |= dot_check();
    bad |= wdepth_check();
    bad |= alo_check();
    if (census)
        bad |= census_corpus(census);
    if (s_list) {
        fclose(s_list);
        printf("glsl_split: corpus in %s: %d vertex and %d fragment texts\n", s_corpus,
               s_nvert, s_nfrag);
    }
#ifdef GLSL_NO_EXPECT
    printf("FAIL: no expected.h table\n");
    return 1;
#endif
    if (bad)
        return 1;
    if (s_bad) {
        printf("FAIL: %d of %d cases differ (GLSL_DUMP=<file> writes the text)\n",
               s_bad, NCASE);
        return 1;
    }
    if (s_hash != EXPECTED_HASH || s_chars != EXPECTED_CHARS) {
        printf("FAIL: expected %lu chars, hash %08x\n",
               (unsigned long)EXPECTED_CHARS, EXPECTED_HASH);
        return 1;
    }
    printf("done\n");
    return 0;
}
