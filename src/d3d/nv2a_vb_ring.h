/**
 * The D3D11 backend's vertex ring, free of D3D so tests/nv2a_vb_ring can
 * run it on every host.
 *
 * The ring is one DYNAMIC buffer. A map that fits before the end is a
 * WRITE_NO_OVERWRITE: the GPU may still be reading earlier bytes, and the
 * new ones go after them. One that does not fit goes at 0 and is a
 * WRITE_DISCARD: the driver hands back a fresh buffer and keeps the old one
 * alive for the draws already queued on it. A draw queued after the
 * discard, though, reads the new buffer, so anything it references that was
 * written before the discard is gone (orphaned) and it reads undefined data
 * there.
 *
 * The invariant: every byte a draw references is written after the last
 * discard before that draw. The backend keeps it by giving each batch one
 * map (one reservation) for all of its streams and its indices, sized by an
 * upper bound of what they take with their alignment, so a wrap can only
 * fall before a batch's first byte. A batch larger than the ring grows the
 * ring to fit it. Before this, the streams of batches above a quarter of the
 * ring were mapped one by one, a wrap landed between two, and BLiNX 1's
 * skinned meshes lost their bone weights, colours and UVs for a frame and
 * drew as screen-wide slabs.
 */
#ifndef XBOXRECOMP_NV2A_VB_RING_H
#define XBOXRECOMP_NV2A_VB_RING_H

#include <stdint.h>

/* The ring never grows past this: no NV2A batch comes near it (65536
 * vertices of 16 streams at the widest stride is 256 MB). */
#define NV2A_VB_RING_MAX (512u << 20)

/* Where a reservation of `need` bytes goes; *wrap is 1 when it goes at 0
 * (the map that discards). The caller checks need <= size first. */
static inline uint32_t nv2a_vb_ring_at(uint32_t pos, uint32_t size, uint32_t need,
                                       uint32_t align, int *wrap)
{
    uint64_t at = ((uint64_t)pos + align - 1) / align * align;
    *wrap = at + need > size;
    return *wrap ? 0u : (uint32_t)at;
}

/* A 16-aligned piece of `bytes` in a reservation of `cap` with `used` taken:
 * 1 and its offset, or 0 when it does not fit (the bound was wrong: the
 * caller skips the draw rather than map outside the reservation). */
static inline int nv2a_vb_ring_sub(uint32_t used, uint32_t cap, uint32_t bytes,
                                   uint32_t *off)
{
    uint64_t o = ((uint64_t)used + 15u) & ~(uint64_t)15u;
    if (o + bytes > cap)
        return 0;
    *off = (uint32_t)o;
    return 1;
}

/* The ring size for a batch of `need` bytes that does not fit in `size`:
 * the next power of two that holds it, 0 past NV2A_VB_RING_MAX. */
static inline uint32_t nv2a_vb_ring_grow(uint32_t size, uint32_t need)
{
    uint64_t s = size ? size : 1u;
    while (s < need)
        s <<= 1;
    return s > NV2A_VB_RING_MAX ? 0u : (uint32_t)s;
}

#endif
