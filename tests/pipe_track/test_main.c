/*
 * det.pipe's copy guard tracker (nv2a_pipe_track.c, openspec det-pipe D3).
 *
 *   ranges     add, merge (touching ranges join, nested ones vanish) and
 *              contains (inside one range only, not across a gap)
 *   arrays     DRAW_ARRAYS: each enabled vertex array from its first to
 *              its last element, the element's bytes from its format
 *   elements   ARRAY_ELEMENT16 and 32: the index range's minimum to maximum
 *   stride 0   one element, whatever the indices
 *   inline     INLINE_ARRAY draws read no array
 *   textures   an enabled stage's whole extent (nv2a_tex_extent), a
 *              disabled stage nothing, a P8 stage its palette too
 *   cache      a stage is decoded again after one of its registers
 *              changes; a range already listed in the segment is not
 *              listed twice, and is listed again in the next segment
 *   spans      consecutive draws over one array list its whole index span
 *              (the executor merges them into one batch), until its offset
 *              or format changes or a segment starts
 *   more tex   a cube map's six faces, a stage decoded again after
 *              SET_SHADER_STAGE_PROGRAM, a texture past RANGE_MAX left out,
 *              textures to their own list (tex_out)
 *   persist    registers carry from one draw (and segment) to the next; an
 *              END with no BEGIN draws nothing
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_pipe_track.h"
#include "nv2a_backend_common.h"

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Offsets as addresses, so the expectations read plainly. */
static uint32_t ident(uint32_t o) { return o; }

static Nv2aPipeTrack T;
static Nv2aPipeRanges R;

static void m(uint32_t method, uint32_t param) { nv2a_pipe_track_method(&T, &R, method, param); }

static void fresh(void)
{
    nv2a_pipe_track_init(&T, ident);
    nv2a_pipe_ranges_clear(&R);
    nv2a_pipe_track_segment(&T);
}

static int has(uint32_t lo, uint32_t hi)
{
    uint32_t i;
    for (i = 0; i < R.n; i++)
        if (R.r[i].lo == lo && R.r[i].hi == hi)
            return 1;
    return 0;
}

static void dump(const char *what)
{
    uint32_t i;
    printf("  %s:", what);
    for (i = 0; i < R.n; i++)
        printf(" [0x%X,0x%X)", R.r[i].lo, R.r[i].hi);
    printf("\n");
}

/* SET_VERTEX_DATA_ARRAY_FORMAT: type, size, stride. */
static uint32_t vfmt(uint32_t type, uint32_t size, uint32_t stride)
{
    return type | size << 4 | stride << 8;
}

static void case_ranges(void)
{
    Nv2aPipeRanges s = {0};

    nv2a_pipe_ranges_clear(&s);
    nv2a_pipe_ranges_add(&s, 100, 200);
    nv2a_pipe_ranges_add(&s, 300, 400);
    nv2a_pipe_ranges_add(&s, 200, 250);      /* touches the first */
    nv2a_pipe_ranges_add(&s, 120, 130);      /* nested */
    nv2a_pipe_ranges_add(&s, 50, 50);        /* empty: dropped */
    nv2a_pipe_ranges_add(&s, 10, 5);         /* wraps: dropped */
    CHECK(!nv2a_pipe_ranges_contains(&s, 100, 110), "contains before the merge");
    nv2a_pipe_ranges_merge(&s);
    CHECK(s.n == 2 && s.r[0].lo == 100 && s.r[0].hi == 250 && s.r[1].lo == 300
          && s.r[1].hi == 400, "merge: %u ranges", s.n);
    CHECK(nv2a_pipe_ranges_contains(&s, 100, 250), "a whole range");
    CHECK(nv2a_pipe_ranges_contains(&s, 240, 250), "a range's tail");
    CHECK(!nv2a_pipe_ranges_contains(&s, 240, 251), "past a range's end");
    CHECK(!nv2a_pipe_ranges_contains(&s, 99, 120), "before a range");
    CHECK(!nv2a_pipe_ranges_contains(&s, 200, 350), "across the gap");
    CHECK(!nv2a_pipe_ranges_contains(&s, 260, 270), "in the gap");
    CHECK(nv2a_pipe_ranges_contains(&s, 399, 400), "the last byte");
    CHECK(nv2a_pipe_ranges_bytes(&s) == 250, "bytes %llu", (unsigned long long)nv2a_pipe_ranges_bytes(&s));
    nv2a_pipe_ranges_free(&s);
}

static void case_arrays(void)
{
    fresh();
    m(0x1720, 0x10000);                          /* attr 0: float3, stride 24 */
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 3, 24));
    m(0x1720 + 3 * 4, 0x1000C);                  /* attr 3: D3DCOLOR in the same array */
    m(0x1760 + 3 * 4, vfmt(NV2A_VTX_D3DCOLOR, 4, 24));
    m(0x1760 + 5 * 4, vfmt(NV2A_VTX_FLOAT, 2, 8)); /* attr 5: a format, no offset */
    m(0x17FC, 5);                                /* BEGIN triangles */
    m(0x1810, (4u << 24) | 10);                  /* 5 vertices from 10 */
    m(0x17FC, 0);
    CHECK(has(0x10000 + 10 * 24, 0x10000 + 14 * 24 + 12), "attr 0's range");
    CHECK(has(0x1000C + 10 * 24, 0x1000C + 14 * 24 + 4), "attr 3's range");
    CHECK(R.n == 2, "only the two arrays with an offset (%u)", R.n);
    nv2a_pipe_ranges_merge(&R);
    CHECK(R.n == 1 && R.r[0].lo == 0x10000 + 240 && R.r[0].hi == 0x1000C + 14 * 24 + 4,
          "interleaved: one range");
    if (s_fail)
        dump("arrays");
}

static void case_elements(void)
{
    fresh();
    m(0x1720, 0x20000);
    m(0x1760, vfmt(NV2A_VTX_S1, 2, 4));          /* 4 bytes an element */
    m(0x17FC, 6);
    m(0x1800, (7u << 16) | 3);                   /* 3, 7 */
    m(0x1800, (2u << 16) | 5);                   /* 5, 2 */
    m(0x1808, 4);
    m(0x17FC, 0);
    CHECK(R.n == 1 && has(0x20000 + 2 * 4, 0x20000 + 7 * 4 + 4), "16-bit indices 2..7");
    fresh();
    m(0x1720, 0x20000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 1, 4));
    m(0x17FC, 6);
    m(0x1808, 40000);
    m(0x1808, 39990);
    m(0x17FC, 0);
    CHECK(R.n == 1 && has(0x20000 + 39990 * 4, 0x20000 + 40001 * 4), "32-bit indices");
    if (s_fail)
        dump("elements");
}

static void case_stride0_inline(void)
{
    fresh();
    m(0x1720, 0x30000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 4, 0));
    m(0x17FC, 5);
    m(0x1810, (9u << 24) | 100);
    m(0x17FC, 0);
    CHECK(R.n == 1 && has(0x30000, 0x30010), "stride 0: one element");
    fresh();
    m(0x1720, 0x30000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 4, 16));
    m(0x17FC, 5);
    m(0x1818, 0x3F800000);
    m(0x1818, 0);
    m(0x17FC, 0);
    CHECK(R.n == 0, "inline array: %u ranges", R.n);
    /* The next draw reads its arrays again. */
    m(0x17FC, 5);
    m(0x1810, (1u << 24) | 0);
    m(0x17FC, 0);
    CHECK(R.n == 1 && has(0x30000, 0x30020), "after an inline draw");
}

/* SET_TEXTURE_FORMAT: DMA A, 2D, colour, levels, log2 width and height. */
static uint32_t tfmt(uint32_t color, uint32_t levels, uint32_t lu, uint32_t lv)
{
    return 1u | 2u << 4 | color << 8 | levels << 16 | lu << 20 | lv << 24;
}

static void case_textures(void)
{
    uint32_t ext, pal;

    fresh();
    m(0x1B00, 0x400000);                         /* stage 0 */
    m(0x1B04, tfmt(0x06u, 1, 6, 6));
    m(0x1B0C, 1u << 30);                         /* enabled */
    m(0x1B00 + 0x40, 0x500000);                  /* stage 1: not enabled */
    m(0x1B04 + 0x40, tfmt(0x06u, 1, 6, 6));
    m(0x17FC, 5);
    m(0x17FC, 0);                                /* no vertices: still a draw */
    ext = nv2a_tex_extent(0x06u, 64, 64, 0, 1);
    CHECK(ext == 64 * 64 * 4, "extent %u", ext);
    CHECK(R.n == 1 && has(0x400000, 0x400000 + ext), "stage 0 only");
    /* P8 with its palette (256 entries). */
    fresh();
    m(0x1B00 + 0x80, 0x600000);                  /* stage 2 */
    m(0x1B04 + 0x80, tfmt(NV2A_TEX_P8, 1, 5, 5));
    m(0x1B0C + 0x80, 1u << 30);
    m(0x1B20 + 0x80, 0x700000);                  /* palette: 256 entries */
    m(0x17FC, 5);
    m(0x17FC, 0);
    ext = nv2a_tex_extent(NV2A_TEX_P8, 32, 32, 0, 1);
    pal = 256 * 4;
    CHECK(R.n == 2 && has(0x600000, 0x600000 + ext) && has(0x700000, 0x700000 + pal),
          "P8 and its palette");
    if (s_fail)
        dump("textures");
}

static void case_cache(void)
{
    uint32_t ext = nv2a_tex_extent(0x06u, 64, 64, 0, 1);

    fresh();
    m(0x1B00, 0x400000);
    m(0x1B04, tfmt(0x06u, 1, 6, 6));
    m(0x1B0C, 1u << 30);
    m(0x17FC, 5);
    m(0x17FC, 0);
    m(0x17FC, 5);
    m(0x17FC, 0);
    CHECK(R.n == 1, "the same texture twice: %u ranges", R.n);
    m(0x1B00, 0x480000);                         /* rebound */
    m(0x17FC, 5);
    m(0x17FC, 0);
    CHECK(R.n == 2 && has(0x480000, 0x480000 + ext), "rebound texture");
    m(0x1B0C, 0);                                /* disabled */
    m(0x17FC, 5);
    m(0x17FC, 0);
    CHECK(R.n == 2, "disabled stage listed");
    m(0x1B0C, 1u << 30);
    nv2a_pipe_ranges_clear(&R);                  /* the next segment */
    nv2a_pipe_track_segment(&T);
    m(0x17FC, 5);
    m(0x17FC, 0);
    CHECK(R.n == 1 && has(0x480000, 0x480000 + ext), "listed again next segment");
    /* A wider read from the same start is listed; a narrower one is not. */
    fresh();
    m(0x1720, 0x8000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 3, 12));
    m(0x17FC, 5);
    m(0x1810, (2u << 24) | 0);
    m(0x17FC, 0);
    m(0x17FC, 5);
    m(0x1810, (5u << 24) | 0);
    m(0x17FC, 0);
    m(0x17FC, 5);
    m(0x1810, (1u << 24) | 0);
    m(0x17FC, 0);
    CHECK(R.n == 2 && has(0x8000, 0x8000 + 36) && has(0x8000, 0x8000 + 72),
          "same start: %u ranges", R.n);
    if (s_fail)
        dump("cache");
}

static void draw(uint32_t first, uint32_t count)
{
    m(0x17FC, 5);
    m(0x1810, ((count - 1u) << 24) | first);
    m(0x17FC, 0);
}

static int covers(uint32_t lo, uint32_t hi)
{
    nv2a_pipe_ranges_merge(&R);
    return nv2a_pipe_ranges_contains(&R, lo, hi);
}

static void case_spans(void)
{
    fresh();
    m(0x1720, 0x10000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 3, 12));
    draw(0, 3);
    draw(10, 3);                                 /* disjoint: one batch span */
    CHECK(covers(0x10000, 0x10000 + 12 * 12 + 12), "merged span 0..12 not covered");
    m(0x1720, 0x10000);                          /* the same offset: span kept */
    draw(20, 1);
    CHECK(covers(0x10000, 0x10000 + 20 * 12 + 12), "span after a repeated offset");
    m(0x1720, 0x20000);                          /* moved: a new span */
    draw(5, 1);
    CHECK(!covers(0x20000, 0x20000 + 12), "new offset kept the old span start");
    CHECK(covers(0x20000 + 60, 0x20000 + 72), "moved array");
    nv2a_pipe_ranges_clear(&R);
    nv2a_pipe_track_segment(&T);
    draw(7, 1);
    CHECK(R.n == 1 && has(0x20000 + 84, 0x20000 + 96), "span after a segment start");
    if (s_fail)
        dump("spans");
}

static void case_more_tex(void)
{
    Nv2aPipeRanges tex;
    uint32_t face, ext;

    memset(&tex, 0, sizeof tex);
    nv2a_pipe_ranges_clear(&tex);
    fresh();
    T.tex_out = &tex;
    m(0x1720, 0x8000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 3, 12));
    m(0x1B00, 0x400000);
    m(0x1B04, tfmt(0x06u, 1, 4, 4) | 1u << 2);   /* cube, 16x16 faces */
    m(0x1B0C, 1u << 30);
    draw(0, 1);
    face = nv2a_tex_extent(0x06u, 16, 16, 0, 1);
    ext = 5u * nv2a_tex_face_stride(0x06u, 16, 16, 0, 1) + face;
    CHECK(R.n == 1 && has(0x8000, 0x800C), "arrays stay in out");
    CHECK(tex.n == 1 && tex.r[0].lo == 0x400000 && tex.r[0].hi == 0x400000 + ext,
          "cube: six faces, %u ranges", tex.n);
    /* A new program redoes the stage (and finds it as it was: no repeat). */
    m(0x1E70, 0);
    draw(0, 1);
    CHECK(tex.n == 1, "program change listed a repeat: %u", tex.n);
    /* 4096x4096 A8R8G8B8 is 64 MB: past RANGE_MAX, left out. */
    m(0x1B04, tfmt(0x06u, 1, 12, 12));
    draw(0, 1);
    CHECK(tex.n == 1 && T.skipped >= 1, "huge texture listed (%u, skipped %u)", tex.n,
          T.skipped);
    T.tex_out = NULL;
    nv2a_pipe_ranges_free(&tex);
}

static void case_persist(void)
{
    fresh();
    m(0x17FC, 0);                                /* END without BEGIN */
    CHECK(T.draws == 0 && R.n == 0, "a stray END drew");
    m(0x1720, 0x8000);
    m(0x1760, vfmt(NV2A_VTX_FLOAT, 3, 12));
    m(0x17FC, 5);
    m(0x1810, (2u << 24) | 0);
    m(0x17FC, 0);
    nv2a_pipe_ranges_clear(&R);                  /* the next segment */
    nv2a_pipe_track_segment(&T);
    m(0x17FC, 5);
    m(0x1810, (2u << 24) | 3);
    m(0x17FC, 0);
    CHECK(R.n == 1 && has(0x8000 + 36, 0x8000 + 5 * 12 + 12), "registers carry over");
    CHECK(T.draws == 2, "draws %u", T.draws);
}

int main(void)
{
    case_ranges();
    case_arrays();
    case_elements();
    case_stride0_inline();
    case_textures();
    case_cache();
    case_spans();
    case_more_tex();
    case_persist();
    nv2a_pipe_ranges_free(&R);
    printf("%s\n", s_fail ? "pipe_track: FAIL" : "pipe_track: ok");
    return s_fail != 0;
}
