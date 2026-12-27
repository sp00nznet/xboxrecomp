/*
 * d3d8_hlsl_split: does the parse -> HLSL pipeline still emit the same text?
 *
 * Feeds NPROG pseudo-random vertex programs (LCG microcode, a random
 * instruction marked final) through d3d8_vsh_parse and
 * d3d8_vsh_generate_hlsl_ex (both flag settings), and NCOMB pseudo-random
 * combiner register sets through d3d8_combiners_from_regs and
 * d3d8_combiners_generate_hlsl. Each case's output (text, or the -1 of an
 * overflow) is hashed (FNV-1a) and compared with its entry in expected.h,
 * recorded from the toolkit before the parsers moved to their own, API-free
 * files (5d3d0f3; the full dumps of that and the split are byte-identical).
 * A mismatch names the case; HLSL_DUMP=<path> writes all the text, so two
 * builds can be diffed directly. After an intended emitter change,
 * HLSL_EXPECT_OUT=<path> writes a new expected.h.
 *
 * Only the API-free headers are used, so this builds and runs on every host.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_hlsl.h"

#define NPROG 400
#define NCOMB 400
#define NCASE (2 * NPROG + NCOMB)
#define EXPECTED_HASH 0x375fe941u      /* all cases, one FNV-1a */
#define EXPECTED_CHARS 7806584u        /* re-recorded: occ_grid tex_oy and occ_sh */

#include "expected.h"   /* s_expect[NCASE], or HLSL_NO_EXPECT */
#include "dot_cases.h"  /* k_dot_cases, also compiled by d3dcompile_smoke */

static uint32_t s_seed = 0x2f6b1d3u;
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
#ifndef HLSL_NO_EXPECT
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
    fprintf(f, "/* Per-case FNV-1a of d3d8_hlsl_split's output: %d vsh, %d vsh"
               " screen-space,\n * %d combiner sets, in run order. Written by"
               " HLSL_EXPECT_OUT. */\n", NPROG, NPROG, NCOMB);
    fprintf(f, "static const uint32_t s_expect[%d] = {\n", NCASE);
    for (i = 0; i < NCASE; i++)
        fprintf(f, "%s0x%08xu,%s", i % 6 ? " " : "    ", s_case[i],
                i % 6 == 5 || i == NCASE - 1 ? "\n" : "");
    fprintf(f, "};\n");
    fclose(f);
    return 1;
}

/* Texture-shader modes the hashes above would only catch as "changed": a
 * NONE stage reads (0, 0, 0, 1), as xemu, and CLIPPLANE reads 0 with no
 * texture bound and kills from its own clip_mode word, the only stage that
 * does. Stage 0 2D, 1 NONE, 2 CLIPPLANE, 3 NONE; then stage 0 alone, which
 * emits no kill and no helper. */
static int texmode_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u,
                             1u | 0u << 5 | 5u << 10 | 0u << 15, &st);
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "x9 = float4(0.0, 0.0, 0.0, 1.0);")
            || !strstr(text, "x11 = float4(0.0, 0.0, 0.0, 1.0);")) {
        printf("FAIL: a NONE stage does not read (0, 0, 0, 1)\n");
        bad = 1;
    }
    if (strstr(text, "\n    x10 =") || strstr(text, "Texture2D tex2") || strstr(text, "tex2.Sample")) {
        printf("FAIL: the CLIPPLANE stage is sampled or written\n");
        bad = 1;
    }
    if (!strstr(text, "bool nv2a_clip_kills(uint cm, float4 t)")
            || !strstr(text, "if (nv2a_clip_kills(clip_mode[2], i.tc2)) discard;")
            || strstr(strstr(text, "nv2a_clip_kills(clip_mode[") + 1, "nv2a_clip_kills(clip_mode[")) {
        printf("FAIL: the CLIPPLANE stage does not kill, or another stage does\n");
        bad = 1;
    }
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "nv2a_clip_kills")) {
        printf("FAIL: a shader with no CLIPPLANE stage tests clip planes\n");
        bad = 1;
    }
    return bad;
}

/* rect_snap (render scale > 1): stage 0 (2D) samples through nv2a_snap_uv,
 * the helper is the shared text, and the same state without the flag emits
 * neither, so the hashed cases above stay the stock text. */
static int snap_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0, n;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.rect_snap = 1;
    if ((n = d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, D3D8_HLSL_SNAP_UV) || !strstr(text, "uv = nv2a_snap_uv(uv, i.pos.xy - occ_sh.xy, tex_scale[0]);")) {
        printf("FAIL: rect_snap does not sample stage 0 through nv2a_snap_uv\n");
        bad = 1;
    }
    /* render.snap_2d off: the stock text, no 2D helpers or gradients */
    if (strstr(text, "nv2a_snap_grad") || strstr(text, "SampleGrad")
            || strstr(text, "nv2a_snap_uv2d")) {
        printf("FAIL: rect_snap without snap_2d emits the 2D snap\n");
        bad = 1;
    }
    /* snap_2d: a 2D-snapped stage (.z < 0) takes the 1x gradients
     * (nv2a_snap_grad) */
    st.snap_2d = 1;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, D3D8_HLSL_SNAP_2D)
            || !strstr(text, "uv = nv2a_snap_uv2d(uv, i.pos.xy - occ_sh.xy, tex_scale[0]);")
            || !strstr(text, "float4 g = nv2a_snap_grad(uv, tex_scale[0]) * tex_scale[0].xyxy;")
            || !strstr(text, "if (tex_scale[0].z < 0.0) x8 = tex0.SampleGrad(samp0, uv, g.xy, g.zw);\n"
                             "        else x8 = tex0.Sample(samp0, uv);")) {
        printf("FAIL: snap_2d does not sample a .z < 0 stage 0 with the 1x gradients\n");
        bad = 1;
    }
    st.snap_2d = 0;
    (void)n;
    st.rect_snap = 0;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "nv2a_snap_uv")) {
        printf("FAIL: nv2a_snap_uv without rect_snap\n");
        bad = 1;
    }
    return bad;
}

/* BUMPENVMAP (bump_on): stage 1 in mode 6 reads stage 0, stage 2 in mode 7
 * reads stage 1. The input's blue and green over 128, the matrix as the
 * slots hold it (00 01 11 10: .xw and .yz), the offset before tex_scale,
 * the luminance on the whole texel. Without bump_on the same modes are the
 * plain 2D sample, so the hashed cases above stay the stock text. */
static int bump_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0, n;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u,
                             1u | 6u << 5 | 7u << 10, &st);
    st.fog_input = 1;
    st.tex_input[1] = 0;
    st.tex_input[2] = 1;
    st.bump_on = 1;
    if ((n = d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, "float2 ds = round(x8.bg * 255.0);")
            || !strstr(text, "float2 ds = round(x9.bg * 255.0);")
            || !strstr(text, "ds = (ds >= 128.0 ? ds - 256.0 : ds) / 128.0;")
            || !strstr(text, "ds = float2(dot(ds, bump[1].xw), dot(ds, bump[1].yz));")
            || !strstr(text, "x9 = tex1.Sample(samp1, (i.tc1.xy + ds) * tex_scale[1].xy);")) {
        printf("FAIL: the BUMPENVMAP stage 1 text\n");
        bad = 1;
    }
    if (!strstr(text, "x10 *= x9.r * bumpls[2].x + bumpls[2].y;")
            || strstr(text, "x9 *= x8.r")) {
        printf("FAIL: the BUMPENVMAP_LUMINANCE stage 2 text\n");
        bad = 1;
    }
    st.bump_on = 0;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "ds = ") || strstr(text, "bumpls[2].x")) {
        printf("FAIL: BUMPENVMAP text without bump_on\n");
        bad = 1;
    }
    return bad;
}

/* rt_offset (hor+, display.aspect): a 2D stage and a BUMPENVMAP stage add
 * tex_scale.w to u, the shift into a padded render target's guest columns;
 * the same state without the flag reads no .w, so the hashed cases above
 * stay the stock text. */
static int rt_offset_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0, n;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u | 6u << 5, &st);
    st.fog_input = 1;
    st.tex_input[1] = 0;
    st.bump_on = 1;
    st.rt_offset = 1;
    if ((n = d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, "x8 = tex0.Sample(samp0, uv * tex_scale[0].xy + float2(tex_scale[0].w, tex_oy[0]));")
            || !strstr(text, "x9 = tex1.Sample(samp1, (i.tc1.xy + ds) * tex_scale[1].xy + float2(tex_scale[1].w, tex_oy[1]));")) {
        printf("FAIL: rt_offset does not add tex_scale.w on the 2D and bump stages\n");
        bad = 1;
    }
    (void)n;
    st.rt_offset = 0;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "tex_scale[0].w") || strstr(text, "tex_scale[1].w")) {
        printf("FAIL: tex_scale.w without rt_offset\n");
        bad = 1;
    }
    return bad;
}

/* The texture shader's dot-product cases (dot_cases.h), each with and
 * without rt_offset: the text exists, uses the dot helpers where a stage is
 * in the family, declares a cube exactly where tex_cube or CUBEMAP says, and
 * applies no alpha_only fix-up to a stage that reads no texture. The text is
 * compiled by d3dcompile_smoke on Windows. */
static int dot_check(void)
{
    static char text[256 * 1024];
    uint32_t seen[DOT_NCASE * 2];
    NV2ACombinerState st;
    char want[64];
    int bad = 0, i, k, off, nseen = 0;

    for (i = 0; i < DOT_NCASE; i++)
        for (off = 0; off < 2; off++) {
            int dot = 0;
            dot_case_state(i, off, &st);
            if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0) {
                printf("FAIL: %s: no HLSL\n", k_dot_cases[i].name);
                bad = 1;
                continue;
            }
            for (k = 0; k < NV2A_MAX_TEXTURES; k++) {
                int m = (int)st.tex_mode[k];
                dot |= NV2A_TEXMODE_DOT_ON(&st, k);
                snprintf(want, sizeof want, "TextureCube tex%d", k);
                if (!strstr(text, want) != !nv2a_texmode_cube_decl(m, st.tex_cube[k])) {
                    printf("FAIL: %s: stage %d cube declaration\n", k_dot_cases[i].name, k);
                    bad = 1;
                }
                snprintf(want, sizeof want, "alpha_only[%d] == 2u", k);
                if (m != NV2A_TEXMODE_NONE && m != NV2A_TEXMODE_PASSTHRU
                    && !strstr(text, want) != !nv2a_texmode_samples(m) ) {
                    printf("FAIL: %s: stage %d alpha_only\n", k_dot_cases[i].name, k);
                    bad = 1;
                }
            }
            if (dot && !strstr(text, "nv2a_dotmap")) {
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

/* tex_mag, as the MSL test's tex_mag_check: the slot is the draw id's, the
 * buffer u7. Without the flag none of it, so the hashed cases above stay the
 * stock text. */
static int tex_mag_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.tex_mag = 1;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "RWBuffer<uint> mag_buf : register(u7);")
            || !strstr(text, "cbuffer TexMag : register(b3) { uint mag_draw; };")
            || !strstr(text, "mag_uv[0] = uv * tex_scale[0].xy;")
            || !strstr(text, "mag_lod[0] = tex0.CalculateLevelOfDetailUnclamped(samp0, mag_uv[0]);")
            || !strstr(text, "(uint(i.pos.x) & 6u) == 0u && (uint(i.pos.y) & 6u) == 0u")
            || !strstr(text, "InterlockedMax(mag_buf[mag_draw * 20u + slot], v, was);")
            /* the repeat span: NV2A_TEX_MAG_SLOTS, _SPAN_ONE and _SPAN_BIAS */
            || !strstr(text, "uint o = mag_draw * 20u + 4u + stage * 4u, was;")
            || !strstr(text, "uint2 q = uint2(int2(floor(t * 64.0)) + 16777216);")
            || !strstr(text, "InterlockedMax(mag_buf[o + 1u], 33554432u - q.x, was);")
            || !strstr(text, "        mag_span(0u, mag_uv[0]);\n")) {
        printf("FAIL: the tex_mag variant's text\n");
        bad = 1;
    }
    st.tex_mag = 0;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "mag_")) {
        printf("FAIL: tex_mag text without the flag\n");
        bad = 1;
    }
    return bad;
}

/* w_depth, as the MSL test's wdepth_check: PS_IN runs through VS_OUT's
 * order to zw : TEXCOORD6, the shader writes SV_Depth from WDepthCB after
 * the cull and the alpha test; the vertex program outputs oZW. Without the
 * flag none of it, so the hashed cases above stay the stock text. */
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
    st.fog_input = 0;   /* the W variant declares fog all the same */
    st.w_depth = 1;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    kill = strstr(text, "if (wkill) discard;");
    atest = strstr(text, "if (alpha_test_enable != 0u)");
    if (!strstr(text, "    float4 tc3 : TEXCOORD3;\n"
                      "    float  fog : FOG;\n"
                      "    float  pts : PSIZE;\n"
                      "    float4 b0  : TEXCOORD4;\n"
                      "    float4 b1  : TEXCOORD5;\n"
                      "    float  zw  : TEXCOORD6;\n"
                      "};\n")
            || !strstr(text, D3D8_HLSL_WDEPTH)
            || !strstr(text, "PS_OUT main(PS_IN i) {\n" D3D8_HLSL_WDEPTH_BEGIN)
            || !strstr(text, D3D8_HLSL_WDEPTH_END)
            || !kill || !atest || kill < atest) {
        printf("FAIL: the w_depth variant's text\n");
        bad = 1;
    }
    st.w_depth = 0;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "zw") || strstr(text, "WDepth") || strstr(text, "SV_Depth")
            || strstr(text, "FOG")) {
        printf("FAIL: W text without w_depth\n");
        bad = 1;
    }
    d3d8_vsh_parse(prog, 1, &parsed);
    if (d3d8_vsh_generate_hlsl_ex(&parsed, NV2A_VSH_HLSL_SCREEN_SPACE, text, (int)sizeof text) <= 0
            || !strstr(text, "    float4 oB1  : TEXCOORD5;\n"
                             "    float  oZW  : TEXCOORD6;\n")
            || !strstr(text, "    o.oZW = pw;\n")
            || !strstr(text, "if (spec_ctl.w != 0u) o.oPos.z = 0.5 * o.oPos.w;")) {
        printf("FAIL: the vertex epilogue's oZW and W mode\n");
        bad = 1;
    }
    return bad;
}

/* hex_tile (textures.detile): the helper beside mag_span, the stage's
 * coordinate and derivatives before the branch, the uniform branch on
 * tex_detile, the stock sample in its else; under snap_2d after the .z < 0
 * SampleGrad. Without the flag none of it, so the hashed cases above stay
 * the stock text. */
static int hex_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.hex_tile = 1;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "cbuffer TexDetile : register(b4) { uint4 tex_detile; };")
            || !strstr(text, "float4 nv2a_hex(Texture2D tx, SamplerState sm, float2 t, float2 dx, float2 dy) {")
            || !strstr(text, "tx.SampleGrad(sm, t + nv2a_hex_off(ib + int2(si, si)), dx, dy);")
            || !strstr(text, "uint n = (q.x ^ q.y) * 1597334673u;")
            || !strstr(text, "float2 hex_dx = ddx(hex_t), hex_dy = ddy(hex_t);")
            || !strstr(text, "        if (tex_detile[0] != 0u) x8 = nv2a_hex(tex0, samp0, hex_t, hex_dx, hex_dy);\n        else\n        x8 = tex0.Sample(samp0, uv * tex_scale[0].xy);")) {
        printf("FAIL: the hex_tile variant's text\n");
        bad = 1;
    }
    st.rect_snap = 1;
    st.snap_2d = 1;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "        else if (tex_detile[0] != 0u) x8 = nv2a_hex(tex0, samp0, hex_t, hex_dx, hex_dy);\n        else x8 = tex0.Sample(samp0, uv);")) {
        printf("FAIL: the hex_tile variant's snap_2d branch\n");
        bad = 1;
    }
    st.hex_tile = 0;
    if (d3d8_combiners_generate_hlsl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "hex") || strstr(text, "detile")) {
        printf("FAIL: hex_tile text without the flag\n");
        bad = 1;
    }
    return bad;
}

int main(void)
{
    static uint32_t prog[NV2A_VS_MAX_INSTRUCTIONS * 4];
    static NV2AVshProgram parsed;
    static char buf[256 * 1024];
    const char *dump = getenv("HLSL_DUMP");
    int i, k, n;

    if (dump && !(s_dump = fopen(dump, "wb"))) {
        fprintf(stderr, "cannot write %s\n", dump);
        return 2;
    }

    for (i = 0; i < NPROG; i++) {
        int len = 1 + (int)(rnd() % 40), fin = (int)(rnd() % (uint32_t)len);
        for (k = 0; k < len * 4; k++)
            prog[k] = rnd();
        for (k = 0; k < len; k++)
            prog[k * 4 + 3] &= ~1u;
        prog[fin * 4 + 3] |= 1u;
        d3d8_vsh_parse(prog, len, &parsed);
        n = d3d8_vsh_generate_hlsl_ex(&parsed, 0, buf, (int)sizeof buf);
        absorb("vsh", i, buf, n);
        n = d3d8_vsh_generate_hlsl_ex(&parsed, NV2A_VSH_HLSL_SCREEN_SPACE,
                                      buf, (int)sizeof buf);
        absorb("vsh-ss", i, buf, n);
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
        n = d3d8_combiners_generate_hlsl(&st, buf, (int)sizeof buf);
        absorb("rc", i, buf, n);
    }

    if (s_dump)
        fclose(s_dump);
    printf("hlsl_split: %d programs, %d combiner sets, %lu chars, hash %08x\n",
           NPROG, NCOMB, s_chars, s_hash);
    if (getenv("HLSL_EXPECT_OUT")) {
        if (!write_expect(getenv("HLSL_EXPECT_OUT"))) {
            fprintf(stderr, "cannot write %s\n", getenv("HLSL_EXPECT_OUT"));
            return 2;
        }
        printf("wrote %s\n", getenv("HLSL_EXPECT_OUT"));
    }
#ifdef HLSL_NO_EXPECT
    printf("FAIL: no expected.h table\n");
    return 1;
#endif
    if (texmode_check())
        return 1;
    if (snap_check())
        return 1;
    if (bump_check())
        return 1;
    if (rt_offset_check())
        return 1;
    if (dot_check())
        return 1;
    if (tex_mag_check())
        return 1;
    if (hex_check())
        return 1;
    if (wdepth_check())
        return 1;
    if (s_bad) {
        printf("FAIL: %d of %d cases differ (HLSL_DUMP=<file> writes the text)\n",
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
