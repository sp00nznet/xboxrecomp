/* SET_CONTROL0 CRYCB_TO_RGB. Breakdown's intro movie binds a
 * YUY2 texture with CONTROL0 0x10100001 and a combiner program that scales
 * red from zero and green and blue about 0.5: the NV2A samples the texture
 * raw (Y, Cb, Cr) and converts the combiners' output. Converting at the
 * texture ran those gains on RGB and tinted the movie blue. Checked: the
 * stages that go up raw, the raw byte order, the conversion against the
 * stock texel decoder, and the generated HLSL and MSL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend_common.h"
#include "d3d8_hlsl.h"
#include "d3d8_msl.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int chan_diff(uint32_t a, uint32_t b)
{
    int k, m = 0;
    for (k = 0; k < 32; k += 8) {
        int d = abs((int)(a >> k & 0xFF) - (int)(b >> k & 0xFF));
        if (d > m)
            m = d;
    }
    return m;
}

int main(void)
{
    static char text[256 * 1024];
    static const uint32_t zero[8];
    struct nv2a_stage st[4];
    NV2ACombinerState cs;
    uint8_t px[4 * 4];
    uint32_t raw[8], ref[8];
    int n, y, u, v, worst = 0;

    /* The mode field and which stages go up raw. */
    CHECK(nv2a_csc_mode(0x10100001u) == NV2A_CSC_CRYCB);
    CHECK(nv2a_csc_mode(0x00100001u) == 0 && nv2a_csc_mode(0x20000000u) == 2);
    memset(st, 0, sizeof st);
    st[0].on = 1;
    st[0].color = 0x24;
    st[0].mode = st[0].raw_mode = 1;
    st[1].on = 1;
    st[1].color = 0x12;     /* A8R8G8B8: never raw */
    st[1].mode = st[1].raw_mode = 1;
    st[2].on = 1;
    st[2].color = 0x25;
    st[2].mode = st[2].raw_mode = 1;
    CHECK(nv2a_ps_yuv_key(st, 0x10100001u) == 0x5u);
    CHECK(nv2a_ps_yuv_key(st, 0x00100001u) == 0);   /* PASS: stock */
    CHECK(nv2a_ps_yuv_key(st, 0x20100001u) == 0);   /* SCRYSCB: not done */
    st[2].mode = st[2].raw_mode = 0;                 /* a stage that fetches nothing */
    CHECK(nv2a_ps_yuv_key(st, 0x10100001u) == 0x1u);
    /* a cube bind keeps the conversion at the texture on both backends */
    st[0].cube = 1;
    st[0].width = st[0].height = 16;
    st[0].mode = st[0].raw_mode = 3;
    CHECK(nv2a_stage_cube_bind(&st[0], nv2a_stage_ps_mode(&st[0], 0)));
    CHECK(nv2a_ps_yuv_key(st, 0x10100001u) == 0);
    st[0].cube = 0;
    st[0].mode = st[0].raw_mode = 1;

    /* The raw order: Y in red, Cb in green, Cr in blue, the pair's chroma. */
    {
        const uint8_t yuy2[8] = { 0x10, 0x80, 0xEB, 0x40, 0x50, 0x11, 0x60, 0xF0 };
        const uint8_t uyvy[8] = { 0x80, 0x10, 0x40, 0xEB, 0x11, 0x50, 0xF0, 0x60 };
        nv2a_tex_decode_yuv_raw(yuy2, 0x24, 4, 1, 8, raw);
        CHECK(raw[0] == 0xFF108040u && raw[1] == 0xFFEB8040u);
        CHECK(raw[2] == 0xFF5011F0u && raw[3] == 0xFF6011F0u);
        nv2a_tex_decode_yuv_raw(uyvy, 0x25, 4, 1, 8, ref);
        CHECK(!memcmp(raw, ref, 4 * sizeof raw[0]));
        /* the pitch steps rows */
        {
            uint8_t two[16];
            memcpy(two, yuy2, 4);
            memset(two + 4, 0xAA, 4);
            memcpy(two + 8, yuy2 + 4, 4);
            nv2a_tex_decode_yuv_raw(two, 0x24, 2, 2, 8, raw);
            CHECK(raw[0] == 0xFF108040u && raw[3] == 0xFF6011F0u);
        }
    }

    /* Raw then the conversion is the stock texel decoder within rounding,
     * both formats, across the range. */
    for (y = 0; y < 256; y += 5)
        for (u = 0; u < 256; u += 17)
            for (v = 0; v < 256; v += 17) {
                int f;
                for (f = 0; f < 2; f++) {
                    uint32_t fmt = f ? 0x25u : 0x24u;
                    if (fmt == 0x24) {
                        px[0] = (uint8_t)y; px[1] = (uint8_t)u;
                        px[2] = (uint8_t)(255 - y); px[3] = (uint8_t)v;
                    } else {
                        px[0] = (uint8_t)u; px[1] = (uint8_t)y;
                        px[2] = (uint8_t)v; px[3] = (uint8_t)(255 - y);
                    }
                    nv2a_tex_decode(px, fmt, 2, 1, 4, 1, NULL, 0, ref);
                    nv2a_tex_decode_yuv_raw(px, fmt, 2, 1, 4, raw);
                    for (n = 0; n < 2; n++) {
                        int d = chan_diff(nv2a_csc_crycb(raw[n]), ref[n]);
                        if (d > worst)
                            worst = d;
                    }
                }
            }
    CHECK(worst <= 1);
    /* black and white */
    CHECK(nv2a_csc_crycb(0xFF108080u) == 0xFF000000u);
    CHECK(nv2a_csc_crycb(0xFFEB8080u) == 0xFFFFFFFFu);

    /* The generators: nv2a_csc on the final colour only with csc set. */
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, 1u, &cs);
    cs.fog_input = 1;
    cs.bump_on = 1;
    CHECK(d3d8_combiners_generate_hlsl(&cs, text, (int)sizeof text) > 0);
    CHECK(!strstr(text, "nv2a_csc"));
    CHECK(d3d8_combiners_generate_msl(&cs, text, (int)sizeof text) > 0);
    CHECK(!strstr(text, "nv2a_csc"));
    cs.csc = 1;
    CHECK(d3d8_combiners_generate_hlsl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "float3 nv2a_csc(float3 c)"));
    /* the shader's constants are nv2a_csc_crycb's */
    CHECK(strstr(text, "1.164383") && strstr(text, "1.596027") && strstr(text, "0.391762")
          && strstr(text, "0.812968") && strstr(text, "2.017232"));
    CHECK(strstr(text, "res.rgb = nv2a_csc(res.rgb);"));
    CHECK(strstr(text, "res.rgb = nv2a_csc(res.rgb);") > strstr(text, "res = float4("));
    CHECK(d3d8_combiners_generate_msl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "float3 nv2a_csc(float3 c)"));
    /* the shader's constants are nv2a_csc_crycb's */
    CHECK(strstr(text, "1.164383") && strstr(text, "1.596027") && strstr(text, "0.391762")
          && strstr(text, "0.812968") && strstr(text, "2.017232"));
    CHECK(strstr(text, "res.rgb = nv2a_csc(res.rgb);"));
    CHECK(strstr(text, "res.rgb = nv2a_csc(res.rgb);") > strstr(text, "res = float4("));

    printf("nv2a_csc: ok (worst channel error %d)\n", worst);
    return 0;
}
