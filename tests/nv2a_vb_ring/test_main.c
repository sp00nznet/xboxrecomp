/* The D3D11 vertex ring (nv2a_vb_ring.h). The invariant: every byte a draw
 * references is written after the last discard before that draw. The
 * backend keeps it with one reservation per batch, so this replays batches
 * through a model of the ring, with a discard counter as the buffer's
 * generation, and checks that each batch's pieces all carry the generation
 * its draw reads. The old scheme (pieces mapped one by one past a quarter
 * of the ring) is replayed too, to show the model catches the ring-wrap bug. */
#include "nv2a_vb_ring.h"

#include <stdio.h>

static int fails;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } \
} while (0)

#define RING (8u << 20)

/* BLiNX 1's skinned ice-stage batch in miniature: a native block, five
 * float4 streams, then the indices. */
static const uint32_t k_pieces[] = {312444, 46288, 46288, 46288, 46288, 46288, 39042};
#define NPIECES (sizeof k_pieces / sizeof k_pieces[0])

struct ring {
    uint32_t size, pos, gen;   /* gen: discards so far */
};

static uint64_t bound_of(const uint32_t *pieces, unsigned n)
{
    uint64_t b = 0;
    unsigned i;
    for (i = 0; i < n; i++)
        b += pieces[i] + 15u;
    return b;
}

/* The fixed scheme: one map of the bound, pieces carved from it. Returns 1
 * when every piece is in the generation the draw reads and inside the map. */
static int batch_one_map(struct ring *r, const uint32_t *pieces, unsigned n)
{
    uint64_t bound = bound_of(pieces, n);
    uint32_t at, used = 0, off, i;
    int wrap, ok = 1;
    if (bound > r->size) {
        uint32_t size = nv2a_vb_ring_grow(r->size, (uint32_t)bound);
        if (!size)
            return 0;
        r->size = size;
        r->pos = 0;
        r->gen++;              /* a new buffer: as fresh as a discard */
    }
    at = nv2a_vb_ring_at(r->pos, r->size, (uint32_t)bound, 16, &wrap);
    if (wrap)
        r->gen++;
    for (i = 0; i < n; i++) {
        if (!nv2a_vb_ring_sub(used, (uint32_t)bound, pieces[i], &off))
            ok = 0;
        else
            used = off + pieces[i];
        if (at + used > r->size)
            ok = 0;
    }
    r->pos = at + used;
    return ok;
}

/* The old scheme: one map per piece. Returns 1 when no piece was orphaned
 * by a later piece's discard. */
static int batch_per_piece(struct ring *r, const uint32_t *pieces, unsigned n)
{
    uint32_t first_gen = 0, i;
    int wrap, ok = 1;
    for (i = 0; i < n; i++) {
        uint32_t at = nv2a_vb_ring_at(r->pos, r->size, pieces[i], 16, &wrap);
        if (wrap)
            r->gen++;
        if (i == 0)
            first_gen = r->gen;
        else if (r->gen != first_gen)
            ok = 0;
        r->pos = at + pieces[i];
    }
    return ok;
}

static void test_at(void)
{
    int wrap;
    CHECK(nv2a_vb_ring_at(0, RING, 100, 16, &wrap) == 0 && !wrap);
    CHECK(nv2a_vb_ring_at(1, RING, 100, 16, &wrap) == 16 && !wrap);
    CHECK(nv2a_vb_ring_at(RING - 112, RING, 112, 16, &wrap) == RING - 112 && !wrap);
    CHECK(nv2a_vb_ring_at(RING - 100, RING, 100, 16, &wrap) == 0 && wrap);   /* rounds up past the end */
    CHECK(nv2a_vb_ring_at(RING, RING, 1, 16, &wrap) == 0 && wrap);
}

static void test_sub_grow(void)
{
    uint32_t off;
    CHECK(nv2a_vb_ring_sub(0, 100, 100, &off) && off == 0);
    CHECK(nv2a_vb_ring_sub(1, 116, 100, &off) && off == 16);
    CHECK(!nv2a_vb_ring_sub(1, 115, 100, &off));
    CHECK(nv2a_vb_ring_grow(RING, RING + 1) == 2 * RING);
    CHECK(nv2a_vb_ring_grow(RING, 3 * RING) == 4 * RING);
    CHECK(nv2a_vb_ring_grow(RING, NV2A_VB_RING_MAX) == NV2A_VB_RING_MAX);
    CHECK(nv2a_vb_ring_grow(RING, NV2A_VB_RING_MAX + 1u) == 0);
}

/* Every start position near the end, one batch each: the one map never
 * orphans a piece, the old scheme does at some of them. */
static void test_batch_near_end(void)
{
    uint64_t b = bound_of(k_pieces, NPIECES);
    uint32_t pos;
    int old_bad = 0;
    for (pos = RING - (uint32_t)b - 4096; pos <= RING; pos += 4) {
        struct ring r = {RING, pos, 0}, o = {RING, pos, 0};
        CHECK(batch_one_map(&r, k_pieces, NPIECES));
        CHECK(r.pos <= RING);
        old_bad += !batch_per_piece(&o, k_pieces, NPIECES);
    }
    CHECK(old_bad > 0);
}

/* A frame's worth of mixed batches, many laps of the ring: no batch ever
 * spans a discard. */
static void test_laps(void)
{
    struct ring r = {RING, 0, 0};
    uint32_t seed = 1506, k;
    for (k = 0; k < 20000; k++) {
        uint32_t pieces[8], n, i;
        seed = seed * 1103515245u + 12345u;
        n = 1 + (seed >> 28) % 8;
        for (i = 0; i < n; i++) {
            seed = seed * 1103515245u + 12345u;
            pieces[i] = 16 + (seed >> 8) % (k % 7 ? 60000u : 900000u);
        }
        CHECK(batch_one_map(&r, pieces, n));
    }
    CHECK(r.gen > 10);
    CHECK(r.size == RING);
}

/* A batch larger than the ring grows it and still lands in one map. */
static void test_oversize(void)
{
    struct ring r = {RING, RING / 2, 0};
    const uint32_t big[] = {6u << 20, 6u << 20, 1u << 20};
    CHECK(batch_one_map(&r, big, 3));
    CHECK(r.size == 16u << 20 && r.gen == 1);
    CHECK(batch_one_map(&r, k_pieces, NPIECES));
}

int main(void)
{
    test_at();
    test_sub_grow();
    test_batch_near_end();
    test_laps();
    test_oversize();
    if (fails) {
        fprintf(stderr, "nv2a_vb_ring: %d failure(s)\n", fails);
        return 1;
    }
    printf("nv2a_vb_ring: ok\n");
    return 0;
}
