/**
 * NV2A state logic shared by the pushbuffer backends.
 *
 * Everything here is API-independent: it turns NV2A register values and
 * guest memory into plain numbers and texels, and leaves the graphics API to
 * the backend. The D3D11 backend (src/d3d/nv2a_pb_d3d11.c) and the CPU
 * rasteriser (nv2a_pb_exec.c) both use it, so a fix to a texel format, a
 * blend factor or a stage decode lands in both at once, and a new backend
 * (Metal) starts from the same tables.
 *
 * Builds on every platform: no OS or graphics headers. The per-texel and
 * per-vertex helpers are static inline because the CPU path calls them per
 * pixel.
 */
#ifndef NV2A_BACKEND_COMMON_H
#define NV2A_BACKEND_COMMON_H

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../d3d/d3d8_combiners_parse.h"
#include "../d3d/d3d8_swizzle.h"
#include "../d3d/d3d8_vsh_parse.h"
#include "nv2a_pb_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Textures                                                                  */
/* ------------------------------------------------------------------------ */

#define NV2A_TEX_P8 0x0Bu               /* SZ_I8_A8R8G8B8, through a palette */
#define NV2A_TEX_MAGENTA 0xFFFF00FFu    /* what an undecodable texel reads as */

/* The linear format with the same texel encoding as a swizzled one.
 *
 * Swizzling changes where a texel lives, not what it says: A8R8G8B8 (0x06)
 * and LIN_A8R8G8B8 (0x12) are the same four bytes in the same order, so the
 * whole difference is the address calculation, and one decoder serves both.
 * Pairs read off the table in d3d8_xbox.h. */
static inline uint32_t nv2a_tex_linear_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13;             /* L8        -> LIN_L8        */
    case 0x02: return 0x10;             /* A1R5G5B5  -> LIN_A1R5G5B5  */
    case 0x03: return 0x1C;             /* X1R5G5B5  -> LIN_X1R5G5B5  */
    case 0x04: return 0x1D;             /* A4R4G4B4  -> LIN_A4R4G4B4  */
    case 0x05: return 0x11;             /* R5G6B5    -> LIN_R5G6B5    */
    case 0x06: return 0x12;             /* A8R8G8B8  -> LIN_A8R8G8B8  */
    case 0x07: return 0x1E;             /* X8R8G8B8  -> LIN_X8R8G8B8  */
    case 0x19: return 0x1F;             /* A8        -> LIN_A8        */
    case 0x01: return 0x1B;             /* AY8       -> LIN_AY8       */
    case 0x1A: return 0x20;             /* A8Y8      -> LIN_A8Y8      */
    case 0x27: return 0x37;             /* R6G5B5    -> LIN_R6G5B5    */
    case 0x28: return 0x17;             /* G8B8      -> LIN_G8B8      */
    case 0x29: return 0x16;             /* R8B8      -> LIN_R8B8      */
    case 0x32: return 0x35;             /* Y16       -> LIN_Y16       */
    case 0x2A: return 0x2E;             /* D24S8     -> LIN_D24S8     */
    case 0x2B: return 0x2F;             /* F24S8     -> LIN_F24S8     */
    case 0x2C: return 0x30;             /* D16       -> LIN_D16       */
    case 0x2D: return 0x31;             /* F16       -> LIN_F16       */
    case 0x38: return 0x3D;             /* R5G5B5A1  -> LIN_R5G5B5A1  */
    case 0x39: return 0x3E;             /* R4G4B4A4  -> LIN_R4G4B4A4  */
    case 0x3A: return 0x3F;             /* A8B8G8R8  -> LIN_A8B8G8R8  */
    case 0x3B: return 0x40;             /* B8G8R8A8  -> LIN_B8G8R8A8  */
    case 0x3C: return 0x41;             /* R8G8B8A8  -> LIN_R8G8B8A8  */
    default:   return fmt;              /* already linear, P8, or unhandled */
    }
}

/* Bytes per texel of a linear format nv2a_tex_decode_texel reads (P8
 * included), 0 if it has no decoder. */
static inline uint32_t nv2a_tex_texel_bytes(uint32_t lin)
{
    switch (lin) {
    case 0x12: case 0x1E: case 0x3F: case 0x40: case 0x41:
    case 0x2E: case 0x2F: return 4;
    case 0x10: case 0x1C: case 0x11: case 0x1D: case 0x24: case 0x25:
    case 0x20: case 0x37: case 0x35: case 0x3D: case 0x3E:
    case 0x17: case 0x16: case 0x30: case 0x31: return 2;
    case 0x13: case 0x1F: case 0x1B: case 0x0B: return 1;
    default: return 0;
    }
}

/* Whether the size comes from the format register (swizzled and DXT, power
 * of two, mipmapped) rather than from the image-rect register (linear). */
static inline int nv2a_tex_size_from_format(uint32_t fmt)
{
    return d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt);
}

/* The depth textures: the bits of depth a texel holds, 16 (D16 0x2C, F16
 * 0x2D, LIN_D16 0x30, LIN_F16 0x31) or 24 (D24S8 0x2A, F24S8 0x2B,
 * LIN_D24S8 0x2E, LIN_F24S8 0x2F), 0 for any other format. The NV2A's
 * texture unit reads such a stage as a shadow map (xemu psh.c
 * psh_append_shadowmap): the texel, scaled to the format's depth range, is
 * compared with the stage's projected z (PROJECT3D: tc.z / tc.w, in depth
 * units; 0 for a 2D stage) under SET_SHADOW_DEPTH_FUNC, and the stage
 * reads 1 where the compare passes, 0 elsewhere, in every channel. The GPU
 * backends bind the zeta surface's own depth buffer, which holds z / zmax,
 * and compare against the reference over the same range. The float forms
 * are read as the fixed ones (xemu does the same for its fixed path). */
static inline uint32_t nv2a_tex_depth_bits(uint32_t fmt)
{
    switch (fmt) {
    case 0x2C: case 0x2D: case 0x30: case 0x31: return 16;
    case 0x2A: case 0x2B: case 0x2E: case 0x2F: return 24;
    default: return 0;
    }
}

/* SET_SHADOW_DEPTH_FUNC (0 NEVER, 1 LESS, 2 EQUAL, 3 LEQUAL, 4 GREATER, 5
 * NOTEQUAL, 6 GEQUAL, 7 ALWAYS) passes where `texel func ref`. A host
 * comparison sampler (D3D11 SampleCmp, Metal sample_compare) passes where
 * `ref func texel`, so the ordered functions swap sides; the host's code
 * is then this value in the same numbering (D3D11_COMPARISON_NEVER + it,
 * MTLCompareFunctionNever + it). */
static inline uint32_t nv2a_shadow_func_host(uint32_t func)
{
    switch (func & 7u) {
    case 1: return 4;   /* LESS    -> GREATER */
    case 3: return 6;   /* LEQUAL  -> GEQUAL */
    case 4: return 1;   /* GREATER -> LESS */
    case 6: return 3;   /* GEQUAL  -> LEQUAL */
    default: return func & 7u;
    }
}

/* Level l's size: halved per level, never below 1. */
static inline uint32_t nv2a_tex_level_dim(uint32_t d, uint32_t l)
{
    d >>= l;
    return d ? d : 1u;
}

/* Bytes of guest memory a w x h texture of `levels` levels occupies, 0 if it
 * cannot be decoded. Swizzled and DXT levels are packed one after another;
 * a linear texture is one level at `pitch` bytes per row. The caller checks
 * validity and its own size limit first. */
/* SET_TEXTURE_FILTER, as every path reads it: MIN in bits 16-21, MAG in
 * 24-27, the LOD bias in 0-12. MIN: 1 nearest and 2 linear on level 0, 3/4
 * nearest/linear within the nearest level, 5/6 nearest/linear blended
 * between two levels, 7 convolution on level 0 (taken as linear). MAG: 1
 * nearest, 2 linear, 4 convolution (linear). */
static inline int nv2a_tex_filter_linear(uint32_t f, int mag)
{
    uint32_t m = mag ? (f >> 24) & 0xF : (f >> 16) & 0x3F;
    if (mag)
        return m == 2 || m == 4;
    return m == 2 || m == 4 || m == 6 || m == 7;
}

/* The signed channels, bits 28-31 (A, R, G, B): 1 A, 2 R, 4 G, 8 B. */
static inline int nv2a_tex_filter_signed(uint32_t f)
{
    return (int)(f >> 28);
}

/* The bits of a decoded A8R8G8B8 texel that the signed channels' mask
 * (nv2a_tex_filter_signed) flips: each marked byte's top bit. */
static inline uint32_t nv2a_tex_signed_xor(int mask)
{
    return (mask & 1 ? 0x80000000u : 0u) | (mask & 2 ? 0x00800000u : 0u)
         | (mask & 4 ? 0x00008000u : 0u) | (mask & 8 ? 0x00000080u : 0u);
}

/* The texels of a stage with signed channels as they go up: each marked
 * byte from two's complement to offset binary (b ^ 0x80), so the sampler's
 * unsigned filter interpolates the signed values. Filtered as stored, the
 * bytes 0xFF (-1) and 0x01 (+1) of a bump map's du/dv crossing zero average
 * to 0x80, -128: the hardware filters the signed value and gets 0. The
 * shader takes the bias off again (NV2A_TEX_SIGNED_BIASED). */
static inline void nv2a_tex_signed_bias(uint32_t *texels, size_t n, int mask)
{
    uint32_t x = nv2a_tex_signed_xor(mask);
    size_t i;
    if (x)
        for (i = 0; i < n; i++)
            texels[i] ^= x;
}

/* 0: level 0 only, 1: nearest level, 2: blend two levels. */
static inline int nv2a_tex_filter_mip(uint32_t f)
{
    uint32_t m = (f >> 16) & 0x3F;
    return m == 3 || m == 4 ? 1 : m == 5 || m == 6 ? 2 : 0;
}

/* What a sampler does with the texture a stage's cache entry holds: stock,
 * or a pack entry's size and chain. The GPU computes the LOD against the
 * entry's real size, so guest level k is entry LOD k + log2(scale): the
 * entry's LODs below that are the new detail, reached only at magnification.
 * scale is the entry's width over the guest's (1 for a guest texture, or an
 * entry at no exact multiple); entry_levels its chain.
 *   - lod_max follows the guest's clamp into the longer chain;
 *   - lod_min stays 0 when the guest's is 0, or those levels could never be
 *     reached; a guest that clamps away its own level 0 keeps that intent;
 *   - a guest that does not mip, under an entry with a chain, gets the
 *     nearest level over [0, log2(scale)]: without it the entry aliases
 *     worse than stock, and past it the far end is what the guest showed;
 *   - the same under an entry marked XRTP_FLAG_MIP_BLEND (`blend`, a chain
 *     the pack built for minified 2D art and fonts) blends the two levels
 *     around the LOD, moved by `blend_bias` (nv2a_stage_blend_bias). The
 *     nearest level switches a 4x font drawn at 0.81 from level 0 at RS3
 *     (LOD 0.72, rounded up to the softer 2x level) to level 1 at RS2,
 *     where a 2x level minified 1.23 times doubles its stems; a blend
 *     pulled half a level towards the sharper one tracked a box-filtered
 *     reference best on the font and HUD art at RS1 to RS3;
 * mip is what the sampler filters with (nv2a_tex_filter_mip's values), key
 * its bits above the stock key's: 0 for stock, so stock states stay what
 * they were. The key carries the integer scale, which quantises the shift
 * (a 3x chain's levels fall between the guest's: log2 3). Float clamps, on
 * both APIs. bias is the LOD bias the stage samples with when the guest's
 * own has no say (no guest chain): 0 but for a blend. */
struct nv2a_stage_lod {
    int      mip;
    float    min, max;
    float    bias;
    uint64_t key;
};
#define NV2A_STAGE_LOD_SCALE_BIT  44   /* 4 bits */
#define NV2A_STAGE_LOD_FORCED_BIT 48
#define NV2A_STAGE_LOD_BLEND_BIT  49
#define NV2A_STAGE_LOD_SCALE_MAX  15u
/* The default blend_bias: half a level towards level 0. */
#define NV2A_STAGE_BLEND_BIAS    (-0.5f)

static inline struct nv2a_stage_lod nv2a_stage_lod(int guest_mip, uint32_t lod_min,
                                                   uint32_t lod_max, uint32_t scale,
                                                   uint32_t entry_levels, int blend,
                                                   float blend_bias)
{
    struct nv2a_stage_lod l;
    float shift = scale > 1u ? (float)log2((double)scale) : 0.0f;

    l.mip = guest_mip;
    l.min = guest_mip ? (float)lod_min : 0.0f;
    l.max = guest_mip ? (float)lod_max : 0.0f;
    l.bias = 0.0f;
    l.key = 0;
    if (scale <= 1u)
        return l;
    l.key = (uint64_t)scale << NV2A_STAGE_LOD_SCALE_BIT;
    if (guest_mip) {
        if (lod_min)
            l.min += shift;
        l.max += shift;
    } else if (entry_levels > 1u) {
        l.mip = 1;
        l.max = shift;
        l.key |= (uint64_t)1 << NV2A_STAGE_LOD_FORCED_BIT;
        if (blend) {
            /* The bias is one value per process: the bit alone keys it. */
            l.mip = 2;
            l.bias = blend_bias;
            l.key |= (uint64_t)1 << NV2A_STAGE_LOD_BLEND_BIT;
        }
    }
    return l;
}

/* blend_bias for nv2a_stage_lod from RECOMP_DEBUG=pack_mip_bias=x (`v`,
 * already read; NULL when unset): within [-2, 2], else the default. */
static inline float nv2a_stage_blend_bias(const char *v)
{
    char *end;
    double b = v ? strtod(v, &end) : 0.0;
    if (!v || end == v || !(b >= -2.0 && b <= 2.0))
        return NV2A_STAGE_BLEND_BIAS;
    return (float)b;
}

/* An entry's scale over the guest texture: its width over the guest's when
 * that is an exact multiple the key can carry, else 1 (the stock clamps). */
static inline uint32_t nv2a_stage_pack_scale(uint32_t guest_w, uint32_t entry_w)
{
    uint32_t s = guest_w && entry_w % guest_w == 0 ? entry_w / guest_w : 1u;
    return s >= 1u && s <= NV2A_STAGE_LOD_SCALE_MAX ? s : 1u;
}

/* The GPU backends' texture cache (RECOMP_DEBUG=tex_cache=n). A draw binds
 * up to four cache textures before it draws, and each bind makes its entry
 * the newest on a 64-bit use clock (a 32-bit one wraps within hours of
 * play, after which the newest entries look oldest). A bind that misses
 * evicts the least recently used entry and frees its view, so with fewer
 * than four entries a later stage's bind would free the view an earlier
 * stage of the same draw is about to bind (a crash at tex_cache=2). With
 * four or more, the victim is never one of the draw's own. D3D11's
 * stages_flat binds again after the draw's views are set and can evict
 * one of them; that is safe, as the D3D11 context holds its own reference
 * to each bound view. */
#define NV2A_TEX_CACHE_MIN 4u

/* The entries in use for RECOMP_DEBUG=tex_cache=n: n within
 * [NV2A_TEX_CACHE_MIN, cap]. */
static inline uint32_t nv2a_tex_cache_entries(long n, uint32_t cap)
{
    if (n < (long)NV2A_TEX_CACHE_MIN)
        return NV2A_TEX_CACHE_MIN;
    return n > (long)cap ? cap : (uint32_t)n;
}

/* The miss scan's rule: entry c takes over as the victim from v when c is
 * free, or both are live and c was used before v. */
static inline int nv2a_tex_cache_older(int c_live, uint64_t c_used, int v_live, uint64_t v_used)
{
    return !c_live || (v_live && c_used < v_used);
}

/* The key hint table checked before the scan: slot -> entry + 1. A live
 * entry with a key is the only one (one is made only when the scan finds
 * none), so a hint whose entry matches the whole key is the entry the scan
 * would find; a stale or colliding one just falls through to it. Without
 * it a bind walks the cache from its first entry every batch (Metal's
 * px_stages was 4-7x D3D11's). */
#define NV2A_TEX_CACHE_HINTS 2048u

static inline uint32_t nv2a_tex_cache_slot(uint32_t offset, uint32_t color, uint32_t width,
                                           uint32_t height, uint32_t pitch, uint32_t palette,
                                           uint32_t levels, int cube)
{
    uint32_t h = (offset + (uint32_t)cube) * 0x9E3779B1u;
    h ^= (color + (width << 8) + (height << 20)) * 0x85EBCA77u;
    h ^= (pitch ^ palette ^ (levels << 27)) * 0xC2B2AE3Du;
    return (h >> 16) & (NV2A_TEX_CACHE_HINTS - 1u);
}

/* The mip LOD bias, signed 5.8 fixed point. */
static inline float nv2a_tex_lod_bias(uint32_t f)
{
    int b = (int)(f & 0x1FFFu);
    if (b & 0x1000)
        b -= 0x2000;
    return (float)b / 256.0f;
}

/* Cube-map face and its 2D coordinates for direction `c` (xemu, and the
 * D3D face order +X -X +Y -Y +Z -Z); s, t in [0,1] on the face. */
static inline uint32_t nv2a_cube_face(const float c[3], float *s, float *t)
{
    float x = c[0], y = c[1], z = c[2];
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), ma, sc, tc;
    uint32_t face;
    if (ax >= ay && ax >= az) {
        face = x > 0 ? 0 : 1; ma = ax; sc = x > 0 ? -z : z; tc = -y;
    } else if (ay >= az) {
        face = y > 0 ? 2 : 3; ma = ay; sc = x; tc = y > 0 ? z : -z;
    } else {
        face = z > 0 ? 4 : 5; ma = az; sc = z > 0 ? x : -x; tc = -y;
    }
    if (ma == 0.0f)
        ma = 1.0f;
    *s = (sc / ma + 1.0f) * 0.5f;
    *t = (tc / ma + 1.0f) * 0.5f;
    return face;
}

/* Bytes from one cube-map face to the next: a face with all `levels` of
 * its levels, rounded up to the NV2A's 128-byte face alignment (xemu
 * texture.c). A linear face is `pitch` * h. */
uint32_t nv2a_tex_face_stride(uint32_t fmt, uint32_t w, uint32_t h,
                              uint32_t pitch, uint32_t levels);

uint32_t nv2a_tex_extent(uint32_t fmt, uint32_t w, uint32_t h,
                         uint32_t pitch, uint32_t levels);

/* Level l's byte offset from level 0 in a swizzled or DXT mip chain (the
 * levels before it, packed). */
static inline uint32_t nv2a_tex_level_offset(uint32_t fmt, uint32_t w,
                                             uint32_t h, uint32_t l)
{
    return l ? nv2a_tex_extent(fmt, w, h, 0, l) : 0u;
}

/* A sampler's level of detail, for a sampler that computes its own (the
 * GPU paths get it from their sampler state: MipLODBias, MinLOD, MaxLOD):
 * log2 of rho, the larger of the pixel's x and y footprints in level-0
 * texels (rho2x, rho2y are their squares), plus the filter's LOD bias,
 * clamped to CONTROL0's [lod_min, lod_max]. No footprint (0 or NaN) gives
 * lod_min. */
static inline float nv2a_tex_lod(float rho2x, float rho2y, float bias,
                                 float lod_min, float lod_max)
{
    float r2 = rho2x > rho2y ? rho2x : rho2y, l;
    if (!(r2 > 0.0f))
        return lod_min;
    l = 0.5f * log2f(r2) + bias;
    if (!(l > lod_min)) return lod_min;     /* NaN too */
    return l < lod_max ? l : lod_max;
}

/* The level(s) MIN mip mode `mip` (nv2a_tex_filter_mip) reads at a clamped
 * LOD (>= 0) of a chain of `levels`: mode 1 the nearest level (*l0), mode 2
 * the two around it, *l1 weighted *f. Level l1 == l0 with *f 0 when one
 * level is all there is. */
static inline void nv2a_tex_mip_levels(int mip, float lod, uint32_t levels,
                                       uint32_t *l0, uint32_t *l1, float *f)
{
    uint32_t top = levels ? levels - 1u : 0u, l;
    if (mip == 2) {
        l = (uint32_t)lod;                  /* lod >= 0: floor */
        if (l >= top) { *l0 = *l1 = top; *f = 0.0f; return; }
        *l0 = l; *l1 = l + 1u; *f = lod - (float)l;
        return;
    }
    l = mip == 1 ? (uint32_t)(lod + 0.5f) : 0u;
    *l0 = *l1 = l < top ? l : top;
    *f = 0.0f;
}

/* FNV-style over n bytes, four independent lanes so it runs at memory
 * speed. h is the seed (NV2A_TEX_HASH_SEED for a fresh hash). */
#define NV2A_TEX_HASH_SEED 0xCBF29CE484222325ull
uint64_t nv2a_tex_hash(const uint8_t *p, uint32_t n, uint64_t h);

/* Render-target ownership. A GPU backend keeps a target per surface the
 * title draws into, but the title owns that memory: it can free it and load
 * a stage's textures, vertices or tables there, and the old image must then
 * neither be sampled nor written back over them. Recompiled stores go
 * straight to guest memory, so there is no write tracking to ask; a target
 * keeps instead the hash of its guest bytes (pitch x h at its resolved
 * address, the bytes the seed reads and a write-back writes, clamped to the
 * window it lies in) as of the last time the backend knew them: its
 * creation and each write-back. A target not drawn in the current flip whose
 * bytes no longer hash the same was overwritten by the title and is stale.
 * One check per target per flip at most (checked_flip caches a good
 * result), plus one after each reset. */
#define NV2A_RT_WINDOW 0x08000000u   /* address compares use the low 27 bits */
/* The windows a resolved address lies in, as kernel.h's XBOX_CONTIG_BASE and
 * XBOX_CONTIG_SIZE and the 128 MB low mapping (this header takes no kernel
 * headers). */
#define NV2A_RT_CONTIG_BASE 0x80000000u
#define NV2A_RT_CONTIG_SIZE 0x04000000u
struct nv2a_rt_own {
    uint64_t mem_hash;
    uint32_t draw_flip;      /* the flip of the last draw or clear into it */
    uint32_t checked_flip;   /* the flip of the last hash */
};

/* Hash now: the bytes are the target's (creation, write-back). */
void nv2a_rt_own_reset(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                       uint32_t pitch, uint32_t h, uint32_t flip);

static inline void nv2a_rt_own_drawn(struct nv2a_rt_own *o, uint32_t flip)
{
    o->draw_flip = flip;
}

/* 1 when the title has rewritten the target's bytes: never for a target
 * drawn this flip, nor rehashed twice in one flip. */
int nv2a_rt_own_stale(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                      uint32_t pitch, uint32_t h, uint32_t flip);

/* Hashes taken so far by the two above (tests and the profile). */
uint64_t nv2a_rt_own_hashes(void);
/* The bytes those hashes read and the time they took (RECOMP_TRACE=pb_cost). */
uint64_t nv2a_rt_own_hash_bytes(void);
uint64_t nv2a_rt_own_hash_ns(void);
/* Nonzero while those two are kept (nv2a_pb_cost_init sets it). */
extern int nv2a_rt_own_cost_on;
/* RECOMP_TRACE=pb_census: each occlusion count a settle writes
 * (nv2a_census_occ), NULL when off. */
extern void (*nv2a_occ_census)(uint32_t count);

/* Whether [a, a + an) and [b, b + bn) share a byte, through the low 27 bits
 * (the backends' rule for "the same memory through either window"). */
static inline int nv2a_rt_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)
{
    a &= NV2A_RT_WINDOW - 1u;
    b &= NV2A_RT_WINDOW - 1u;
    return an && bn && a < b + bn && b < a + an;
}

/* Bytes per pixel of SET_SURFACE_FORMAT's colour field, 0 if unknown (the
 * table nv2a_pb_exec.c's surf_fmt_bpp reads). */
static inline uint32_t nv2a_surf_color_bytes(uint32_t format)
{
    switch (format & 0xFu) {
    case 0x1: case 0x2: case 0x3: return 2;    /* X1R5G5B5 x2, R5G6B5 */
    case 0x4: case 0x5: case 0x6: case 0x7:
    case 0x8: case 0xC: return 4;              /* X8R8G8B8 x2, X1A7.., A8R8G8B8, A8B8G8R8 */
    case 0x9: return 1;                        /* B8 */
    case 0xA: case 0xB: return 2;              /* G8B8 */
    default:  return 0;
    }
}

/* R5G6B5, X1R5G5B5 and X8R8G8B8 have no alpha, so a target read as one
 * reads alpha 1 as their decoders give it (nv2a_ps_consts' alpha_only 2);
 * the target's alpha is whatever the draws into it left. */
static inline int nv2a_rt_no_alpha(uint32_t lin)
{
    return lin == 0x11 || lin == 0x1C || lin == 0x1E;
}

/* Whether a texture stage at a render target's address (color: its format
 * register's colour field, tex_pitch: its pitch) samples that target in
 * place rather than decoding guest memory. rt_fmt is the SET_SURFACE_FORMAT
 * word the target was drawn with. The read must see the bytes the surface
 * holds: the same colour layout (R5G6B5 as R5G6B5, X1R5G5B5 as A1R5G5B5 or
 * X1R5G5B5, any 32-bit texture of a 32-bit surface), the same memory order
 * (swizzled as swizzled, linear as linear at the target's pitch), not DXT.
 * Read another way the same address is not the target's picture on the
 * console either. A4R4G4B4 matches no surface format.
 *
 * Hor+ depends on it: the target is padded and its guest bytes are not (a
 * write-back keeps the stock columns), so a frame copy decoded from them is
 * a 4:3 picture, centred, under a full-screen effect that should cover the
 * padded frame. Burnout 3 runs its speed blur through 16-bit R5G6B5
 * targets of 320x240 and 160x120. */
static inline int nv2a_rt_tex_reads(uint32_t color, uint32_t tex_pitch, uint32_t rt_fmt,
                                    uint32_t rt_pitch)
{
    uint32_t lin = nv2a_tex_linear_twin(color);
    uint32_t surf = rt_fmt & 0xFu;
    int rt_swizzled = ((rt_fmt >> 8) & 0xFu) == 2u;   /* SURFACE_FORMAT type */

    if (d3d8_format_dxt_block_bytes(color) || d3d8_format_is_swizzled(color) != rt_swizzled
        || (!rt_swizzled && tex_pitch != rt_pitch))
        return 0;
    switch (lin) {
    case 0x11: return surf == 0x3;                     /* R5G6B5 */
    case 0x10: case 0x1C: return surf == 0x1 || surf == 0x2;   /* X1R5G5B5 */
    default:   return nv2a_tex_texel_bytes(lin) == 4 && nv2a_surf_color_bytes(rt_fmt) == 4;
    }
}

/* Whether a texture over a dirty render target's memory that the target
 * cannot serve (nv2a_rt_tex_reads said no) decodes guest memory as it
 * stands instead of having the target written back first: a linear read of
 * a linear target, more than one row tall, at a narrower pitch than the
 * target's. Each texture row is then a slice of a target row and the next
 * texture row starts partway along the same target row, so the texels are
 * the target's rows cut up and restacked: on the console too that is no
 * picture of the target, and a write-back would only make the decode exact
 * for bytes no picture depends on. Kingdom Under Fire's front end reads its
 * 1280x960 pitch-5120 XDK supersample backbuffer through a 640x480
 * pitch-2560 header into a 256x256 copy it never samples; the
 * write-back of the whole target cost one readback per flip, worse at each
 * render scale. A wider pitch keeps the write-back: at k times the target's
 * pitch each texture row is a whole target row, so the texture is the
 * target's picture with rows skipped (a field read). So do a one-row read
 * (a span of one target row), same-pitch, swizzled and DXT reads. */
static inline int nv2a_rt_pitch_alias(uint32_t color, uint32_t tex_pitch, uint32_t tex_height,
                                      uint32_t rt_fmt, uint32_t rt_pitch)
{
    int rt_swizzled = ((rt_fmt >> 8) & 0xFu) == 2u;   /* SURFACE_FORMAT type */

    return !rt_swizzled && !d3d8_format_is_swizzled(color) && !d3d8_format_dxt_block_bytes(color)
           && tex_pitch && tex_pitch < rt_pitch && tex_height > 1;
}

/* A linear texture that starts inside a linear target rather than at its
 * base: at a whole number of target rows down (and whole texels along),
 * at the target's pitch, with every row inside it. Then *x, *y (guest
 * pixels) is the window of the target the texture reads, which a backend
 * that writes no target back binds as a copy of that rectangle: decoded
 * from guest memory it reads black. Breakdown's post pass samples its
 * 640x480 frame as a 640x448 LIN_A8R8G8B8 texture at the surface 16 rows
 * down (the letterbox rows it never draws). The base read (offset 0) is
 * the whole-target bind, not a window; a read whose rows overrun the
 * target, or that starts partway along a row at another pitch, is not
 * one either (nv2a_rt_pitch_alias). The low 27 bits of the addresses
 * compare, as the whole-target match does. */
static inline int nv2a_rt_tex_window(uint32_t tex_addr, uint32_t color, uint32_t tex_pitch,
                                     uint32_t tex_w, uint32_t tex_h, uint32_t rt_addr,
                                     uint32_t rt_fmt, uint32_t rt_pitch, uint32_t rt_w,
                                     uint32_t rt_h, uint32_t *x, uint32_t *y)
{
    uint32_t a = tex_addr & 0x07FFFFFFu, b = rt_addr & 0x07FFFFFFu;
    uint32_t off, bpp;
    int rt_swizzled = ((rt_fmt >> 8) & 0xFu) == 2u;   /* SURFACE_FORMAT type */

    if (rt_swizzled || a <= b || !rt_pitch || !tex_w || !tex_h
        || !nv2a_rt_tex_reads(color, tex_pitch, rt_fmt, rt_pitch))
        return 0;
    off = a - b;
    bpp = nv2a_tex_texel_bytes(nv2a_tex_linear_twin(color));
    if (!bpp || (off % rt_pitch) % bpp)
        return 0;
    *y = off / rt_pitch;
    *x = (off % rt_pitch) / bpp;
    return *y + tex_h <= rt_h && *x + tex_w <= rt_w;
}

/* Hor+: the pad a window copy (nv2a_rt_tex_window) of a padded target
 * carries. A window across the target's whole width (x 0, the target's
 * columns) is the frame's rows, so its copy keeps the frame's pads, as the
 * self copy does: the pass that samples it then samples a padded target
 * and is stretched over the wide frame (nv2a_aspect_place), reading the
 * pads it has. Unpadded, Breakdown's post pass (its 640x448 window of the
 * 640x480 frame) was a flat target: centred, it painted the effect over
 * the 4:3 columns alone, a step at the old edges. A narrower
 * window is a piece of the frame with no pads of its own: unpadded. */
static inline uint32_t nv2a_rt_window_pad(uint32_t x, uint32_t tex_w, uint32_t rt_w,
                                          uint32_t rt_pad)
{
    return x == 0 && tex_w == rt_w ? rt_pad : 0u;
}

/* Whether a (target format, target pitch, texture format, texture pitch)
 * key is new to one trace's seen-set, so a trace says each distinct pair
 * once. A small open-addressed set (NV2A_PAIR_SET slots, the caller's);
 * half full, it says nothing more. */
enum { NV2A_PAIR_SET = 256 };
struct nv2a_pair_set {
    uint64_t key[NV2A_PAIR_SET];
    unsigned used;
};

static inline int nv2a_pair_new(struct nv2a_pair_set *s, uint32_t rt_fmt, uint32_t rt_pitch,
                                uint32_t color, uint32_t tex_pitch)
{
    uint64_t key = (((uint64_t)rt_fmt << 32 | rt_pitch) * 0x9E3779B97F4A7C15ull
                    ^ ((uint64_t)color << 32 | tex_pitch)) | 1u;
    unsigned h = (unsigned)(key >> 56) & (NV2A_PAIR_SET - 1u);

    while (s->key[h] && s->key[h] != key)
        h = (h + 1u) & (NV2A_PAIR_SET - 1u);
    if (s->key[h] || s->used >= NV2A_PAIR_SET / 2u)
        return 0;
    s->key[h] = key;
    s->used++;
    return 1;
}

/* Whether this pair is new to the caller's trace of reads nv2a_rt_tex_reads
 * rejects. One set per translation unit. */
static inline int nv2a_rt_reject_new(uint32_t rt_fmt, uint32_t rt_pitch, uint32_t color,
                                     uint32_t tex_pitch)
{
    static struct nv2a_pair_set set;

    return nv2a_pair_new(&set, rt_fmt, rt_pitch, color, tex_pitch);
}

/* A swizzled surface's side from its SURFACE_FORMAT log2 field, at most
 * 4096 (the NV2A limit): a garbage format would otherwise overflow the
 * w*h*bpp extent the CPU clear checks before writing. */
static inline uint32_t nv2a_swizzle_side(uint32_t log2)
{
    return 1u << (log2 > 12u ? 12u : log2);
}

/* What a colour clear covers, in guest pixels, box = {x0, y0, x1, y1} with
 * x1/y1 exclusive: the clear rect once the title has set one (inclusive max),
 * else the surface clip, clamped to the surface and to a w x h target. The
 * rect alone, not its intersection with the clip: xemu clears the rect
 * clamped to the surface, and upstream #212 adopts that rule. The surface is
 * xemu's too: a swizzled one is its power-of-two FORMAT size (SSX 3 clears
 * 128x128 under a 124x124 clip and samples the ring), a pitch one ends at
 * the clip's far corner. A GPU target is only as large as the clips it was
 * drawn with, so there w x h can cut a swizzled rect short; neither BLiNX 2
 * nor Burnout 3 sends a rect past its clip. 0 when nothing is left.
 * One box for every path: since a GPU target serves every clip of its
 * surface (Burnout 3 clears 159x344 regions of its 640x480 back buffer), a
 * whole-target clear would wipe what another clip drew. */
static inline int nv2a_clear_box(const struct nv2a_pb_gpu *g, uint32_t w, uint32_t h,
                                 uint32_t box[4])
{
    uint32_t ax = g->clip_x, ay = g->clip_y;
    uint32_t bx = g->clip_x + g->clip_w, by = g->clip_y + g->clip_h;
    uint32_t sw = bx, sh = by;
    if (((g->format >> 8) & 0xFu) == 2u) {   /* SURFACE_FORMAT type: swizzled */
        sw = nv2a_swizzle_side((g->format >> 16) & 0x1Fu);
        sh = nv2a_swizzle_side((g->format >> 24) & 0x1Fu);
    }
    if ((g->clear_rect_set & 3) == 3) {
        ax = g->clear_rect_h & 0xFFFFu;
        bx = (g->clear_rect_h >> 16) + 1u;
        ay = g->clear_rect_v & 0xFFFFu;
        by = (g->clear_rect_v >> 16) + 1u;
    }
    if (w > sw) w = sw;
    if (h > sh) h = sh;
    if (bx > w) bx = w;
    if (by > h) by = h;
    if (ax >= bx || ay >= by)
        return 0;
    box[0] = ax;
    box[1] = ay;
    box[2] = bx;
    box[3] = by;
    return 1;
}

/* SET_COLOR_CLEAR_VALUE is in the colour surface's own format, not always
 * A8R8G8B8: on a 16-bit surface D3D packs the colour before sending it, as
 * xemu's clear unpacks it per format. JSRF (XDK 4134) draws its logos on an
 * R5G6B5 back buffer and clears to 0x0000FFFF for white: read as A8R8G8B8
 * that is cyan, and its near-black 0x20E4 came out blue.
 *
 * Nonzero, with the low 16 bits in *packed, when the surface is a 16-bit
 * RGB format, so the CPU path writes the value as given. */
static inline int nv2a_clear_packed16(const struct nv2a_pb_gpu *g, uint16_t *packed)
{
    switch (g->format & 0xFu) {
    case 0x1: case 0x2: case 0x3:          /* X1R5G5B5 x2, R5G6B5 */
        *packed = (uint16_t)g->clear_color;
        return 1;
    default:
        return 0;
    }
}

/* The clear colour as A8R8G8B8, for the GPU backends' 8-bit targets: a
 * packed 16-bit value widened per channel (a 5-bit 31 to 255), opaque. */
static inline uint32_t nv2a_clear_argb(const struct nv2a_pb_gpu *g)
{
    uint32_t v = g->clear_color & 0xFFFFu, r, gr, b;

    switch (g->format & 0xFu) {
    case 0x1: case 0x2:                    /* X1R5G5B5 */
        r = (v >> 10) & 0x1Fu;
        gr = (v >> 5) & 0x1Fu;
        b = v & 0x1Fu;
        r = (r << 3) | (r >> 2);
        gr = (gr << 3) | (gr >> 2);
        b = (b << 3) | (b >> 2);
        break;
    case 0x3:                              /* R5G6B5 */
        r = (v >> 11) & 0x1Fu;
        gr = (v >> 5) & 0x3Fu;
        b = v & 0x1Fu;
        r = (r << 3) | (r >> 2);
        gr = (gr << 2) | (gr >> 4);
        b = (b << 3) | (b >> 2);
        break;
    default:
        return g->clear_color;
    }
    return 0xFF000000u | (r << 16) | (gr << 8) | b;
}

/* What a draw may write, in guest pixels, box as nv2a_clear_box's: the
 * surface clip, clamped to a w x h target. The GPU scissors every draw to
 * the clip, and the CPU rasteriser bounds its spans by it. A GPU target
 * serves every clip of its surface (rt_grow), so a backend has to scissor
 * too: Burnout 3 draws its 640x448 frame under a clip at y 16 of a 640x480
 * buffer, and geometry running past the clip (its HUD panels, the menu
 * frame) otherwise lands in the 16 rows above and below, which no clear
 * covers, and stays there frame after frame. 0 when nothing is left. */
static inline int nv2a_draw_box(const struct nv2a_pb_gpu *g, uint32_t w, uint32_t h,
                                uint32_t box[4])
{
    uint32_t ax = g->clip_x, ay = g->clip_y;
    uint32_t bx = g->clip_x + g->clip_w, by = g->clip_y + g->clip_h;
    if (bx > w) bx = w;
    if (by > h) by = h;
    if (ax >= bx || ay >= by)
        return 0;
    box[0] = ax;
    box[1] = ay;
    box[2] = bx;
    box[3] = by;
    return 1;
}

/* A guest-pixel box on a w x h target made hw x hh host pixels
 * (render.scale): the host box covering the same pixels, x1/y1 exclusive. */
static inline void nv2a_host_box(const uint32_t box[4], uint32_t w, uint32_t h,
                                 uint32_t hw, uint32_t hh, uint32_t out[4])
{
    out[0] = (uint32_t)((uint64_t)box[0] * hw / w);
    out[1] = (uint32_t)((uint64_t)box[1] * hh / h);
    out[2] = (uint32_t)((uint64_t)box[2] * hw / w);
    out[3] = (uint32_t)((uint64_t)box[3] * hh / h);
}

static inline uint8_t nv2a_clamp255(int x)
{
    return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
}

/* One texel as A8R8G8B8 into *argb, from texel index u of the row at p
 * (linear formats; for a swizzled one p is the image base and u the Morton
 * index). P8 reads pal[0..pal_len), magenta for a missing palette or an
 * index past it. Returns 0, *argb untouched, for a format with no decoder. */
static inline int nv2a_tex_decode_texel(uint32_t fmt, const uint8_t *p,
                                        uint32_t u, const uint32_t *pal,
                                        uint32_t pal_len, uint32_t *argb)
{
    uint32_t t;
    switch (fmt) {

    /* 32-bit, alpha-red-green-blue in the dword. */
    case 0x12:                                      /* LIN_A8R8G8B8 */
        *argb = ((const uint32_t *)p)[u];
        return 1;
    case 0x1E:                                      /* LIN_X8R8G8B8 */
        *argb = ((const uint32_t *)p)[u] | 0xFF000000u;
        return 1;

    /* 32-bit, other channel orders. The name gives the byte order from the
     * top of the dword down, so each is a permutation of the same four. */
    case 0x3F:                                      /* LIN_A8B8G8R8 */
        t = ((const uint32_t *)p)[u];
        *argb = (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
        return 1;
    case 0x40:                                      /* LIN_B8G8R8A8 */
        t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24) | (((t >> 8) & 0xFFu) << 16)
              | (((t >> 16) & 0xFFu) << 8) | ((t >> 24) & 0xFFu);
        return 1;
    case 0x41:                                      /* LIN_R8G8B8A8 */
        t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24) | (t >> 8);
        return 1;

    /* 16-bit. */
    case 0x10:                                      /* LIN_A1R5G5B5 */
        t = ((const uint16_t *)p)[u];
        *argb = ((t & 0x8000u) ? 0xFF000000u : 0u)
              | (d3d8_expand_channel((t >> 10) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x1F, 5) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x1C:                                      /* LIN_X1R5G5B5 */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (d3d8_expand_channel((t >> 10) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x1F, 5) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x11:                                      /* LIN_R5G6B5 */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (d3d8_expand_channel((t >> 11) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x3F, 6) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x1D:                                      /* LIN_A4R4G4B4 */
        t = ((const uint16_t *)p)[u];
        *argb = (d3d8_expand_channel((t >> 12) & 0xF, 4) << 24)
              | (d3d8_expand_channel((t >> 8) & 0xF, 4) << 16)
              | (d3d8_expand_channel((t >> 4) & 0xF, 4) << 8)
              |  d3d8_expand_channel(t & 0xF, 4);
        return 1;

    /* 8-bit. */
    case 0x13:                                      /* LIN_L8 */
        t = p[u];
        *argb = 0xFF000000u | (t << 16) | (t << 8) | t;
        return 1;
    case 0x1F:                                      /* LIN_A8 */
        *argb = ((uint32_t)p[u] << 24) | 0x00FFFFFFu;
        return 1;
    case 0x1B:                                      /* LIN_AY8: Y in all four */
        *argb = (uint32_t)p[u] * 0x01010101u;
        return 1;
    case 0x0B:                                      /* P8, through the palette */
        t = p[u];
        *argb = (pal && t < pal_len) ? pal[t] : NV2A_TEX_MAGENTA;
        return 1;

    /* 16-bit, the rest of the D3D8 set. */
    case 0x20:                                      /* LIN_A8Y8: Y low, A high */
        t = ((const uint16_t *)p)[u];
        *argb = ((t >> 8) << 24) | (t & 0xFFu) * 0x010101u;
        return 1;
    case 0x17:                                      /* LIN_G8B8 (and V8U8) */
        /* xemu's table loads it as GL_RG8 (low byte red, high byte green)
         * and swizzles to (R, G, R, G): so B and R are the low byte, G and
         * A the high one. A bump-map stage reads it back from b and g. */
        t = ((const uint16_t *)p)[u];
        *argb = ((t >> 8) << 24) | ((t & 0xFFu) << 16) | ((t >> 8) << 8)
              | (t & 0xFFu);
        return 1;
    case 0x16:                                      /* LIN_R8B8 */
        /* G8B8's sibling with the high byte in red instead of green: B low,
         * R high. xemu loads it as GL_RG8 swizzled (G, R, R, G) and Cxbx
         * expands it the same way, so R and A carry the high byte, G and B
         * the low one. */
        t = ((const uint16_t *)p)[u];
        *argb = ((t >> 8) << 24) | ((t >> 8) << 16) | ((t & 0xFFu) << 8)
              | (t & 0xFFu);
        return 1;
    case 0x35:                                      /* LIN_Y16: top byte */
    case 0x30: case 0x31:                           /* LIN_D16, LIN_F16: as Y16 */
        t = ((const uint16_t *)p)[u] >> 8;
        *argb = 0xFF000000u | t * 0x010101u;
        return 1;
    case 0x2E: case 0x2F:                           /* LIN_D24S8, LIN_F24S8: the
                                                     * depth's top byte, as Y16 */
        t = ((const uint32_t *)p)[u] >> 24;
        *argb = 0xFF000000u | t * 0x010101u;
        return 1;
    case 0x37:                                      /* LIN_R6G5B5 */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (d3d8_expand_channel((t >> 10) & 0x3F, 6) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x1F, 5) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x3D:                                      /* LIN_R5G5B5A1 */
        t = ((const uint16_t *)p)[u];
        *argb = ((t & 1u) ? 0xFF000000u : 0u)
              | (d3d8_expand_channel((t >> 11) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 6) & 0x1F, 5) << 8)
              |  d3d8_expand_channel((t >> 1) & 0x1F, 5);
        return 1;
    case 0x3E:                                      /* LIN_R4G4B4A4 */
        t = ((const uint16_t *)p)[u];
        *argb = (d3d8_expand_channel(t & 0xF, 4) << 24)
              | (d3d8_expand_channel((t >> 12) & 0xF, 4) << 16)
              | (d3d8_expand_channel((t >> 8) & 0xF, 4) << 8)
              |  d3d8_expand_channel((t >> 4) & 0xF, 4);
        return 1;

    /* 4:2:2 packed YUV, two texels per four bytes: how a title hands over a
     * decoded video frame. The chroma pair is shared between an even texel
     * and the one after it, so the group is found by masking the bottom bit
     * of the index. BT.601, the coefficients the D3D8 upload path uses. */
    case 0x24:                                      /* YUY2 */
    case 0x25: {                                    /* UYVY */
        uint32_t yoff = (fmt == 0x24) ? 0u : 1u;
        const uint8_t *g = p + (size_t)(u & ~1u) * 2;
        int c  = (int)g[(u & 1u) ? 2 + yoff : yoff] - 16;
        int cu = (int)g[1 - yoff] - 128;
        int cv = (int)g[3 - yoff] - 128;
        *argb = 0xFF000000u
              | ((uint32_t)nv2a_clamp255((298 * c + 409 * cv + 128) >> 8) << 16)
              | ((uint32_t)nv2a_clamp255((298 * c - 100 * cu - 208 * cv + 128) >> 8) << 8)
              |  (uint32_t)nv2a_clamp255((298 * c + 516 * cu + 128) >> 8);
        return 1;
    }

    default:
        return 0;
    }
}

/* Texels in levels 0..levels-1 of a w x h texture. */
size_t nv2a_tex_texels(uint32_t w, uint32_t h, uint32_t levels);

/* One swizzled or DXT level of w x h at mem into out (A8R8G8B8, row-major,
 * 0 for a texel with no decoder); returns the guest bytes it took, which is
 * where the next level starts. */
uint32_t nv2a_tex_decode_level(const uint8_t *mem, uint32_t fmt, uint32_t w,
                               uint32_t h, const uint32_t *pal,
                               uint32_t pal_len, uint32_t *out);

/* A whole texture into out (nv2a_tex_texels() entries, A8R8G8B8): level 0
 * (w x h), then each further level packed after it. Swizzled and DXT
 * formats read `levels` levels from mem; a linear one reads one level at
 * `pitch` bytes per row. */
void nv2a_tex_decode(const uint8_t *mem, uint32_t fmt, uint32_t w, uint32_t h,
                     uint32_t pitch, uint32_t levels, const uint32_t *pal,
                     uint32_t pal_len, uint32_t *out);

/* A YUV texture (0x24 YUY2, 0x25 UYVY, linear, one level) as the NV2A
 * samples it under CRYCB_TO_RGB (nv2a_ps_yuv_key): the raw bytes, Y in red,
 * Cb in green and Cr in blue, alpha 1, each texel with its pair's chroma.
 * The order is empirical, from one title: Breakdown's movie combiners
 * scale red from zero and green and blue about 0.5, which only fits Y in
 * red, and converting their output that way matches the console capture,
 * black and the text cards included, where Cb and Cr swapped does not
 * (Breakdown's intro movie). No document found states it (xemu, envytools and the pgraph
 * tests do not). nv2a_csc_crycb and the shaders' nv2a_csc take that order
 * back to RGB. */
static inline void nv2a_tex_decode_yuv_raw(const uint8_t *mem, uint32_t fmt, uint32_t w,
                                           uint32_t h, uint32_t pitch, uint32_t *out)
{
    uint32_t yoff = (fmt == 0x24) ? 0u : 1u, x, y;
    for (y = 0; y < h; y++) {
        const uint8_t *row = mem + (size_t)y * pitch;
        for (x = 0; x < w; x++) {
            const uint8_t *g = row + (size_t)(x & ~1u) * 2;
            uint32_t l = g[(x & 1u) ? 2 + yoff : yoff];
            *out++ = 0xFF000000u | l << 16 | (uint32_t)g[1 - yoff] << 8 | g[3 - yoff];
        }
    }
}

/* The CSC's CrYCb-to-RGB step on one A8R8G8B8 pixel in nv2a_tex_decode_yuv_raw's
 * order: BT.601 studio range, nv2a_tex_decode_texel's conversion in float,
 * as the generators' nv2a_csc (D3D8_HLSL_CSC) does it. For the tests. */
static inline uint32_t nv2a_csc_crycb(uint32_t argb)
{
    float yl = 1.164383f * ((float)(argb >> 16 & 0xFF) - 16.0f);
    float cb = (float)(argb >> 8 & 0xFF) - 128.0f, cr = (float)(argb & 0xFF) - 128.0f;
    float c[3] = { yl + 1.596027f * cr, yl - 0.391762f * cb - 0.812968f * cr,
                   yl + 2.017232f * cb };
    uint32_t out = argb & 0xFF000000u;
    int k;
    for (k = 0; k < 3; k++)
        out |= (uint32_t)(c[k] <= 0.0f ? 0 : c[k] >= 255.0f ? 255 : (int)(c[k] + 0.5f))
               << (16 - 8 * k);
    return out;
}

/* ------------------------------------------------------------------------ */
/* Texture stages                                                            */
/* ------------------------------------------------------------------------ */

/* One texture stage as the registers program it. */
struct nv2a_stage {
    uint32_t offset, color, width, height, pitch;
    uint32_t addr_u, addr_v;    /* SET_TEXTURE_ADDRESS per axis, as sampled:
                                 * NV2A_ADDR_BORDER only with the border
                                 * colour as the border source */
    uint32_t border;            /* SET_TEXTURE_BORDER_COLOR, A8R8G8B8 */
    uint32_t palette, pal_len;  /* P8: resolved palette address, entries */
    uint32_t filter;            /* SET_TEXTURE_FILTER as written */
    uint32_t levels;            /* mip levels (1 for linear, or without
                                 * NV2A_STAGE_MIPS) */
    uint32_t lod_min, lod_max;  /* CONTROL0 LOD clamps, within levels    */
    uint32_t fmt_levels;        /* FORMAT's MIPMAP_LEVELS as stored (>= 1):
                                 * the memory layout, whatever is sampled */
    int      cube;              /* FORMAT CUBEMAP_ENABLE: six faces      */
    uint32_t dims;              /* FORMAT DIMENSIONALITY: 1, 2 or 3      */
    int      valid;
    int      on;        /* CONTROL0 enable as used (never-set stage 0 counts on) */
    int      mode;      /* 0 none, 1 2D, 4 pass-through, other: sampled as 2D */
    /* SET_TEXTURE_SET_BUMP_ENV_MAT (0x1B28..0x1B34), as stored: the four
     * slots hold 00, 01, 11, 10 (see nv2a_ps_consts.bump); then
     * BUMP_ENV_SCALE (0x1B38) and BUMP_ENV_OFFSET (0x1B3C). */
    float    bump[4], bump_scale, bump_offset;
    int      raw_mode;  /* the shader program's mode before the gating */
    /* Set by the GPU backend for each draw: a CUBEMAP_ENABLE texture whose
     * six-face span (nv2a_stage_cube_extent) overlaps a live render target.
     * Such a stage is not bound as a cube (nv2a_stage_cube_bind), so its
     * key, its shader and its bind all take the 2D read, the render
     * target's own where one starts at t->offset, rather than decode faces
     * from guest bytes the target has not written back. */
    int      cube_rt;
};

/* SET_TEXTURE_ADDRESS modes: 1 wrap, 2 mirror, 3 clamp to edge, 4 border,
 * 5 clamp (OpenGL's, taken as clamp to edge). */
#define NV2A_ADDR_BORDER       4u

#define NV2A_STAGE_MIPS        1u   /* count mip levels as xemu does */
#define NV2A_STAGE_P8_PALETTE  2u   /* P8 is valid only with a palette */
#define NV2A_STAGE_PITCH_LINEAR 4u  /* pitch 0 for a swizzled or DXT texture */

typedef uint32_t (*nv2a_dma_resolve_fn)(uint32_t offset);

/* SET_TEXTURE_PALETTE (0x1B20 + 0x40 * stage): DMA offset in bits 6-31,
 * length 256 >> bits 2-3 entries of A8R8G8B8. *pal is the resolved guest
 * address, 0 for none. */
static inline void nv2a_tex_palette_decode(uint32_t reg,
                                           nv2a_dma_resolve_fn resolve,
                                           uint32_t *pal, uint32_t *len)
{
    *pal = (reg & ~0x3Fu) ? resolve(reg & ~0x3Fu) : 0;
    *len = 256u >> ((reg >> 2) & 3u);
}

/* Stage n from its 16 registers r (SET_TEXTURE_OFFSET 0x1B00 + 0x40 * n
 * onwards) and their written flags, with the shader-stage program
 * (shader_set false: stage 0 2D, the rest off). mode is the program's mode,
 * 0 where it asks for a texture the stage cannot give (disabled or
 * invalid; pass-through, 4, needs none). */
void nv2a_stage_decode(int n, const uint32_t *r, const uint8_t *set,
                       int shader_set, uint32_t shader_prog,
                       nv2a_dma_resolve_fn resolve, unsigned flags,
                       struct nv2a_stage *t);

/* ------------------------------------------------------------------------ */
/* Vertex attributes                                                         */
/* ------------------------------------------------------------------------ */

/* SET_VERTEX_DATA_ARRAY_FORMAT type codes: NV2A_VTX_* (d3d8_vsh_parse.h). */

/* One element of `size` components of `type`: its byte size, and in *comp
 * the component size, which is also what an INLINE_ARRAY payload aligns the
 * element to (xemu's VertexAttribute size: 1 for bytes and a D3DCOLOR, 2 for
 * shorts, 4 for floats and the packed CMP dword). A type with no decoder is
 * sized as floats, as it always was. */
static inline uint32_t nv2a_vtx_bytes(uint32_t type, uint32_t size,
                                      uint32_t *comp)
{
    switch (type) {
    case NV2A_VTX_D3DCOLOR: *comp = 1; return 4;
    case NV2A_VTX_UBYTE:    *comp = 1; return size;
    case NV2A_VTX_S1:
    case NV2A_VTX_S32K:     *comp = 2; return 2 * size;
    case NV2A_VTX_CMP:      *comp = 4; return 4;
    default:                *comp = 4; return 4 * size;
    }
}

/* One attribute of `size` components of `type` at p as float4, missing
 * components (0,0,0,1). Returns 0 for a type with no decoder (out is then
 * (0,0,0,1)). Decoded the way xemu hands them to GL. */
static inline int nv2a_vtx_decode(uint32_t type, uint32_t size,
                                  const uint8_t *p, float out[4])
{
    uint32_t i;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (type) {
    case NV2A_VTX_D3DCOLOR:
        /* A DWORD 0xAARRGGBB, so little-endian bytes are B,G,R,A -- not the
         * component order of every other format here. Returned as R,G,B,A. */
        out[0] = (float)p[2] / 255.0f;
        out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[0] / 255.0f;
        out[3] = (float)p[3] / 255.0f;
        return 1;
    case NV2A_VTX_FLOAT:
        for (i = 0; i < size && i < 4; i++)
            memcpy(&out[i], p + 4 * i, 4);
        return 1;
    case NV2A_VTX_UBYTE:
        for (i = 0; i < size && i < 4; i++)
            out[i] = (float)p[i] / 255.0f;
        return 1;
    case NV2A_VTX_S1:
        for (i = 0; i < size && i < 4; i++) {
            int16_t s;
            float f;
            memcpy(&s, p + 2 * i, 2);
            f = (float)s / 32767.0f;
            out[i] = f < -1.0f ? -1.0f : f;
        }
        return 1;
    case NV2A_VTX_S32K:
        for (i = 0; i < size && i < 4; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            out[i] = (float)s;
        }
        return 1;
    case NV2A_VTX_CMP: {
        uint32_t w;
        int32_t x, y, z;
        memcpy(&w, p, 4);
        x = (int32_t)(w << 21) >> 21;
        y = (int32_t)(w << 10) >> 21;
        z = (int32_t)w >> 22;
        out[0] = (float)x / 1023.0f;
        out[1] = (float)y / 1023.0f;
        out[2] = (float)z / 511.0f;
        return 1;
    }
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------------ */
/* Native vertex streams (the stream planner, gles-backend 5.4)              */
/* ------------------------------------------------------------------------ */

/* A draw's vertex inputs laid out for a host that reads the guest's own
 * formats, instead of every input expanded to float4 on the CPU (the
 * fetch/nv2a_vtx_decode loop the backends share). The values the vertex
 * shader sees are the same: every host format here converts as
 * nv2a_vtx_decode does (unsigned bytes c/255, signed shorts max(c/32767,
 * -1) or as integers, missing components (0,0,0,1)). What a host cannot
 * read (the packed CMP dword, a D3DCOLOR where BGRA is not a vertex
 * format) is decoded or swizzled on the CPU, and an input every vertex
 * reads the same value of (no array, size 0, stride 0, an unknown type)
 * becomes a constant, with no bytes per vertex.
 *
 * One host vertex of `stride` bytes holds every per-vertex input, so a
 * backend keeps its one vertex buffer binding. When the guest's own
 * vertex already is that host vertex (one interleaved array whose inputs
 * all read natively, at offsets that keep their alignment), `block` is
 * set and the fill is one copy of the vertex range; inputs the host cannot
 * read follow each copied vertex as float4s. */
enum nv2a_vfmt {
    NV2A_VFMT_CONST = 0,   /* no bytes: value[] for every vertex */
    NV2A_VFMT_F32,         /* size floats */
    NV2A_VFMT_U8N,         /* size unsigned bytes, normalised */
    NV2A_VFMT_RGBA8N,      /* a D3DCOLOR as R,G,B,A bytes (swizzled from
                            * the guest's B,G,R,A by the fill), normalised */
    NV2A_VFMT_BGRA8N,      /* a D3DCOLOR as the guest's B,G,R,A bytes, for a
                            * host with a BGRA vertex format */
    NV2A_VFMT_S16N,        /* size signed shorts, normalised */
    NV2A_VFMT_S16,         /* size signed shorts, converted as integers */
    NV2A_VFMT_F32X4        /* decoded on the CPU to float4 (nv2a_vtx_decode) */
};

/* What a host reads natively, beyond F32, U8N, S16N and S16 (which every
 * GPU path has). */
#define NV2A_VSTREAM_BGRA 1u   /* BGRA8N: a D3DCOLOR is copied as it is */

struct nv2a_vstream_in {
    uint8_t  fmt;          /* enum nv2a_vfmt */
    uint8_t  size;         /* components the host reads, 1..4 */
    uint16_t off;          /* byte offset in the host vertex */
    uint32_t src;          /* the guest attribute (NV_VERTEX_ATTRS index) */
    float    value[4];     /* CONST's value; F32X4's past ilim */
    /* the fill's, from the guest attribute */
    const uint8_t *ptr;    /* element 0 */
    uint32_t astride;      /* bytes between elements */
    uint32_t bytes;        /* bytes of one element (nv2a_vtx_bytes) */
    uint32_t type, asize;  /* NV2A_VTX_* and its size, for F32X4 */
    uint32_t ilim;         /* last element inside an inline payload */
};

struct nv2a_vstream_plan {
    uint32_t n;                         /* inputs, in the caller's order */
    struct nv2a_vstream_in in[16];
    uint32_t stride;                    /* host vertex bytes, a multiple of
                                         * 4; 0 when every input is CONST */
    const uint8_t *block;               /* non-NULL: the host vertex is the
                                         * guest's, element 0 here */
    uint32_t span;                      /* block: the bytes of one guest
                                         * vertex the inputs read */
    uint32_t gstride;                   /* block: the guest's stride; the
                                         * host's is larger by the F32X4
                                         * inputs placed after it */
    uint32_t xmask;                     /* block: F32X4 inputs (bit per
                                         * input), decoded after it */
    uint32_t swz;                       /* RGBA8N inputs (bit per input):
                                         * swizzled after a block copy */
    uint32_t key;                       /* the layout (formats, sizes,
                                         * offsets, stride; not CONST
                                         * values) for a backend's cache */
};

/* Plans the n inputs slot[0..n) of draw d (guest attribute indices; inl
 * their SET_VERTEX_DATA* values, as fetch falls back to) for vertices up
 * to hi. mem is guest memory's base (xbox_GetMemoryOffset()), caps the
 * NV2A_VSTREAM_* the host has. Returns 1; 0 only when n exceeds the plan
 * (the caller then keeps its float4 path). */
int nv2a_vstream_plan(const struct nv2a_pb_draw *d, const int *slot, uint32_t n,
                      const float (*inl)[4], const uint8_t *mem, uint32_t hi,
                      unsigned caps, struct nv2a_vstream_plan *p);

/* Writes vertices lo..lo+count-1 of the plan to dst (count * stride
 * bytes; a block's last vertex only its span), vertex 0 first. dst may be
 * write-combined: it is only written, front to back. */
void nv2a_vstream_fill(const struct nv2a_vstream_plan *p, uint32_t lo, uint32_t count,
                       uint8_t *dst);

/* ------------------------------------------------------------------------ */
/* Primitives and programs                                                   */
/* ------------------------------------------------------------------------ */

enum nv2a_topology {
    NV2A_TOPO_NONE = 0,
    NV2A_TOPO_POINTS,
    NV2A_TOPO_LINES,
    NV2A_TOPO_TRIANGLES
};

/* Point, line and triangle lists from any NV097 primitive (NV_PRIM_*):
 * the n indices at v, each rebased by -base, into out (room for 3 * n).
 * Returns the index count and sets *topo; 0 and NV2A_TOPO_NONE for an
 * unknown primitive. Strips keep their winding, loops close. */
uint32_t nv2a_prim_to_list(uint32_t prim, const uint16_t *v, uint32_t n,
                           uint32_t base, uint32_t *out,
                           enum nv2a_topology *topo);

/* Draw merging (nv2a_pb_exec.c): back-to-back batches of one triangle
 * primitive with no method between them (or only a cull face change or a
 * write that changes nothing, merge_neutral) are drawn as one triangle list.
 * Titles that draw every particle or sprite as its own 3- or 4-vertex
 * strip (BLiNX 1's snow: 18k batches a flip, most of them with nothing in
 * between) pay a backend draw call per strip otherwise. The list is
 * nv2a_prim_to_list of each batch in turn, so the triangles, their order,
 * winding and last vertex are the ones the batches would have drawn.
 *
 * A batch joins with up to NV2A_MERGE_BATCH_MAX indices; the list holds
 * NV2A_MERGE_LIST_MAX, and the chain's indices span at most
 * NV2A_MERGE_SPAN_MAX vertices, since a backend fetches the whole range
 * lo..hi of a draw. */
#define NV2A_MERGE_BATCH_MAX 256u
#define NV2A_MERGE_LIST_MAX  0x6000u
#define NV2A_MERGE_SPAN_MAX  0x1000u
struct nv2a_merge {
    uint32_t prim;        /* the chain's primitive (NV_PRIM_*) */
    uint32_t batches;     /* guest batches held, 0: none */
    uint32_t verts;       /* indices they carried */
    uint32_t raw_n;       /* the first batch, drawn as it came if it stays alone */
    uint16_t raw[NV2A_MERGE_BATCH_MAX];
    uint32_t n;           /* list indices, once batches >= 2 */
    uint16_t list[NV2A_MERGE_LIST_MAX];
    uint16_t lo, hi;      /* vertex range of the chain */
};
/* Whether a batch of n indices of prim may join a chain at all. */
int nv2a_merge_joinable(uint32_t prim, uint32_t n);
/* Add a joinable batch to m (batches 0 starts a chain). Returns 0, with m
 * unchanged, when it does not fit: another primitive, the list full or the
 * span too wide; the caller draws m and starts again. flip (not for the
 * first batch) winds the batch's triangles the other way, for a batch whose
 * cull faces cull the other winding from the chain's. */
int nv2a_merge_add(struct nv2a_merge *m, uint32_t prim, const uint16_t *v, uint32_t n,
                   int flip);

/* FNV-1a over the vertex program's slots, from v->start through the slot
 * with the FINAL bit (or the end). *len, if given, gets the slot count. */
uint32_t nv2a_vsh_program_hash(const struct nv2a_pb_vsh *v, uint32_t *len);

/* ------------------------------------------------------------------------ */
/* Depth, stencil, alpha test and blending                                   */
/* ------------------------------------------------------------------------ */

/* Compare functions in GL's order (SET_DEPTH_FUNC / SET_ALPHA_FUNC take GL's
 * 0x200 NEVER .. 0x207 ALWAYS, SET_STENCIL_FUNC its low bits), which is also
 * D3D11_COMPARISON_* - 1 and MTLCompareFunction's order. */
enum nv2a_cmp {
    NV2A_CMP_NEVER = 0, NV2A_CMP_LESS, NV2A_CMP_EQUAL, NV2A_CMP_LEQUAL,
    NV2A_CMP_GREATER, NV2A_CMP_NOTEQUAL, NV2A_CMP_GEQUAL, NV2A_CMP_ALWAYS
};

/* A GL compare code as nv2a_cmp; anything else tests as ALWAYS. */
static inline uint32_t nv2a_cmp_from_gl(uint32_t gl)
{
    return (gl >= 0x200 && gl <= 0x207) ? gl - 0x200 : NV2A_CMP_ALWAYS;
}

/* Whether `a cmp b` passes (a the incoming value, b the stored or ref). */
static inline int nv2a_cmp_test_u(uint32_t cmp, uint32_t a, uint32_t b)
{
    switch (cmp) {
    case NV2A_CMP_NEVER:    return 0;
    case NV2A_CMP_LESS:     return a <  b;
    case NV2A_CMP_EQUAL:    return a == b;
    case NV2A_CMP_LEQUAL:   return a <= b;
    case NV2A_CMP_GREATER:  return a >  b;
    case NV2A_CMP_NOTEQUAL: return a != b;
    case NV2A_CMP_GEQUAL:   return a >= b;
    default:                return 1;
    }
}

static inline int nv2a_cmp_test_f(uint32_t cmp, float a, float b)
{
    switch (cmp) {
    case NV2A_CMP_NEVER:    return 0;
    case NV2A_CMP_LESS:     return a <  b;
    case NV2A_CMP_EQUAL:    return a == b;
    case NV2A_CMP_LEQUAL:   return a <= b;
    case NV2A_CMP_GREATER:  return a >  b;
    case NV2A_CMP_NOTEQUAL: return a != b;
    case NV2A_CMP_GEQUAL:   return a >= b;
    default:                return 1;
    }
}

/* Stencil ops, in D3D11_STENCIL_OP_* - 1 (and MTLStencilOperation) order. */
enum nv2a_stencil_op {
    NV2A_SOP_KEEP = 0, NV2A_SOP_ZERO, NV2A_SOP_REPLACE, NV2A_SOP_INCR_SAT,
    NV2A_SOP_DECR_SAT, NV2A_SOP_INVERT, NV2A_SOP_INCR, NV2A_SOP_DECR
};

/* GL's stencil op codes; anything else keeps. */
static inline uint32_t nv2a_stencil_op_from_gl(uint32_t gl)
{
    switch (gl) {
    case 0x0000: return NV2A_SOP_ZERO;
    case 0x1E01: return NV2A_SOP_REPLACE;
    case 0x1E02: return NV2A_SOP_INCR_SAT;
    case 0x1E03: return NV2A_SOP_DECR_SAT;
    case 0x150A: return NV2A_SOP_INVERT;
    case 0x8507: return NV2A_SOP_INCR;
    case 0x8508: return NV2A_SOP_DECR;
    default:     return NV2A_SOP_KEEP;
    }
}

/* The stencil value op makes of v (before the write mask). */
static inline uint32_t nv2a_stencil_op_apply(uint32_t op, uint32_t v,
                                             uint32_t ref)
{
    switch (op) {
    case NV2A_SOP_ZERO:     return 0;
    case NV2A_SOP_REPLACE:  return ref;
    case NV2A_SOP_INCR_SAT: return v < 255u ? v + 1u : 255u;
    case NV2A_SOP_DECR_SAT: return v ? v - 1u : 0u;
    case NV2A_SOP_INVERT:   return ~v;
    case NV2A_SOP_INCR:     return v + 1u;
    case NV2A_SOP_DECR:     return v - 1u;
    default:                return v;
    }
}

/* SET_SURFACE_FORMAT's zeta field: 1 = Z16, else Z24S8. The largest depth
 * value, and a CLEAR_SURFACE value as depth in [0,1]. */
static inline float nv2a_zmax(uint32_t surface_format)
{
    return ((surface_format >> 4) & 0xF) == 1 ? 65535.0f : 16777215.0f;
}

static inline float nv2a_zclear_depth(uint32_t surface_format, uint32_t zclear)
{
    return ((surface_format >> 4) & 0xF) == 1
         ? (float)(zclear & 0xFFFFu) / 65535.0f
         : (float)(zclear >> 8) / 16777215.0f;
}

/* Blend factors (SET_BLEND_FUNC_SFACTOR / DFACTOR take GL's codes). */
enum nv2a_blend {
    NV2A_BF_ZERO = 0, NV2A_BF_ONE,
    NV2A_BF_SRC_COLOR, NV2A_BF_INV_SRC_COLOR,
    NV2A_BF_SRC_ALPHA, NV2A_BF_INV_SRC_ALPHA,
    NV2A_BF_DST_ALPHA, NV2A_BF_INV_DST_ALPHA,
    NV2A_BF_DST_COLOR, NV2A_BF_INV_DST_COLOR,
    NV2A_BF_SRC_ALPHA_SAT,
    NV2A_BF_CONST_COLOR, NV2A_BF_INV_CONST_COLOR,
    NV2A_BF_CONST_ALPHA, NV2A_BF_INV_CONST_ALPHA,
    NV2A_BF_UNKNOWN
};

static inline uint32_t nv2a_blend_from_gl(uint32_t gl)
{
    switch (gl) {
    case 0x0000: return NV2A_BF_ZERO;
    case 0x0001: return NV2A_BF_ONE;
    case 0x0300: return NV2A_BF_SRC_COLOR;
    case 0x0301: return NV2A_BF_INV_SRC_COLOR;
    case 0x0302: return NV2A_BF_SRC_ALPHA;
    case 0x0303: return NV2A_BF_INV_SRC_ALPHA;
    case 0x0304: return NV2A_BF_DST_ALPHA;
    case 0x0305: return NV2A_BF_INV_DST_ALPHA;
    case 0x0306: return NV2A_BF_DST_COLOR;
    case 0x0307: return NV2A_BF_INV_DST_COLOR;
    case 0x0308: return NV2A_BF_SRC_ALPHA_SAT;
    case 0x8001: return NV2A_BF_CONST_COLOR;
    case 0x8002: return NV2A_BF_INV_CONST_COLOR;
    case 0x8003: return NV2A_BF_CONST_ALPHA;
    case 0x8004: return NV2A_BF_INV_CONST_ALPHA;
    default:     return NV2A_BF_UNKNOWN;
    }
}

/* The factor as used on the alpha channel: a _COLOR factor reads alpha. */
static inline uint32_t nv2a_blend_for_alpha(uint32_t bf)
{
    switch (bf) {
    case NV2A_BF_SRC_COLOR:     return NV2A_BF_SRC_ALPHA;
    case NV2A_BF_INV_SRC_COLOR: return NV2A_BF_INV_SRC_ALPHA;
    case NV2A_BF_DST_COLOR:     return NV2A_BF_DST_ALPHA;
    case NV2A_BF_INV_DST_COLOR: return NV2A_BF_INV_DST_ALPHA;
    default:                    return bf;
    }
}

/* A factor for the channel at bit `sh` of the ARGB words, 0..255, as the CPU
 * blender computes it. ponytail: SRC_ALPHA_SAT and unknown codes read as
 * INV_DST_COLOR here, as the CPU path always has. */
static inline uint32_t nv2a_blend_factor_u8(uint32_t bf, uint32_t src,
                                            uint32_t dst, uint32_t constant,
                                            uint32_t sh)
{
    switch (bf) {
    case NV2A_BF_ZERO:            return 0;
    case NV2A_BF_ONE:             return 255;
    case NV2A_BF_SRC_COLOR:       return (src >> sh) & 0xFF;
    case NV2A_BF_INV_SRC_COLOR:   return 255 - ((src >> sh) & 0xFF);
    case NV2A_BF_SRC_ALPHA:       return src >> 24;
    case NV2A_BF_INV_SRC_ALPHA:   return 255 - (src >> 24);
    case NV2A_BF_DST_ALPHA:       return dst >> 24;
    case NV2A_BF_INV_DST_ALPHA:   return 255 - (dst >> 24);
    case NV2A_BF_DST_COLOR:       return (dst >> sh) & 0xFF;
    case NV2A_BF_CONST_COLOR:     return (constant >> sh) & 0xFF;
    case NV2A_BF_INV_CONST_COLOR: return 255 - ((constant >> sh) & 0xFF);
    case NV2A_BF_CONST_ALPHA:     return constant >> 24;
    case NV2A_BF_INV_CONST_ALPHA: return 255 - (constant >> 24);
    case NV2A_BF_SRC_ALPHA_SAT: {         /* min(As, 1 - Ad); 1 for alpha */
        uint32_t sa = src >> 24, ida = 255 - (dst >> 24);
        return sh == 24 ? 255 : (sa < ida ? sa : ida);
    }
    default:                      return 255 - ((dst >> sh) & 0xFF);
    }
}

/* The constant blend factor an API with one RGBA constant needs, from
 * SET_BLEND_COLOR (ARGB) and the two factors: with only _ALPHA constants the
 * alpha is replicated into all four, a mix of _COLOR and _ALPHA keeps the
 * colour (*mixed set, for the caller to report). With no constant factor in
 * use, (1,1,1,1) and 0 is returned. */
int nv2a_blend_constant(int enable, uint32_t sfactor, uint32_t dfactor,
                        uint32_t color, float bf[4], int *mixed);

/* ------------------------------------------------------------------------ */
/* Fog                                                                       */
/* ------------------------------------------------------------------------ */

/* SET_FOG_MODE, decoded: func 0 linear, 1 exp, 2 exp2; abs_ for the _ABS
 * forms; edge_one when an infinite or NaN fog distance gives 1 (LINEAR,
 * LINEAR_ABS, EXP) rather than 0. Returns 0 for a mode that is not set. */
static inline int nv2a_fog_mode(uint32_t mode, uint32_t *func, uint32_t *abs_,
                                uint32_t *edge_one)
{
    switch (mode) {
    case 0x2601: *func = 0; *abs_ = 0; *edge_one = 1; return 1;  /* LINEAR */
    case 0x0804: *func = 0; *abs_ = 1; *edge_one = 1; return 1;  /* LINEAR_ABS */
    case 0x0800: *func = 1; *abs_ = 0; *edge_one = 1; return 1;  /* EXP */
    case 0x0802: *func = 1; *abs_ = 1; *edge_one = 0; return 1;  /* EXP_ABS */
    case 0x0801: *func = 2; *abs_ = 0; *edge_one = 0; return 1;  /* EXP2 */
    case 0x0803: *func = 2; *abs_ = 1; *edge_one = 0; return 1;  /* EXP2_ABS */
    default:     *func = 0; *abs_ = 0; *edge_one = 0; return 0;
    }
}

/* The fog factor for fog distance d (xemu vsh.c), with SET_FOG_PARAMS p0,
 * p1; 1 when fog is off or the mode is not set. */
static inline float nv2a_fog_factor(int enable, uint32_t mode, float p0,
                                    float p1, float d)
{
    uint32_t func, abs_, edge_one;
    int known;
    float f;

    if (!enable)
        return 1.0f;
    known = nv2a_fog_mode(mode, &func, &abs_, &edge_one);
    if (isinf(d))
        return edge_one ? 1.0f : 0.0f;
    if (!known)
        return 1.0f;
    if (func == 0)
        f = p0 + d * p1 - 1.0f;
    else if (func == 1)
        f = p0 + exp2f(d * p1 * 16.0f) - 1.5f;
    else
        f = p0 + exp2f(-d * d * p1 * p1 * 32.0f) - 1.5f;
    if (abs_)
        f = fabsf(f);
    if (isnan(f))
        return edge_one ? 1.0f : 0.0f;
    return f;
}

/* ------------------------------------------------------------------------ */
/* Shader constants                                                          */
/* ------------------------------------------------------------------------ */

static inline void nv2a_argb_to_float4(uint32_t c, float o[4])
{
    o[0] = (float)((c >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((c >> 8) & 0xFF) / 255.0f;
    o[2] = (float)(c & 0xFF) / 255.0f;
    o[3] = (float)(c >> 24) / 255.0f;
}

/* The combiner pixel shader's constants. This layout is the shader ABI any
 * emitter (HLSL now, MSL later) must honour: the same layout as
 * NV2APSConstants in d3d8_combiners.h, which nv2a_pb_d3d11.c checks field by
 * field with _Static_assert, and the cbuffer PS_CB_DECL declares there. */
struct nv2a_ps_consts {
    float    c0[8][4], c1[8][4], fc0[4], fc1[4], fog_color[4];
    float    alpha_ref;
    uint32_t alpha_func;        /* enum nv2a_cmp + 1: 1 NEVER .. 8 ALWAYS */
    uint32_t alpha_test_enable, fog_enable;
    uint32_t alpha_only[4];     /* 1: rgb reads 1 (A8); 2: alpha reads 1 (no alpha) */
    float    tex_scale[4][4];   /* xy: texcoord multiplier (1/size for linear);
                                 * z: nv2a_uv_snap (n, -n for 2D), 0 for none;
                                 * w: u offset into a render target (rt_offset):
                                 * hor+'s into a padded one, plus occ_grid's
                                 * move (tex_oy has its v), 0 otherwise */
    uint32_t tex_mode[4];       /* stage texture-shader mode, 0 = none */
    /* BUMPENVMAP stages: the bump matrix as the method slots hold it --
     * 00, 01, 11, 10, not the 00 01 10 11 their order suggests. The XDK's
     * texture-stage states run BUMPENVMAT00, 01, 11, 10 (22..25) and are
     * written to the slots in index order, and xemu's
     * SET_TEXTURE_SET_BUMP_ENV_MAT handler stores slot 2 in BUMPMAT11 and
     * slot 3 in BUMPMAT10 (its swizzle[]): du' = dot(dudv, bump.xw),
     * dv' = dot(dudv, bump.yz) -- and BUMPENVMAP_LUMINANCE's scale (x) and
     * offset (y). */
    float    bump[4][4];
    float    bumpls[4][4];
    /* CLIPPLANE (mode 5) stages: 0x10 | the stage's nibble of
     * SET_SHADER_CLIP_PLANE_MODE, else 0. Bit j set kills the pixel where
     * the interpolated coordinate's component j is >= 0, clear where it is
     * < 0 (stage_clip_kills). The flag is there because nibble 0 is a real
     * setting and tex_mode reads 0 for a CLIPPLANE stage, which binds no
     * texture: without it fs_basic could not tell the stage from NONE. */
    uint32_t clip_mode[4];
    /* occ_grid (nv2a_occ_grid_read_shift): tex_oy[k], stage k's v offset
     * into a moved source target (its u offset adds to tex_scale.w);
     * occ_sh.xy, how far this batch was moved, host pixels, for the snap's
     * block (nv2a_snap_uv's pos - occ_sh). Zero without occ_grid. */
    float    tex_oy[4];
    float    occ_sh[4];
};

/* tex_scale[n].z for stage t drawn at render scale n: 0 when the shaders'
 * nv2a_snap_uv leave the sample at the host pixel, else how they move it to
 * its guest pixel's 1x sample point. Only a sampled (mode not 0 or 4),
 * bilinear-filtered stage at n > 1: there the N host pixels of a guest
 * pixel sample between texel centres, and near a picture's edge bilinear
 * blends in what lies past it -- a rect texture's padding, or through WRAP
 * the far edge of a tile (BLiNX 2's loading screen, swizzled DXT1 quads:
 * a light line at each tile edge). A point-filtered stage reads
 * one texel and never bleeds.
 *   flat2d 0 (a 3D batch, or a 2D one off the guest grid): n for a
 *   linear-format stage (coordinates in texels), whose shader test also
 *   asks for a unity blit; 0 for any other, so textured 3D surfaces keep
 *   their scaled detail.
 *   flat2d 1 (nv2a_snap_flat2d): -n for any format; the shader then asks
 *   only for an axis-aligned mapping (magnified or minified tiles, a
 *   constant u or v), and the batch samples exactly as it does at 1x. */
float nv2a_uv_snap(const struct nv2a_stage *t, unsigned n, int flat2d);

/* Every stage's .z (nv2a_uv_snap at n, the target's render scale) but the
 * ones in keep (bit k), which keep the .z they had: a render target's,
 * whose texels are at host scale already (nv2a_ps_consts_rt leaves it 0),
 * and a texture pack's (nv2a_snap_pack_aside). */
void nv2a_ps_consts_snap(struct nv2a_ps_consts *pc, const struct nv2a_stage st[4],
                         unsigned keep, unsigned n, int flat2d);

/* Fill pc from the combiner registers and the four stages. A stage that
 * samples a render target instead of guest memory is then corrected with
 * nv2a_ps_consts_rt. scale is that of the target drawn (its rt->n, which
 * nv2a_host_size may have lowered below render.scale), for the snap. */
void nv2a_ps_consts_fill(const struct nv2a_pb_vsh *v,
                         const struct nv2a_stage st[4],
                         struct nv2a_ps_consts *pc, unsigned scale);

/* SET_SHADER_OTHER_STAGE_INPUT: the earlier stage whose texel a dependent
 * read in stage n (BUMPENVMAP, ...) takes. Stage 1 always reads stage 0;
 * stages 2 and 3 name theirs in bits 16-19 and 20-23, as xemu's
 * input_tex[]. An input at or past n is a title bug: xemu asserts, and it
 * is clamped to n - 1 here so the shader still builds. 0 for stage 0. */
static inline int nv2a_stage_input(int n, uint32_t other_stage_input)
{
    uint32_t in;
    if (n <= 1)
        return 0;
    in = (other_stage_input >> (n == 2 ? 16 : 20)) & 0xFu;
    return in < (uint32_t)n ? (int)in : n - 1;
}

/* The texture-shader dot-product family (xemu psh.c, PS_TEXTUREMODES 8 to
 * 0x12) and the stages each mode may sit in: a mode outside its stages is a
 * title bug the hardware would not run, and is sampled as 2D instead.
 * DOTPRODUCT (0x11), DOT_ZW (0x0A), BRDF (8) and DOT_RFLCT_SPEC_CONST
 * (0x12) sample nothing: they read 0, as xemu's. */
static inline int nv2a_dot_mode_ok(uint32_t m, int n)
{
    switch (m) {
    case 0x08: case 0x09: case 0x0A: return n >= 2;   /* BRDF, DOT_ST, DOT_ZW */
    case 0x0B: return n == 2;                          /* DOT_RFLCT_DIFF */
    case 0x0C: case 0x0D: case 0x0E: case 0x12:
        return n == 3;      /* DOT_RFLCT_SPEC, DOT_STR_3D, DOT_STR_CUBE, _SPEC_CONST */
    case 0x0F: case 0x10: return n >= 1;               /* DPNDNT_AR, DPNDNT_GB */
    case 0x11: return n == 1 || n == 2;                /* DOTPRODUCT */
    default: return 0;
    }
}

/* Modes that look up a cube map with a 3D vector: CUBEMAP, DOT_RFLCT_DIFF,
 * DOT_RFLCT_SPEC and DOT_STR_CUBE. */
static inline int nv2a_mode_cube(uint32_t m)
{
    return m == 3 || m == 0x0B || m == 0x0C || m == 0x0E;
}

/* Stage n's texture goes up as a real cube map: a cube-sampling mode over a
 * CUBEMAP_ENABLE texture that is bound (t->mode) and square, as every
 * NV2A cube face is. Both GPU backends bind it as a cube, and their shaders
 * declare it so (NV2ACombinerState.tex_cube); any other stage over a cube
 * texture samples its face 0 as 2D. */
static inline int nv2a_stage_cube_bind(const struct nv2a_stage *t, uint32_t ps_mode)
{
    return t->mode && t->cube && !t->cube_rt && t->width == t->height
        && nv2a_mode_cube(ps_mode);
}

/* Bytes from one face of t's cube map to the next, by FORMAT's level count
 * (the memory layout, whatever is sampled), and the guest span of all six
 * faces as t samples them. */
static inline uint32_t nv2a_stage_face_stride(const struct nv2a_stage *t)
{
    return nv2a_tex_face_stride(t->color, t->width, t->height, t->pitch, t->fmt_levels);
}
static inline uint32_t nv2a_stage_cube_extent(const struct nv2a_stage *t)
{
    uint32_t face = nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    return face ? 5u * nv2a_stage_face_stride(t) + face : 0u;
}

/* t's cube faces overlap a render target of `bytes` bytes at rt_addr: the
 * backend's test for nv2a_stage.cube_rt, over each live target. */
static inline int nv2a_stage_cube_over_rt(const struct nv2a_stage *t, uint32_t rt_addr,
                                          uint32_t bytes)
{
    return t->mode && t->cube && t->offset
        && nv2a_rt_overlap(rt_addr, bytes, t->offset, nv2a_stage_cube_extent(t));
}

/* Stage n's dot mapping (SET_DOT_RGBMAPPING): 0 for stage 0, which has no
 * dot-product mode. */
static inline int nv2a_stage_dot_map(int n, uint32_t dot_rgbmapping)
{
    return n > 0 ? (int)((dot_rgbmapping >> (4 * (n - 1))) & 7u) : 0;
}

/* The pixel shader's mode for stage n of a backend that generates the
 * texture shader: NONE, PASSTHRU and CLIPPLANE (5, from raw_mode) stay; 6
 * and 7 stay from stage 1 on (stage 0 has no earlier stage to read); the
 * dot-product family stays in its stages (nv2a_dot_mode_ok), from raw_mode,
 * since a DOTPRODUCT stage reads no texture and titles leave it disabled
 * (Quantum Redshift's water); CUBEMAP stays over a cube it can bind
 * (nv2a_stage_cube_bind); every other mode is sampled as 2D. Both GPU
 * backends key their shaders on it. */
static inline uint32_t nv2a_stage_ps_mode(const struct nv2a_stage *t, int n)
{
    uint32_t m = (uint32_t)t->mode;
    if (t->raw_mode == 5)
        return 5;   /* CLIPPLANE reads 0, not NONE's (0, 0, 0, 1) */
    if (nv2a_dot_mode_ok((uint32_t)t->raw_mode, n))
        return (uint32_t)t->raw_mode;
    if ((m == 6 || m == 7) && n > 0)
        return m;
    if (m == 3 && nv2a_stage_cube_bind(t, m))
        return 3;
    return m && m != 4 ? 1u : m;
}

/* The shadow-map half of a GPU backend's pixel-shader key: for each stage
 * that reads a depth texture (nv2a_tex_depth_bits) as 2D, the bits / 8 (2
 * for 16, 3 for 24) in two bits from bit 2 n; 0 for a stock draw. The
 * backends bind such a stage to the zeta's depth buffer with a comparison
 * sampler (SET_SHADOW_DEPTH_FUNC) and the combiner generators emit the
 * compare (NV2ACombinerState.tex_depth). */
static inline uint32_t nv2a_ps_depth_key(const struct nv2a_stage st[4])
{
    uint32_t key = 0;
    int n;
    for (n = 0; n < 4; n++) {
        const struct nv2a_stage *t = &st[n];
        if (t->mode && t->mode != 4 && nv2a_stage_ps_mode(t, n) == 1u
                && nv2a_tex_depth_bits(t->color))
            key |= (nv2a_tex_depth_bits(t->color) / 8u) << (2 * n);
    }
    return key;
}

/* The texture-shader half of a GPU backend's pixel-shader key: *modes
 * holds nv2a_stage_ps_mode, 5 bits a stage; *extra the input stage of each
 * stage that reads one (BUMPENVMAP and the dot-product family), 4 bits a
 * stage from bit 0, the dot mappings of stages 1-3, 4 bits each from bit
 * 16 (nv2a_stage_dot_map), and from bit 28 a bit a stage bound as a cube
 * map (nv2a_stage_cube_bind). Stage 3's input and map go in too under a
 * DOT_RFLCT_DIFF stage 2, whose third dot product they make whatever stage
 * 3's own mode. The backend unpacks *extra into the combiner state's
 * tex_input, dot_map and tex_cube. */
static inline void nv2a_ps_stage_key(const struct nv2a_stage st[4], uint32_t other_stage_input,
                                     uint32_t dot_rgbmapping, uint32_t *modes, uint32_t *extra)
{
    int n;
    *modes = 0;
    *extra = 0;
    for (n = 0; n < 4; n++) {
        uint32_t m = nv2a_stage_ps_mode(&st[n], n);
        int diff3 = n == 3 && (*modes >> 10 & 31u) == 0x0Bu;
        if (m >= 6 || diff3)
            *extra |= (uint32_t)nv2a_stage_input(n, other_stage_input) << (4 * n);
        if ((m >= 8 && n > 0) || diff3)
            *extra |= (uint32_t)nv2a_stage_dot_map(n, dot_rgbmapping) << (16 + 4 * (n - 1));
        if (nv2a_stage_cube_bind(&st[n], m))
            *extra |= 1u << (28 + n);
        *modes |= m << (5 * n);
    }
}

/* The signed-channel half of the key: each stage's nv2a_tex_filter_signed,
 * 4 bits a stage from bit 0, for the stages whose pixel-shader mode fetches
 * a texel (nv2a_texmode_samples, as the generators' nv2a_signed_on), so a
 * mode that reads none keys no variant of its own; 0 for a stock draw. The
 * backend unpacks it into the combiner state's tex_signed. */
static inline uint32_t nv2a_ps_signed_key(const struct nv2a_stage st[4])
{
    uint32_t k = 0;
    int n;
    for (n = 0; n < 4; n++)
        if (nv2a_texmode_samples((int)nv2a_stage_ps_mode(&st[n], n)))
            k |= (uint32_t)nv2a_tex_filter_signed(st[n].filter) << (4 * n);
    return k;
}

/* SET_CONTROL0 COLOR_SPACE_CONVERT (bits 31:28, the XDK's D3DRS_YUVENABLE):
 * 0 PASS, 1 CRYCB_TO_RGB, 2 SCRYSCB_TO_RGB. The NV2A samples a YUV texture
 * (CR8YB8CB8YA8 0x24, YB8CR8YA8CB8 0x25) as its raw bytes and converts the
 * combiners' output to RGB, so a title can do its own maths on Y and on the
 * chroma first: Breakdown's movie scales Y from zero and the chroma about
 * its midpoint. Converting at the texture instead, as before (and
 * as xemu still does), ran those gains on R, G and B and tinted the movie. */
#define NV2A_CSC_CRYCB 1u
static inline uint32_t nv2a_csc_mode(uint32_t control0)
{
    return control0 >> 28 & 0xFu;
}

/* In a stage's s_tex_sgn (the backends' upload mask, beside the signed
 * channels' bits 0-3): the YUV texels go up raw (nv2a_tex_decode_yuv_raw)
 * for a CRYCB_TO_RGB combiner draw. In the texture cache's key with them. */
#define NV2A_TEX_YUV_RAW 0x100

/* The stages a combiner draw binds as raw YUV: those over a YUV format
 * whose mode fetches a 2D texel (a cube bind keeps the conversion at the
 * texture on both backends; YUV is linear 2D on the console anyway), while
 * SET_CONTROL0 asks for CRYCB_TO_RGB; 0 otherwise, so every other draw is
 * unchanged. The shader converts only draws with such a stage bound raw:
 * the console converts whatever CONTROL0 says, so a title that leaves
 * YUVENABLE on over an RGB-only draw gets stock output here (the
 * conservative choice). SCRYSCB_TO_RGB (signed chroma) is not done: those
 * draws keep the conversion at the texture. */
static inline uint32_t nv2a_ps_yuv_key(const struct nv2a_stage st[4], uint32_t control0)
{
    uint32_t k = 0;
    int n;
    if (nv2a_csc_mode(control0) != NV2A_CSC_CRYCB)
        return 0;
    for (n = 0; n < 4; n++)
        if ((st[n].color == 0x24 || st[n].color == 0x25)
                && nv2a_texmode_samples((int)nv2a_stage_ps_mode(&st[n], n))
                && !nv2a_stage_cube_bind(&st[n], nv2a_stage_ps_mode(&st[n], n)))
            k |= 1u << n;
    return k;
}

/* One stderr line per backend per run, the first time a combiner variant
 * with nv2a_csc is built: which titles take the CRYCB_TO_RGB path, and with
 * what final combiner (a fade through it scales the chroma, which is only
 * right if the channel order above holds). */
static inline void nv2a_csc_note(const char *backend, uint32_t control0, uint32_t yuv_stages,
                                 uint32_t fcw0, uint32_t fcw1)
{
    static int noted;
    if (noted)
        return;
    noted = 1;
    fprintf(stderr, "[nv2a.csc] %s: first CRYCB_TO_RGB combiner variant (control0 %08X,"
                    " raw YUV stages %X, final combiner %08X %08X)\n",
            backend, (unsigned)control0, (unsigned)yuv_stages, (unsigned)fcw0, (unsigned)fcw1);
}

/* RECOMP_TRACE=bump: one line on stderr the first time a batch shows a
 * distinct BUMPENVMAP configuration (stage, mode, input stage, the matrix as
 * stored, scale, offset, the stage's and the input's format and size), with
 * the flip. The caller checks the key. Printing only. */
void nv2a_bump_trace(const struct nv2a_pb_vsh *v, const struct nv2a_stage st[4],
                     uint32_t flip);

/* Stage n samples a w x h render target instead of guest memory: linear
 * coordinates are texels of the surface as drawn (1/size), normalised ones
 * span the texture's size, not the target's (texture size / w x h), and no snap,
 * since a scaled target holds host-rate detail the 1x rule would discard. */
void nv2a_ps_consts_rt(struct nv2a_ps_consts *pc, int n,
                       const struct nv2a_stage *t, uint32_t w, uint32_t h);

/* A screen-space vertex coordinate on the NV2A rasteriser's grid: 4 fraction
 * bits, truncated (xemu's roundScreenCoords). XDK D3D adds 0.53125 to every
 * position so that, after this, a D3D pixel-aligned edge lands exactly on a
 * host pixel centre and the top-left rule keeps the first row and column. A
 * host rasteriser with finer sub-pixel precision kept the 1/32 and drew every
 * full-screen pass one pixel right and down. The MSL and HLSL epilogues and
 * the Metal and D3D11 pass-through shaders apply the same expression.
 *
 * trunc, not floor, on purpose: a negative coordinate rounds toward zero
 * (-0.53125 -> -0.5, -0.03 -> 0), as xemu's roundScreenCoords does. Geometry
 * that starts left of or above the surface keeps the same edge the hardware
 * gives it; floor would move it a sixteenth out and change which column the
 * top-left rule includes. */
static inline float nv2a_screen_snap(float p)
{
    return truncf(p * 16.0f) / 16.0f;
}

/* The vertex stage's viewport and fog constants: c = 2/w, -2/h, 1/zmax, 0,
 * -1, 1, 0, 0, fog params 0..2, 0; u = fog on, fog func, fog abs, fog
 * edge-one, specular on, light_ctl bit 17 (separate specular), 0, 0.
 *
 * `pad` is the hor+ padding of the target (nv2a_host_pad), guest pixels on
 * each side: with it the x mapping is 2/(w + 2 pad), -w/(w + 2 pad), so the
 * title's columns 0..w land centred in the wider target and a perspective
 * batch's geometry beyond them is drawn instead of clipped. 0 is stock. */
struct nv2a_vp_consts {
    float    c[12];
    uint32_t u[8];
};

void nv2a_vp_consts_fill(const struct nv2a_pb_vsh *v, uint32_t surface_format,
                         uint32_t w, uint32_t h, uint32_t pad,
                         struct nv2a_vp_consts *o);

/* ------------------------------------------------------------------------ */
/* Depth: W-buffering and polygon offset                                     */
/* ------------------------------------------------------------------------ */

/* SET_CONTROL0 bit 16 Z_PERSPECTIVE: the depth unit stores the
 * perspective-interpolated clip w instead of z/w (a W-buffer; Quantum
 * Redshift). The GPU backends emulate it in the fragment shader,
 * as xemu does (psh.c), only for a batch that has the depth test on, runs a
 * vertex program (its output carries w: the vertex epilogue's zw) and
 * programs the combiners (the generated shader's W variant). Anything else
 * keeps the host's z/w, its early-Z and its stock shader text. */
static inline int nv2a_w_depth_on(const struct nv2a_pb_vsh *v, int program, int combiners)
{
    return ((v->control0 >> 16) & 1u) && v->depth_enable && program && combiners;
}

/* Polygon offset applies to this primitive: SET_POLY_OFFSET_FILL_ENABLE and
 * a filled (triangle-family) primitive, NV097 BEGIN 5..10. The line and
 * point enables (0x0330, 0x0334) are not emulated. */
static inline int nv2a_poly_offset_on(const struct nv2a_pb_vsh *v, uint32_t prim)
{
    return v->poly_offset && prim >= 5u && prim <= 10u;
}

/* The host's depth bias for a batch that does not take the W path, into
 * the backends' D32F target that stores z / zmax: *bias in the target's
 * units (D3D11 DepthBias, Metal depthBias) and *slope the factor on the
 * host's depth slope (SlopeScaledDepthBias, slopeScale). Both 0 when the
 * offset does not apply.
 *
 * SET_POLYGON_OFFSET_BIAS counts NV2A depth steps, 1/zmax of the range. A
 * float target's unit is 2^(e - 23), e the exponent of the triangle's
 * largest z: 2^-24 for z in [0.5, 1), where a 3D scene's depth sits, so
 * bias * 2^24 / zmax is the hardware's offset there (x1 for Z24, x256 for
 * Z16) and smaller nearer the eye. SCALE_FACTOR multiplies the slope per
 * guest pixel, the host's is per host pixel: times the render scale. */
void nv2a_depth_bias(const struct nv2a_pb_vsh *v, uint32_t prim, uint32_t surface_format,
                     unsigned scale, float *bias, float *slope);

/* The W variant's fragment constants (the generated shader's WDepth):
 * w0 = (bias, factor * render scale, clip min, clip max), the bias and
 * factor 0 unless polygon offset applies; w1 = (1 / zmax, 1 to cull outside
 * the clip range or 0 to clamp to it (SET_ZMIN_MAX_CONTROL ZCLAMP_EN), 0,
 * 0). The clip range is [0, zmax] until the title sets one; a title that
 * sets only one end keeps the other's default. */
struct nv2a_wdepth_consts {
    float w0[4];
    float w1[4];
};

void nv2a_wdepth_consts_fill(const struct nv2a_pb_vsh *v, uint32_t prim,
                             uint32_t surface_format, unsigned scale,
                             struct nv2a_wdepth_consts *o);

/* ------------------------------------------------------------------------ */
/* Visibility-test reports (GET_REPORT)                                      */
/* ------------------------------------------------------------------------ */

/* A report's 16 bytes at guest va: timestamp (two words), count, status.
 * The count is stored before the status, with a fence between, so a title
 * polling the status from another core never reads a stale count. */
/* Every visibility result the guest gets passes here first:
 * a netplay session whose players draw at different render scales
 * replaces the local GPU's count (src/enhance/net_occ.c), and occ_log
 * records it. NULL outside those: the count as the backend measured it.
 * Called from the walker (the CPU backend's GET_REPORT, a forced result)
 * and from the GPU backends' settle and poll, on the walker or the ack
 * thread; set before the first pushbuffer method and not changed after. */
extern uint32_t (*volatile nv2a_report_hook)(uint32_t va, uint32_t count);
void nv2a_report_write(uint8_t *mem, uint32_t va, uint32_t count);

/* A fixed result for every report, written at GET_REPORT time on the
 * walker, as RECOMP_ZPASS_FIXED does, with no query on the GPU: both
 * peers of a mixed-scale session see it at the same point of the
 * stream, and the higher-scale peer no longer waits for its own GPU.
 * Set before the first pushbuffer method. nv2a_report_forced: 1 with the
 * value in *v while on. */
void nv2a_report_force(int on, uint32_t value);
int nv2a_report_forced(uint32_t *v);

/* Mark a report pending: status 0xFFFFFFFF, which GetVisibilityTestResult
 * reads as D3DERR_TESTINCOMPLETE. */
void nv2a_report_set_pending(uint8_t *mem, uint32_t va);

/* API-independent bookkeeping for occlusion queries.
 *
 * Each stretch with SET_ZPASS_PIXEL_COUNT_ENABLE on is one query (begun at
 * enable, or at a clear while enabled; ended at disable or the report), and
 * a report sums the stretches since the last clear. Reports go on a pending
 * list and are polled; one still pending after NV2A_OCC_LATE_US, or with
 * more than NV2A_OCC_SEG stretches, completes as visible (NV2A_OCC_VISIBLE).
 * A GET_REPORT naming a va that still has one pending supersedes it: the old
 * queries go back unread, and nothing is written for the old test. The
 * backend supplies the queries through nv2a_occ_ops; handles are opaque.
 *
 * Settled before the title can read (nv2a_occ_settle): a report still pending
 * there is written complete with the last completed count for its address,
 * else a lone test's slot beside, else the count the same ordinal got in
 * the frame before (both below), or NV2A_OCC_VISIBLE when the address has
 * none younger than NV2A_OCC_LATE_US and the fallbacks have nothing. The
 * executor has the backend settle (its on_poll) at the end of each walk,
 * before GET is stored, and before a semaphore release that follows a
 * GET_REPORT; the backend settles again at the flip
 * (nv2a_occ_flip). On the console the GPU writes a test's count ahead of
 * anything later in the stream, so the title never reads one incomplete;
 * BLiNX 2's LOAD GAME screen reads its two tests 4-12 ms after their
 * GET_REPORT, in the same frame, and skips its characters on an incomplete
 * one. A host GPU slower than that lost them on every late frame.
 * The title can read once the walker hands back GET or a semaphore it waits
 * on, so those are the last points before a read; the flip alone is too
 * late. Before settling, the tracker waits for the results, up to settle_us
 * a frame in all (NV2A_OCC_SETTLE_US; 0: no wait), so a host that keeps up
 * gives exact counts and one far behind pays at most that per frame. 8 ms,
 * as Metal's stage1 results often land 2-8 ms after the walk and D3D11's
 * within 2 ms; the wait ends when they do. The wait goes through the
 * backend's wait op on the oldest pending report's last query, and polls
 * once it returns: D3D11 reads a fence's value in a loop, Metal blocks on
 * a command buffer's completed handler. It used to poll every pending
 * query in a loop: on BLiNX 1's stage 1-3 at 2x on the Deck that was 65k
 * flushing GetData calls a flip (20k at 1x), and 38% of the walker's
 * samples on Metal. D3D11 does not block: a walker asleep in
 * the wait made the rest of the frame ~9 ms slower on the Deck. The
 * results, and so what the title reads, are the same;
 * RECOMP_DEBUG=occ_settle_spin brings the loop back for an A/B, and a
 * backend with no wait op polls. The address's last
 * count is what a lagging GPU can give: at most one frame stale when the
 * title reuses one address a frame. A settled report keeps its queries on retired[]; when the
 * late result comes in it updates the address's last count and amends the
 * report: the true count replaces the settled one, but only while the slot
 * still holds what the settle wrote (status 0, the same count) and no later
 * GET_REPORT has named the address. A slot the title has reset for its next
 * test stays reset. Burnout 3 needs the amend: it rotates its sun
 * test over ten report slots and reads each one frames after its GET_REPORT,
 * as the console allows, so with no amend it read the settle's value, and at
 * the start of every sun shot (no count for those slots within
 * NV2A_OCC_LATE_US) that was NV2A_OCC_VISIBLE, hundreds of times the sun's
 * true count: the lens-flare rings drew at full strength. A slot with no
 * count of its own within NV2A_OCC_LATE_US settles to the youngest count of
 * a slot beside it (within NV2A_OCC_NEAR) before falling back to visible, so
 * a read that comes before the amend sees the previous flip's sun, not
 * NV2A_OCC_VISIBLE. B3 reads some slots before the late result lands, so
 * the amend alone still left 148 flare frames in the delayed A/B where the
 * borrow brings it to 3 (one with no delay): the borrow carries most of the
 * fix. It applies only to one test rotating: when another report within
 * NV2A_OCC_NEAR is pending in the same settle or was issued in the same
 * flip, the slots hold different objects at once (JSRF's lights, SSX 3's
 * flares), a neighbour's count says nothing about this one.
 * After the neighbours, a crowded report with no count of its own takes
 * the count the same ordinal got in the frame before, or the one before
 * that (byord[]: the k-th GET_REPORT of a flip, its result in within
 * NV2A_OCC_LATE_US and no more than two flips back): a title that tests
 * the same objects in the same order every frame and takes a fresh slot
 * for each test gets each object's own last count. Quantum
 * Redshift does: a dozen to forty tests a frame from a slot
 * allocator that comes back to an address seconds later, its flares and
 * specular points scaled by the counts, and read in the frame of the test.
 * At render scale 3 on the Deck the results land 9-10 ms after the report,
 * past the settle budget, so every test of the frame settled, each one
 * visible with no history at its address: every flare at full strength,
 * a flash on each late frame, worse with the scene AO pass's GPU time and
 * still there with it off. With the ordinal's count the flare keeps the
 * frame before's brightness for the frame, and the amend corrects the slot
 * when the result lands. Two flips is the bound because QRS's results land
 * 9-10 ms after the report, in before the next settle; further back the
 * index names another object, or another screen's zeros. The ordinal is a
 * guess, as the neighbour's is: an object that leaves the list shifts the
 * ones after it by one for a frame.
 * One window is accepted: a title that reset the slot for frame N+1 before
 * frame N's report settles reads frame N's count where the console would
 * read incomplete; the next GET_REPORT makes it pending again.
 *
 * Everything here runs on the NV2A ack thread; the title's reads see a
 * report through nv2a_report_write()'s release store. */
#define NV2A_OCC_SEG      8         /* stretches per report */
#define NV2A_OCC_PENDING  128
#define NV2A_OCC_VISIBLE  0x10000u
#define NV2A_OCC_LATE_US  250000u
#define NV2A_OCC_LAST     64        /* report addresses with a last count */
#define NV2A_OCC_AGES     8         /* result-age histogram buckets */
#define NV2A_OCC_SETTLE_US 8000u    /* settle wait budget a frame, default */
/* The budget a backend starts from when RECOMP_DEBUG=occ_settle_us is unset.
 * Android waits not at all: on the phone's Mali the
 * 8 ms went whole into every heavy flip (BLiNX 1's snow stage 25.7 -> 29.9
 * flips/s without it), and the trade is a late test reading its address's
 * last count, so a flare reacts about a frame late. Desktop hosts keep the
 * full budget; golden runs, and deterministic runs meant to be exact, name
 * theirs (occ_settle_us), since deterministic mode alone does not set one:
 * an Android deterministic run without it answers by timing, and its GLES
 * backend fences tests at the pass end (gles_occ_fence) as a player's does. */
#if defined(__ANDROID__)
#define NV2A_OCC_SETTLE_US_HOST 0u
#else
#define NV2A_OCC_SETTLE_US_HOST NV2A_OCC_SETTLE_US
#endif
/* Above 1x the default budget grows with render.scale, to at most
 * NV2A_OCC_SETTLE_US_MAX (nv2a_occ_settle_for_scale). The host draws n*n
 * samples per guest pixel, so its results land later: BLiNX 1 at 6x on an
 * RTX-class PC spent the 8 ms on the first few walk ends of a frame
 * (results ~2 ms behind each), and every later test of the frame settled
 * by guess, 2-14 ms old. About one guess in nine was wrong when its result
 * came in, and a wrong "visible" drew an object its test had culled for
 * that frame: the huge translucent planes and white bands at 4-2 and on
 * the ice stages (occ_fixed=visible draws them every frame). With
 * 32 ms nothing settled by guess there, and the flip rate held. One frame
 * of a 30 fps title is the cap: a host further behind than that is
 * GPU-bound, and waiting longer would only stop the walker. 1x keeps
 * 8 ms, and Android 0 at any scale. */
#define NV2A_OCC_SETTLE_US_MAX 32000u
#define NV2A_OCC_EXACT_US 2000000u /* one exact settle's bound (2 s) */
/* Under det_pace=net (a netplay session): a guess ends the session as a
 * desync, and a first-run shader compile can stall the GPU past 2 s, so
 * the bound is a lost GPU's, not a slow one's. */
#define NV2A_OCC_NET_EXACT_US 15000000u
#define NV2A_OCC_NEAR     0x100u    /* "beside": report slots this close */
#define NV2A_OCC_ORDS     128       /* reports a flip with a count by ordinal */

struct nv2a_occ_ops {
    void *(*get)(void *ctx);                        /* NULL if none */
    void  (*put)(void *ctx, void *q);               /* back to the pool */
    void  (*begin)(void *ctx, void *q);
    void  (*end)(void *ctx, void *q);
    /* 1 and *count when q's result is in; flush: may push the GPU. */
    int   (*result)(void *ctx, void *q, int flush, uint64_t *count);
    uint64_t (*now_us)(void *ctx);
    void *ctx;
    /* Optional: wait until q's result is in or us passes, on what the GPU
     * signals (a fence, a command buffer's completion), not by polling q.
     * 1 when q's work is done on the GPU, 0 on a timeout, -1 when the
     * backend cannot wait (no fence: the settle then polls, as with no wait
     * at all, and does not count it as a wait). */
    int   (*wait)(void *ctx, void *q, uint64_t us);
};

struct nv2a_occ_report {
    uint32_t va;
    int      n, overflow;
    uint64_t t0;
    uint64_t flip;                      /* o->flips at GET_REPORT */
    unsigned ord;                       /* its place among the flip's reports */
    /* Retired: the count the settle wrote, and whether a late result may
     * still amend the report (no GET_REPORT at va since). */
    uint32_t settled;
    int      amend;
    void    *q[NV2A_OCC_SEG];
    unsigned qn[NV2A_OCC_SEG];          /* each query's target scale (seg_n) */
};

/* The last completed count at a report address, guest size (after the
 * render-scale division), and the push time and flip of the report it came
 * from, so a late result never replaces a newer one. */
struct nv2a_occ_last {
    uint32_t va, count;
    uint64_t t0, flip;
};

/* The last completed count of the k-th report of a flip, and the push time
 * and flip of the report it came from (see byord[] above). */
struct nv2a_occ_ord {
    uint32_t count;
    uint64_t t0, flip;
    int      have;
};

struct nv2a_occ {
    const struct nv2a_occ_ops *ops;
    uint8_t *mem;                       /* guest memory base */
    void    *seg[NV2A_OCC_SEG];         /* since the last clear */
    int      nseg, open, en, ovf;
    /* nv2a_occ_pause closed the open stretch; resume reopens it. */
    int      paused;
    struct nv2a_occ_report pend[NV2A_OCC_PENDING];
    int      npend;
    /* Settled, their queries still out: a result updates last[] and amends
     * the report (see above). The oldest is dropped unread when full. */
    struct nv2a_occ_report retired[NV2A_OCC_PENDING];
    int      nret;
    struct nv2a_occ_last last[NV2A_OCC_LAST];
    int      nlast, last_next;          /* filled, next to replace when full */
    struct nv2a_occ_ord byord[NV2A_OCC_ORDS];
    /* The flip the next report's ordinal counts in, and the ordinal. */
    uint64_t ord_flip;
    unsigned ord_next;
    /* For the flip log: reports, completed visible (count != 0, fallbacks
     * and settles included), late fallbacks, superseded, and microseconds
     * waited in sync mode. */
    uint64_t reports, vis, late, super, sync_us;
    /* Settled (stale: with the address's last count; ordinal: with the
     * count its ordinal got in an earlier flip; beside: with the youngest
     * count of a slot beside it; first: no count yet, visible), retired
     * results dropped unread, and microseconds waited before settling
     * (settle_us), in all and in the current frame. */
    uint64_t settled, stale, first, ret_drop, settle_wait_us, frame_wait_us;
    /* Settled reports a late result amended. */
    uint64_t amended, beside, ordinal;
    /* Settle waits through ops->wait, and the polls the settle made after
     * its first (one a wake with the wait op, one a loop turn without). */
    uint64_t waits, settle_polls;
    /* nv2a_occ_pause calls that closed an open stretch. */
    uint64_t pauses;
    /* nv2a_occ_flip calls, and the age (GET_REPORT to the poll that found
     * it) of every result taken: <1, <2, <4, <8, <16, <33, <66, >=66 ms. */
    uint64_t flips, age[NV2A_OCC_AGES];
    /* Render scale of the targets counted (0 or 1 = guest size): a count
     * is samples, N*N of them per guest pixel, so it is divided back. */
    unsigned scale;
    /* The scale of the target being drawn when the backend has named one
     * (nv2a_occ_target_scale; 0: scale), and each open query's: a target
     * too large for the GPU at render.scale is made at a lower one
     * (nv2a_host_size), and its samples are divided by its own N*N. */
    unsigned target;
    unsigned seg_n[NV2A_OCC_SEG];
    /* Test hook: a result is not taken before it is delay_us old. The
     * settles of one frame wait up to settle_us in all for results (0: no
     * wait; NV2A_OCC_SETTLE_US from nv2a_occ_init). */
    uint64_t delay_us, settle_us;
    /* nv2a_occ_set_settle_auto's base, and 1 while settle_us follows the
     * scale. */
    uint64_t settle_base;
    int      settle_auto;
    /* RECOMP_DEBUG=occ_settle_spin: poll in a loop even with a wait op. */
    int      spin;
    /* Results are visible or not, never a count: a backend whose queries
     * answer any-samples-passed, or RECOMP_DEBUG=occ_bool on one that
     * counts (what such a backend would hand the title). */
    int      boolean;
    /* The deterministic mode (nv2a_occ_set_exact): a settle waits for every
     * pending result, with no frame budget and no fallback count, and
     * nothing is given up as late. Which of the settle's guesses a report
     * got, and when a late result amended it, depended on how far behind
     * the host GPU was: two runs of one record on one PC parted on it.
     * NV2A_OCC_EXACT_US bounds one settle against a lost GPU. */
    int      exact;
    uint32_t exact_us;          /* that bound: NV2A_OCC_EXACT_US, or _NET_ (set_pace) */
    /* RECOMP_TRACE=zpass: print the first 64 settles and, in the summary,
     * the age histogram. */
    int      trace;
    unsigned trace_n;
};

/* Microseconds every tracker has waited in its settles (settle_wait_us, all
 * of them), for the [PB-PERF] line: the walker reads it either side of the
 * settles it asks for and reports the difference as settle, not decode.
 * Ack thread only, as the settles. */
extern uint64_t nv2a_occ_wait_us;
/* Exact settles (the deterministic mode) that gave up after
 * NV2A_OCC_EXACT_US and guessed: a guess may differ between two hosts, so
 * a netplay session counts a new one as a desync (coop-p1-lockstep D8).
 * Any thread reads it with an atomic load. */
extern volatile uint32_t nv2a_occ_guesses;

void nv2a_occ_init(struct nv2a_occ *o, const struct nv2a_occ_ops *ops,
                   uint8_t *mem);
void nv2a_occ_zpass(struct nv2a_occ *o, int enable);
void nv2a_occ_zpass_clear(struct nv2a_occ *o);
/* Host draws of the backend's own (enhancement passes) between pause and
 * resume are kept out of the title's visibility test: pause ends the open
 * stretch, resume begins a new one if ZPASS is still on. A query counts
 * every sample of the context while it is open, NULL depth target or not,
 * so a fullscreen pass inside a test reads as the tested object being in
 * full view (BLiNX 1's lamp flares through walls with AO on). */
void nv2a_occ_pause(struct nv2a_occ *o);
void nv2a_occ_resume(struct nv2a_occ *o);
/* GET_REPORT at va; sync waits (up to NV2A_OCC_LATE_US) for the result. */
void nv2a_occ_report(struct nv2a_occ *o, uint32_t va, int sync);
void nv2a_occ_poll(struct nv2a_occ *o, int flush);
/* Take every result that is in (with a flush), wait for the rest while the
 * frame's settle_us lasts, then settle each report still pending (see
 * above). After it nothing is pending. With nothing pending it only polls
 * retired[], without a flush. The backends call it from on_poll. */
void nv2a_occ_settle(struct nv2a_occ *o);
/* The same at the flip, once the frame is submitted; counts the flip and
 * starts the next frame's wait budget. */
void nv2a_occ_flip(struct nv2a_occ *o);
/* nv2a_occ_init takes the scale from nv2a_host_opts(); this overrides it.
 * Retired reports are dropped unread: a result counted at the old scale and
 * divided at the new one would be off by the square of the ratio. Call
 * nv2a_occ_settle first, so nothing pending is read at the new scale either. */
void nv2a_occ_set_scale(struct nv2a_occ *o, unsigned scale);
/* The scale of the target the next draws go to (its rt->n). Another than
 * the open query's ends that query and begins one for it, so no query
 * counts samples of two scales. */
void nv2a_occ_target_scale(struct nv2a_occ *o, unsigned n);
/* A test is counting and has a stretch left for an nv2a_occ_resume after
 * an nv2a_occ_pause (occ_grid's stencil writers, nv2a_occ_grid_batch). */
int nv2a_occ_can_pause(const struct nv2a_occ *o);
void nv2a_occ_set_delay(struct nv2a_occ *o, uint64_t us);
void nv2a_occ_set_settle(struct nv2a_occ *o, uint64_t us);
/* The default budget at a render scale: base (NV2A_OCC_SETTLE_US_HOST) at
 * 1x, base * scale above, capped at NV2A_OCC_SETTLE_US_MAX (or base, if
 * larger); 0 stays 0. A scale of 0 (unset, guest size) counts as 1x. */
uint64_t nv2a_occ_settle_for_scale(uint64_t base, unsigned scale);
/* occ_settle_us unset: the budget is nv2a_occ_settle_for_scale(base,
 * scale), and follows nv2a_occ_set_scale. nv2a_occ_set_settle ends that. */
void nv2a_occ_set_settle_auto(struct nv2a_occ *o, uint64_t base);
void nv2a_occ_set_trace(struct nv2a_occ *o, int on);
void nv2a_occ_set_spin(struct nv2a_occ *o, int on);
void nv2a_occ_set_boolean(struct nv2a_occ *o, int on);
void nv2a_occ_set_exact(struct nv2a_occ *o, int on);
/* RECOMP_DEBUG=det_pace's value (NULL: unset): "net" lengthens the exact
 * settle's bound to NV2A_OCC_NET_EXACT_US. */
void nv2a_occ_set_pace(struct nv2a_occ *o, const char *det_pace);
/* Whether visibility results go to the title as visible/hidden only, from
 * RECOMP_DEBUG=occ_bool (`value`, NULL when unset) and the deterministic
 * mode (`det`). Unset follows the mode: Metal and D3D11 count the samples
 * of an edge one apart now and then, so exact counts would part two
 * lockstep hosts (the co-op decision of 2026-12-24). `=0` or
 * `=off` keeps the counts, any other value forces visible/hidden. */
int nv2a_occ_boolean_pick(const char *value, int det);
/* The running totals under `tag` ("[D3D11]"), and with trace the age
 * histogram: what a run states of its GPU latency. */
void nv2a_occ_summary(const struct nv2a_occ *o, const char *tag);
/* A summed sample count at `scale` as the guest-size count: / scale^2,
 * rounded, a non-zero count staying >= 1 (visible never turns hidden),
 * saturated to 32 bits. */
uint32_t nv2a_occ_scale_count(uint64_t samples, unsigned scale);

/* ---- Host options: enhancements the backends and the presenter honour ----
 *
 * Filled once by the opt-in enhancements layer (src/enhance, xbox_enhance_init)
 * before the guest starts. All zero is stock: guest-size targets, nearest
 * letterbox, windowed. Without the layer nothing sets them. After init the
 * struct is written only on the walker thread, by nv2a_host_opts_apply() at a
 * flip: the backends read it in many places, and a change between a target's
 * size and its scale mid-frame would be a torn frame. */
enum nv2a_present_filter {
    NV2A_PRESENT_NEAREST = 0,   /* stock: letterbox, nearest */
    NV2A_PRESENT_LINEAR,        /* letterbox, bilinear */
    NV2A_PRESENT_INTEGER        /* largest whole multiple that fits, centred */
};

/* present.surface, resolved (never "auto"). Read when the window is made,
 * so it has no NV2A_OPT_* bit: the menu cannot change it. */
enum nv2a_present_surface {
    NV2A_PRESENT_SURFACE_WINDOW = 0,    /* stock: the swap chain follows the window */
    NV2A_PRESENT_SURFACE_INTERNAL       /* swap chain = the frame; the compositor scales */
};

struct nv2a_host_opts {
    unsigned render_scale;      /* 0 or 1 = guest size; 2 up to nv2a_host_scale_max */
    unsigned aniso;             /* 0 = stock; 2..16: anisotropic filtering
                                 * on mipmapped textures */
    int      present_filter;    /* enum nv2a_present_filter */
    int      fullscreen;        /* borderless desktop fullscreen at start */
    unsigned pack_off;          /* NV2A_PACK_OFF_* bits: 0 = every kind on */
    int      present_surface;   /* enum nv2a_present_surface */
    /* display.aspect as a ratio, 0:0 = stock (4:3, no padding): 4:3-shaped
     * and square targets get hor+ padding (nv2a_host_pad). */
    unsigned aspect_w, aspect_h;
    int      movie_mode;        /* enum nv2a_movie_mode: display.movie */
    unsigned overscan;          /* display.overscan: guest px cropped from each
                                 * side edge at present, 0 = stock (nv2a_present_crop) */
    int      snap_2d;           /* render.snap_2d: above scale 1, 2D batches sample
                                 * on the guest grid (nv2a_snap_flat2d); 0 = off */
    int      detile;            /* textures.detile: stages bound to a pack entry
                                 * marked XRTP_FLAG_DETILE_HEX sample hex-tiled
                                 * (nv2a_hex_tile.h); 0 = off */
};

/* pack_off bits: the whole pack, or one kind of entry (nv2a_tex_pack.h). */
#define NV2A_PACK_OFF_ALL   0x1u
#define NV2A_PACK_OFF_FONT  0x2u
#define NV2A_PACK_OFF_TEXT  0x4u
#define NV2A_PACK_OFF_ART   0x8u
#define NV2A_PACK_OFF_WORLD 0x10u

/* Field masks for nv2a_host_opts_request / _apply. ANISO, MOVIE and
 * OVERSCAN need nothing from a backend at the flip: the samplers are keyed
 * on the aniso value, the movie placement is read at each movie draw and the
 * crop at each present, so the stored value is the whole change. SNAP2D
 * is read at each draw (nv2a_snap_flat2d) the same way, and DETILE at each
 * draw's stage setup (the texture cache keeps the pack's mark either way). */
#define NV2A_OPT_SCALE      0x1u
#define NV2A_OPT_FILTER     0x2u
#define NV2A_OPT_FULLSCREEN 0x4u
#define NV2A_OPT_PACK       0x8u
#define NV2A_OPT_ANISO      0x10u
#define NV2A_OPT_MOVIE      0x20u
#define NV2A_OPT_OVERSCAN   0x40u
#define NV2A_OPT_SNAP2D     0x80u
#define NV2A_OPT_DETILE     0x100u
/* nv2a_host_pack_request's: the pack file itself, loaded at the flip. */
#define NV2A_OPT_PACK_FILE  0x200u
/* display.overscan's range (enhance.c clamps the key to it): 10% of a
 * 640-wide frame a side, past any TV's overscan. */
#define NV2A_OVERSCAN_MAX   64u

void nv2a_host_opts_set(const struct nv2a_host_opts *o);
const struct nv2a_host_opts *nv2a_host_opts(void);
/* Queue a change of the fields in `mask` (any thread); the backend applies it
 * at its next flip. A second request before that flip merges into the first,
 * the later value winning per field. */
void nv2a_host_opts_request(const struct nv2a_host_opts *o, unsigned mask);
/* At the flip, on the walker thread: apply the pending request. Returns the
 * mask of fields whose value changed (0 when nothing was pending, which costs
 * one atomic load). A PACK change also sets the pack's enable mask and bumps
 * nv2a_tex_pack_gen(), so every backend's texture cache re-uploads. Values
 * are taken as xbox_enhance_init takes them: aniso below 2 is off and above
 * 16 is 16, overscan above NV2A_OVERSCAN_MAX is that, and a movie mode out
 * of range or a non-zero overscan with a wide display.aspect is refused
 * with one line (the latter's 4:3 edges are inside the padded frame). */
unsigned nv2a_host_opts_apply(void);
/* Load the pack at `path` (resolved: absolute, or as the caller's working
 * directory has it) at the next flip, or drop the loaded one for NULL or
 * "" (any thread; the menu's pack picker). The walker swaps it in
 * nv2a_host_opts_apply, which returns NV2A_OPT_PACK_FILE, logs one
 * "[ENHANCE] textures.pack live: ..." line and bumps nv2a_tex_pack_gen().
 * The pack_off bits carry over: they are the player's, not the file's. */
void nv2a_host_pack_request(const char *path);
/* How many such loads have been applied, and the last one's outcome into
 * out ("none", "<n> entries" or the refusal's reason). */
unsigned nv2a_host_pack_status(char *out, size_t n);
/* Bumped by every apply that changed a field, after the fields are stored:
 * a reader on another thread (the SDL presenter) that sees a new gen with
 * acquire sees the new values. */
uint32_t nv2a_host_opts_gen(void);
/* render_scale as a factor: 1 when unset. */
unsigned nv2a_host_render_scale(void);
/* The scale a draw goes at: its target's (rt_n, set by nv2a_host_size),
 * or render.scale with no target. Consumers of the scale (depth bias,
 * occlusion counts, the 2D snap, tex-mag) take this, not render.scale, so
 * a target lowered on its own keeps one scale with its buffers. */
static inline unsigned nv2a_host_draw_scale(unsigned rt_n)
{
    return rt_n ? rt_n : nv2a_host_render_scale();
}

/* render.scale has no fixed top: the one real limit is the
 * GPU's largest texture side, past which a host target cannot be made.
 * A backend sets it where it makes its device (D3D11 16384 at feature
 * level 11_0, 8192 below; Metal 16384; GLES GL_MAX_TEXTURE_SIZE), before
 * its first frame; until then NV2A_HOST_MAX_DIM_DEFAULT stands in.
 * nv2a_host_opts_set, nv2a_host_opts_apply, nv2a_host_set_max_dim and
 * nv2a_host_scale_frame lower render_scale to nv2a_host_scale_max with one
 * [ENHANCE] line naming the asked and the used value, so the frame and its
 * buffers keep one scale; a larger target (a widened square, a surface past
 * the display mode) still falls back to a lower factor of its own in
 * nv2a_host_size. Once a flip has run, such a refit goes through the
 * request queue: the backends see NV2A_OPT_SCALE at the next flip and drop
 * every target, as for the menu. */
#define NV2A_HOST_MAX_DIM_DEFAULT 16384u
/* Not a cap a player meets (the device's is far lower): the largest value
 * enhance.c takes from the config, so every size in guest pixels times the
 * scale stays well inside 32 bits. */
#define NV2A_HOST_SCALE_LIMIT     65535u
void nv2a_host_set_max_dim(uint32_t max_dim);
uint32_t nv2a_host_max_dim(void);
/* The scale's second bound on a GPU that shares the system's memory (a
 * phone): host bytes the frame-sized targets may take, 0 (the default, and
 * every desktop backend) for none. A title keeps a few targets the frame's
 * size, each with its host image, and the scale squares their area: at 14
 * Auto Modellista's 21:9 frame is 15680x6720, about 2 GB of targets, and a
 * 6 GB phone raised the system's low-memory warning. The GLES
 * backend on Android sets it; it refits the scale as set_max_dim does. */
void nv2a_host_set_mem_budget(uint64_t bytes);
uint64_t nv2a_host_mem_budget(void);
/* What one pixel of the frame costs at host size, for the budget: three
 * RGBA8 colour targets (the front, the back and an effect copy), a D32F_S8
 * depth buffer, and the Android presenter's three RGBA8 window images
 * (s_wimg), 3 * 4 + 8 + 3 * 4. An estimate of the common case,
 * not a count: a title with more targets overruns it, and target_fail
 * says so. */
#define NV2A_HOST_FRAME_BYTES_PER_PX 32u
/* The largest N in 1..scale whose w*N x h*N frame (times the own view's
 * band) costs at most budget bytes at NV2A_HOST_FRAME_BYTES_PER_PX; scale
 * itself (at least 1) with no budget or no size, 1 when even 1x is past
 * it. */
unsigned nv2a_host_scale_fit_mem(unsigned scale, uint32_t w, uint32_t h, uint64_t budget);
/* The budget for a GPU in the system's memory of ram_bytes: an eighth.
 * On the Moto (5.5 GB) that is about 720 MB, render.scale 6 for AM's 21:9
 * frame (about 620 MB of host images), where 14 (3.4 GB) raised the
 * system's low-memory warning. */
static inline uint64_t nv2a_host_mem_budget_for_ram(uint64_t ram_bytes)
{
    return ram_bytes / 8u;
}
/* The largest render scale whose frame fits the device: the largest
 * display mode set so far (never below 640x480) with its hor+ padding
 * (display.aspect), 854x480 at 16:9, so 19 at 16384 (25 at 4:3; 12 once a
 * title sets 1280x720), and within the memory budget when one is set. The
 * menu's Render scale slider ends there. */
unsigned nv2a_host_scale_max(void);
/* At each flip (nv2a_pb_exec present_pick), the display mode's frame size
 * (xbox_GetDisplayMode; 0 when unknown, which changes nothing). A larger
 * mode than any before lowers the top, and the scale in use is fitted
 * again through the request queue. The fit frame only grows, so the scale
 * never swings back and forth with a title's modes. */
void nv2a_host_scale_frame(uint32_t w, uint32_t h);
/* A backend's target, depth buffer or depth-only surface of hw x hh host
 * pixels at factor n that the device would not make: one [ENHANCE] line per
 * factor (n > 1; at 1 the backend's own log stands), since past the
 * texture limit the scale's other bound is video memory. */
void nv2a_host_target_fail(const char *what, uint32_t hw, uint32_t hh, unsigned n);
/* render_scale as last asked (nv2a_host_opts_set, an apply), before the
 * device fit: what a caller that sets the options again hands back, so a
 * later device limit fits the player's value, not an earlier fit. */
unsigned nv2a_host_render_scale_asked(void);
/* Whether a flip has run, after which targets may exist at the scale in
 * use (a later change drops them, and Metal and GLES write them back). */
int nv2a_host_scale_live(void);
/* While on, a render.scale request from any path (the menu, a config
 * reload, opts_at) is refused with a line: a netplay session fixes the
 * scale at its handshake. The device refit still runs. */
void nv2a_host_scale_lock(int on);

/* present.vsync: whether a present waits for the display. Each
 * presenter has its own stock answer, which it still works out from
 * RECOMP_PRESENT_VSYNC as before: the SDL renderer and the CAMetalLayer
 * wait, gpu_present.c waits, the D3D11 backend does not (the guest's vblank
 * clock paces it). STOCK keeps that answer; ON and OFF replace it on every
 * path. Outside nv2a_host_opts because it is read at each present on the
 * presenter's own thread (the SDL main loop, the D3D11 ack thread), never
 * at the walker's flip, and a change needs no target rebuilt. Indexes match
 * the key's choices (enhance.c). Without the enhancements layer it stays
 * STOCK. */
enum nv2a_vsync {
    NV2A_VSYNC_STOCK = 0,
    NV2A_VSYNC_ON,
    NV2A_VSYNC_OFF
};
/* Any thread; a presenter takes it at its next present. A value out of
 * range is STOCK. */
void nv2a_host_vsync_set(int mode);
int nv2a_host_vsync_mode(void);
/* The answer for a presenter whose stock answer is `stock` (0 or 1). */
int nv2a_host_vsync(int stock);
/* A presenter's stock answer from RECOMP_PRESENT_VSYNC's raw value `v`, the
 * env tier of present.vsync: unset or "stock" is `dflt`, "on" 1, "off" 0,
 * and any other value the older rule (on unless empty or starting with 0).
 * The words must not read as the older rule's "on": RECOMP_PRESENT_VSYNC=
 * stock would then turn the D3D11 backend's stock off into on. */
int nv2a_host_vsync_stock(const char *v, int dflt);

/* The stages of a draw that a later stage reads as its input
 * (OTHER_STAGE_INPUT): BUMPENVMAP(_LUMINANCE)'s offsets, the dot-product
 * family's normal and DEPENDENT_AR/GB's coordinates (every mode from 8 on),
 * and stage 3's under a DOT_RFLCT_DIFF stage 2 (nv2a_ps_stage_key); as bits
 * 1 << n. 0 for a draw without register combiners, whose basic shader
 * samples every stage as plain 2D. combiner is v->rc_set && (v->rc_ctl &
 * 0xFF). */
unsigned nv2a_bump_sources(const struct nv2a_stage st[4], int combiner,
                           uint32_t other_stage_input);
/* render.aniso's max anisotropy for stage t's sampler, 0 = off: only a
 * mipmapped texture that filters on minification (min_linear), is not a cube
 * map and is not a bump source (bump_source: its bit in nv2a_bump_sources).
 * Textures without mips are render targets read back (bloom, blur), linear-format movie
 * frames and lookup tables, screen-aligned or data, which shimmer under it. A
 * bump source's texels are offsets, not colour: at stock its mips average a
 * ripple map to ~0 at a distance, so a far sea is calm; anisotropic filtering
 * keeps the sharp ripple at grazing angles and scatters the dependent lookups
 * into noise (BLiNX 2's stage 1 sea). Both GPU backends key their samplers
 * on the result. */
/* The hash a stage's texture is known by: the upload's change check, the
 * pack's key and the dump's file name. A P8 texture's folds its palette in:
 * the same indices under another palette are other texels. */
uint64_t nv2a_stage_hash(const uint8_t *mem, const struct nv2a_stage *t, uint32_t bytes);
/* The two halves of a P8 texture's nv2a_stage_hash: the index plane's hash
 * over nv2a_tex_extent's bytes (a recolour entry's key, the first term of
 * the stage hash) and the palette's; the stage hash is
 * plane ^ palette * 31. A 2D stage only: a cube map is never recoloured. */
uint64_t nv2a_stage_plane_hash(const uint8_t *mem, const struct nv2a_stage *t);
uint64_t nv2a_stage_palette_hash(const uint8_t *mem, const struct nv2a_stage *t);
/* The hash of level 0 alone, as nv2a_stage_hash takes it (a P8 texture's
 * palette folded in): the key a pack built from the game's files has for
 * a texture whose load rebuilt its small levels, and the dump sidecar's
 * `top_hash`. 0 when it would add nothing: a one-level upload (its full
 * hash is this one), a cube map, a linear texture. */
uint64_t nv2a_stage_top_hash(const uint8_t *mem, const struct nv2a_stage *t);
struct nv2a_tex_pack_entry;
/* The pack entry for a 2D stage whose full hash is `hash`: the exact entry
 * first (the one a dump of this very palette built), then, for a P8 texture
 * and a pack holding recolour entries, the recolour entry of its index
 * plane, then the entry keyed by level 0 alone (nv2a_stage_top_hash; off
 * under RECOMP_DEBUG=tex_pack_exact), counted by nv2a_tex_pack_top_hits.
 * NULL when none. An exact hit computes no other hash. */
struct nv2a_tex_pack_entry *nv2a_stage_pack_find(const uint8_t *mem, const struct nv2a_stage *t,
                                                 uint64_t hash);
/* The entry's payload for stage t: the texels, or for a recolour entry the
 * texels under the palette t has bound now. NULL when it cannot be read
 * (the guest texels go up). */
const uint32_t *nv2a_stage_pack_texels(const uint8_t *mem, const struct nv2a_stage *t,
                                       struct nv2a_tex_pack_entry *e);
/* The stock transcode cache's entry for stage t (textures.stock,
 * nv2a_tex_pack_load_stock), for a backend that cannot sample the guest's
 * format: by the full hash, then by level 0's (as nv2a_stage_pack_find;
 * the level-0 hit counted by nv2a_tex_pack_stock_top_hits, off under
 * RECOMP_DEBUG=tex_pack_exact). Never a cube map, a P8 texture (the cache
 * holds no palette) or a linear one. Call it after the pack missed: the
 * pack answers first. NULL when none or none loaded. */
struct nv2a_tex_pack_entry *nv2a_stage_stock_find(const uint8_t *mem, const struct nv2a_stage *t,
                                                  uint64_t hash);

unsigned nv2a_stage_aniso(const struct nv2a_stage *t, int mip, int min_linear,
                          int bump_source);
/* Hor+ padding of a guest w x h colour target, guest pixels on each side:
 * 0 unless display.aspect is set and the target is 4:3 within 1% (the frame
 * and its half-size post buffers), then round((h * aw/ah - w) / 2): 107 for
 * 640x480 at 16:9 (an 854-wide target), 53 for 320x240. A square target
 * (screen-space reflections) is widened by the same ratio plus w/8 of
 * overscan for bumped reads, round(w * (3aw / 4ah - 1) / 2 + w / 8): 115
 * for 512x512 at 16:10, 149 at 16:9. Other shapes keep theirs. */
uint32_t nv2a_host_pad(uint32_t w, uint32_t h);
/* The ratio's share of nv2a_host_pad, without a square's overscan: what a
 * stretched pass spans (nv2a_aspect_map, nv2a_aspect_box,
 * nv2a_rt_stretch_read), so a full-width copy between the frame and a
 * square keeps lining up. Equal to nv2a_host_pad for other shapes. */
uint32_t nv2a_host_pad_ratio(uint32_t w, uint32_t h);

/* Width of the window for a guest w x h frame shown `scale` times larger:
 * the padded target's, (w + 2 nv2a_host_pad) * scale, so a 16:9 window
 * shows the pads 1:1 (854 for 640x480) instead of letterboxing them into a
 * 4:3 window. Even, since the pad is doubled; w * scale at stock. */
uint32_t nv2a_host_window_w(uint32_t w, uint32_t h, unsigned scale);

/* Hor+ placement of one batch on a padded target (display.aspect). The
 * title's 4:3 frame sits centred in the wider target; each batch is mapped
 * one of these ways (nv2a_aspect_map) and scissored to match
 * (nv2a_aspect_box). */
enum nv2a_aspect_place {
    NV2A_PLACE_CENTRE = 0,  /* 3D and 2D: columns 0..w centred, x + pad */
    NV2A_PLACE_STRETCH,     /* a full-width screen pass, or a movie under
                             * display.movie=fit: 0..w over the whole target */
    NV2A_PLACE_COVER        /* display.movie=fill: 0..w over the whole width,
                             * y scaled the same about the centre (cropped) */
};

/* display.movie (nv2a_host_opts). */
enum nv2a_movie_mode { NV2A_MOVIE_BLACK = 0, NV2A_MOVIE_FIT, NV2A_MOVIE_FILL };

/* A 2D batch whose vertices span lo_x..hi_x (surface pixels) on a w-wide
 * target covers the whole guest width: a fade, a post quad, a letterbox
 * bar, a movie frame. 2 pixels of slack each side. */
static inline int nv2a_aspect_full_width(float lo_x, float hi_x, uint32_t w)
{
    return lo_x <= 2.0f && hi_x >= (float)w - 2.0f;
}

/* Whether a guest texture under a full-width 2D batch is a picture (a
 * movie frame, a still, a menu backdrop) for nv2a_aspect_place's guest_tex.
 * One at most a quarter of the frame's width is magnified 4x or more over
 * it: a flat colour or a gradient, which is a fade (BLiNX 2 fades through
 * a 16x16 white texture, every frame of a stage), and a fade is stretched
 * like an untextured one so the pads fade too. Nor is a bump stage's
 * offset map (bump_src: the stage is in nv2a_bump_sources), whatever its
 * size: JSRF's Can boost warps its blurred square over the frame through a
 * 256 wide one. */
static inline int nv2a_aspect_picture(uint32_t tex_w, uint32_t w, int bump_src)
{
    return !bump_src && tex_w * 4u > w;
}

/* The w a program vertex is drawn at. A w of 0 (a program that never
 * divided) or +inf draws at w 1 on every path: both screen-space vertex
 * shaders (d3d8_vsh_msl.c, d3d8_vsh_hlsl.c) and the CPU rasteriser
 * (nv2a_pb_exec.c). The 2D tests read oPos.w through this so they classify
 * what is drawn. CRI Sofdec's movie quads leave w at 0: Shadow the
 * Hedgehog's Op.sfd frame is one 1024x512 texture at 0.53..640.53, every
 * w 0. Read raw, the quad was no screen layer, so it was placed as 3D and
 * centred whatever display.movie said. nv2a_aspect_screen_quad reads w
 * this way too: once a program is settled 3D the scan runs only on its
 * gate-due batches, so a frame quad at w 0 from it reaches the screen
 * quad test, and must be taken as the same quad at w 1 is. */
static inline float nv2a_aspect_draw_w(float w)
{
    return w == 0.0f || w == INFINITY ? 1.0f : w;
}

/* Whether a program vertex's oPos.w puts it on a screen layer. oPos.xy
 * are surface pixels whatever w is (w only steers perspective-correct
 * interpolation and the depth), so a batch is 2D when its vertices share
 * one w. Orthographic output has w 1; BLiNX 2 also draws parts of its
 * stage HUD (the status panel's frame, its red lamps) through the world's
 * projection at a fixed view depth, every vertex at w 2 or 3, and its
 * title movie at w 100. Those are exact whole floats. A world sprite also
 * shares one w, but a computed depth lands exactly on a whole number about
 * once in 10^4 or less below 1024 (float spacing there is 6e-5 or finer),
 * so a layer is an exact whole w from 1 to 1024. */
static inline int nv2a_aspect_layer_w(float w)
{
    return w >= 1.0f && w <= 1024.0f && w == floorf(w);
}

/* Whether a program batch counts a shadow volume into destination alpha:
 * the depth test on (not ALWAYS) with depth writes off, blending on and
 * adding into the target (destination factor ONE), and only alpha written
 * (color_keep is SET_COLOR_MASK inverted, alpha its top byte). That is no
 * screen layer whatever its w. BLiNX 1's stage shadows add each volume
 * face's alpha over the scene, then a full-width pass darkens by it; the
 * volume's caps at infinity come out of its program at w 1 and z 0, so the
 * 2D test took those batches for a layer. Centred they were scissored to
 * the 4:3 columns, stretched they were 1.2x wider than the faces beside
 * them (16:10), and the face counts stopped cancelling: the shadows broke
 * up in panes as the camera turned, at a wide aspect only. Drawn as 3D
 * (x + pad, unscissored) they meet their neighbours as at 4:3. A 2D alpha
 * mask stays a layer: one that replaces (blend off, or a destination
 * factor other than ONE), writes depth or passes every depth (ALWAYS).
 * BLiNX 1's full-frame alpha reset has the depth test off and stays one
 * too. */
static inline int nv2a_aspect_volume(int depth_test, int depth_write, uint32_t depth_func,
                                     int blend, uint32_t dfactor, uint32_t color_keep)
{
    return depth_test && !depth_write && depth_func != 0x0207u /* GL ALWAYS */
           && blend && dfactor == 1u /* GL ONE */
           && color_keep != 0xFFFFFFFFu && (color_keep & 0x00FFFFFFu) == 0x00FFFFFFu;
}

/* How a batch is placed. two_d: the batch is 2D (pass-through, or every
 * vertex at one nv2a_aspect_layer_w); full_w: nv2a_aspect_full_width;
 * guest_tex: a stage samples a guest texture (not a render target), and
 * nv2a_aspect_picture says it is one; flat_rt: a stage samples a render
 * target without pads, one neither 4:3 nor square (a 512x256 shadow or
 * blur buffer; squares are padded, nv2a_host_pad). A full-width
 * pass that samples only padded render targets, or nothing, is stretched
 * (its source is padded too, or it is a flat fade); one over an unpadded
 * target is centred, since stretching it would widen a 4:3 picture over
 * the padded frame. One over a guest texture is a movie or a still and
 * keeps its shape unless display.movie says otherwise. Everything else is
 * centred, the HUD included: it keeps its 4:3 layout. */
static inline int nv2a_aspect_place(int two_d, int full_w, int guest_tex, int flat_rt,
                                    int movie_mode)
{
    if (!two_d || !full_w)
        return NV2A_PLACE_CENTRE;
    if (!guest_tex)
        return flat_rt ? NV2A_PLACE_CENTRE : NV2A_PLACE_STRETCH;
    return movie_mode == NV2A_MOVIE_FIT ? NV2A_PLACE_STRETCH
         : movie_mode == NV2A_MOVIE_FILL ? NV2A_PLACE_COVER : NV2A_PLACE_CENTRE;
}

/* The guest_tex that nv2a_aspect_place takes: a guest picture counts only
 * when the batch samples no padded render target (padded_rt). A pass that
 * reads the padded frame is a post pass, whatever else it binds: BLiNX 1's
 * glow downsamples the padded 640x480 frame into a padded 320x240 target
 * with a 640x480 guest mask on stage 1. Centred as a "movie", it filled
 * only the small target's guest columns, its pads stayed black, and the
 * composite brightened the 4:3 centre alone, a step at the old edges. */
static inline int nv2a_aspect_place_tex(int guest_tex, int padded_rt)
{
    return guest_tex && !padded_rt;
}

/* Hor+: the placement of a 2D batch that samples a frame copy (copy_rt: a
 * padded render target a 2D-engine blit made and nothing has drawn into
 * since). Such a batch is a lens effect over the frame, not HUD art:
 * Quantum Redshift's raindrops refract the copy of the back buffer each one
 * lies over. Centred, its texture reads were the copy's guest
 * columns while the frame under it spans the pads, and every drop was
 * scissored to the 4:3 centre. Stretched, it covers the wide frame and
 * reads the whole padded copy, so a drop at guest x sits where it reads:
 * each drop is (w + 2 pad) / w wider (1.33x at 16:9) and the drops reach
 * the wings. The HUD never samples a blit copy and keeps its placement. */
static inline int nv2a_aspect_place_copy(int place, int two_d, int copy_rt)
{
    return place == NV2A_PLACE_CENTRE && two_d && copy_rt ? NV2A_PLACE_STRETCH : place;
}

/* Whether a 2D batch reads a frame copy where it lies: each of its n
 * sampled vertices (screen xy, that stage's texcoord uv) maps to guest
 * pixels by about the identity. su, sv take uv to guest texels (1 for a
 * linear texture's texel coordinates, its size for a swizzled one's
 * normalised ones). The offset uv * s - xy may drift across the batch by
 * an eighth of the batch's extent plus 2 pixels (a drop magnifies what it
 * lies over a little), and its mean stays within a sixteenth of the w x h
 * frame (a refraction shifts it a little). Quantum Redshift's raindrops do.
 * A batch that lays the copy elsewhere or at another scale
 * (a picture in picture, a mirror, a blur pass into a smaller target)
 * reads pixels the stretch would not move with it, and keeps its place.
 * 0 for no vertices. */
int nv2a_aspect_uv_tracks(const float (*xy)[2], const float (*uv)[2], uint32_t n, float su,
                          float sv, uint32_t w, uint32_t h);

/* Whether a batch's stages take nv2a_uv_snap's 2D form: the batch is 2D
 * (pass-through, or a program on one screen layer, nv2a_aspect_scan), so
 * its mapping is affine and textured 3D is left alone, and it is centred,
 * so host pixel p lies in guest pixel floor(p / n): the hor+ offset is the
 * pad, a whole number of guest pixels. A stretch or cover maps guest
 * pixels to fractional host spans, where there is no 1x point to snap to.
 * The backends pass two_d 0 for a program batch whose vertices do not
 * share one oPos.z (nv2a_aspect_gate's vary_z). */
static inline int nv2a_snap_flat2d(int two_d, int place)
{
    return two_d == 1 && place == NV2A_PLACE_CENTRE;
}

/* Whether a target drawn at render scale n gets the 2D snap at all:
 * render.snap_2d (default off) above scale 1. Off, the backends neither
 * scan for 2D batches without hor+ nor touch tex_scale.z, so every scale
 * draws as it did before the 2D form: only the movie-style unity blits
 * snap (nv2a_uv_snap with flat2d 0). The snap trades host-rate smoothing
 * of magnified 2D art for 1x-exact edges (no seams between WRAP tiles):
 * a player choice, toggled live from the menu. */
static inline int nv2a_snap_2d_on(unsigned n)
{
    return n > 1 && nv2a_host_opts()->snap_2d;
}

/* The combiner pixel shader's key, NV2A_PS_KEY_WORDS words, one builder for
 * every GPU backend (Metal, D3D11 and GLES each copied it before): the
 * combiner registers (words 0-34), nv2a_ps_stage_key's modes (35), the
 * variant bits (36), its stage inputs (37) and nv2a_ps_depth_key (38). Two
 * batches with equal keys take the same shader, and nv2a_ps_key_state turns
 * a key into the NV2ACombinerState the generators read. The variant bits:
 * 1 render scale above 1 (nv2a_snap_uv), 2 hor+ or a scale above 1
 * (tex_scale.w and tex_oy: nv2a_occ_grid_read_shift), 4
 * render.snap_2d, 8 W-buffered (the w_depth variant), 16 RECOMP_TRACE=tex_mag,
 * 32 textures.detile (nv2a_hex), 64 raw YUV stages (nv2a_csc), bits 8-23 the
 * signed channels (nv2a_ps_signed_key) and bits 24-27 the signed stages read
 * from the stock bytes, bits 28-31 occ_grid's alpha_lo scale. The
 * per-backend inputs are in nv2a_ps_key_var. */
#define NV2A_PS_KEY_WORDS 39
struct nv2a_ps_key_var {
    int      w;      /* W-buffered: the w_depth variant */
    int      mag;    /* RECOMP_TRACE=tex_mag's variant */
    int      hex;    /* textures.detile: a stage reads through nv2a_hex */
    int      yraw;   /* a stage bound as raw YUV under CRYCB_TO_RGB */
    uint32_t sraw;   /* the signed stages bound as the stock bytes, a bit each */
    unsigned alo;    /* occ_grid: the alpha test samples log2 alo coarser (nv2a_occ_grid_alpha_lo) */
};

/* key[36]'s bits that come from the settings, not the game's state: render
 * scale above 1, source offsets (hor+, or a scale above 1, where occ_grid
 * moves the even ones) and render.snap_2d. A key without them names the
 * same combiner setup at every setting (the GLES warm list, gles-warmup
 * D3). */
#define NV2A_PS_KEY_SETTINGS 7u
static inline uint32_t nv2a_ps_key_settings(void)
{
    /* render.scale changes at run time: each scale class has its own text */
    return (nv2a_host_render_scale() > 1)
         | (nv2a_host_opts()->aspect_w || nv2a_host_render_scale() > 1 ? 2u : 0u)
         | (nv2a_snap_2d_on(nv2a_host_render_scale()) ? 4u : 0u);
}

static inline void nv2a_ps_key_build(uint32_t key[NV2A_PS_KEY_WORDS],
                                     const struct nv2a_pb_vsh *v,
                                     const struct nv2a_stage st[4],
                                     const struct nv2a_ps_key_var *var)
{
    uint32_t modes = 0, inputs = 0;
    nv2a_ps_stage_key(st, v->other_stage_input, v->dot_rgbmapping, &modes, &inputs);
    memcpy(key, v->rc_cicw, 32);
    memcpy(key + 8, v->rc_aicw, 32);
    memcpy(key + 16, v->rc_cocw, 32);
    memcpy(key + 24, v->rc_aocw, 32);
    key[32] = v->rc_ctl;
    key[33] = v->rc_fcw0;
    key[34] = v->rc_fcw1;
    key[35] = modes;
    key[36] = nv2a_ps_key_settings()
            | (var->w ? 8u : 0u)
            | (var->mag ? 16u : 0u)
            | (var->hex ? 32u : 0u)
            | (var->yraw ? 64u : 0u)
            | nv2a_ps_signed_key(st) << 8    /* SET_TEXTURE_FILTER signed */
            | var->sraw << 24
            | (var->alo & 0xFu) << 28;   /* occ_grid's alpha_lo */
    key[37] = inputs;
    key[38] = nv2a_ps_depth_key(st);   /* the shadow-map stages */
}

/* The combiner state a key (nv2a_ps_key_build) stands for, field for field
 * as both backends set it: the generators' input, and the bytes the
 * backends hash for their shader caches. */
static inline void nv2a_ps_key_state(const uint32_t key[NV2A_PS_KEY_WORDS],
                                     NV2ACombinerState *st)
{
    uint32_t inputs = key[37];
    int n;
    d3d8_combiners_from_regs(key, key + 8, key + 16, key + 24, key[32], key[33], key[34],
                             key[35], st);
    st->fog_input = 1;   /* FOG.a is the interpolated vertex fog factor */
    st->rect_snap = (int)(key[36] & 1u);        /* nv2a_snap_uv */
    st->rt_offset = (int)(key[36] >> 1 & 1u);   /* tex_scale.w, tex_oy: hor+, occ_grid */
    st->snap_2d = (int)(key[36] >> 2 & 1u);     /* render.snap_2d: nv2a_snap_uv2d */
    st->w_depth = (int)(key[36] >> 3 & 1u);     /* Z_PERSPECTIVE: nv2a_w_depth_on */
    st->tex_mag = (int)(key[36] >> 4 & 1u);     /* RECOMP_TRACE=tex_mag */
    st->hex_tile = (int)(key[36] >> 5 & 1u);    /* textures.detile */
    st->csc = (int)(key[36] >> 6 & 1u);         /* raw YUV stages: nv2a_csc */
    st->alpha_lo = (int)(key[36] >> 28 & 0xFu); /* occ_grid: nv2a_occ_grid_alpha_lo */
    for (n = 0; n < 4; n++) {   /* SET_TEXTURE_FILTER bits 28-31 */
        st->tex_signed[n] = (int)(key[36] >> (8 + 4 * n) & 0xFu);
        if (st->tex_signed[n] && !(key[36] >> (24 + n) & 1u))
            st->tex_signed[n] |= NV2A_TEX_SIGNED_BIASED;
    }
    for (n = 0; n < 4; n++) {
        st->tex_input[n] = (int)((inputs >> (4 * n)) & 0xF);
        st->dot_map[n] = n ? (int)((inputs >> (16 + 4 * (n - 1))) & 0xF) : 0;
        st->tex_cube[n] = (int)((inputs >> (28 + n)) & 1u);
        st->tex_depth[n] = (int)((key[38] >> (2 * n)) & 3u) * 8;   /* shadow maps */
    }
    st->bump_on = 1;
}

/* Whether render.snap_2d leaves a stage as it is with the snap off: the
 * texture pack replaced its texture at 2x to 15x its width (the entry's
 * nv2a_stage_pack_scale, above 1; it reads the width only). The snap takes one bilinear sample at the guest pixel's 1x
 * point, which on an N-times entry falls between pack texels: the 4x font
 * goes hard-edged with uneven strokes (BLiNX 2's LOAD GAME names), 2x text
 * loses what the pack added and 3x art fringes. The seam the
 * snap is for, WRAP pulling a tile's far edge into its edge pixels, spans
 * half a texel: on an N-times entry a half pack texel, 1/N of the stock
 * line; on BLiNX 2's loading screen the stages it leaves show only the
 * faint line the pack shows with the snap off. */
static inline int nv2a_snap_pack_aside(uint32_t pack_scale)
{
    return pack_scale > 1;
}

/* Hor+: how a batch that is not stretched reads a padded render target.
 * The target's guest columns sit pad in from the left of w + 2 pad, so a
 * read at u (0..1 over the stock target) is taken to u * scale + off. A
 * read past 0..1 lands in the pads: a screen-space reflection sampled from
 * the frame's pad finds the mirrored pass's pad, since both are padded by
 * the same share of their width (nv2a_host_pad). */
static inline void nv2a_rt_guest_read(uint32_t w, uint32_t pad, float *scale, float *off)
{
    float pw = (float)(w + 2u * pad);
    *scale = (float)w / pw;
    *off = (float)pad / pw;
}

/* Hor+: how a stretched batch reads a padded w x h render target: across
 * its ratio's pad (nv2a_host_pad_ratio), as a stretch draws into it, so the
 * whole target except a square's overscan columns. Returns 0 when that is
 * the whole target (nothing to change). The read keeps a guest texel
 * inside the columns the stretch drew: a title's edge u sits at the
 * region's edge or a little past it (the 0.53 of its pixel-centre quads),
 * where a linear sample takes up to half the column beyond. On the stock
 * target that column is the texture's edge, which the clamp folds back;
 * here it is the overscan, never drawn, and the black it gave was a dark
 * line down the frame's last column: Breakdown's 256x256 glow square read
 * stretched onto the frame. Half a texel left a tenth of the
 * line at 1x and most of it at render scale 2 (the overreach is in guest
 * texels, so a host texel there is half as much); a whole one cleared
 * both. It moves an edge sample by a texel and the centre not at all. */
static inline int nv2a_rt_stretch_read(uint32_t w, uint32_t h, uint32_t pad, float *scale,
                                       float *off)
{
    uint32_t r = nv2a_host_pad_ratio(w, h);
    float pw = (float)(w + 2u * pad);

    if (!r || r >= pad)
        return 0;
    *scale = (float)(w + 2u * r - 2u) / pw;
    *off = (float)(pad - r + 1u) / pw;
    return 1;
}

/* Hor+: a squeeze pass draws the whole padded frame into a target the pad
 * leaves alone (neither 4:3 nor square, nv2a_host_pad), squeezed across its
 * stock width. Breakdown's glow takes the frame's 640x448 window into a
 * 256x128 bright pass, blurs that into the top half of a 256x256 square
 * and adds the square back over the frame. The 256x128 had no
 * pad, so the bright pass read the frame's guest columns only, the blur
 * taps were centred into the square's stock columns (a flat source,
 * nv2a_aspect_place), and the wake-up blur and the glow ended at the old
 * 4:3 edges. Squeezed, the target holds the wide frame, a pass from it is
 * stretched over the square's ratio region as a padded source's is, and the
 * glow spans the wide frame. nv2a_rt_squeeze_pass decides which batches
 * are one. This returns the share of the squeezed width that one side's
 * pad takes for the source w x h with pad (or, unpadded, the share it
 * already holds as a squeezed target, squeeze), or 0 when the source rules
 * the pass out: a square is a reflection or glow map, not the frame
 * (Burnout 3's unpadded 640x464 frame samples padded squares), and a
 * target wider than its source is no downsample. The pad is tested first:
 * a squeezed target that grew padded holds a frame of its own. Stock never
 * pads, so never squeezes. */
static inline float nv2a_rt_squeeze_src(uint32_t w, uint32_t h, uint32_t pad, float squeeze,
                                        uint32_t dst_w)
{
    if (dst_w > w)
        return 0.0f;
    if (!pad)
        return squeeze > 0.0f ? squeeze : 0.0f;
    if (w == h)
        return 0.0f;
    return (float)pad / (float)(w + 2u * pad);
}

/* Hor+: how a centred batch reads a squeezed target (nv2a_rt_squeeze_src's
 * share f a side): its stock picture is the middle 1 - 2f of the width. A
 * stretched batch, or another squeeze pass, reads it whole. */
static inline void nv2a_rt_squeeze_read(float f, float *scale, float *off)
{
    *scale = 1.0f - 2.0f * f;
    *off = f;
}

/* Per vertex program: whether its batches are 2D. Every BLiNX 2 batch is a
 * program (the XDK's fixed function is one too), so the program's own
 * output decides: every vertex on one screen layer (nv2a_aspect_layer_w)
 * after an orthographic transform, a depth per vertex after a perspective
 * one. The interpreter costs about a draw, so it is
 * gated: two_d is -1 until a batch is checked; a program whose first 16
 * batches were all 3D is checked every 256th batch after (the same program
 * with an orthographic matrix is caught then, late); one seen 2D once is
 * checked every batch. */
struct nv2a_aspect_gate {
    int      two_d;
    uint32_t n;
    /* After a scan that returned 1: the scanned vertices did not share one
     * oPos.z. Hor+ ignores it; render.snap_2d leaves such a batch alone
     * (nv2a_snap_flat2d), since an orthographic 3D mesh (a menu model at
     * w 1) is on one layer too, and snapping only its axis-aligned faces
     * would mix snapped and smooth faces in one mesh. */
    int      vary_z;
};

/* Run a program batch's vertices through the interpreter (nv2a_vsh_run) if
 * the gate says so. vf holds count vertices of nf4 float4 inputs each,
 * input k of a vertex going to register slot[k]; c is the constant file.
 * With xy (count entries) every vertex runs and its x, y land there
 * (for nv2a_aspect_full_tris); without, up to 33 evenly
 * spaced. Returns 1 for a 2D batch with its x range in *lo, *hi (surface
 * pixels, as the epilogue leaves them), 0 for 3D or not checked. */
/* Whether the next nv2a_aspect_scan through this gate runs the program, so
 * a backend that has to gather the inputs first skips that when it won't. */
int nv2a_aspect_due(const struct nv2a_aspect_gate *gate);

/* Under Hor+ or render.snap_2d: whether a batch may join a merged list
 * (nv2a_merge), its placement being one no set of its own vertices could
 * change. A program batch whose program's first 16 batches were all 3D
 * (gate two_d 0) is centred and never snapped whatever its vertices; with
 * the depth test on it is no flat near layer (nv2a_aspect_flat) nor a
 * letterbox band (nv2a_aspect_band); sampling no render target it is no
 * screen quad (nv2a_aspect_screen_quad). Everything else (pass-through,
 * a program not yet settled or seen 2D, a batch reading a target) is
 * placed from its own vertices and drawn alone. The walker asks at every
 * batch's END: a batch answering 0 flushes the chain held so far and draws
 * alone, so a chain only ever holds batches that each answered 1. With
 * merging, the gate's n counts draws, not batches, so its every-256th
 * recheck of a settled 3D program comes later in guest batches, and scans
 * the merged list: a program that turns orthographic is caught later, and
 * a merged list whose vertices span several depths sets vary_z, so the
 * snap leaves that one draw alone. Merging used to stop altogether under
 * Hor+, so wide views drew every guest batch on its own. */
static inline int nv2a_merge_placed(int program, int depth_enable,
                                    const struct nv2a_aspect_gate *gate, int samples_rt)
{
    return program && depth_enable && gate && gate->two_d == 0 && gate->n >= 16 && !samples_rt;
}

int nv2a_aspect_scan(struct nv2a_aspect_gate *gate,
                     const uint32_t prog[][4], uint32_t start, float c[][4],
                     const float *vf, unsigned nf4, const int *slot, uint32_t count,
                     float (*xy)[2], float *lo, float *hi);

/* The dump's own question, apart from any program's gate and from what Hor+
 * or the snap decide, so asking never moves a frame: whether this batch is 2D
 * on one screen layer. 1: every sampled vertex (nv2a_aspect_scan's stride) has
 * one w and one z, the w a whole screen layer (nv2a_aspect_layer_w) or, with
 * the depth test off, a near layer (nv2a_aspect_flat_w, as nv2a_aspect_flat's
 * callers require). 0: it is not; an orthographic 3D mesh (a menu model) has
 * depths. -1: no answer, for no vertices or a program the interpreter cannot
 * finish. A w of neither kind (1.5, computed) stays 0: nothing tells such a
 * quad from a perspective mesh's flat face. */
int nv2a_aspect_batch_2d(const uint32_t prog[][4], uint32_t start, float c[][4],
                         const float *vf, unsigned nf4, const int *slot, uint32_t count,
                         int depth_test);

/* A screen quad through a perspective program: count (at most
 * NV2A_ASPECT_QUAD_MAX) vertices that all share one positive oPos.w, run
 * without the gate, their x, y in xy and x range in *lo, *hi. JSRF's Can
 * boost renders the world into 512 and 128 squares and lays them over the
 * frame with a quad of four vertices at one w that is not a whole number
 * (0.836, 1.413), from a program that also draws the world, so neither
 * nv2a_aspect_layer_w nor the gate catches it. The caller takes it as 2D
 * only when its stages pass nv2a_aspect_quad_ok, its x range
 * nv2a_aspect_quad_span and one triangle nv2a_aspect_full_tris: a sprite
 * in the world shares one w too, but it does not read the frame or a
 * square across exactly the frame's width. Returns 1 for a quad of one
 * positive finite w, its positions in xy and x range in lo..hi. */
#define NV2A_ASPECT_QUAD_MAX 6u

/* Whether a batch's stages let it be a screen quad: it samples a padded
 * render target (padded_rt) and nothing nv2a_aspect_place would centre for
 * (flat_rt, guest_tex), or it samples nothing (untextured). An untextured
 * one is a clear by drawing, and must also cover the frame's height
 * (nv2a_aspect_quad_fills): Shadow the Hedgehog clears its 512x384 scene
 * target each frame with one untextured quad through the world's
 * perspective program, depth on, in place of a hardware clear. Centred,
 * it cleared the guest columns alone: the pads kept stale depth and
 * colour, the world failed the depth test there and gameplay showed a 4:3
 * picture between white bars. Stretched, as a flat 2D fade is, it clears
 * the whole padded target. */
static inline int nv2a_aspect_quad_ok(int padded_rt, int flat_rt, int guest_tex,
                                      int untextured)
{
    return (padded_rt || untextured) && !flat_rt && !guest_tex;
}

/* Whether the bounding box of a screen quad's n positions spans the w x h
 * frame and no more on both axes (2 pixels of slack each edge), as an
 * untextured screen quad's must (nv2a_aspect_quad_ok): a flat untextured
 * face in the world (a shadow volume's cap, a haze plane) has a box that
 * overhangs or falls short of the frame. When it does and box is not NULL,
 * box gets lo_x, lo_y, hi_x, hi_y (for nv2a_aspect_fill_map). */
int nv2a_aspect_quad_fills(const float (*xy)[2], uint32_t n, uint32_t w, uint32_t h,
                           float box[4]);

/* The vertex constants of an untextured screen quad that fills the frame
 * (nv2a_aspect_quad_fills, its box lo_x, lo_y, hi_x, hi_y), already placed
 * and tie-filled (nv2a_aspect_map, nv2a_vp_tie_fill), remapped so the
 * quad's snapped box lands on the frame's placed edges: the quad covers the
 * target edge to edge. Such a clear draws through a perspective program, so
 * its w is not 1 and the tie shift leaves it: Shadow the Hedgehog's lies at
 * 0.53..512.53 (the XDK bias), snapped to 0.5..512.5. The NV2A's top-left
 * rule keeps column and row 0 for that tie, but at render.scale 2 (host
 * edge 1.0) or under the 16:10 stretch (0.6) the host's first column and
 * row of pixel centres fall outside it and kept stale white colour and
 * depth: a 1-2 px line on the left and top. The quad samples nothing, so
 * the map moves no content; it widens it by at most 2 guest pixels a side
 * (the slack). Its depth and colour are those of the vertices. The
 * backends map a quad placed NV2A_PLACE_STRETCH on a padded target, and one
 * on an unpadded target drawn at another size (nv2a_aspect_fill_quad): at
 * render.scale 2 the line shows with hor+ off too. */
void nv2a_aspect_fill_map(struct nv2a_vp_consts *o, const float box[4], uint32_t w, uint32_t h);

/* Whether a matched fill quad (nv2a_aspect_quad_fills on a padded target,
 * nv2a_aspect_fill_quad on an unpadded scaled one) takes nv2a_aspect_fill_map
 * as placed: stretched over a padded target, or on an unpadded one. A
 * padded quad kept CENTRE (a flat render target) covers only the guest
 * columns, and widening it there would paint the pad. */
static inline int nv2a_aspect_fill_applies(uint32_t pad, int place)
{
    return place == NV2A_PLACE_STRETCH || !pad;
}

/* Whether a screen quad's x range lo..hi covers the w-wide frame and no
 * more (2 pixels of slack each side). A pass laid over the frame is
 * exactly frame-sized (JSRF's spans 0.53..640.53); a camera-facing quad in
 * the world (a haze plane, a near sprite) that overhangs both edges is not
 * one and keeps its place. */
static inline int nv2a_aspect_quad_span(float lo_x, float hi_x, uint32_t w)
{
    return nv2a_aspect_full_width(lo_x, hi_x, w) && lo_x >= -2.0f && hi_x <= (float)w + 2.0f;
}
int nv2a_aspect_screen_quad(const uint32_t prog[][4], uint32_t start, float c[][4],
                            const float *vf, unsigned nf4, const int *slot, uint32_t count,
                            float (*xy)[2], float *lo, float *hi);

/* Whether the host draws an unpadded w x h target at another size (hw x
 * hh, render.scale): there a guest edge on the 0.5 tie no longer reaches
 * the first host column and row (nv2a_aspect_fill_quad). At 1:1 the
 * host's own top-left rule keeps them, and nothing changes. */
static inline int nv2a_aspect_fill_scaled(uint32_t pad, uint32_t w, uint32_t h, uint32_t hw,
                                          uint32_t hh)
{
    return !pad && (hw != w || hh != h);
}

/* Whether a small untextured triangle batch into an unpadded scaled target
 * (nv2a_aspect_fill_scaled) is a clear by drawing for nv2a_aspect_fill_map:
 * one screen quad (nv2a_aspect_screen_quad) with no vertex at a raw oPos.w
 * of exactly 1 (the shaders' tie shift, nv2a_vp_tie_fill, moves those, so
 * that quad is left as it was; a raw w of 0 or +inf draws as 1 but is not
 * shifted, and takes the map), that spans
 * the frame (nv2a_aspect_quad_span, nv2a_aspect_full_tris over ntri
 * triangles of idx) and fills it (nv2a_aspect_quad_fills, its box into
 * box). Shadow the Hedgehog clears its scene this way every frame, and at
 * render.scale 2 with hor+ off the first host column and row kept stale
 * white too. Measured on Metal at render.scale 2 into gameplay
 * (RECOMP_TRACE=aspect, [aspect.fill]): BLiNX 2 (golden stage1) and
 * BLiNX 1 (stage 1 replay) match no batch, hor+ off or 16:10, so their
 * output is unchanged. */
int nv2a_aspect_fill_quad(const uint32_t prog[][4], uint32_t start, float c[][4],
                          const float *vf, unsigned nf4, const int *slot, uint32_t count,
                          const uint32_t *idx, uint32_t ntri, uint32_t w, uint32_t h,
                          float box[4]);

/* Up to max of a batch's count vertices, spread evenly: their screen xy
 * and stage's texcoord (s, t) into uv, for nv2a_aspect_uv_tracks. prog
 * NULL is a pass-through batch, read straight from vf (position in input
 * 0, the texcoord in 9 + stage); otherwise the program runs on each. The
 * number sampled, 0 when the stage has no texcoord input or the program
 * fails. */
#define NV2A_ASPECT_UV_MAX 32u
uint32_t nv2a_aspect_uv_sample(const uint32_t prog[][4], uint32_t start, float c[][4],
                               const float *vf, unsigned nf4, const int *slot, uint32_t count,
                               unsigned stage, float (*xy)[2], float (*uv)[2], uint32_t max);

/* Hor+: one texture stage of a batch into an unpadded target, for
 * nv2a_rt_squeeze_pass. kind: NV2A_SQUEEZE_NONE for a stage that is off or
 * samples nothing the pass cares about (a passthrough, a flat colour or
 * gradient below nv2a_aspect_picture), NV2A_SQUEEZE_RT for a render target
 * (w, h, pad, squeeze its own, spans: nv2a_rt_squeeze_spans over the
 * stage's texcoords), NV2A_SQUEEZE_PICTURE for any other texture that is a
 * picture by nv2a_aspect_picture: a guest image, a cube or a shadow map.
 * Both backends fill it the same way, so they decide alike. */
enum { NV2A_SQUEEZE_NONE = 0, NV2A_SQUEEZE_RT, NV2A_SQUEEZE_PICTURE };
struct nv2a_squeeze_stage {
    int      kind;
    uint32_t w, h, pad;
    float    squeeze;
    int      spans;
};

/* Hor+: whether n screen points (a 2D batch's vertices, surface pixels)
 * cover the whole w x h target, 2 pixels of slack a side
 * (nv2a_aspect_full_width on each axis). A strip filled across the width
 * only (a sky band, a letterbox source) does not. */
static inline int nv2a_rt_squeeze_covers(const float (*xy)[2], uint32_t n, uint32_t w,
                                         uint32_t h)
{
    float lo_x, hi_x, lo_y, hi_y;
    uint32_t j;

    if (!n)
        return 0;
    lo_x = hi_x = xy[0][0];
    lo_y = hi_y = xy[0][1];
    for (j = 0; j < n; j++) {
        if (!isfinite(xy[j][0]) || !isfinite(xy[j][1]))
            return 0;
        lo_x = fminf(lo_x, xy[j][0]);
        hi_x = fmaxf(hi_x, xy[j][0]);
        lo_y = fminf(lo_y, xy[j][1]);
        hi_y = fmaxf(hi_y, xy[j][1]);
    }
    return nv2a_aspect_full_width(lo_x, hi_x, w) && nv2a_aspect_full_width(lo_y, hi_y, h);
}

/* Hor+: whether a stage's n texcoords span its whole tw x th texture, a
 * 32nd of a side of slack (a blur's offset taps, half-texel centres). su,
 * sv scale them to texels: the texture's size for a swizzled texture's
 * normalised coordinates, 1 for a linear one's texels. tw x th is the
 * guest texture's size, which the coordinates address, not the target's
 * (aspect_copy_tracks measures a copy's placement, so it takes the
 * target's). A full-screen pass
 * that zooms into the frame (a scope, a heat or radial blur) reads a
 * middle rectangle and is no squeeze: squeezed, it would label a crop
 * with the pad's share. */
static inline int nv2a_rt_squeeze_spans(const float (*uv)[2], uint32_t n, float su, float sv,
                                        uint32_t tw, uint32_t th)
{
    float lo_u, hi_u, lo_v, hi_v, eu = (float)tw / 32.0f, ev = (float)th / 32.0f;
    uint32_t j;

    if (!n || !tw || !th)
        return 0;
    lo_u = hi_u = uv[0][0] * su;
    lo_v = hi_v = uv[0][1] * sv;
    for (j = 0; j < n; j++) {
        float u = uv[j][0] * su, v = uv[j][1] * sv;
        if (!isfinite(u) || !isfinite(v))
            return 0;
        lo_u = fminf(lo_u, u);
        hi_u = fmaxf(hi_u, u);
        lo_v = fminf(lo_v, v);
        hi_v = fmaxf(hi_v, v);
    }
    return lo_u <= eu && hi_u >= (float)tw - eu && lo_v <= ev && hi_v >= (float)th - ev;
}

/* Hor+: the share a side of the wide frame a batch into the dst_w-wide
 * target with pad dst_pad squeezes (nv2a_rt_squeeze_src), or 0 when it is
 * no squeeze pass. One is a 2D batch of at most NV2A_ASPECT_UV_MAX
 * vertices (a long batch is no full-screen pass) that covers the target
 * (covers: nv2a_rt_squeeze_covers), samples at least one render target
 * and every one of them across its whole texture (nv2a_rt_squeeze_spans)
 * and as a source of the wide frame (nv2a_rt_squeeze_src), and samples no
 * other picture. The sources of one pass are one frame (a window copy, a
 * squeezed downsample, a blur's taps of it), so the first stage's share
 * stands for them all. Padded targets never squeeze: hor+ widens them. */
static inline float nv2a_rt_squeeze_pass(const struct nv2a_squeeze_stage st[4],
                                         uint32_t dst_w, uint32_t dst_pad, uint32_t count,
                                         int covers)
{
    float f = 0.0f;
    int k;

    if (dst_pad || !covers || !count || count > NV2A_ASPECT_UV_MAX)
        return 0.0f;
    for (k = 0; k < 4; k++) {
        float fk;
        if (st[k].kind == NV2A_SQUEEZE_PICTURE)
            return 0.0f;
        if (st[k].kind != NV2A_SQUEEZE_RT)
            continue;
        fk = nv2a_rt_squeeze_src(st[k].w, st[k].h, st[k].pad, st[k].squeeze, dst_w);
        if (!fk || !st[k].spans)
            return 0.0f;
        if (!f)
            f = fk;   /* the first stage's: one frame */
    }
    return f;
}

/* Whether a batch's blend leaves nothing of the destination: blending
 * off, or a destination factor of zero with a source factor and equation
 * that read no destination (min, max and reverse subtract do). A covering
 * alpha or additive quad (a decay fade over a trail buffer, a vignette)
 * keeps what it draws over. */
static inline int nv2a_blend_replaces(int enable, uint32_t sfactor, uint32_t dfactor,
                                      uint32_t equation)
{
    uint32_t sf = nv2a_blend_from_gl(sfactor);

    if (!enable)
        return 1;
    if (nv2a_blend_from_gl(dfactor) != NV2A_BF_ZERO)
        return 0;
    if (equation == 0x8007 || equation == 0x8008 || equation == 0x800B || equation == 0xF005)
        return 0;
    return sf != NV2A_BF_DST_ALPHA && sf != NV2A_BF_INV_DST_ALPHA && sf != NV2A_BF_DST_COLOR
           && sf != NV2A_BF_INV_DST_COLOR && sf != NV2A_BF_SRC_ALPHA_SAT
           && sf != NV2A_BF_UNKNOWN;
}

/* Hor+: the squeeze mark an unpadded target keeps after a batch (pass:
 * nv2a_rt_squeeze_pass's answer). It marks what the target holds, not what
 * last drew there: a sprite, a HUD piece, a partial pass or a blended
 * covering quad over a squeezed glow leaves it squeezed, and only a batch
 * that covers the target (nv2a_rt_squeeze_covers) with a blend that
 * replaces it (nv2a_blend_replaces), without squeezing, clears the mark:
 * the caller passes covers for both. Any batch the 2D test does not cover
 * (a 3D batch, a long one) keeps the mark. A full colour clear and a grow
 * reset it on their own. */
static inline float nv2a_rt_squeeze_mark(float mark, float pass, int covers)
{
    if (pass > 0.0f)
        return pass;
    return covers ? 0.0f : mark;
}

/* Hor+: the squeeze mark of a copy of a w-wide window from x of a target
 * whose own mark is squeeze, as nv2a_rt_window_pad gives its pad: a
 * window across the target's width holds the squeezed frame, any other is
 * a crop of it. */
static inline float nv2a_rt_window_squeeze(uint32_t x, uint32_t tex_w, uint32_t rt_w,
                                           float squeeze)
{
    return x == 0 && tex_w == rt_w ? squeeze : 0.0f;
}

/* Hor+: whether a batch that is no squeeze pass reads the middle of a
 * squeezed source (nv2a_rt_squeeze_read; src_squeeze its mark). Not when
 * it stretches or covers (whole: it wants the wide frame across its
 * target), nor when its own target holds a squeezed frame too (dst_squeeze,
 * the mark after this batch): a feedback batch reading its target's self
 * or window copy, both in squeezed space, reads it as is. */
static inline int nv2a_rt_squeeze_remap(float src_squeeze, float dst_squeeze, int whole)
{
    return src_squeeze > 0.0f && dst_squeeze <= 0.0f && !whole;
}

/* The thirds of a w x h frame a letterbox band lies in (nv2a_aspect_third). */
#define NV2A_BAND_TOP 1u
#define NV2A_BAND_BOT 2u

/* Which third a screen quad (n vertices at xy, finite, within the frame's
 * height with 2 pixels of slack) lies wholly in: NV2A_BAND_TOP,
 * NV2A_BAND_BOT or 0. The bottom third, not quarter: Burnout 3's crash-cam
 * list backing has a raised right end that starts at y 349. */
unsigned nv2a_aspect_third(const float (*xy)[2], uint32_t n, uint32_t h);

/* A target's band bars: stamp[t] is the flip (plus one, 0 for never) in
 * which a full-width screen quad lying in third t (nv2a_aspect_third) was
 * stretched on it. nv2a_aspect_bars gives the thirds stamped this flip or
 * the last, so a piece drawn before its bar in a flip still finds it. */
static inline void nv2a_aspect_bar_mark(uint32_t stamp[2], unsigned third, uint32_t flips)
{
    if (third & NV2A_BAND_TOP)
        stamp[0] = flips + 1u;
    if (third & NV2A_BAND_BOT)
        stamp[1] = flips + 1u;
}
static inline unsigned nv2a_aspect_bars(const uint32_t stamp[2], uint32_t flips)
{
    return (stamp[0] && flips + 1u - stamp[0] <= 1u ? NV2A_BAND_TOP : 0u)
           | (stamp[1] && flips + 1u - stamp[1] <= 1u ? NV2A_BAND_BOT : 0u);
}

/* Whether a screen quad (nv2a_aspect_screen_quad, n vertices at xy) drawn
 * with the depth test off, over no guest picture or unpadded target, is a
 * piece of a letterbox band on a w x h frame: it keeps within the frame's
 * width, reaches its left or right edge, and lies in a third that holds a
 * stretched bar (bars, nv2a_aspect_bars). Such a piece is stretched with
 * the band. Burnout 3's crash cam draws its bars, their thin edge lines
 * and the list backing as quads at one fractional w (24.37) from the
 * program that draws its HUD: each bar spans the frame, but each line is
 * two half-width quads drawn apart and the backing samples a 32x32
 * texture, so only the bars passed as full-width passes and the rest
 * stayed 4:3 inside them. A stretch is one map about the frame's centre,
 * so pieces that met at stock still meet. Without the bar the rule takes
 * the front end's menu frame too: its header strips and bottom rule reach
 * an edge at the same w and broke away into the pads. Text and icons
 * inside the band reach neither edge and keep their place, unless they
 * sample a texture at most a quarter of the frame's width
 * (nv2a_aspect_picture) and touch an edge; lens flares likewise keep their
 * place unless one touches an edge inside a band. */
int nv2a_aspect_band(const float (*xy)[2], uint32_t n, uint32_t w, uint32_t h, unsigned bars);

/* Whether one triangle of a 2D triangle list (ntri triangles, idx into xy)
 * spans the w-wide frame (nv2a_aspect_full_width). A batch's bounds are not
 * enough: BLiNX 2 draws its blue corner triangles, one in each corner, as
 * one batch whose bounds are the whole screen, and stretching it would
 * widen them a third. A full-screen quad, a fade, a post pass or a movie
 * frame has triangles that span the width. */
int nv2a_aspect_full_tris(const float (*xy)[2], const uint32_t *idx, uint32_t ntri,
                          uint32_t w);

/* Whether w is a near layer's (nv2a_aspect_flat): under 1 and the
 * reciprocal of a whole number from 2 to 1024. A game that draws a screen
 * layer in front of everything writes a literal reciprocal w (rhw): Burnout
 * 3's front end draws all of its menus at rhw 10, w 0.1. Its race tags the
 * rival cars with their place ("3rd") through the same program at the
 * car's depth, every vertex of a tag at one w that drifts from 0.54 to 1;
 * a tag rides its car into the pads and must not be cut at the old 4:3
 * edge, and it can't be: no 1/n lies between 0.5 and 1, so the range,
 * not rarity, keeps the tags out. Further off, a computed depth landing
 * within a few ulps of a 1/n is rare, as nv2a_aspect_layer_w's whole
 * numbers are. The known limit: camera-locked geometry drawn without depth
 * at a round view distance (w 0.5, 0.25, 0.1, often the near plane), such
 * as a full-screen flash or tint quad or a lens or speed-lines overlay,
 * passes too. Such a quad that overhangs the 4:3 frame on purpose is cut
 * at the old 4:3 edge, and shows as a half-tinted pad. */
static inline int nv2a_aspect_flat_w(float w)
{
    float n;

    if (!(w > 0.0f && w < 1.0f))
        return 0;
    n = floorf(1.0f / w + 0.5f);
    return n >= 2.0f && n <= 1024.0f && fabsf(w * n - 1.0f) <= 1e-6f;
}

/* The step between the vertices nv2a_aspect_flat samples from a count-
 * vertex batch: all of them under 64, about 32 evenly spaced beyond. It
 * samples at most NV2A_ASPECT_FLAT_MAX vertices (63, at step 1; 48 at
 * most from step 2), so a backend that gathers the sample first passes
 * at most that many and the helper takes them all. */
#define NV2A_ASPECT_FLAT_MAX 63u
static inline uint32_t nv2a_aspect_flat_step(uint32_t count)
{
    return count > 32 ? count / 32 : 1;
}

/* Whether a program batch drawn without the depth test is a flat near
 * layer: every sampled vertex (nv2a_aspect_flat_step: all of them under
 * 64, about 32 evenly spaced beyond) at one w that passes
 * nv2a_aspect_flat_w. Such a batch keeps its centred place but is clipped
 * like a 2D one (nv2a_aspect_box's two_d), to the guest columns. Burnout
 * 3's front end draws its menu grid and selection lines through the
 * program that draws its HUD, at w 0.1: not a whole number, so not 2D
 * (nv2a_aspect_layer_w), and the grid's right edge overhangs the frame to
 * x 656 and the lines to -271..911, which stock hides past the screen's
 * edge. Clipped as 3D, the overhang reached into the pads as a strip at
 * the old 4:3 edge, and menu text sliding in from off screen (x -235..-5)
 * showed there too. A world batch has a depth per vertex, or, a camera-
 * facing sprite, flare or tag, one computed w, and still reaches the pads.
 * Returns 1 for a flat batch and its w in *w (when w is not NULL). */
int nv2a_aspect_flat(const uint32_t prog[][4], uint32_t start, float c[][4], const float *vf,
                     unsigned nf4, const int *slot, uint32_t count, float *w);

/* Adjust vertex constants filled with `pad` (nv2a_vp_consts_fill) to a
 * placement. CENTRE leaves them; with pad 0 every placement is stock. */
void nv2a_aspect_map(struct nv2a_vp_consts *o, uint32_t w, uint32_t h, uint32_t pad,
                     int place);

/* The tie shift, vp_off.zw (c[6], c[7]), of constants already mapped
 * (nv2a_vp_consts_fill, nv2a_aspect_map) onto a hw x hh host viewport.
 *
 * A screen coordinate that the snap leaves on a guest pixel centre (a
 * fraction of exactly 0.5, the XDK's 0.53125 bias on a D3D pixel-aligned
 * edge, nv2a_screen_snap) is a tie the NV2A's top-left rule settles: the
 * first row or column is kept, the last dropped. Scaled by s host pixels a
 * guest pixel, the same edge cuts that guest pixel's host block, and the
 * host pixels before it stay uncovered: every full-screen pass drawn at
 * 0.5 left host row and column 0 (render.scale 2 and up) or column 0
 * (a hor+ stretch at 1x, 768/640 moving 0.5 to 0.6) showing what lay
 * under it, the "1 px line" on the top and left. Moving a tie by
 * 0.5 - 0.25 / s guest pixels puts it a quarter host pixel into its block,
 * between two host centres rather than on one, so the host covers exactly
 * the guest pixels the NV2A does without a host tie of its own (s need not
 * be whole: 1.2 under the stretch). An edge off the centres keeps its
 * place, and so does any vertex with w != 1: the shaders move only flat
 * screen-space ones, so perspective 3D edges never step (shimmer, cracks
 * at T-junctions). Scales within 1% of 1 are stock, both shifts 0, so 1x
 * 4:3 is unchanged. */
void nv2a_vp_tie_fill(struct nv2a_vp_consts *o, uint32_t hw, uint32_t hh);

/* ---- occ_grid: visibility counts at guest resolution ----------
 *
 * A visibility test's count must not depend on render.scale: BLiNX 2 fades
 * its flares by count / quad area over quads of 1-30 pixels, and a
 * lockstep session needs the count equal on two peers drawing at different
 * scales. Dividing a host count by n^2 is not exact (a partly covered
 * block at an edge reads 1 at 3x and 0 at 1x: 80 of 1901 visible results
 * in BLiNX 2's clip2 flip).
 *
 * The vertices are already on the NV2A's 1/16 guest-pixel grid before the
 * scale (nv2a_screen_snap), so a host pixel whose centre is a guest pixel
 * centre rasterises exactly as 1x would: the same edges at the same point,
 * ties settled by the same top-left rule. At an odd n the middle pixel of
 * each n x n block is one; at an even n the centres fall on host pixel
 * corners, and moving the whole raster half a host pixel puts them on
 * centres. occ_grid makes that move (nv2a_occ_grid_fit) and counts a test's
 * bounding draw only on those pixels (the backends' grid fragment shader),
 * as a guest count. An alpha-tested batch that writes depth decides its
 * covered centres by its alpha, so its alpha test samples the mip level 1x
 * would (log2 n coarser), its colour keeping the scaled level (the
 * generators' alpha_lo variant). On by default above 1x; 1x is untouched
 * (the fit leaves n 1 alone). RECOMP_DEBUG=occ_grid=0 turns it off. */
struct nv2a_occ_grid {
    unsigned n;          /* host pixels a guest pixel, 2 or more */
    unsigned kx, ky;     /* the column and row of a guest centre in its n x n block */
    float dx, dy;        /* the move, host pixels right and down (0 or 0.5 on a
                          * whole guest origin: nv2a_occ_grid_read_shift) */
};

/* On unless value is "0" or "off" (RECOMP_DEBUG=occ_grid). */
int nv2a_occ_grid_pick(const char *value);

/* The GPU backend's grid shader: nv2a_occ_grid_built(ok) after it tried to
 * build it (at its first batch); nv2a_occ_grid_ready() is 0 once a build
 * failed (its tests are then counted whole), else 1, so a session tells
 * its peer (~det.occ_grid) whether this side counts on the guest grid. */
void nv2a_occ_grid_built(int ok);
int nv2a_occ_grid_ready(void);

/* ~det.occ_grid, what a session tells its peer: 1 when this side counts
 * every test on the guest grid. value is RECOMP_DEBUG=occ_grid's; gles:
 * the GLES backend draws. GLES counts stencil-writing tests whole (Metal
 * and D3D11 draw them twice, nv2a_occ_grid_batch), and BLiNX 2's flare
 * tests all write stencil, so a GLES peer above 1x would count the host
 * pixels a peer on the fixed rule's exception does not: it says 0 until
 * the split is ported. Asked before the first batch, so a build that
 * fails later is not seen (nv2a_occ_grid_ready says 1 while untried). */
int nv2a_occ_grid_advertise(const char *value, int gles);

/* After every map of o onto its hw x hh host viewport (nv2a_aspect_map,
 * nv2a_vp_tie_fill, nv2a_aspect_fill_map): when a guest pixel is a whole n
 * >= 2 host pixels on both axes, moves o so guest pixel centres are host
 * pixel centres, fills *g and returns n. Otherwise (1x, a hor+ stretch,
 * an own-view fold) leaves o alone and returns 0. The move depends only on
 * the scale and the guest origin, so every batch placed alike on a target
 * moves alike. */
unsigned nv2a_occ_grid_fit(struct nv2a_vp_consts *o, uint32_t hw, uint32_t hh,
                           struct nv2a_occ_grid *g);

/* The grid's n for a w x h guest target padded pad columns a side (hor+)
 * held hw x hh on the host at draw scale n: n when it is whole, 2 or more,
 * on both axes, else 0. The backends pick a batch's shaders with it before
 * they place the batch (nv2a_occ_grid_fit). */
static inline unsigned nv2a_occ_grid_scale(uint32_t w, uint32_t h, uint32_t pad, uint32_t hw,
                                           uint32_t hh, unsigned n)
{
    return n >= 2 && hw == (w + 2u * pad) * n && hh == h * n ? n : 0;
}

/* How far occ_grid moved what a target holds (nv2a_occ_grid_fit), host
 * pixels right and down, for the batches and write-backs that read it: on
 * a w x h guest target padded pad columns a side, held hw x hh, 0.5 when a
 * guest pixel is an even whole n >= 2 host pixels on both axes, else 0.
 * The fit moves a batch whose guest origin is a whole pixel by exactly
 * that (every BLiNX 2 and Burnout 3 viewport). A reader adds it to its
 * texture coordinates (tex_scale.w, tex_oy) and its snap takes its own
 * (occ_sh), so each pass reads the texels it read before, and only the
 * scanout shows the half host pixel. on: occ_grid is on. A batch the fit
 * could not place (a stretch, an aspect fill) was not moved, and its
 * reader still adds the half pixel: one resample of that element, not a
 * build-up (TASKS). */
static inline float nv2a_occ_grid_read_shift(int on, uint32_t w, uint32_t h, uint32_t pad,
                                             uint32_t hw, uint32_t hh)
{
    uint32_t n;
    if (!on || !w || !h || hh % h)
        return 0.0f;
    n = hh / h;
    return n >= 2 && n <= 15 && !(n & 1u) && hw == (w + 2u * pad) * n ? 0.5f : 0.0f;
}

/* The batch writes stencil: the zeta surface has one (Z24S8, as the
 * backends' use_s), the test is on, a mask bit is set and an op is other
 * than KEEP (0x1E00). surface_format is SET_SURFACE_FORMAT's. */
static inline int nv2a_stencil_writes(const struct nv2a_pb_vsh *v, uint32_t surface_format)
{
    return v->stencil_enable && ((surface_format >> 4) & 0xFu) == 2u
        && (v->stencil_wmask & 0xFFu)
        && (v->stencil_op[0] != 0x1E00u || v->stencil_op[1] != 0x1E00u
            || v->stencil_op[2] != 0x1E00u);
}

/* The batch is a test's bounding draw the grid can count: a test is open
 * and the batch writes no colour or depth and keeps every fragment it
 * rasterises (no alpha test, no W-buffer depth).
 *
 * It may write stencil (nv2a_stencil_writes): BLiNX 2's flare tests do.
 * The grid's discards would leave that stencil written on block centres
 * alone, so such a batch is drawn twice (Metal, D3D11): on the grid,
 * counted, with its stencil writes masked off, then whole and uncounted
 * (nv2a_occ_pause, nv2a_occ_resume) for its stencil. The first draw tests
 * the stencil as it was, as the stock draw does, as long as the batch's
 * primitives do not overlap: a self-overlapping test (a box drawn with
 * both faces) would see its own earlier writes in the stock draw and not
 * in the masked one. BLiNX 2's are quads. With no stretch left in the
 * report for that (nv2a_occ_can_pause), or on GLES, it is counted whole,
 * at the host scale. */
static inline int nv2a_occ_grid_batch(int test_open, uint32_t color_keep,
                                      const struct nv2a_pb_vsh *v)
{
    return test_open && color_keep == 0xFFFFFFFFu && !(v->depth_enable && v->depth_mask)
        && !v->atest_enable && !((v->control0 >> 16) & 1u);
}

/* The alpha_lo variant's n for a batch on a grid of n (0: none): an
 * alpha-tested batch that writes depth. */
static inline unsigned nv2a_occ_grid_alpha_lo(unsigned n, const struct nv2a_pb_vsh *v)
{
    return n > 1 && n <= 15 && v->atest_enable && v->depth_enable && v->depth_mask ? n : 0;
}

/* The host scissor of a batch placed `place` on a guest w x h target padded
 * by pad and made n times larger (host (w + 2 pad) n x h n), from its guest
 * surface-clip box (nv2a_draw_box). The clip box is in the batch's own
 * coordinates, so it moves with the placement. A centred 2D batch keeps to
 * the guest columns: a HUD piece slid off-screen (x < 0) must not show in
 * the pads. A centred 3D batch's clip edges at 0 and w reach out to the
 * target's edges, so the world fills the pads. A stretched or covering one
 * scales with the mapping (a stretch over the ratio's pad only,
 * nv2a_host_pad_ratio). pad 0 gives nv2a_host_box's result. lift
 * (nv2a_aspect_hud_lift) boxes a centred 2D batch like a 3D one. */
void nv2a_aspect_box(const uint32_t box[4], uint32_t w, uint32_t h, uint32_t pad,
                     unsigned n, int place, int two_d, int lift, uint32_t out[4]);

/* ---- The HUD layer (src/enhance/hud_anchor.h) as the backends see it ----
 * While a HUD mod is active (its table registered, the mod on, the pad
 * above 0) the layer shifts and clips its elements in guest memory, so on
 * the canvas's target the backends lift the 4:3 clip of centred 2D and
 * bound the full-width test. With the flag clear everything is as stock. */

/* The layer sets its flag and its canvas's target size (guest pixels). */
void nv2a_aspect_hud_set(int on, uint32_t tw, uint32_t th);
/* 1 while the flag is set and a w x h target is the canvas's target. */
int nv2a_aspect_hud_on(uint32_t w, uint32_t h);
/* The lift input of nv2a_aspect_box for one batch on a rt_w x rt_h
 * target: 1 only while the layer is on that target, for a 2D batch that
 * is not a flat near layer (Burnout 3's menus stay clipped), not full width
 * (fades, backings and movies keep their H5 box) and not wholly inside the
 * guest columns x_lo..x_hi in [0, rt_w] (no clip to lift). Pass 0..rt_w
 * when the batch's x range is not known. */
int nv2a_aspect_hud_lift(uint32_t rt_w, uint32_t rt_h, int two_d, int flat, int full_w,
                         float x_lo, float x_hi);
/* The full-width input of the placement (nv2a_aspect_place): the batch's
 * bounds lo_x..hi_x span the w-wide frame (nv2a_aspect_full_width) and,
 * for a triangle list (xy and idx not NULL, ntri triangles), one triangle
 * does (nv2a_aspect_full_tris). While the layer is on this w x h target a
 * triangle counts only when it is not past both -NV2A_HUD_WIDE_BAND and
 * w + NV2A_HUD_WIDE_BAND guest pixels: the layer's stretch map is
 * symmetric and puts its sprites past both on purpose, and H5 must not
 * stretch them again. An oversized full-screen triangle (0..2w, KUF's
 * menu resolve) passes one edge only and stays full width; a symmetric
 * overscan draw still passes both and is cleared. Without a list the
 * whole batch must lie inside both bounds (one edge proves nothing of a
 * mixed batch). *wide (may be NULL) is 1 when that bound alone cleared
 * the batch's full width. */
#define NV2A_HUD_WIDE_BAND 8.0f
int nv2a_aspect_full(float lo_x, float hi_x, const float (*xy)[2], const uint32_t *idx,
                     uint32_t ntri, uint32_t w, uint32_t h, int *wide);
/* nv2a_aspect_full_tris counting only a triangle not past both lo and hi
 * (its min x >= lo or its max x <= hi). */
int nv2a_aspect_full_tris_in(const float (*xy)[2], const uint32_t *idx, uint32_t ntri,
                             uint32_t w, float lo, float hi);
/* The presented frame's guest size: a backend publishes it at each flip,
 * the layer reads it for a canvas whose target is the frame. 0 before the
 * first flip. */
void nv2a_aspect_frame_publish(uint32_t w, uint32_t h);
int nv2a_aspect_frame(uint32_t *w, uint32_t *h);

/* The own view (nv2a_view.h): 2 makes every render target and depth
 * buffer twice as tall, the band below the frame; 1 (the default) is
 * stock. Set once, before the backend makes its first target, by a session
 * asked for with net.own_view on or by RECOMP_DEBUG=own_view. The scale is
 * fitted with the doubled height (nv2a_host_scale_fit). */
void nv2a_host_set_view_band(unsigned band);
unsigned nv2a_host_view_band(void);
/* The factor for a guest w x h target or depth buffer: nv2a_host_view_band
 * for one at least the display mode's frame size (640x480 before the first
 * mode), else 1. A depth buffer is sized as its colour target, so the two
 * agree while the mode stays. */
unsigned nv2a_host_view_band_for(uint32_t w, uint32_t h);

/* The largest N in 1..scale with w*N and h*N*nv2a_host_view_band() all
 * within max_dim; 1 when even that does not fit (a target past max_dim at
 * 1x is the guest's). */
unsigned nv2a_host_scale_fit(unsigned scale, uint32_t w, uint32_t h, uint32_t max_dim);
/* Host size of a guest w x h target at `scale`: w*N x h*N, N lowered for
 * this target until both fit max_dim. Returns the N used (>= 1). */
unsigned nv2a_host_size(uint32_t w, uint32_t h, unsigned scale, uint32_t max_dim,
                        uint32_t *hw, uint32_t *hh);

/* Where a src_w x src_h frame goes in a dst_w x dst_h output (device
 * pixels). NEAREST/LINEAR: the largest rectangle of the frame's aspect that
 * fits, centred; an axis short of the output by under 1/256 takes the whole
 * axis (a hor+ frame's whole-column pad rounding) unless it is already 1:1.
 * INTEGER: the largest whole multiple that fits, centred; if 1x does not
 * fit, the NEAREST/LINEAR fit. Returns 1 when the result is the integer
 * placement, 0 for a fit (the caller filters a downscaled fit linearly). A
 * zero size gives an empty rectangle. */
struct nv2a_rect { int32_t x, y, w, h; };
int nv2a_present_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                      int filter, struct nv2a_rect *r);

/* The scaling blit's taps per axis for a frame drawn at render scale n
 * whose shown part (src_w x src_h host px, display.overscan's crop) goes
 * into a dst_w x dst_h rectangle (nv2a_present_rect's). Above 1x, where
 * the frame is larger than its rectangle, each output pixel averages a
 * tx x ty grid of bilinear taps over the host pixels it covers: one tap
 * per pixel, nearest or bilinear, skips host rows and columns, so a scale
 * past the screen's (3 on a 1440-line screen for a 4:3 frame) drew the
 * same jaggies slower. An axis shrunk by under 1/256 (hor+'s
 * whole-column rounding) or not at all, and every axis at scale 1 (stock),
 * get 1; at most NV2A_PRESENT_DOWN_TAPS_MAX. */
#define NV2A_PRESENT_DOWN_TAPS_MAX 8u
void nv2a_present_down_taps(float src_w, float src_h, int32_t dst_w, int32_t dst_h,
                            unsigned n, unsigned *tx, unsigned *ty);

/* present.shader: the rectangle the chain fills, the one the stock present
 * shows on the screen. Under present.surface=window that is
 * nv2a_present_rect's; under internal the stock frame goes whole to the
 * compositor (gamescope, or the Metal layer), which fits it to the output,
 * so INTEGER fits there too instead of leaving a 1x frame in a corner of
 * the output-sized surface the chain draws to. surface_internal:
 * the surface the config asked for, not the one the chain switched to. */
int nv2a_present_chain_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                            int filter, int surface_internal, struct nv2a_rect *r);

/* present.surface=internal while the menu holds the output-sized surface
 * (nv2a_overlay_wants_output): the filter the frame is drawn
 * with so it stays where the compositor showed it a present earlier, an
 * aspect fit, never INTEGER (a 640x480 frame on 800 lines would sit at 1x
 * in the middle). Under a compositor (gamescope) LINEAR, its own scaler's
 * look; else the Metal layer's rule: NEAREST stays nearest, the rest are
 * LINEAR. down: the frame is larger than the output (render.scale 3 on a
 * 1280x800 screen), where NEAREST would drop whole host rows and columns:
 * LINEAR too. */
int nv2a_present_held_filter(int filter, int compositor, int down);

/* The swap chain's size while the menu or a shader holds the output
 * under present.surface=internal: never another shape than the
 * client area cw x ch the hold found, so the compositor shows the picture
 * at the same size and place. With a scaling compositor
 * (gamescope) the window may grow to the largest rectangle of that shape
 * in the monitor mw x mh, so the menu gets more pixels than the frame;
 * the monitor Wine reports under gamescope is the nested size, not the
 * panel (1920x1080 on a 1280x800 Deck), and a monitor-sized surface of
 * its shape was letterboxed by gamescope. Without one the client area is
 * what the screen shows 1:1: its own size. A client of 0 (no window yet)
 * takes the monitor. */
void nv2a_present_hold_size(int compositor, uint32_t cw, uint32_t ch, uint32_t mw, uint32_t mh,
                            uint32_t *w, uint32_t *h);

/* present.shader: the chain's input for a frame of host size hw x hh at
 * render scale n. A preset that draws one scanline per source line (lines:
 * a CRT) gets the guest's line count, hh / n rows of the whole host width,
 * each the mean of its n host rows: fed the host rows it drew 2 or 3
 * scanlines per guest line, finer than the output's rows at 800 or 1080,
 * and they beat into bands. Anything else (fsr), scale 1, and a
 * height that is not a multiple of n (no whole guest line per n rows) get
 * the host frame as it is. The one owner of that rule: a backend resolves
 * exactly when *sh < hh. */
void nv2a_present_chain_source(uint32_t hw, uint32_t hh, unsigned n, int lines,
                               uint32_t *sw, uint32_t *sh);

/* display.overscan: the part of a frame of host size fw x fh (render scale
 * n, hor+ pad guest px) that a crop of ov guest px a side shows, in a
 * texture of tw x th. The top and bottom lose ov * fh / fw so the picture
 * keeps its shape, a TV's overscan zoom. x/y/w/h are host px, the u_ and
 * v_ terms map the presenter's 0..1 quad onto that part of the texture,
 * and fit_w x fit_h is what to hand nv2a_present_rect: the whole frame for
 * NEAREST/LINEAR (the crop has its aspect exactly; a rounded cropped size
 * would leave a one-column bar), the cropped size for INTEGER, whose cut is
 * rounded to whole host rows so whole multiples exist. ov 0, a pad (hor+
 * refuses the key) or a frame no wider than 2 * ov guest px gives the whole
 * frame. */
struct nv2a_crop {
    float x, y, w, h;
    float u_scale, v_scale, u_off, v_off;
    uint32_t fit_w, fit_h;
};
void nv2a_present_crop(uint32_t fw, uint32_t fh, uint32_t tw, uint32_t th, unsigned n,
                       unsigned pad, unsigned ov, int filter, struct nv2a_crop *c);

/* 32-bit pixels: nearest N x upscale of a w x h image (src_pitch bytes a
 * row) into dst (w*n x h*n, dst_pitch bytes a row), and the box filter back:
 * each n x n block of src (w*n x h*n) averaged per byte channel, rounded,
 * into dst (w x h). */
void nv2a_upscale_nearest32(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            unsigned n, uint8_t *dst, uint32_t dst_pitch);
void nv2a_downscale_box32(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                          unsigned n, uint8_t *dst, uint32_t dst_pitch);
/* nv2a_downscale_box32 for a target drawn shift host pixels right and down
 * of the stock place (nv2a_occ_grid_read_shift: 0 or 0.5): each guest
 * pixel's own area, n + 1 host pixels an axis with the end ones half in,
 * so the guest reads the frame it read before occ_grid. src_w x src_h host
 * pixels may be read from src (the last row and column stand in past
 * them). shift 0 is nv2a_downscale_box32. */
void nv2a_downscale_box32_grid(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                               unsigned n, float shift, uint32_t src_w, uint32_t src_h,
                               uint8_t *dst, uint32_t dst_pitch);

/* w BGRA8 host pixels (every target's texture format) as a row of guest
 * surface in SET_SURFACE_FORMAT's colour format: R5G6B5; X1R5G5B5 with X 0
 * (Z1R5G5B5) or 1 (O1R5G5B5); the X8R8G8B8 pair with the alpha byte 0 (Z)
 * or 0xFF (O); X1A7R8G8B8 with X 0 or 1 over the top 7 bits of the host
 * alpha, the layout xemu's clear gives them; A8R8G8B8 and A8B8G8R8 as they
 * are. The constant bits are what the title reads back from such a
 * surface, not what the host drew. in and out may be the same buffer for
 * the 32-bit formats. The bytes written a pixel (2 or 4), 0 when the
 * format has no encoding here (out untouched); w 0 with NULL buffers asks
 * only that. */
uint32_t nv2a_surf_pack_row(uint32_t format, const uint8_t *in, uint32_t w, uint8_t *out);

/* ------------------------------------------------------------------------ */
/* Batch filter (enhancements layer only)                                    */
/* ------------------------------------------------------------------------ */

/* A predicate the enhancements layer's mods install (src/enhance/mod.h,
 * batch_filter) to drop whole batches, such as a HUD hidden for a photo.
 * Both GPU backends ask it at the top of on_draw, after their init, so
 * Metal and D3D11 drop the same batches; the executor has already counted
 * the batch and noted its surface, so the flip still presents what it
 * would. The CPU rasteriser does not ask.
 *
 * With XBOXRECOMP_ENHANCE off this compiles to nothing. On, with no filter
 * installed, the cost is one load and one well-predicted branch per batch;
 * nothing is computed and nothing changes. Installed before the guest
 * starts (mod init) and removed at shutdown, while the ack thread may still
 * be drawing: the pointer is stored with release and loaded with acquire.
 *
 * A skipped batch inside a visibility test (GET_REPORT) adds no samples, so
 * the test reads it as occluded: a title that hides a lens flare or a sprite
 * behind such a test hides it too when its bounding draw is filtered. */
struct nv2a_batch_info {
    uint32_t program_hash;  /* nv2a_vsh_program_hash; 0 for a fixed-function batch */
    int      program;       /* the batch runs the vertex program */
    uint32_t prim;          /* NV_PRIM_*; NV_PRIM_TRIANGLES for a merged chain */
    uint32_t idx_count;     /* a merged chain's list (nv2a_merge), not one batch's */
    uint32_t color_offset;  /* SET_SURFACE_COLOR_OFFSET, as the title set it */
    uint32_t surface_w, surface_h;   /* the clip's extent: clip_x + clip_w, clip_y + clip_h */
    uint32_t surface_format;         /* SET_SURFACE_FORMAT */
    int      depth_test, depth_write, stencil_test, alpha_test;
    int      blend;                  /* BLEND_ENABLE */
    uint32_t blend_sfactor, blend_dfactor;   /* raw GL codes */
    uint32_t color_keep;    /* SET_COLOR_MASK inverted: 0 writes every channel */
    uint32_t flip;          /* flips completed so far */
    /* The colour surface the last flip presented (nv2a_pb_present_state),
     * 0 before the first. A title swaps two or three back buffers, so a
     * batch drawing into one of them has color_offset equal to the offset
     * one or two flips ago; a filter that wants "into a back buffer, not an
     * offscreen target" keeps the offsets it has seen here. */
    uint32_t present_offset;
    const struct nv2a_pb_draw *draw;   /* the batch itself */
};

/* Returns 1 to drop the batch. */
typedef int (*nv2a_batch_filter_fn)(const struct nv2a_batch_info *b);

#ifdef XBOXRECOMP_ENHANCE
extern nv2a_batch_filter_fn nv2a_batch_filter_installed;
/* Install (NULL removes) the filter. One: the mod table composes its own. */
void nv2a_batch_filter_set(nv2a_batch_filter_fn fn);
/* The slow half of nv2a_batch_skip: fills the info and asks the filter. */
int nv2a_batch_filter_ask(const struct nv2a_pb_draw *d, const struct nv2a_pb_gpu *g,
                          const struct nv2a_pb_vsh *v);
#endif

/* 1 when the installed filter drops this batch. The backends pass the
 * executor's state they already hold. */
static inline int nv2a_batch_skip(const struct nv2a_pb_draw *d, const struct nv2a_pb_gpu *g,
                                  const struct nv2a_pb_vsh *v)
{
#ifdef XBOXRECOMP_ENHANCE
    if (__atomic_load_n(&nv2a_batch_filter_installed, __ATOMIC_ACQUIRE))
        return nv2a_batch_filter_ask(d, g, v);
#endif
    (void)d; (void)g; (void)v;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Flip hook (enhancements layer only)                                      */
/* ------------------------------------------------------------------------ */

/* Called once per flip on the ack thread, after the backend's on_flip, for
 * the host actions' tick (src/enhance/enhance_actions.c): a title that stops
 * polling its pad (a loading screen) still opens the menu. Installed only
 * when a feature key arms the actions; with none installed the cost is one
 * load and a branch per flip, and with XBOXRECOMP_ENHANCE off nothing. */
typedef void (*nv2a_flip_hook_fn)(void);

#ifdef XBOXRECOMP_ENHANCE
extern nv2a_flip_hook_fn nv2a_flip_hook_installed;
/* Install (NULL removes) the hook. One. */
void nv2a_flip_hook_set(nv2a_flip_hook_fn fn);
#endif

static inline void nv2a_flip_hook_run(void)
{
#ifdef XBOXRECOMP_ENHANCE
    nv2a_flip_hook_fn fn = __atomic_load_n(&nv2a_flip_hook_installed, __ATOMIC_ACQUIRE);
    if (fn)
        fn();
#endif
}

/* ------------------------------------------------------------------------ */
/* HUD capture glue (enhancements layer only)                               */
/* ------------------------------------------------------------------------ */

/* The HUD mapping capture (src/enhance/hud_capture.c, RECOMP_DEBUG=
 * hud_capture) asks for one BMP per captured guest frame, taken at the flip
 * that presents it. The guest's frame thread posts a request naming that
 * flip; the walker takes it at the flip and writes the picture (the CPU
 * path and write-back backends from guest memory in nv2a_pb_exec.c, D3D11
 * from its render target). It lives here, not in the layer, because the
 * layer links the runtime and never the other way round. While nothing is
 * posted a flip costs one load. */
#define NV2A_CAP_SLOTS 64u
#define NV2A_CAP_PATH  512u

enum {
    NV2A_CAP_FREE = 0,
    NV2A_CAP_LIVE,              /* posted, its flip not reached */
    NV2A_CAP_TAKEN,             /* the walker is writing it */
    NV2A_CAP_DONE,
    NV2A_CAP_FAILED,
    NV2A_CAP_DEAD               /* its flip passed without a take */
};

/* What only the kernel knows (xbox_memory_layout.c registers it at the ack
 * thread's start): whether the walker has executed everything the guest
 * kicked (poking it when not), and where the title's code lies. */
struct nv2a_cap_kernel {
    int (*walk_idle)(void);
    void (*code_range)(uint32_t *lo, uint32_t *hi);
};

#ifdef XBOXRECOMP_ENHANCE
extern int nv2a_cap_live;       /* atomic: LIVE requests */

void nv2a_cap_set_kernel(const struct nv2a_cap_kernel *k);
const struct nv2a_cap_kernel *nv2a_cap_kernel(void);
/* The walker, at every flip (FLIP_STALL), after the backend's present. */
void nv2a_cap_note_flip(uint32_t flip);
/* The last flip the walker reached. */
uint32_t nv2a_cap_flips(void);
/* Guest side: a request for `flip` into `path`; the slot, or -1 when the
 * ring is full or the path too long. */
int nv2a_cap_post(uint32_t flip, const char *path);
/* Guest side: the slot's end state (DONE, FAILED, DEAD), the slot then
 * free again; or -1 while it is LIVE or TAKEN. With `retract`, a LIVE slot
 * is taken back and reads as DEAD. */
int nv2a_cap_poll(int slot, int retract);
/* Walker side, at `flip`: the slot to write (its path copied out), or -1.
 * Requests for an earlier flip are marked DEAD on the way. */
int nv2a_cap_take(uint32_t flip, char *path, size_t len);
void nv2a_cap_done(int slot, int ok);
/* Tests: every slot free, no kernel, flip 0. */
void nv2a_cap_reset(void);
#endif

static inline int nv2a_cap_pending(void)
{
#ifdef XBOXRECOMP_ENHANCE
    return __atomic_load_n(&nv2a_cap_live, __ATOMIC_ACQUIRE) != 0;
#else
    return 0;
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* NV2A_BACKEND_COMMON_H */
