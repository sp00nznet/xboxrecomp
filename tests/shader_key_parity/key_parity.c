/*
 * shader_key_parity: the three shader emitters (HLSL, MSL, GLSL ES) agree on
 * what matters (gles-backend design D7). For each bit of the 39-word combiner
 * key (nv2a_ps_key_build's layout, through nv2a_ps_key_state as the
 * backends use it) over a set of base keys, and each bit of a vertex
 * program's instruction words over a set of programs, the bit is flipped and
 * each emitter's text compared with its text for the base: the three change
 * together or none does. A feature added to one emitter and not the others
 * then fails here, not in a golden.
 *
 * Known gaps, each named: the GLSL emitter refuses (-1) textures.detile
 * (key[36] bit 5) and RECOMP_TRACE=tex_mag (bit 4) until P6. A new gap must
 * be added to k_gaps with its reason, or the emitter fixed.
 *
 * PARITY_VERBOSE=1 prints every disagreement, not the first few.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_glsl.h"
#include "d3d8_hlsl.h"
#include "d3d8_msl.h"
#include "nv2a_backend_common.h"   /* NV2A_PS_KEY_WORDS, nv2a_ps_key_state */

#define TEXT 262144

static uint32_t s_seed = 0x5eed1234u;
static uint32_t rnd(void)
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return s_seed ^ (s_seed >> 15);
}

/* The bits GLSL leaves to P6: the emitter refuses a state with them. */
static const struct { int word, bit; const char *why; } k_gaps[] = {
    { 36, 4, "tex_mag (RECOMP_TRACE=tex_mag): SSBO atomics and an LOD query, P6" },
    { 36, 5, "hex_tile (textures.detile): the GLSL HEX helper, P6" },
};

static int gap(int word, int bit)
{
    size_t i;
    for (i = 0; i < sizeof k_gaps / sizeof k_gaps[0]; i++)
        if (k_gaps[i].word == word && k_gaps[i].bit == bit)
            return 1;
    return 0;
}

struct texts {
    char h[TEXT], m[TEXT], g[TEXT];
    int nh, nm, ng;
};

static void gen_ps(const uint32_t key[NV2A_PS_KEY_WORDS], struct texts *t)
{
    NV2ACombinerState st;
    nv2a_ps_key_state(key, &st);
    t->nh = d3d8_combiners_generate_hlsl(&st, t->h, TEXT);
    t->nm = d3d8_combiners_generate_msl(&st, t->m, TEXT);
    /* occ_grid's alpha_lo (key[36] bits 28-31) is only ever set on an
     * alpha-tested batch, whose GLSL program the backend keys with the alpha
     * test: the GLSL emitter makes the variant only there. */
    t->ng = d3d8_combiners_generate_glsl(&st, st.alpha_lo > 1 ? D3D8_GLSL_ALPHA_TEST : 0u, t->g,
                                         TEXT);
}

static int differs(const char *a, int na, const char *b, int nb)
{
    return na != nb || (na > 0 && memcmp(a, b, (size_t)na));
}

static int s_fail, s_shown, s_verbose;

static void report(const char *what, int base, int word, int bit, int ch, int cm, int cg)
{
    s_fail++;
    if (s_verbose || ++s_shown <= 12)
        printf("FAIL: %s base %d, word %d bit %d changes HLSL %d, MSL %d, GLSL %d\n",
               what, base, word, bit, ch, cm, cg);
}

/* A base key: random registers and a stage mode set that makes the variant
 * bits matter (2D, bump, dot, cube, 3D, clip plane, passthrough). */
static void base_key(int b, uint32_t key[NV2A_PS_KEY_WORDS])
{
    static const uint32_t mode_sets[][4] = {
        { 1, 1, 1, 1 },   /* 2D everywhere: snap, signed, hor+ */
        { 1, 6, 7, 0 },   /* BUMPENVMAP, _LUM */
        { 1, 0x11, 0x11, 0x0C },   /* the water's dot chain */
        { 3, 2, 5, 4 },   /* cube, 3D, CLIPPLANE, PASSTHRU */
        { 1, 0x0F, 0x10, 0x09 },   /* the dependent reads */
        { 1, 1, 0x11, 0x0B },
    };
    const uint32_t *ms = mode_sets[b % (int)(sizeof mode_sets / sizeof mode_sets[0])];
    int k;
    for (k = 0; k < 35; k++)
        key[k] = rnd();
    key[32] = (key[32] & ~0xFFu) | (1u + (uint32_t)b % 8u);   /* 1-8 general stages */
    key[35] = ms[0] | ms[1] << 5 | ms[2] << 10 | ms[3] << 15;
    key[36] = (b & 1) ? 1u : 0u;   /* half the bases at a render scale */
    key[37] = 0x00000210u | (b & 2 ? 0xF0000000u & rnd() : 0u);
    key[38] = 0;
}

static int ps_parity(void)
{
    static struct texts base, flip;
    uint32_t key[NV2A_PS_KEY_WORDS], k2[NV2A_PS_KEY_WORDS];
    int b, w, bit, checked = 0;

    for (b = 0; b < 12; b++) {
        base_key(b, key);
        gen_ps(key, &base);
        if (base.nh <= 0 || base.nm <= 0 || base.ng <= 0) {
            printf("FAIL: base %d: an emitter made no text (%d %d %d)\n", b, base.nh, base.nm,
                   base.ng);
            s_fail++;
            continue;
        }
        for (w = 0; w < NV2A_PS_KEY_WORDS; w++)
            for (bit = 0; bit < 32; bit++) {
                int ch, cm, cg;
                memcpy(k2, key, sizeof k2);
                k2[w] ^= 1u << bit;
                gen_ps(k2, &flip);
                ch = differs(base.h, base.nh, flip.h, flip.nh);
                cm = differs(base.m, base.nm, flip.m, flip.nm);
                cg = differs(base.g, base.ng, flip.g, flip.ng);
                checked++;
                if (gap(w, bit) && ((key[w] >> bit) & 1u) == 0u) {
                    /* set: the GLSL emitter refuses it */
                    if (flip.ng != -1) {
                        printf("FAIL: gap word %d bit %d is no longer refused by GLSL:"
                               " remove it from k_gaps\n", w, bit);
                        s_fail++;
                    }
                    continue;
                }
                if (ch != cm || cm != cg)
                    report("ps", b, w, bit, ch, cm, cg);
            }
    }
    printf("shader_key_parity: %d combiner-key flips over 12 bases\n", checked);
    return 0;
}

/* The vertex side: each instruction-word bit of random programs, and the
 * screen-space flag, change the three texts together. */
static int vs_parity(void)
{
    static struct texts base, flip;
    static uint32_t prog[16 * 4], p2[16 * 4];
    static NV2AVshProgram parsed;
    int n, len, i, bit, checked = 0, k;

    for (n = 0; n < 24; n++) {
        len = 1 + (int)(rnd() % 8);
        for (k = 0; k < len * 4; k++)
            prog[k] = rnd();
        for (k = 0; k < len; k++)
            prog[k * 4 + 3] &= ~1u;
        prog[(len - 1) * 4 + 3] |= 1u;
        for (i = -1; i < len * 4 * 32; i++) {
            struct texts *t = i < 0 ? &base : &flip;
            int ch, cm, cg;
            memcpy(p2, prog, sizeof p2);
            if (i >= 0) {
                if (i / 32 % 4 == 3 && i % 32 == 0)
                    continue;   /* the final flag: a different length, not a bit */
                p2[i / 32] ^= 1u << (i % 32);
            }
            d3d8_vsh_parse(p2, len, &parsed);
            t->nh = d3d8_vsh_generate_hlsl_ex(&parsed, NV2A_VSH_HLSL_SCREEN_SPACE, t->h, TEXT);
            t->nm = d3d8_vsh_generate_msl(&parsed, D3D8_MSL_SCREEN_SPACE, t->m, TEXT);
            t->ng = d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE, t->g, TEXT);
            if (i < 0)
                continue;
            ch = differs(base.h, base.nh, flip.h, flip.nh);
            cm = differs(base.m, base.nm, flip.m, flip.nm);
            cg = differs(base.g, base.ng, flip.g, flip.ng);
            checked++;
            if (ch != cm || cm != cg)
                report("vs", n, i / 32, i % 32, ch, cm, cg);
        }
        /* The screen-space flag itself. */
        d3d8_vsh_parse(prog, len, &parsed);
        flip.nh = d3d8_vsh_generate_hlsl_ex(&parsed, 0, flip.h, TEXT);
        flip.nm = d3d8_vsh_generate_msl(&parsed, 0, flip.m, TEXT);
        flip.ng = d3d8_vsh_generate_glsl(&parsed, 0, flip.g, TEXT);
        if (!differs(base.h, base.nh, flip.h, flip.nh) || !differs(base.m, base.nm, flip.m, flip.nm)
                || !differs(base.g, base.ng, flip.g, flip.ng))
            report("vs screen-space flag", n, -1, -1, 1, 1, 1);
    }
    printf("shader_key_parity: %d vertex-program bit flips over 24 programs\n", checked);
    return 0;
}

int main(void)
{
    s_verbose = getenv("PARITY_VERBOSE") != NULL;
    ps_parity();
    vs_parity();
    if (s_fail) {
        printf("FAIL: %d disagreements between the emitters\n", s_fail);
        return 1;
    }
    printf("done\n");
    return 0;
}
