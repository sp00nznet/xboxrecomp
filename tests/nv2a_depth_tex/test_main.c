/* Depth textures (D16 0x2C, D24S8 0x2A and their linear forms) in the code
 * both GPU backends share: the SZ_DEPTH formats are swizzled, sized by the
 * format word's log2 fields (Breakdown read its 256x256 Z16 shadow map as
 * the stale 640x448 rect of the last linear texture); their depth bits and
 * the shadow compare's host function (the sides swapped for a comparison
 * sampler); the pixel-shader key; and the HLSL and MSL the combiner
 * generators emit for a shadow-map stage (a depth texture with a
 * comparison sampler, the projected reference over the format's range),
 * none of it in a stock draw's text. On macOS the MSL is compiled with
 * Metal. */
#include <stdio.h>
#include <string.h>
#include "nv2a_backend_common.h"
#include "d3d8_hlsl.h"
#include "d3d8_msl.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

#ifdef MSL_HAVE_METAL
int msl_compile(const char *src, const char *fn, char *err, int errsize);
#endif

static uint32_t resolve_id(uint32_t offset) { return offset; }

int main(void)
{
    static uint32_t regs[4][16];
    static uint8_t set[4][16];
    static char text[256 * 1024], stock[256 * 1024];
    static const uint32_t zero[8];
    static uint8_t mem[256 * 256 * 4];
    static uint32_t out[256 * 256];
    struct nv2a_stage st[4];
    NV2ACombinerState cs;
    int n;

    /* The formats: the SZ_DEPTH ones swizzled, their linear twins and
     * texel sizes, the depth bits. */
    CHECK(d3d8_format_is_swizzled(0x2A) && d3d8_format_is_swizzled(0x2B));
    CHECK(d3d8_format_is_swizzled(0x2C) && d3d8_format_is_swizzled(0x2D));
    CHECK(!d3d8_format_is_swizzled(0x2E) && !d3d8_format_is_swizzled(0x30));
    CHECK(nv2a_tex_size_from_format(0x2C) && !nv2a_tex_size_from_format(0x30));
    CHECK(nv2a_tex_linear_twin(0x2C) == 0x30 && nv2a_tex_linear_twin(0x2A) == 0x2E);
    CHECK(nv2a_tex_texel_bytes(0x30) == 2 && nv2a_tex_texel_bytes(0x2E) == 4);
    CHECK(nv2a_tex_extent(0x2C, 256, 256, 0, 1) == 256 * 256 * 2);
    CHECK(nv2a_tex_extent(0x2A, 512, 512, 0, 1) == 512 * 512 * 4);
    CHECK(nv2a_tex_extent(0x30, 640, 448, 1280, 1) == 1280 * 448);
    CHECK(nv2a_tex_depth_bits(0x2C) == 16 && nv2a_tex_depth_bits(0x2D) == 16);
    CHECK(nv2a_tex_depth_bits(0x30) == 16 && nv2a_tex_depth_bits(0x31) == 16);
    CHECK(nv2a_tex_depth_bits(0x2A) == 24 && nv2a_tex_depth_bits(0x2E) == 24);
    CHECK(nv2a_tex_depth_bits(0x06) == 0 && nv2a_tex_depth_bits(0x12) == 0
          && nv2a_tex_depth_bits(0x35) == 0);
    /* SET_SHADOW_DEPTH_FUNC passes where texel func ref; a host comparison
     * sampler where ref func texel: the ordered functions swap sides. */
    CHECK(nv2a_shadow_func_host(0) == 0 && nv2a_shadow_func_host(7) == 7);
    CHECK(nv2a_shadow_func_host(2) == 2 && nv2a_shadow_func_host(5) == 5);
    CHECK(nv2a_shadow_func_host(1) == 4 && nv2a_shadow_func_host(4) == 1);
    CHECK(nv2a_shadow_func_host(3) == 6 && nv2a_shadow_func_host(6) == 3);

    /* The decode from guest memory (the CPU path, and a GPU backend with no
     * buffer behind the texture): a Y16 grey of the depth's top byte. */
    memset(mem, 0, sizeof mem);
    ((uint16_t *)mem)[0] = 0xABCDu;
    nv2a_tex_decode(mem, 0x30, 2, 1, 4, 1, NULL, 0, out);
    CHECK(out[0] == 0xFFABABABu && out[1] == 0xFF000000u);
    ((uint32_t *)mem)[0] = 0x12345678u;
    nv2a_tex_decode(mem, 0x2E, 2, 1, 8, 1, NULL, 0, out);
    CHECK(out[0] == 0xFF121212u);
    memset(mem, 0, sizeof mem);
    ((uint16_t *)mem)[0] = 0x8000u;   /* swizzled: texel (0, 0) first */
    nv2a_tex_decode(mem, 0x2C, 4, 4, 0, 1, NULL, 0, out);
    CHECK(out[0] == 0xFF808080u && out[1] == 0xFF000000u);

    /* Four stages: 0 a D16 256x256 PROJECT3D (2), as Breakdown's shadow
     * map over the room; 1 a D16 PROJECT2D (1); 2 a swizzled A8R8G8B8 2D;
     * 3 a D24S8 512x512 off. The image rect is a stale 640x448 of the last
     * linear texture: the size comes from the format word. */
    for (n = 0; n < 4; n++) {
        regs[n][0x00 / 4] = 0x1630000u + 0x10000u * (uint32_t)n;
        regs[n][0x04 / 4] = (n == 2 ? 0x06u : n == 3 ? 0x2Au : 0x2Cu) << 8
                          | (n == 3 ? 9u : 8u) << 20 | (n == 3 ? 9u : 8u) << 24
                          | 1u << 16 | 2u << 4;
        regs[n][0x0C / 4] = 1u << 30;
        regs[n][0x10 / 4] = 2560u << 16;
        regs[n][0x14 / 4] = 0x02022000u;
        regs[n][0x1C / 4] = 640u << 16 | 448u;
        set[n][0x0C / 4] = 1;
    }
    for (n = 0; n < 4; n++)
        nv2a_stage_decode(n, regs[n], set[n], 1, 2u | 1u << 5 | 1u << 10,
                          resolve_id, NV2A_STAGE_PITCH_LINEAR, &st[n]);
    CHECK(st[0].width == 256 && st[0].height == 256 && st[0].pitch == 0);
    CHECK(st[0].color == 0x2C && st[0].mode == 2 && st[0].raw_mode == 2);
    CHECK(st[1].mode == 1 && st[2].mode == 1 && st[3].mode == 0);
    CHECK(nv2a_stage_ps_mode(&st[0], 0) == 1u && nv2a_stage_ps_mode(&st[1], 1) == 1u);
    /* The key: two bits a stage, the depth bits / 8, for the depth stages
     * sampled as 2D; the colour stage and the stage that is off key none. */
    CHECK(nv2a_ps_depth_key(st) == (2u | 2u << 2));
    {
        struct nv2a_stage c[4];
        memcpy(c, st, sizeof c);
        c[3].mode = 1;
        CHECK(nv2a_ps_depth_key(c) == (2u | 2u << 2 | 3u << 6));
        /* A cube read of a cube depth texture is no shadow map. */
        memcpy(c, st, sizeof c);
        regs[0][0x04 / 4] |= 1u << 2;
        nv2a_stage_decode(0, regs[0], set[0], 1, 3u | 1u << 5 | 1u << 10,
                          resolve_id, NV2A_STAGE_PITCH_LINEAR, &c[0]);
        regs[0][0x04 / 4] &= ~(1u << 2);
        CHECK(nv2a_stage_ps_mode(&c[0], 0) == 3u);
        CHECK(nv2a_ps_depth_key(c) == 2u << 2);
    }

    /* The generated text. Stock first: no depth stage, none of it. */
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u,
                             1u | 1u << 5 | 1u << 10, &cs);
    cs.fog_input = 1;
    cs.bump_on = 1;
    CHECK(d3d8_combiners_generate_hlsl(&cs, stock, (int)sizeof stock) > 0);
    CHECK(!strstr(stock, "SampleCmp") && !strstr(stock, "SamplerComparisonState")
          && !strstr(stock, "Texture2D<float>"));
    /* The same state with stages 0 and 1 over D16: a depth texture with a
     * comparison sampler each, the reference from z / w for the PROJECT3D
     * stage (tex_mode 2) and 0 for the 2D one, over the 16-bit range; the
     * colour stage reads as before. */
    cs.tex_depth[0] = 16;
    cs.tex_depth[1] = 16;
    CHECK(d3d8_combiners_generate_hlsl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "Texture2D<float> tex0 : register(t0);"));
    CHECK(strstr(text, "SamplerComparisonState samp0 : register(s0);"));
    CHECK(strstr(text, "SamplerComparisonState samp1 : register(s1);"));
    CHECK(strstr(text, "Texture2D tex2 : register(t2);"));
    CHECK(strstr(text, "SamplerState samp2 : register(s2);"));
    CHECK(strstr(text, "if (tex_mode[0] == 2u) { if (tc.w != 0.0) { uv /= tc.w; ref = tc.z / tc.w; } }"));
    CHECK(strstr(text, "ref = saturate(ref * (1.0 / 65535.0));"));
    CHECK(strstr(text, "x8 = tex0.SampleCmpLevelZero(samp0, uv, ref).xxxx;"));
    CHECK(strstr(text, "x9 = tex1.SampleCmpLevelZero(samp1, uv, ref).xxxx;"));
    CHECK(strstr(text, "x10 = tex2.Sample(samp2, uv * tex_scale[2].xy);"));
    /* A 24-bit map's range. */
    cs.tex_depth[1] = 24;
    CHECK(d3d8_combiners_generate_hlsl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "ref = saturate(ref * (1.0 / 16777215.0));"));
    CHECK(strstr(text, "ref = saturate(ref * (1.0 / 65535.0));"));
    /* Hor+ (rt_offset): the map's guest columns sit between the pads, so
     * the uv takes the padded target's offset (tex_scale.w), as a render
     * target stage's. */
    cs.rt_offset = 1;
    CHECK(d3d8_combiners_generate_hlsl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "uv = uv * tex_scale[0].xy + float2(tex_scale[0].w, tex_oy[0]);"));
    CHECK(strstr(text, "uv = uv * tex_scale[1].xy + float2(tex_scale[1].w, tex_oy[1]);"));
    CHECK(d3d8_combiners_generate_msl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "uv = uv * pc.tex_scale[0].xy + float2(pc.tex_scale[0].w, pc.tex_oy[0]);"));
    cs.rt_offset = 0;
    /* A depth texture under a cube read is sampled as its decode. */
    cs.tex_depth[1] = 0;
    cs.tex_mode[0] = NV2A_TEXMODE_CUBEMAP;
    CHECK(d3d8_combiners_generate_hlsl(&cs, text, (int)sizeof text) > 0);
    CHECK(!strstr(text, "SampleCmp") && strstr(text, "TextureCube tex0"));
    cs.tex_mode[0] = NV2A_TEXMODE_2D;
    cs.tex_depth[1] = 16;

    /* The MSL: the same shape, a depth2d texture and sample_compare. */
    cs.tex_depth[0] = 0;
    cs.tex_depth[1] = 0;
    CHECK(d3d8_combiners_generate_msl(&cs, stock, (int)sizeof stock) > 0);
    CHECK(!strstr(stock, "sample_compare") && !strstr(stock, "depth2d"));
    cs.tex_depth[0] = 16;
    cs.tex_depth[1] = 16;
    CHECK(d3d8_combiners_generate_msl(&cs, text, (int)sizeof text) > 0);
    CHECK(strstr(text, "depth2d<float> tex0 [[texture(0)]], sampler samp0 [[sampler(0)]]"));
    CHECK(strstr(text, "depth2d<float> tex1 [[texture(1)]]"));
    CHECK(strstr(text, "texture2d<float> tex2 [[texture(2)]]"));
    CHECK(strstr(text, "if (pc.tex_mode[0] == 2u) { if (tc.w != 0.0) { uv /= tc.w; ref = tc.z / tc.w; } }"));
    CHECK(strstr(text, "x8 = float4(tex0.sample_compare(samp0, uv, ref));"));
    CHECK(strstr(text, "x9 = float4(tex1.sample_compare(samp1, uv, ref));"));
#ifdef MSL_HAVE_METAL
    {
        char err[2048];
        if (msl_compile(text, "fs_main", err, (int)sizeof err) != 0) {
            printf("FAIL: the MSL does not compile: %s\n", err);
            return 1;
        }
    }
#endif
    printf("nv2a_depth_tex: all passed\n");
    return 0;
}
