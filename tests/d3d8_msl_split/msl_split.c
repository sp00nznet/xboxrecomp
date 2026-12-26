/*
 * d3d8_msl_split: the MSL emitters (d3d8_msl.h) on the same inputs as
 * d3d8_msl_split -- NPROG pseudo-random vertex programs through
 * d3d8_vsh_parse and d3d8_vsh_generate_msl (both flag settings), and NCOMB
 * pseudo-random combiner register sets through d3d8_combiners_from_regs and
 * d3d8_combiners_generate_msl. Each case's text is hashed (FNV-1a) and
 * compared with expected.h, so an emitter change shows up as a named case.
 * MSL_DUMP=<path> writes all the text; after an intended emitter change,
 * MSL_EXPECT_OUT=<path> writes a new expected.h.
 *
 * On macOS (MSL_HAVE_METAL) every case is also compiled with Metal, fast
 * math off, as nv2a_pb_metal.m compiles them; any compile error fails the
 * test. MSL_NO_COMPILE=1 skips that step.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_msl.h"

#ifdef MSL_HAVE_METAL
/* msl_compile.m: 0 on success, else the error text in err. */
int msl_compile(const char *src, const char *fn, char *err, int errsize);
#endif

#define NPROG 400
#define NCOMB 400
#define NCASE (2 * NPROG + NCOMB)
#include "expected.h"   /* EXPECTED_HASH, EXPECTED_CHARS, s_expect[NCASE], or MSL_NO_EXPECT */
#include "../d3d8_hlsl_split/dot_cases.h"   /* k_dot_cases, shared with the HLSL tests */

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
static int s_compile = 0, s_compile_bad = 0;

static void compile_case(const char *what, int idx, const char *text, int n,
                         const char *fn)
{
#ifdef MSL_HAVE_METAL
    static char err[4096];
    if (!s_compile || n <= 0)
        return;
    if (msl_compile(text, fn, err, (int)sizeof err) != 0 && ++s_compile_bad <= 5)
        printf("FAIL: %s %d does not compile:\n%s\n", what, idx, err);
#else
    (void)what; (void)idx; (void)text; (void)n; (void)fn;
#endif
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
#ifndef MSL_NO_EXPECT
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
    fprintf(f, "/* Per-case FNV-1a of d3d8_msl_split's output: %d vsh, %d vsh"
               " screen-space,\n * %d combiner sets, in run order. Written by"
               " MSL_EXPECT_OUT. */\n", NPROG, NPROG, NCOMB);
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
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "x9 = float4(0.0, 0.0, 0.0, 1.0);")
            || !strstr(text, "x11 = float4(0.0, 0.0, 0.0, 1.0);")) {
        printf("FAIL: a NONE stage does not read (0, 0, 0, 1)\n");
        bad = 1;
    }
    if (strstr(text, "\n    x10 =") || strstr(text, "texture2d<float> tex2") || strstr(text, "tex2.sample")) {
        printf("FAIL: the CLIPPLANE stage is sampled or written\n");
        bad = 1;
    }
    if (!strstr(text, "bool nv2a_clip_kills(uint cm, float4 t)")
            || !strstr(text, "if (nv2a_clip_kills(pc.clip_mode[2], i.t2)) discard_fragment();")
            || strstr(strstr(text, "pc.clip_mode[") + 1, "pc.clip_mode[")) {
        printf("FAIL: the CLIPPLANE stage does not kill, or another stage does\n");
        bad = 1;
    }
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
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
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, D3D8_MSL_SNAP_UV) || !strstr(text, "uv = nv2a_snap_uv(uv, i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]);")) {
        printf("FAIL: rect_snap does not sample stage 0 through nv2a_snap_uv\n");
        bad = 1;
    }
    /* render.snap_2d off: the stock text, no 2D helpers or gradients */
    if (strstr(text, "nv2a_snap_grad") || strstr(text, "gradient2d")
            || strstr(text, "nv2a_snap_uv2d")) {
        printf("FAIL: rect_snap without snap_2d emits the 2D snap\n");
        bad = 1;
    }
    {
        int before = s_compile_bad;
        compile_case("rc-snap", 0, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    /* snap_2d: as the HLSL, the LOD bias folded into the gradients */
    st.snap_2d = 1;
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, D3D8_MSL_SNAP_2D)
            || !strstr(text, "uv = nv2a_snap_uv2d(uv, i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]);")
            || !strstr(text, "float4 g = nv2a_snap_grad(uv, pc.tex_scale[0]) * pc.tex_scale[0].xyxy"
                      " * exp2(pc.tex_bias[0]);")
            || !strstr(text, "if (pc.tex_scale[0].z < 0.0) x8 = tex0.sample(samp0, uv,"
                             " gradient2d(g.xy, g.zw));\n"
                             "        else x8 = tex0.sample(samp0, uv, bias(pc.tex_bias[0]));")) {
        printf("FAIL: snap_2d does not sample a .z < 0 stage 0 with the 1x gradients\n");
        bad = 1;
    }
    {
        int before = s_compile_bad;
        compile_case("rc-snap-2d", 0, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    st.snap_2d = 0;
    st.rect_snap = 0;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "nv2a_snap_uv")) {
        printf("FAIL: nv2a_snap_uv without rect_snap\n");
        bad = 1;
    }
    return bad;
}

/* occ_grid's alpha_lo: the random combiner sets again with the
 * second run, at scales 2-4, with the snap, hex and W variants mixed in;
 * every text keeps its stock body and compiles. Not hashed: the stock cases
 * above are the ones pinned. */
static int alo_check(void)
{
    static char text[256 * 1024];
    uint32_t seed = s_seed;
    int i, k, n, bad = 0, before = s_compile_bad;

    s_seed = 0x5eed1521u;
    for (i = 0; i < 64; i++) {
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
        st.hex_tile = (int)(i >> 2 & 1);
        st.w_depth = (int)(i >> 3 & 1);
        st.alpha_lo = 2 + i % 3;
        n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text);
        if (n <= 0 || !strstr(text, "occ_a = res.a;") || !strstr(text, "saturate(occ_a)")) {
            printf("FAIL: alpha_lo set %d: no second run\n", i);
            bad = 1;
            continue;
        }
        compile_case("rc-alo", i, text, n, "fs_main");
    }
    s_seed = seed;
    return bad || s_compile_bad != before;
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
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, "float2 ds = round(x8.bg * 255.0);")
            || !strstr(text, "float2 ds = round(x9.bg * 255.0);")
            || !strstr(text, "ds = select(ds, ds - 256.0, ds >= 128.0) / 128.0;")
            || !strstr(text, "ds = float2(dot(ds, pc.bump[1].xw), dot(ds, pc.bump[1].yz));")
            || !strstr(text, "x9 = tex1.sample(samp1, (i.t1.xy + ds) * pc.tex_scale[1].xy, bias(pc.tex_bias[1]));")) {
        printf("FAIL: the BUMPENVMAP stage 1 text\n");
        bad = 1;
    }
    if (!strstr(text, "x10 *= x9.r * pc.bumpls[2].x + pc.bumpls[2].y;")
            || strstr(text, "x9 *= x8.r")) {
        printf("FAIL: the BUMPENVMAP_LUMINANCE stage 2 text\n");
        bad = 1;
    }
    {
        int before = s_compile_bad;
        compile_case("rc-bump", 0, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    st.bump_on = 0;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "ds = ") || strstr(text, "bumpls[2].x")) {
        printf("FAIL: BUMPENVMAP text without bump_on\n");
        bad = 1;
    }
    return bad;
}

/* The texture shader's dot-product modes (bump_on): Quantum Redshift's
 * water (DOTPRODUCT, DOTPRODUCT, DOT_RFLCT_SPEC on a cube), the other
 * reflection and dependent modes, over cubes and over 2D textures
 * (nv2a_cube_2d), and a CUBEMAP stage (dot_cases.h), with and without
 * rt_offset. tests/nv2a_dot and d3d8_hlsl_split check the text; these
 * compile it. */
static int dot_check(void)
{
    static char text[256 * 1024];
    uint32_t seen[DOT_NCASE * 2];
    NV2ACombinerState st;
    int bad = 0, i, k, n, off, nseen = 0;

    for (i = 0; i < DOT_NCASE; i++)
        for (off = 0; off < 2; off++) {
            int dot = 0;
            dot_case_state(i, off, &st);
            if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0) {
                printf("FAIL: %s: no MSL\n", k_dot_cases[i].name);
                bad = 1;
                continue;
            }
            for (k = 0; k < NV2A_MAX_TEXTURES; k++)
                dot |= NV2A_TEXMODE_DOT_ON(&st, k);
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
            {
                int before = s_compile_bad;
                compile_case(k_dot_cases[i].name, off, text, n, "fs_main");
                if (s_compile_bad != before)
                    bad = 1;
            }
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
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, "x8 = tex0.sample(samp0, uv * pc.tex_scale[0].xy + float2(pc.tex_scale[0].w, pc.tex_oy[0]), bias(pc.tex_bias[0]));")
            || !strstr(text, "x9 = tex1.sample(samp1, (i.t1.xy + ds) * pc.tex_scale[1].xy + float2(pc.tex_scale[1].w, pc.tex_oy[1]), bias(pc.tex_bias[1]));")) {
        printf("FAIL: rt_offset does not add tex_scale.w on the 2D and bump stages\n");
        bad = 1;
    }
    {
        int before = s_compile_bad;
        compile_case("rc-rt-offset", 0, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    st.rt_offset = 0;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "tex_scale[0].w") || strstr(text, "tex_scale[1].w")) {
        printf("FAIL: tex_scale.w without rt_offset\n");
        bad = 1;
    }
    return bad;
}

/* tex_mag (RECOMP_TRACE=tex_mag): the variant measures each 2D stage's
 * unclamped LOD and max's it, one pixel in 64, into buffer 2, and compiles.
 * Without the flag none of it, so the hashed cases above stay the stock text. */
static int tex_mag_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    NV2ACombinerState st;
    int bad = 0, n;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.tex_mag = 1;
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    if (!strstr(text, "device atomic_uint *mag [[buffer(2)]]")
            || !strstr(text, "mag_uv[0] = uv * pc.tex_scale[0].xy;")
            || !strstr(text, "mag_lod[0] = tex0.calculate_unclamped_lod(samp0, mag_uv[0]);")
            || !strstr(text, "device atomic_uint *o = mag + 4u + stage * 4u;")
            || !strstr(text, "atomic_fetch_max_explicit(o + 3u, 33554432u - q.y, memory_order_relaxed);")
            || !strstr(text, "        mag_span(mag, 0u, mag_uv[0]);\n")
            || !strstr(text, "(uint(i.pos.x) & 6u) == 0u && (uint(i.pos.y) & 6u) == 0u")
            || !strstr(text, "mag_put(mag, 3u, mag_lod[3]);")
            || !strstr(text, "uint(m * 1024.0)")) {
        printf("FAIL: the tex_mag variant's text\n");
        bad = 1;
    }
    {
        int before = s_compile_bad;
        compile_case("rc-tex-mag", 0, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    st.tex_mag = 0;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "mag_")) {
        printf("FAIL: tex_mag text without the flag\n");
        bad = 1;
    }
    return bad;
}

/* w_depth (a W-buffered batch, nv2a_w_depth_on): the shader takes zw and
 * WDepth, writes [[depth(any)]] from w / zmax after the cull and the
 * alpha test, and compiles; the vertex program's screen-space epilogue
 * outputs zw and switches z on spec_ctl.w. Without the flag the fragment
 * text has none of it, so the hashed cases above stay the stock text. */
static int wdepth_check(void)
{
    static const uint32_t zero[8];
    static char text[256 * 1024];
    static uint32_t prog[4] = {0, 0x0020001Bu, 0x0836106Cu, 0x2070F800u | 1u};
    static NV2AVshProgram parsed;
    NV2ACombinerState st;
    const char *kill, *atest;
    int bad = 0, n;

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.w_depth = 1;
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0)
        return 1;
    kill = strstr(text, "if (wkill) discard_fragment();");
    atest = strstr(text, "if (pc.atest.z != 0u)");
    if (!strstr(text, D3D8_MSL_VOUT_W) || !strstr(text, D3D8_MSL_WDEPTH)
            || !strstr(text, "fragment FOut fs_main(VOut i [[stage_in]],")
            || !strstr(text, "constant WDepth &wd [[buffer(1)]]")
            || !strstr(text, D3D8_MSL_WDEPTH_BEGIN) || !strstr(text, D3D8_MSL_WDEPTH_END)
            || !kill || !atest || kill < atest
            || strstr(text, D3D8_MSL_WDEPTH_BEGIN) > strstr(text, "float4 x0 =")) {
        printf("FAIL: the w_depth variant's text\n");
        bad = 1;
    }
    {
        int before = s_compile_bad;
        compile_case("rc-wdepth", 0, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    st.w_depth = 0;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "zw") || strstr(text, "WDepth") || strstr(text, "[[depth(")) {
        printf("FAIL: W text without w_depth\n");
        bad = 1;
    }
    d3d8_vsh_parse(prog, 1, &parsed);
    if (d3d8_vsh_generate_msl(&parsed, D3D8_MSL_SCREEN_SPACE, text, (int)sizeof text) <= 0
            || !strstr(text, D3D8_MSL_VOUT_W) || !strstr(text, "    o.zw = pw;\n")
            || !strstr(text, "if (vp.spec_ctl.w != 0u) o.pos.z = 0.5 * o.pos.w;")) {
        printf("FAIL: the vertex epilogue's zw and W mode\n");
        bad = 1;
    }
    /* CRYCB_TO_RGB: the final colour through nv2a_csc. */
    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &st);
    st.fog_input = 1;
    st.csc = 1;
    if ((n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text)) <= 0
            || !strstr(text, "res.rgb = nv2a_csc(res.rgb);")) {
        printf("FAIL: the csc variant's text\n");
        bad = 1;
    } else {
        int before = s_compile_bad;
        compile_case("rc-csc", 0, text, n, "fs_main");
        if (s_compile_bad != before)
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
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "constant uint4 &tex_detile [[buffer(3)]]")
            || !strstr(text, "static inline float4 nv2a_hex(texture2d<float> tx, sampler sm, float2 t, float2 dx,")
            || !strstr(text, "gradient2d(dx, dy));")
            || !strstr(text, "uint n = (q.x ^ q.y) * 1597334673u;")
            || !strstr(text, "float2 hex_dx = dfdx(hex_t) * exp2(pc.tex_bias[0]), hex_dy = dfdy(hex_t) * exp2(pc.tex_bias[0]);")
            || !strstr(text, "        if (tex_detile[0] != 0u) x8 = nv2a_hex(tex0, samp0, hex_t, hex_dx, hex_dy);\n        else\n        x8 = tex0.sample(samp0, uv * pc.tex_scale[0].xy, bias(pc.tex_bias[0]));")) {
        printf("FAIL: the hex_tile variant's text\n");
        bad = 1;
    }
    st.rect_snap = 1;
    st.snap_2d = 1;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (!strstr(text, "        else if (tex_detile[0] != 0u) x8 = nv2a_hex(tex0, samp0, hex_t, hex_dx, hex_dy);\n        else x8 = tex0.sample(samp0, uv, bias(pc.tex_bias[0]));")) {
        printf("FAIL: the hex_tile variant's snap_2d branch\n");
        bad = 1;
    }
    st.hex_tile = 0;
    if (d3d8_combiners_generate_msl(&st, text, (int)sizeof text) <= 0)
        return 1;
    if (strstr(text, "hex") || strstr(text, "detile")) {
        printf("FAIL: hex_tile text without the flag\n");
        bad = 1;
    }
    /* Every hex variant the key can ask for compiles: one stage or four,
     * with rect_snap, snap_2d, hor+'s rt_offset and the W epilogue. */
    for (int v = 0; v < 32; v++) {
        int before = s_compile_bad;
        memset(&st, 0, sizeof st);
        d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u,
                                 (v & 8) ? (1u | 1u << 5 | 1u << 10 | 1u << 15) : 1u, &st);
        st.fog_input = 1;
        st.bump_on = 1;
        st.hex_tile = 1;
        st.rect_snap = v & 1;
        st.snap_2d = (v >> 1) & st.rect_snap;
        st.rt_offset = (v >> 2) & 1;
        st.w_depth = (v >> 4) & 1;
        int n = d3d8_combiners_generate_msl(&st, text, (int)sizeof text);
        if (n <= 0 || !strstr(text, "nv2a_hex(tex0")) {
            printf("FAIL: hex variant %d has no hex read\n", v);
            bad = 1;
            continue;
        }
        compile_case("rc-hex", v, text, n, "fs_main");
        if (s_compile_bad != before)
            bad = 1;
    }
    return bad;
}

int main(void)
{
    static uint32_t prog[NV2A_VS_MAX_INSTRUCTIONS * 4];
    static NV2AVshProgram parsed;
    static char buf[256 * 1024];
    const char *dump = getenv("MSL_DUMP");
    int i, k, n;

#ifdef MSL_HAVE_METAL
    s_compile = !getenv("MSL_NO_COMPILE");
#endif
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
        n = d3d8_vsh_generate_msl(&parsed, 0, buf, (int)sizeof buf);
        absorb("vsh", i, buf, n);
        compile_case("vsh", i, buf, n, "vs_main");
        n = d3d8_vsh_generate_msl(&parsed, D3D8_MSL_SCREEN_SPACE,
                                  buf, (int)sizeof buf);
        absorb("vsh-ss", i, buf, n);
        compile_case("vsh-ss", i, buf, n, "vs_main");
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
        n = d3d8_combiners_generate_msl(&st, buf, (int)sizeof buf);
        absorb("rc", i, buf, n);
        compile_case("rc", i, buf, n, "fs_main");
    }

    if (s_dump)
        fclose(s_dump);
    printf("msl_split: %d programs, %d combiner sets, %lu chars, hash %08x\n",
           NPROG, NCOMB, s_chars, s_hash);
    if (getenv("MSL_EXPECT_OUT")) {
        if (!write_expect(getenv("MSL_EXPECT_OUT"))) {
            fprintf(stderr, "cannot write %s\n", getenv("MSL_EXPECT_OUT"));
            return 2;
        }
        printf("wrote %s\n", getenv("MSL_EXPECT_OUT"));
    }
#ifdef MSL_NO_EXPECT
    printf("FAIL: no expected.h table\n");
    return 1;
#endif
    if (s_compile)
        printf("msl_split: compiled %d cases with Metal, %d failed\n", NCASE, s_compile_bad);
    if (s_compile_bad)
        return 1;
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
    if (alo_check())
        return 1;
    if (s_bad) {
        printf("FAIL: %d of %d cases differ (MSL_DUMP=<file> writes the text)\n",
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
