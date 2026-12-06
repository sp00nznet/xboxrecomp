/*
 * nv2a_xbr.h - the integer xBR pixel-art scaler, in C.
 *
 * A port of xboxrecomp-cli's enhance/scaler.py (Hyllian's edge-directed
 * kernel, levels 1 and 2, scales 2 to 4, alpha as a fourth channel): the
 * same colour distance, the same equality threshold and the same corner
 * decisions. The weights of the output pixels a corner's line cuts are
 * the exact areas in 16-bit fixed point rather than the CLI's rationals,
 * so a blended pixel can differ from the CLI's by one level; the flat and
 * hard-edged pixels are the same.
 *
 * Used where a provider has no better image for a part of a texture
 * (nv2a_glyph_pages: a cell no glyph entry knows). Not thread-safe: one
 * scratch buffer is kept between calls (the upload thread's).
 */
#ifndef NV2A_XBR_H
#define NV2A_XBR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Scale the w x h A8R8G8B8 image `in` by s (2, 3 or 4) into `out`
 * ((w * s) x (h * s), row pitch out_pitch texels); level 1 keeps to the
 * 45-degree line, 2 also takes the 2:1 slopes. Edges replicate. Returns 0
 * for a scale outside 2..4 (out untouched). */
int nv2a_xbr_scale(const uint32_t *in, uint32_t w, uint32_t h, unsigned s, int level,
                   uint32_t *out, uint32_t out_pitch);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_XBR_H */
