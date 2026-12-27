/**
 * vstream_plan: native vertex streams (gles-backend 5.4).
 *
 * The backends used to expand every vertex input to float4 on the CPU
 * (fetch: nv2a_vtx_decode, or the SET_VERTEX_DATA* value when the array
 * gives none). The stream planner instead lays out the guest's own bytes
 * for the GPU to convert. Each case here plans a draw, fills the host
 * vertices and reads them back the way GL reads vertex formats (bytes
 * c/255, shorts max(c/32767, -1) or as integers, missing components
 * (0,0,0,1), a constant input its value), and checks every input of every
 * vertex against fetch's float4, and the plan's shape (one copy, packed,
 * constant) against the expected one.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_pb_state.h"
#include "nv2a_backend_common.h"

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

static int s_fail;
static uint8_t s_mem[1 << 16];
static VertexAttr s_attr[16];
static float s_inl[16][4];

/* the backends' fetch (nv2a_pb_gles.c), the reference */
static int fetch(const struct nv2a_pb_draw *d, const VertexAttr *a, uint32_t index,
                 float out[4])
{
    const uint8_t *p;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (d->inline_data) {
        size_t at = (size_t)a->offset + (size_t)index * a->stride;
        uint32_t comp;
        if (at + nv2a_vtx_bytes(a->type, a->size, &comp) > d->inline_bytes)
            return 0;
        p = (const uint8_t *)d->inline_buf + at;
    } else {
        if (!a->offset)
            return 0;
        p = s_mem + a->offset + (size_t)index * a->stride;
    }
    return nv2a_vtx_decode(a->type, a->size, p, out);
}

/* a GPU's read of one planned input */
static void gl_read(const struct nv2a_vstream_in *q, const uint8_t *v, float out[4])
{
    uint32_t i;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (i = 0; i < q->size; i++) {
        switch (q->fmt) {
        case NV2A_VFMT_F32:
        case NV2A_VFMT_F32X4:
            memcpy(&out[i], v + q->off + 4 * i, 4);
            break;
        case NV2A_VFMT_U8N:
        case NV2A_VFMT_RGBA8N:
            out[i] = (float)v[q->off + i] / 255.0f;
            break;
        case NV2A_VFMT_BGRA8N:   /* a BGRA vertex format: B,G,R,A bytes to R,G,B,A */
            out[i] = (float)v[q->off + (i == 3 ? 3 : 2 - i)] / 255.0f;
            break;
        case NV2A_VFMT_S16N:
        case NV2A_VFMT_S16: {
            int16_t s;
            memcpy(&s, v + q->off + 2 * i, 2);
            out[i] = q->fmt == NV2A_VFMT_S16 ? (float)s
                   : (float)s / 32767.0f < -1.0f ? -1.0f : (float)s / 32767.0f;
            break;
        }
        }
    }
}

/* Plans inputs slot[0..n) over lo..hi with caps, checks the shape (0 one
 * copy, 1 packed, 2 constant only) and every value. */
static void check(const char *name, const struct nv2a_pb_draw *d, const int *slot,
                  uint32_t n, uint32_t lo, uint32_t hi, unsigned caps, int shape)
{
    static struct nv2a_vstream_plan p;
    static uint8_t host[1 << 16];
    uint32_t v, k, count = hi - lo + 1, bad = 0;
    int got;

    if (!nv2a_vstream_plan(d, slot, n, (const float (*)[4])s_inl, s_mem, hi, caps, &p)) {
        printf("FAIL %s: no plan\n", name);
        s_fail++;
        return;
    }
    got = p.block ? 0 : p.stride ? 1 : 2;
    if (got != shape || p.stride % 4u) {
        printf("FAIL %s: shape %d stride %u, want shape %d\n", name, got, p.stride, shape);
        s_fail++;
    }
    memset(host, 0xA5, sizeof host);
    nv2a_vstream_fill(&p, lo, count, host);
    for (v = 0; v < count; v++)
        for (k = 0; k < n; k++) {
            float want[4], have[4];
            const struct nv2a_vstream_in *q = &p.in[k];
            if (!s_attr[slot[k]].size || !fetch(d, &s_attr[slot[k]], lo + v, want))
                memcpy(want, s_inl[slot[k]], sizeof want);
            if (q->fmt == NV2A_VFMT_CONST)
                memcpy(have, q->value, sizeof have);
            else
                gl_read(q, host + (size_t)v * p.stride, have);
            if (memcmp(want, have, sizeof want) && bad++ < 4) {
                printf("FAIL %s: vertex %u input %u (attr %d, fmt %u): (%g %g %g %g)"
                       " want (%g %g %g %g)\n", name, lo + v, k, slot[k], q->fmt,
                       have[0], have[1], have[2], have[3], want[0], want[1], want[2], want[3]);
            }
        }
    if (bad)
        s_fail++;
    else
        printf("ok   %s: shape %d stride %u key %08X\n", name, got, p.stride, p.key);
}

static void put_s(uint32_t at, int16_t s) { memcpy(s_mem + at, &s, 2); }

static void attr(int i, uint32_t off, uint32_t type, uint32_t size, uint32_t stride)
{
    s_attr[i].offset = off;
    s_attr[i].type = type;
    s_attr[i].size = size;
    s_attr[i].stride = stride;
}

int main(void)
{
    struct nv2a_pb_draw d;
    uint32_t i, x = 12345;
    int k;

    for (i = 0; i < sizeof s_mem; i++) {
        x = x * 1103515245u + 12345u;
        s_mem[i] = (uint8_t)(x >> 16);
    }
    /* floats that are numbers (the reference compares bits) */
    for (i = 0; i < sizeof s_mem; i += 4)
        if ((s_mem[i + 3] & 0x7F) == 0x7F)
            s_mem[i + 3] ^= 0x40;
    for (k = 0; k < 16; k++) {
        s_inl[k][0] = 0.25f * (float)k;
        s_inl[k][1] = -1.0f;
        s_inl[k][2] = 2.0f;
        s_inl[k][3] = 0.5f;
    }
    memset(&d, 0, sizeof d);
    d.attr = s_attr;

    /* 1. One interleaved array: pos float3, a D3DCOLOR, uv float2 (24
     * bytes), as BLiNX 1's sprites. One copy; the colour swizzled unless
     * the host reads BGRA. */
    {
        int slot[3] = {0, 3, 9};
        memset(s_attr, 0, sizeof s_attr);
        attr(0, 0x1000, NV2A_VTX_FLOAT, 3, 24);
        attr(3, 0x100C, NV2A_VTX_D3DCOLOR, 4, 24);
        attr(9, 0x1010, NV2A_VTX_FLOAT, 2, 24);
        check("interleaved", &d, slot, 3, 5, 40, 0, 0);
        check("interleaved bgra", &d, slot, 3, 5, 40, NV2A_VSTREAM_BGRA, 0);
        check("interleaved from 0", &d, slot, 3, 0, 3, 0, 0);
    }
    /* 2. Separate arrays: packed, vertex by vertex. */
    {
        int slot[3] = {0, 3, 9};
        attr(0, 0x2000, NV2A_VTX_FLOAT, 3, 12);
        attr(3, 0x3000, NV2A_VTX_D3DCOLOR, 4, 4);
        attr(9, 0x4000, NV2A_VTX_FLOAT, 2, 8);
        check("separate", &d, slot, 3, 2, 30, 0, 1);
    }
    /* 3. Every type: normalised and integer shorts, bytes of each size,
     * the packed CMP decoded to float4 after the copied vertex (BLiNX 1's
     * normals). */
    {
        int slot[7] = {0, 1, 2, 3, 4, 5, 6};
        attr(0, 0x5000, NV2A_VTX_FLOAT, 4, 48);
        attr(1, 0x5010, NV2A_VTX_S1, 3, 48);
        attr(2, 0x5016, NV2A_VTX_S32K, 2, 48);
        attr(3, 0x501A, NV2A_VTX_UBYTE, 3, 48);
        attr(4, 0x501D, NV2A_VTX_UBYTE, 1, 48);
        attr(5, 0x5020, NV2A_VTX_CMP, 1, 48);
        attr(6, 0x5024, NV2A_VTX_UBYTE, 4, 48);
        put_s(0x5010 + 48 * 3, -32768);   /* clamps to -1 */
        check("types", &d, slot, 7, 0, 50, 0, 0);
        /* the same without CMP: one copy, the bytes and shorts in place */
        slot[5] = 7;
        attr(7, 0x5024, NV2A_VTX_UBYTE, 4, 48);
        check("types one copy", &d, slot, 7, 1, 50, 0, 0);
    }
    /* 4. No per-vertex value: size 0, no array (offset 0), an unknown
     * type, stride 0 (pb_stride0: its one element for every vertex). */
    {
        int slot[4] = {0, 1, 2, 3};
        attr(0, 0x6000, NV2A_VTX_FLOAT, 0, 16);
        attr(1, 0, NV2A_VTX_FLOAT, 3, 12);
        attr(2, 0x6000, 3, 2, 8);
        attr(3, 0x6100, NV2A_VTX_FLOAT, 3, 0);
        check("constants", &d, slot, 4, 0, 9, 0, 2);
        /* and beside one live array */
        attr(4, 0x6200, NV2A_VTX_FLOAT, 3, 12);
        {
            int slot5[5] = {0, 1, 4, 2, 3};
            check("constants and one array", &d, slot5, 5, 0, 9, 0, 0);
        }
    }
    /* 4b. A CMP in an array of its own: the other array copied, the
     * normal decoded after each of its vertices. */
    {
        int slot[2] = {0, 5};
        attr(0, 0x2000, NV2A_VTX_FLOAT, 3, 12);
        attr(5, 0x9000, NV2A_VTX_CMP, 1, 4);
        check("cmp alone", &d, slot, 2, 0, 20, 0, 0);
        attr(5, 0x9000, NV2A_VTX_CMP, 1, 8);
        check("cmp separate", &d, slot, 2, 0, 20, 0, 0);
    }
    /* 5. A float out of its alignment in the vertex, a stride not a
     * multiple of 4, a stride over the host limit: packed. */
    {
        int slot[2] = {0, 3};
        attr(0, 0x7002, NV2A_VTX_FLOAT, 3, 20);
        attr(3, 0x7000, NV2A_VTX_S1, 1, 20);
        check("misaligned float", &d, slot, 2, 0, 12, 0, 1);
        attr(0, 0x7000, NV2A_VTX_FLOAT, 3, 14);
        attr(3, 0x700C, NV2A_VTX_S1, 1, 14);
        check("stride 14", &d, slot, 2, 0, 12, 0, 1);
        attr(0, 0x7000, NV2A_VTX_FLOAT, 3, 4096);
        attr(3, 0x700C, NV2A_VTX_D3DCOLOR, 4, 4096);
        check("stride 4096", &d, slot, 2, 0, 12, 0, 1);
        /* two inputs a stride apart cannot share one host vertex */
        attr(0, 0x7000, NV2A_VTX_FLOAT, 3, 16);
        attr(3, 0x7010, NV2A_VTX_FLOAT, 3, 16);
        check("a stride apart", &d, slot, 2, 0, 12, 0, 1);
    }
    /* 6. An INLINE_ARRAY payload (offsets into it), whole and short: past
     * its end fetch gives the inline value, so that input is decoded per
     * vertex. */
    {
        int slot[2] = {0, 3};
        static uint32_t buf[64];
        memcpy(buf, s_mem + 0x8000, sizeof buf);
        d.inline_data = 1;
        d.inline_buf = buf;
        d.inline_bytes = 16u * 10u;
        attr(0, 0, NV2A_VTX_FLOAT, 3, 16);
        attr(3, 12, NV2A_VTX_D3DCOLOR, 4, 16);
        check("inline", &d, slot, 2, 0, 9, 0, 0);
        check("inline short", &d, slot, 2, 0, 12, 0, 1);
        attr(3, 160, NV2A_VTX_D3DCOLOR, 4, 16);   /* wholly past the end */
        check("inline past the end", &d, slot, 2, 0, 9, 0, 0);
        d.inline_data = 0;
    }
    printf("%s\n", s_fail ? "vstream_plan: FAIL" : "vstream_plan: all ok");
    return s_fail ? 1 : 0;
}
