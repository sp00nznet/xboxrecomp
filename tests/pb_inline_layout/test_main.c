/**
 * pb_inline_layout: an INLINE_ARRAY batch is laid out packed, each attribute
 * at its natural size and aligned to its component size (nv2a_pb_exec.c
 * draw_inline_array, as xemu's pgraph_bind_inline_array). The executor used to
 * pad every attribute to a dword and sized the short formats as dwords, so
 * Breakdown's caption glyphs (QUADS of NORMSHORT2 position + float2 texcoord,
 * 12 bytes a vertex) read as three 16-byte vertices and the QUADS converter
 * dropped them.
 *
 * A recording backend (no merging) takes each batch's index count and the
 * synthesised attribute layout at END:
 *
 *   caption    S1 x2 + F x2: 4 vertices from 48 bytes, offsets 0 and 4,
 *              stride 12
 *   padded     F x3 + D3DCOLOR + F x2 (the layout every title used before):
 *              offsets 0, 12, 16, stride 24, unchanged
 *   shorts     S32K x4 + UBYTE x4: offsets 0 and 8, stride 12
 *   cmp        CMP + F x2: offsets 0 and 4, stride 12
 *   aligned    UBYTE x3 + F x2 and S1 x1 + F x2: the floats at 4, stride 12
 *              (the old padding was right here, so the fix keeps it);
 *              S1 x3 + F x2: the floats at 8, stride 16
 *   tail       S1 x2 + UBYTE x1: the byte at 4, stride 5, 4 vertices from
 *              20 bytes (a vertex may end short of a dword)
 *   sizes      nv2a_vtx_bytes, the one table the layout and the backends'
 *              fetch bounds checks share
 *   restored   the title's own formats come back after the batch
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_pb_state.h"
#include "xbox_memory_layout.h"
#include "nv2a_backend_common.h"

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define M(method, param) nv2a_pb_exec_method(0, (method), (param))

#define BEGIN_END    0x17FCu
#define INLINE_ARRAY 0x1818u
#define FORMAT(i)    (0x1760u + 4u * (i))
#define BLEND        0x0304u

static uint32_t s_got_n, s_got_prim;
static VertexAttr s_got_attr[NV_VERTEX_ATTRS];
static int s_draws;
static int s_fail;

static void rec_on_draw(const struct nv2a_pb_draw *d)
{
    s_got_n = d->idx_count;
    s_got_prim = d->prim;
    memcpy(s_got_attr, d->attr, sizeof s_got_attr);
    s_draws++;
}

static const struct nv2a_pb_backend s_rec = {
    NULL, NULL, rec_on_draw, NULL, NULL, NULL, NULL, NULL,
    0,                  /* writes_back */
    NULL,               /* sync_guest */
    0,                  /* merge_draws: each batch drawn as it came */
};

static void check(const char *what, int ok)
{
    fprintf(stderr, "[pb_inline_layout] %-60s %s\n", what, ok ? "PASS" : "FAIL");
    s_fail += !ok;
}

static void build_xbe(uint8_t *xbe, size_t n)
{
    uint32_t v;
    memset(xbe, 0, n);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)n; memcpy(xbe + 0x108, &v, 4);    /* header size */
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);    /* section headers */
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4); /* empty thunks */
}

/* SET_VERTEX_DATA_ARRAY_FORMAT: stride << 8 | size << 4 | type. Every
 * attribute set, the unused ones to size 0, so a default left by the
 * executor's setup cannot join the layout. */
static void formats(const uint32_t *type, const uint32_t *size, uint32_t stride)
{
    uint32_t i;
    for (i = 0; i < NV_VERTEX_ATTRS; i++)
        M(FORMAT(i), (stride << 8) | (size[i] << 4) | type[i]);
}

/* One QUADS batch of `dwords` inline dwords (the values do not matter to the
 * layout) and the batch it produced. */
static void quads(uint32_t dwords)
{
    uint32_t i;
    s_draws = 0;
    s_got_n = 0;
    M(BEGIN_END, NV_PRIM_QUADS);
    for (i = 0; i < dwords; i++)
        M(INLINE_ARRAY, 0x3F000000u + i);
    M(BEGIN_END, 0);
}

static int layout(uint32_t a, uint32_t offset, uint32_t stride)
{
    return s_got_attr[a].offset == offset && s_got_attr[a].stride == stride;
}

int main(void)
{
    static uint8_t xbe[0x1000];
    uint32_t type[NV_VERTEX_ATTRS], size[NV_VERTEX_ATTRS];
    VertexAttr before[NV_VERTEX_ATTRS];

    setvbuf(stderr, NULL, _IONBF, 0);
    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe)) {
        fprintf(stderr, "[pb_inline_layout] FAIL: guest memory init\n");
        return 1;
    }
    nv2a_pb_set_backend(&s_rec);
    M(BLEND, 0);                            /* first method: the executor's setup */

    /* caption: Breakdown's glyph quad. The title's own stride (16) is what
     * its arrays use; the inline payload is packed regardless. */
    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[0] = NV2A_VTX_S1;    size[0] = 2;
    type[9] = NV2A_VTX_FLOAT; size[9] = 2;
    formats(type, size, 16);
    memcpy(before, nv2a_pb_gpu_state()->attr, sizeof before);
    quads(12);
    check("caption: one batch of four vertices from 48 bytes", s_draws == 1 && s_got_n == 4
          && s_got_prim == NV_PRIM_QUADS);
    check("caption: S1 x2 at 0, float2 at 4, stride 12", layout(0, 0, 12) && layout(9, 4, 12));
    check("restored: the title's formats after the batch",
          !memcmp(before, nv2a_pb_gpu_state()->attr, sizeof before));

    /* padded: float3 + D3DCOLOR + float2, the layout of before. */
    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[0] = NV2A_VTX_FLOAT;    size[0] = 3;
    type[3] = NV2A_VTX_D3DCOLOR; size[3] = 4;
    type[9] = NV2A_VTX_FLOAT;    size[9] = 2;
    formats(type, size, 24);
    quads(24);
    check("padded: four vertices of 24 bytes", s_draws == 1 && s_got_n == 4);
    check("padded: offsets 0, 12, 16, stride 24",
          layout(0, 0, 24) && layout(3, 12, 24) && layout(9, 16, 24));

    /* shorts: S32K x4 + UBYTE x4. */
    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[0] = NV2A_VTX_S32K;  size[0] = 4;
    type[3] = NV2A_VTX_UBYTE; size[3] = 4;
    formats(type, size, 12);
    quads(12);
    check("shorts: four vertices of 12 bytes", s_draws == 1 && s_got_n == 4);
    check("shorts: S32K x4 at 0, ubyte4 at 8, stride 12", layout(0, 0, 12) && layout(3, 8, 12));

    /* cmp: one packed dword + float2. */
    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[2] = NV2A_VTX_CMP;   size[2] = 3;
    type[9] = NV2A_VTX_FLOAT; size[9] = 2;
    formats(type, size, 12);
    quads(12);
    check("cmp: four vertices of 12 bytes", s_draws == 1 && s_got_n == 4);
    check("cmp: CMP at 0, float2 at 4, stride 12", layout(2, 0, 12) && layout(9, 4, 12));

    /* aligned: an odd sub-dword attribute before a float one. */
    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[3] = NV2A_VTX_UBYTE; size[3] = 3;
    type[9] = NV2A_VTX_FLOAT; size[9] = 2;
    formats(type, size, 12);
    quads(12);
    check("aligned: ubyte3 + float2, four vertices of 12 bytes", s_draws == 1 && s_got_n == 4);
    check("aligned: ubyte3 at 0, float2 at 4, stride 12", layout(3, 0, 12) && layout(9, 4, 12));

    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[0] = NV2A_VTX_S1;    size[0] = 1;
    type[9] = NV2A_VTX_FLOAT; size[9] = 2;
    formats(type, size, 12);
    quads(12);
    check("aligned: S1 x1 + float2, four vertices of 12 bytes", s_draws == 1 && s_got_n == 4);
    check("aligned: S1 x1 at 0, float2 at 4, stride 12", layout(0, 0, 12) && layout(9, 4, 12));

    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[0] = NV2A_VTX_S1;    size[0] = 3;
    type[9] = NV2A_VTX_FLOAT; size[9] = 2;
    formats(type, size, 16);
    quads(16);
    check("aligned: S1 x3 + float2, four vertices of 16 bytes", s_draws == 1 && s_got_n == 4);
    check("aligned: S1 x3 at 0, float2 at 8, stride 16", layout(0, 0, 16) && layout(9, 8, 16));

    /* tail: a vertex that ends short of a dword. */
    memset(type, 0, sizeof type); memset(size, 0, sizeof size);
    type[0] = NV2A_VTX_S1;    size[0] = 2;
    type[3] = NV2A_VTX_UBYTE; size[3] = 1;
    formats(type, size, 5);
    quads(5);
    check("tail: S1 x2 + ubyte1, four vertices of 5 bytes", s_draws == 1 && s_got_n == 4);
    check("tail: S1 x2 at 0, ubyte1 at 4, stride 5", layout(0, 0, 5) && layout(3, 4, 5));

    /* sizes: the element table behind the layout and the fetch checks. */
    {
        uint32_t c, ok = 1;
        ok &= nv2a_vtx_bytes(NV2A_VTX_D3DCOLOR, 4, &c) == 4 && c == 1;
        ok &= nv2a_vtx_bytes(NV2A_VTX_UBYTE, 3, &c) == 3 && c == 1;
        ok &= nv2a_vtx_bytes(NV2A_VTX_S1, 3, &c) == 6 && c == 2;
        ok &= nv2a_vtx_bytes(NV2A_VTX_S32K, 4, &c) == 8 && c == 2;
        ok &= nv2a_vtx_bytes(NV2A_VTX_CMP, 3, &c) == 4 && c == 4;
        ok &= nv2a_vtx_bytes(NV2A_VTX_FLOAT, 2, &c) == 8 && c == 4;
        check("sizes: D3DCOLOR 4/1, ubyte3 3/1, S1x3 6/2, S32Kx4 8/2, CMP 4/4, float2 8/4", ok);
    }

    return s_fail ? 1 : 0;
}
