/*
 * nv2a_glyph_pages.h - glyph-cache pages drawn at the render scale;
 * a provider of nv2a_host_image.h.
 *
 * Some games draw their text as they run: each new character's bitmap is
 * copied into the next cell of a texture page (Auto Modellista: 2-bit
 * 20x20 glyphs in 22x22 cells of a 256x256 P8 page), and every character
 * on screen is a quad sampling its cell. Nothing fixed keys such a page,
 * so no texture pack entry can replace it. This provider recognises one by
 * its content and draws it at the live render.scale from a glyph file.
 *
 * The glyph file (docs/formats/glyph-pages.md; xboxrecomp-cli `enhance
 * glyphs` builds it from the game's own glyph data and an outline font)
 * gives the page's format and geometry and, per glyph, a key
 * (nv2a_tex_hash, nv2a_backend_common.h, of the glyph's index bytes) and
 * one image per scale. An image's byte is a level on one ramp of four
 * palette indices the header names (AM: 0 transparent, 1 border, 2 AA,
 * 3 fill): 0 the first; 1..127 the border over the first; 128..255 the
 * fill over the border through the AA index. The upload colours it with
 * the palette the game has bound (nv2a_tex_pack_recolour_texels),
 * so a style's own palette still sets the text's colours.
 *
 * A page is taken only when every texel is at most the file's max index,
 * every cell's gutter (past the glyph box) and every texel past the last
 * full cell are 0, and at least one cell is a known glyph; anything else
 * is declined and goes up from the guest as without the provider. A cell
 * no entry knows (and every cell at a scale the file lacks) is scaled by
 * the integer xBR (nv2a_xbr.h), nearest past 4x; render.scale 1 is
 * declined (stock); nv2a_host_image_get never asks past
 * NV2A_STAGE_LOD_SCALE_MAX (15) nor takes a page past the GPU's side. A
 * page's composition is kept by its index bytes and scale (a few pages),
 * so a palette animation over the same indices costs one LUT pass per
 * upload, not a new composition.
 *
 * Not thread-safe: load and unload before the guest starts or on the
 * walker at a flip; the provider runs on the upload thread.
 */
#ifndef NV2A_GLYPH_PAGES_H
#define NV2A_GLYPH_PAGES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NV2A_GLYPH_MAGIC    "XRGL"
#define NV2A_GLYPH_VERSION  1u
#define NV2A_GLYPH_HDR      80u
#define NV2A_GLYPH_ROW      16u
#define NV2A_GLYPH_SCALES   4u
#define NV2A_GLYPH_MAX      65536u

/* Load `path` (UTF-8) and register the provider. Returns the glyph count,
 * or -1 with the reason in err (nothing loaded, no provider). A second
 * load replaces the first. */
int nv2a_glyph_pages_load(const char *path, char *err, size_t errlen);
/* Drop the file and the provider (bumps the pack generation when one was
 * registered). */
void nv2a_glyph_pages_unload(void);

/* The loaded file, for the log line: glyphs, cell size, scales. 0 / empty
 * when none. */
unsigned nv2a_glyph_pages_count(void);
void nv2a_glyph_pages_geometry(uint32_t *cell_w, uint32_t *cell_h);
unsigned nv2a_glyph_pages_scales(unsigned *out, unsigned n);

/* RECOMP_TRACE=glyphs: one line per page composed (cells found, unknown,
 * empty, the scale). */
void nv2a_glyph_pages_set_trace(int on);

/* Counts of the last page answered, for the tests: found, unknown (xBR),
 * empty cells; since the load, pages composed, pages answered from a kept
 * composition under a new palette (recoloured) and pages declined. */
struct nv2a_glyph_pages_stats {
    unsigned found, unknown, empty;
    uint64_t pages, recoloured, declined;
};
void nv2a_glyph_pages_stats(struct nv2a_glyph_pages_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_GLYPH_PAGES_H */
