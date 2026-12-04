# Texture dump (`XRTD`)

`RECOMP_DEBUG=tex_dump=<dir>` makes the Metal and D3D11 backends write every
texture they upload into `<dir>` (created if missing), once per texel hash.
It is how an owner sees what a game draws and gets the decoded texels a
texture pack ([texture-pack.md](texture-pack.md)) is built from. The dump
holds the game's own texels: it stays on the machine of the owner of the
game files and is not something to distribute.

The CPU rasteriser has no uploads; under the same entry it keeps writing its
first-use BMPs with the value as a file prefix, and says once that it does
not write this dump.

## Key

The file name is the upload's texel hash, the one the backend's texture
cache uses and passes to the pack lookup (texture-pack.md, "Key"), as 16
upper-case hex digits. A dumped `<hash>` is the key of the pack entry that
would replace that texture. A P8 texture's hash has its palette folded in
(`nv2a_stage_hash`), so an entry built from its dump replaces that one palette:
the same indices under another palette are another hash and another dump.
Its sidecar also names the index plane's own hash (`plane_hash`), the key of
a recolour pack entry that serves every palette. A mipped texture's sidecar
names the hash of its level 0 alone (`top_hash`), the key a pack built from
the game's files has for it (texture-pack.md, "Level-0 key").

## Files

Per hash:

- `<hash>.xtd`: a 64-byte header, then the decoded texels.
- `<hash>.json`: the facts about the texture (below).

Per P8 index plane, with the first dumped texture of that plane:

- `<plane_hash>.xti`: the `.xtd` header with magic `XRTI`, the plane hash at
  +8 and the byte count at +48, then the guest's index bytes exactly as
  `plane_hash` hashed them (swizzled, every level packed, `nv2a_tex_extent`
  bytes). A reader checks the key with `nv2a_tex_hash` and unswizzles them
  itself. The indices cannot be read back from the decoded texels where a
  palette repeats a colour, and some games keep no readable file of the plane
  (a packed archive), so a recolour entry is built from this file. It is
  written once per plane; a later palette of the plane adds a `.json` and an
  `.xtd`, not a second `.xti`. Dumps from before it lack the file, and so
  can a reused directory: a plane whose address had already reached
  `NV2A_TEX_DUMP_VOLATILE` in the earlier run is skipped before the `.xti`
  write. A pack builder treats a missing `.xti` as "no recolour entry for
  this plane" and falls back to exact entries.

Rewritten at each summary (every 600 flips and at a normal exit), when
anything changed; a run stopped by a signal (SIGINT from a bench timeout)
keeps the last 600-flip summary's, the `.xtd` and `.json` files being
written at the upload:

- `counts.json`: `{"<hash>": <uploads>, ...}`, every upload of each hash the
  dump saw, repeats included.
- `volatile.json`: `[{"offset", "width", "height", "hashes": [8 hashes]}]`,
  the addresses the dump gave up on.
- `render_targets.json`: the targets a stage sampled (below).

Each file is written to `<name>.tmp` and renamed, so a killed run never
leaves half a file under its real name.

## `.xtd` layout

All fields little-endian.

```
offset  size  field
0       4     magic "XRTD"
4       4     version (1)
8       8     texel hash
16      4     width (level 0)
20      4     height (level 0)
24      4     levels
28      4     guest format (NV097_SET_TEXTURE_FORMAT_COLOR)
32      4     pitch (0 for swizzled and DXT)
36      4     flags: 1 swizzled, 2 linear, 4 DXT, 8 palette (P8)
40      4     first flip (the backend's present count when first seen)
44      4     data offset (64)
48      8     texel count, every level
56      8     reserved (0)
64      ...   texels
```

The texels are what `nv2a_tex_decode` produced: A8R8G8B8 words (B, G, R, A
in byte order), level 0 first, each level half the last in each axis (at
least 1), rows top to bottom. That is the payload layout of a raw pack
entry, so a dumped texture goes into a pack unchanged.

## `.json` sidecar

```json
{
  "hash": "1122334455667788",
  "width": 256, "height": 256, "levels": 9,
  "format": "DXT1", "format_id": 12, "pitch": 0,
  "layout": "dxt",
  "palette": false, "palette_len": 0,
  "wrap_u": "wrap", "wrap_v": "clamp_edge",
  "min_filter": "linear_mip_point", "mag_filter": "linear",
  "lod_min": 0, "lod_max": 8, "cube": false,
  "offset": "0x00A41000",
  "first_flip": 312,
  "texels": true,
  "bump": false,
  "rt": false,
  "drawn_2d": true
}
```

- `format`: the D3D name of the guest format, `LIN_` for the linear ones,
  `fmtXX` for one without a name; `format_id` is the register value.
- `layout`: `swizzled`, `linear` or `dxt`.
- `plane_hash`, `palette_argb`: a P8 texture's only (`"palette": true`),
  between `palette_len` and `wrap_u`. `plane_hash` is the hash of its index
  bytes alone (`nv2a_stage_plane_hash`, the key of a v5 recolour entry in
  texture-pack.md), 16 hex digits written like `hash`; `palette_argb` is the palette bound at the upload, one
  string of 8 hex digits (`AARRGGBB`) per entry, `palette_len` entries (256 at
  most). Older dumps lack both.
- `top_hash`: the hash of level 0 alone (`nv2a_stage_top_hash`), before
  `wrap_u`, for a swizzled or DXT texture of more than one level that is not
  a cube map; the pack's level-0 key. Absent otherwise (a one-level upload's
  `hash` is that hash already) and in older dumps, where a reader matches
  level 0's decoded texels instead.
- `wrap_u`, `wrap_v`: `wrap`, `mirror`, `clamp_edge`, `border`, `clamp`, as
  sampled.
- `min_filter`: `point`, `linear`, `point_mip_point`, `linear_mip_point`,
  `point_mip_linear`, `linear_mip_linear`, `convolution`; `mag_filter`:
  `point`, `linear`, `convolution`.
- `offset`: the guest address at the first upload.
- `texels`: whether a `.xtd` holds the texels (below).

The last three are what only a draw or a bind can tell, so they start false
or absent at the first upload and are rewritten by each summary that has
something new. A run that ends without its exit summary loses what it learnt
since the last one.

- `bump`: a draw read this hash as slopes for another stage (a bump or
  dot-product shader mode).
- `rt`: an address and size this hash was uploaded at were also **sampled** by
  a stage as a live render target, before or after the upload. Any of the
  addresses it sat at counts. Addresses compare on their low 27 bits, as the
  backends' target lookup does, so two windows onto the same memory match;
  width and height must be equal; the format is not compared, since a target
  has its own. It says nothing of a target only rendered to: a write-back the
  game reads as a plain texture (one the runtime decoded from guest memory
  because no live target served it) is not flagged unless that address and
  size were sampled live too, and under the `*_NO_RTT` debug keys no target is
  ever sampled, so nothing is flagged. A texture whose memory was later reused
  for a target of the same size is a false positive, which is why a build's
  rule may bring an `rt` entry back. The targets themselves are in
  `render_targets.json`; those past its table mark nothing.
- `drawn_2d`: `true` when every draw seen of the hash was 2D, `false` once one
  was not, and absent when no draw was seen, so a scene that only loaded a
  texture has no say. 2D is a pass-through batch, or a program batch whose
  sampled positions (at most about 33 vertices, evenly spaced) the vertex
  interpreter finds at one z and one w, that w a whole number from 1 to 1024
  (a screen layer) or, with the depth test off, the reciprocal of a whole number
  from 2 to 1024 (a near layer, such as Burnout 3's menus at w 0.1). An
  orthographic model with depths is not 2D, nor a flat quad at any other w
  (1.5). A batch with no vertices, inputs that could not be read or a program
  the interpreter cannot finish gives no answer, which leaves the fact as it
  was. This is about the batch and not the target: an element drawn flat into
  an offscreen target counts as 2D.

Old dumps have no `bump`: unknown, not false.

What these facts cannot promise:

- `drawn_2d` is of the batch as drawn, after draw merging (`merge_on` in
  `nv2a_pb_exec.c`). The samples are spread over the merged count, and Hor+ or
  the snap change what merges, so turning those on can change an answer.
- A pass-through batch always counts as 2D, so a game that transforms its 3D in
  software and submits it pre-transformed has that 3D class as `ui`.
- The facts can differ per backend. Metal drops a batch that writes nothing
  before the dump sees it; D3D11 counts it.
- A run into a directory that already holds a dump starts over for each hash it
  uploads: the first upload's sidecar has `bump` and `rt` false and no
  `drawn_2d`, whatever the old file held, until this run learns them again. A
  hash this run never uploads keeps its old file. Dump each scene to its own
  directory; an inventory merges them.

## `render_targets.json`

```json
{
  "targets": [
    {"offset": "0x03A00000", "width": 640, "height": 480, "format_id": 7, "binds": 918}
  ],
  "dropped_binds": 0
}
```

Each distinct target (offset on its low 27 bits, size, format) a stage sampled,
with its binds over the run. The table holds 1024; `dropped_binds` counts the
binds of targets past it, which have no row and mark no `rt`, and a nonzero
count also shows in the summary line. These have no hash, so this list is the
only record of them; an inventory reads the `<hash>.json` files and does not
read this file, since no pack entry could match a row. It is a diagnostic.

## What is not written

Counted in the summary instead:

- **Linear textures**: the sidecar only, `"texels": false`. Linear textures
  are movie frames and CPU-written surfaces, which a pack leaves out.
- **Volatile addresses**: one guest address and size (offset, width, height)
  that took more than 8 distinct hashes is given up on. Its first 8 stay
  written; it is named in `volatile.json`, and nothing more of it is
  written, not even a hash seen there before. A palette or a few animation
  frames swapped in place stay under the limit; a surface the CPU rewrites
  each frame does not.
- **Render targets**: a stage bound to a render target has no guest texels
  to hash, so it has no `<hash>.json` or `.xtd` and no pack entry. Binds and
  distinct targets (up to 1024) are counted, and each is one row of
  `render_targets.json` (above).
- **Over size**: a texture wider or taller than a pack entry may be (16384).

## Limits and errors

- **Byte cap**: one run writes at most 2048 MiB of `.xtd` files
  (`NV2A_TEX_DUMP_MAX_BYTES`, header and texels). That is far past a
  title's texture set; a BLiNX 2 level with its hub is about 25 MB. At the
  cap the dump stops with one line, `[TEXDUMP] dump stopped: it reached its
  2048 MiB cap; ...`. The uploads after it are only counted, and the
  summary line ends in `; stopped: <why>`. The same happens when the dump
  cannot grow its tables (out of memory).
- **A failed write** counts as an error and leaves the hash unwritten, so
  its next upload tries again, up to 3 times. A `.xtd` whose sidecar could
  not be written is removed: a `.xtd` never sits without its `.json`.
- **The exit summary** waits about 200 ms for the dump's lock. On Windows,
  `ExitProcess` can end the walker thread while it holds the lock. When the
  lock does not come, the summary is skipped with one line, and
  `counts.json` stays as the last 600-flip summary wrote it.

## The log

On: `[TEXDUMP] dumping each uploaded texture once per hash to <dir>`. Every
600 flips and at exit:

```
[TEXDUMP] flip 1800: 412 written (5321040 texels), 30211 repeat uploads, 3 linear (sidecar only), 2 volatile addresses (118 uploads skipped), 2400 render-target binds skipped (4 targets), 0 over size, 0 errors; <dir>
```

A directory that cannot be made turns the dump off with one line. Off, the
backends' only added work per upload is one test.

## The magnification trace

`RECOMP_TRACE=tex_mag` records how far each texture is ever magnified on
screen, what its upscale can be for. It works with or without the dump. With
the dump, each hash's `<hash>.json` also has these fields, last, rewritten by
every summary:

```
"mag_max": 12.000,     highest host pixels per source texel, of any draw
"mag_scale1": 4.000,   mag_max / render_scale
"mag_p90": 3.000,      what 9 draws in 10 stay at or under
"mag_scale1_p90": 1.000, mag_p90 / render_scale, the figure a pack is built for
"mag_draws": 3127,     readings folded in, one per draw and hash
"render_scale": 3,
"uv_span_u": 4.016,    repeats across one draw covered, what 9 draws in 10 stay at or under
"uv_span_v": 2.000,    the same down
"uv_span_u_max": 12.500, the most of any draw, across
"uv_span_v_max": 3.000,  and down
"uv_span_draws": 2980  span readings folded in
```

The `uv_span_*` keys say whether a draw relies on the texture repeating, per
axis, which the address mode cannot: WRAP is a game's default for most 3D
surfaces, a UV-unwrapped prop's too. A span is how far the stage's normalised
coordinate ran over one draw, in repeats of the texture, at the sampled quads
(1/64 steps). A texture drawn once stays at or under 1 on both axes; a tile
reads over 1 on the axes it repeats along, so a strip that wraps along u only
reads over 1 in u and under it in v. Readings are binned by quarter octave
(2^-6 to 2^12) like the magnification, for the p90. A hash with span readings
and no magnification reading (a pre-transformed draw whose triangles have no
area) has the span keys only, never a figure of 0.

The maximum is one draw's word: a sliver, or a texture stretched over a seam,
reads tens to millions of pixels per texel on a texture every other draw shows
at a fraction of that. The p90 comes from each hash's count of readings by
quarter octave (2^-8 to 2^20): it is the largest reading of the quarter octave
that holds it, so a real reading, at most 19% over the exact p90, and exact
when that quarter octave's readings agree (a 1:1 texture reads 1.000).

Without it, each hash gets one line at exit:
`[TEXDUMP] mag <hash> mag_max=... mag_scale1=... mag_scale1_p90=... draws=...
render_scale=... uv_span_u=... uv_span_v=... span_draws=...`, the mag fields
only with magnification readings and the span fields only with span readings.
Each summary and exit print `[TEXDUMP] tex_mag: N textures, highest X (<hash>),
K draws past the frame's slots; an upper bound: occluded fragments count`,
N counting the hashes with magnification readings.

Under the trace the combiner shader of a program batch takes one variant
(`NV2ACombinerState.tex_mag`, in its cache key, so the stock text is untouched)
that reads each 2D stage's unclamped LOD and keeps the largest with an atomic,
at one 2x2 quad in each 8x8 screen tile, in a slot per draw id and stage of a device
buffer read a frame or more behind (8192 draws a frame; more are counted). The
slot holds `(32 - lod) * 1024`, so `2^-lod` is the pixels per texel of what is
bound; a source texel is `scale` texels of a pack entry, so the fold multiplies
by the entry's scale. A pre-transformed batch takes no variant: its figure comes
from up to 64 of its triangles on the CPU (`nv2a_tex_mag_triangle`).

The same quads take the repeat span. After its 4 LOD slots, each draw has 4
per stage (20 in all, `NV2A_TEX_MAG_SLOTS`): u's highest and lowest step, then
v's. A step is `q = floor(t * 64) + 2^24` of the coordinate `t` the sampler
wraps (`uv * tex_scale`, before the snap); the shader max's `q + 1` into the
highest and `2^25 - q` into the lowest, so every slot is a max and a cleared
one is no sample. The decode is `(q_hi - q_lo) / 64` with `q_hi` the stored
`q + 1`. A coordinate past 2^18 repeats, or NaN, is not taken. Only true 2D
stages take a span: cube, 3D, bump-env and dot-product stages read no
coordinate the texture repeats along. A pre-transformed batch has its span
from the same triangles' vertices: at most 64 of them, and not stepped to
1/64.

A span is a lower bound. Only one 2x2 quad per 8x8 tile is sampled, so a
draw smaller than a tile may be missed, and up to about 7 pixels' worth of
coordinate is lost at each edge of a draw.

The sampled pixels are a whole quad, never one pixel of it: an LOD comes from
the derivatives across its quad, and the compiler may move the LOD into the
branch. Taken where one pixel of a quad runs alone, it read the other three's
stale values: zero gradients, so no figure at all for most textures, or one off
by the render scale times the texture's width.

Not measured: 3D, cube, dot-mapped stages and the stage a bump map offsets
(the bump map itself is a 2D stage and has a figure, though no pack uses it), and batches that don't
reach the combiner shader or are not triangles. The figure is an upper bound:
an occluded fragment counts. Off, the only added work is one test per draw.
