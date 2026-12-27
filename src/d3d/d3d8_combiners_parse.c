/**
 * NV2A register combiner decoder (see d3d8_combiners_parse.h).
 */

#include "d3d8_combiners_parse.h"
#include "../kernel/nv2a_combiner.h"
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * Combiner Input Parsing
 *
 * Each combiner input is 8 bits:
 *   [3:0] register select (NV2ACombinerRegister value)
 *   [4]   alpha channel (else RGB, or blue in an alpha portion)
 *   [7:5] input mapping mode (NV2AInputMapping value)
 *
 * The XDK's D3DRS_PS* render states hold the words the hardware
 * registers take, so both paths parse the same layout: the field table
 * in src/kernel/nv2a_combiner.h, which the CPU evaluator reads too.
 * ================================================================ */

static void parse_combiner_input(uint32_t packed, NV2ACombinerInput *input)
{
    input->reg       = (NV2ACombinerRegister)NV2A_RC_IN_REG(packed);
    input->alpha_rep = (int)NV2A_RC_IN_ALPHA(packed);
    input->mapping   = (NV2AInputMapping)NV2A_RC_IN_MAP(packed);
}

/** An input word: [31:24]=A [23:16]=B [15:8]=C [7:0]=D. */
static void parse_four_inputs(uint32_t dword, NV2ACombinerInput inputs[4])
{
    int k;
    for (k = 0; k < 4; k++)
        parse_combiner_input(NV2A_RC_IN(dword, k), &inputs[k]);
}

/** RGB output word: see NV2ACombinerOutput. */
static void parse_rgb_output(uint32_t dword, NV2ACombinerOutput *output)
{
    output->cd_dst     = (NV2ACombinerRegister)((dword >>  0) & 0xF);
    output->ab_dst     = (NV2ACombinerRegister)((dword >>  4) & 0xF);
    output->sum_dst    = (NV2ACombinerRegister)((dword >>  8) & 0xF);
    output->cd_dot     = (int)NV2A_RC_OUT_CD_DOT(dword);
    output->ab_dot     = (int)NV2A_RC_OUT_AB_DOT(dword);
    output->mux_sum    = (int)NV2A_RC_OUT_MUX(dword);
    output->output_map = (NV2AOutputMapping)NV2A_RC_OUT_MAP(dword);
    output->cd_blue_to_alpha = (int)NV2A_RC_OUT_CD_B2A(dword);
    output->ab_blue_to_alpha = (int)NV2A_RC_OUT_AB_B2A(dword);
}

/** Alpha output word: the RGB word's layout -- destinations, mux [14],
 * mapping [17:15] -- with no dot products or blue-to-alpha. The XDK builds
 * both with the one PS_COMBINEROUTPUTS macro, flags << 12, as xemu's psh.c
 * reads them. A shadow resolve seen in one title (aocw 00020800: tex0.a + tex0.a,
 * times 4) shows bit 17 is the mapping's: read as [15:13] the x4 was lost
 * and a one-layer shadow came out 1/10 as dark as on xemu. */
static void parse_alpha_output(uint32_t dword, NV2ACombinerOutput *output)
{
    output->cd_dst     = (NV2ACombinerRegister)((dword >>  0) & 0xF);
    output->ab_dst     = (NV2ACombinerRegister)((dword >>  4) & 0xF);
    output->sum_dst    = (NV2ACombinerRegister)((dword >>  8) & 0xF);
    output->mux_sum    = (int)NV2A_RC_OUT_MUX(dword);
    output->output_map = (NV2AOutputMapping)NV2A_RC_OUT_MAP(dword);
}

/* ================================================================
 * Register Decoding
 * ================================================================ */

void d3d8_combiners_from_regs(const uint32_t cicw[8], const uint32_t aicw[8],
                              const uint32_t cocw[8], const uint32_t aocw[8],
                              uint32_t control, uint32_t fcw0, uint32_t fcw1,
                              uint32_t stage_modes, NV2ACombinerState *state)
{
    int i;

    memset(state, 0, sizeof(*state));
    state->num_stages = (int)NV2A_RC_CTL_STAGES(control);
    if (state->num_stages > NV2A_MAX_COMBINER_STAGES)
        state->num_stages = NV2A_MAX_COMBINER_STAGES;
    state->mux_msb = (int)NV2A_RC_CTL_MUX_MSB(control);
    state->uniq_c0 = (int)NV2A_RC_CTL_UNIQ_C0(control);
    state->uniq_c1 = (int)NV2A_RC_CTL_UNIQ_C1(control);

    /* Only the active stages count: the rest stay zero, so states that
     * differ only in unused stages share a shader. */
    for (i = 0; i < state->num_stages; i++) {
        parse_four_inputs(cicw[i], state->stages[i].rgb_input);
        parse_four_inputs(aicw[i], state->stages[i].alpha_input);
        parse_rgb_output(cocw[i], &state->stages[i].rgb_output);
        parse_alpha_output(aocw[i], &state->stages[i].alpha_output);
    }

    parse_four_inputs(fcw0, &state->final_input[0]);          /* A B C D */
    for (i = 0; i < 3; i++)                                     /* E F G */
        parse_combiner_input(NV2A_RC_IN(fcw1, i), &state->final_input[4 + i]);
    state->final_flags = fcw1 & (NV2A_RC_FC1_R0_INV | NV2A_RC_FC1_V1_INV
                                 | NV2A_RC_FC1_SUM_CLAMP);

    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        state->tex_mode[i] = (NV2ATextureMode)((stage_modes >> (5 * i)) & 0x1F);
}

/* Appends n bytes of src to out (cap room) at *o; 0 when it does not fit. */
static int alo_put(char *out, int cap, int *o, const char *src, int n)
{
    if (*o + n >= cap)
        return 0;
    memcpy(out + *o, src, (size_t)n);
    *o += n;
    return 1;
}

int d3d8_combiners_alo_splice(char *buf, int len, int bufsize, const char *pro,
                              const char *epi, const char *const *reps, int hlsl_bias)
{
    static const char sample[] = ".Sample(";
    char *b = strstr(buf, D3D8_ALO_BEGIN), *e;
    char *copy;
    int o = 0, cap, i, ok = 1;
    const char *p;

    if (!b || !(e = strstr(b, D3D8_ALO_END)))
        return -1;
    cap = bufsize;
    copy = (char *)malloc((size_t)cap);
    if (!copy)
        return -1;
    ok &= alo_put(copy, cap, &o, buf, (int)(b - buf));
    ok &= alo_put(copy, cap, &o, pro, (int)strlen(pro));
    for (p = b + strlen(D3D8_ALO_BEGIN); ok && p < e;) {
        int hit = 0;
        for (i = 0; reps && reps[i] && reps[i + 1]; i += 2) {
            size_t fl = strlen(reps[i]);
            if ((size_t)(e - p) >= fl && !memcmp(p, reps[i], fl)) {
                ok &= alo_put(copy, cap, &o, reps[i + 1], (int)strlen(reps[i + 1]));
                p += fl;
                hit = 1;
                break;
            }
        }
        if (hit)
            continue;
        if (hlsl_bias && (size_t)(e - p) >= sizeof sample - 1
                && !memcmp(p, sample, sizeof sample - 1)) {
            /* .Sample(args) -> .SampleBias(args, occ_lo) */
            const char *q = p + sizeof sample - 1;
            int depth = 1;
            while (q < e && depth) {
                if (*q == '(')
                    depth++;
                else if (*q == ')')
                    depth--;
                q++;
            }
            if (depth) {
                ok = 0;
                break;
            }
            ok &= alo_put(copy, cap, &o, ".SampleBias(", 12);
            ok &= alo_put(copy, cap, &o, p + sizeof sample - 1,
                          (int)(q - 1 - (p + sizeof sample - 1)));
            ok &= alo_put(copy, cap, &o, ", occ_lo)", 9);
            p = q;
            continue;
        }
        ok &= alo_put(copy, cap, &o, p, 1);
        p++;
    }
    ok &= alo_put(copy, cap, &o, epi, (int)strlen(epi));
    /* then the original, markers and all (they are comments) */
    ok &= alo_put(copy, cap, &o, b, len - (int)(b - buf));
    if (!ok || o >= bufsize) {
        free(copy);
        return -1;
    }
    memcpy(buf, copy, (size_t)o);
    buf[o] = 0;
    free(copy);
    return o;
}

int d3d8_alo_from_text(const char *stock, const char *begin, const char *end,
                       const char *alpha, const char *occ_alpha, const char *pro,
                       const char *epi, const char *const *reps, int hlsl_bias,
                       char *out, int cap)
{
    const char *b = strstr(stock, begin), *e = b ? strstr(b, end) : NULL;
    const char *a = e ? strstr(e, alpha) : NULL;
    int o = 0, ok = 1;

    if (!a)
        return -1;
    ok &= alo_put(out, cap, &o, stock, (int)(b - stock));
    ok &= alo_put(out, cap, &o, D3D8_ALO_BEGIN, (int)strlen(D3D8_ALO_BEGIN));
    ok &= alo_put(out, cap, &o, b, (int)(e - b));
    ok &= alo_put(out, cap, &o, D3D8_ALO_END, (int)strlen(D3D8_ALO_END));
    ok &= alo_put(out, cap, &o, e, (int)(a - e));
    ok &= alo_put(out, cap, &o, occ_alpha, (int)strlen(occ_alpha));
    a += strlen(alpha);
    ok &= alo_put(out, cap, &o, a, (int)strlen(a));
    if (!ok)
        return -1;
    out[o] = 0;
    return d3d8_combiners_alo_splice(out, o, cap, pro, epi, reps, hlsl_bias);
}
