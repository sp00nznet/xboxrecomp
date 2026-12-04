# Glyph file (`.xrgl`)

A glyph file lets the runtime draw a game's **glyph-cache pages** at the
render scale (`textures.glyphs`, [config.md](../runtime/config.md)). Some
games draw their text as they run. Each new character's bitmap is copied
into the next free cell of a texture page, and each character on screen is
a quad that samples its cell. Auto Modellista does this with 2-bit 20x20
glyphs, in 22x22 cells of a 256x256 P8 page.

Such a page has no fixed bytes, so a texture pack ([texture-pack.md](texture-pack.md))
cannot key it. A glyph file keys each **cell** instead: by the hash of the
glyph's bitmap. For each glyph it holds an image, redrawn from an outline
font at the scales it was built for. `xbr enhance glyphs` builds the file
from the game's own glyph data. The runtime reads it in
`src/kernel/nv2a_glyph_pages.c`.

All integers are little-endian.

## Header (80 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic `"XRGL"` |
| 4 | 4 | version, 1 |
| 8 | 4 | page width (a power of two, up to 4096) |
| 12 | 4 | page height (a power of two, up to 4096) |
| 16 | 4 | guest format: `0x0B` (P8, swizzled), the one format whose texels are palette indices |
| 20 | 4 | cell width, in guest texels |
| 24 | 4 | cell height |
| 28 | 4 | glyph width, at most the cell width. Cell columns past it are the gutter. |
| 32 | 4 | glyph height, at most the cell height |
| 36 | 4 | max index: the highest palette index a glyph uses |
| 40 | 4 | scale count, 1 to 4 |
| 44 | 16 | scales, u32 each, rising within 2..16. Unused slots are 0. |
| 60 | 4 | glyph count, 1 to 65536 |
| 64 | 4 | the ramp: four palette indices, u8 each: transparent, border, AA, fill. Each is at most the max index. |
| 68 | 12 | reserved, 0 |

## Index (16 bytes per glyph, from offset 80, sorted by key)

Characters whose glyph bitmaps are identical share a key, so the file holds
one image for them: the first one the builder draws (in set order, then
code order) wins.

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | key: `nv2a_tex_hash` (seed `0xCBF29CE484222325`) over the glyph's `glyph width x glyph height` index bytes, one byte per texel, row-major. This is the same hash as the texture pack's (`xboxrecomp_cli.enhance.texhash`). |
| 8 | 8 | offset of the glyph's images |

Keys are unique.

## Images

A glyph's images follow one another, one per scale in header order. The
image for scale S is `(cell width x S) x (cell height x S)` bytes, and
covers the whole cell, gutter included, so an outline may run past the
stock glyph box. Each byte is a level on the ramp:

| Byte | Meaning |
|---|---|
| 0 | the transparent index |
| 1..127 | the border over transparent, weight `round(v x 255 / 127)` |
| 128..255 | the fill over the border, through the AA index. With `t2 = 2 x (v - 128)`: below 127 it is border to AA, weight `round(t2 x 255 / 127)`; otherwise AA to fill, weight `round((t2 - 127) x 255 / 127)`. |

At upload, each (index a, index b, weight w) is coloured with the palette
the game has bound. Every A8R8G8B8 channel takes
`(pal[a] x (255 - w) + pal[b] x w + 127) / 255`, the blend of the texture
pack's recolour entries. So a style's palette still sets the text's
colours: AM's blue-grey border, a grey caption style, or any other.

The border's edge is a special case. When the transparent entry's alpha is
0, a level in 1..127 keeps the border's RGB and scales only its alpha. The
blend runs on straight alpha, and fading the RGB towards the transparent
entry's (usually black) would darken the fringe.

One byte per texel keeps a file small. A Japanese set of about 2000 glyphs
at scales 2 to 4 is near 26 MB.

## How the runtime uses it

**Which pages it takes.** The provider is offered a texture when it has the
file's format, size and one level, and `render.scale` is 2 or more. The
runtime unswizzles the indices and takes the page only when all of these
hold:
- every texel is at most the max index;
- every gutter texel is 0, and so is every texel past the last full cell;
- at least one cell's key is in the file.

Anything else goes up from the guest as stock, so the game's other P8
textures of the same size are never taken.

**How it draws a page.**
- A cell with a known key gets that glyph's image at the live scale.
- An all-zero cell stays index 0 (the output starts filled with palette
  entry 0, whatever its colour).
- Any other cell is decoded through the palette and scaled by the integer
  xBR (`nv2a_xbr.c`, a port of the CLI's `enhance/scaler.py`). For a scale
  above 4 the xBR result is then scaled by nearest.
- At a scale the file lacks, every non-empty cell takes the xBR.
- The runtime keeps a few compositions, keyed by the page's index bytes and
  the scale (a declined page too). A palette animation over the same
  indices, such as a blinking prompt, then costs one pass through the
  level LUT per upload rather than a new composition.

The answer goes up as a pack entry would, at `width x scale`.

**When the page goes up again.** The texture is re-uploaded when the page's
bytes or palette change, which happens when the game adds a glyph. It is
also re-uploaded when `render.scale` changes, because `nv2a_host_image_flip`
bumps the pack generation.
