# Writing a Render Back End

The pushbuffer executor draws into guest memory with a CPU rasteriser. A game
project can register a back end instead and draw with any graphics API. This
page is for the person writing one. The interface itself is documented in
`src/kernel/nv2a_backend.h`, and the executor behind it in
[Pushbuffer Executor](pushbuffer-executor.md).

Complete renderers live in forks and game projects, not in this tree
([#306](https://github.com/sp00nznet/xboxrecomp/issues/306)). What is written
here was learned from a Direct3D 11 and a Vulkan back end in such a fork. Both
are compared with the CPU rasteriser picture by picture, so "has to" below means
that the pictures differ without it. Where something is only advice, it says so.

## The Smallest One

```c
#include "nv2a_backend.h"

static void my_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    /* fill the clip rectangle of the target for s->color_va */
}

static void my_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    /* b->count vertices, three to a triangle, in surface pixels */
}

static void my_flip(void)
{
    /* the frame is over: submit, drop what was not used for a while */
}

static void my_present_sync(void)
{
    /* the surface the flip shows, into guest memory; returns when it is there */
}

static const Nv2aBackend my_back_end = { my_clear, my_draw, my_flip };

void my_back_end_start(void)          /* before the title runs */
{
    nv2a_backend_register_with_present_sync(&my_back_end, my_present_sync);
}
```

`RECOMP_PB_EXEC=1` has to be set, or nothing is called. Create the device on the
first call rather than in `my_back_end_start`: a title can run for a while before
it draws. If there is no usable device, or it is lost later, call
`nv2a_backend_register(NULL)` and the CPU rasteriser draws from then on. Do that
from `flip`, so that no frame is half one and half the other.

## Rules

Decided in [#306](https://github.com/sp00nznet/xboxrecomp/issues/306):

- **One thread.** Every callback runs on the thread that executes the pushbuffer,
  one at a time. What a callback is handed (vertices, state, texture) is only
  good until it returns: copy what the GPU reads later.
- **No GPU round trip per draw.** Record the draws of a frame and submit them
  together. Wait for the GPU only when guest memory needs a picture.
- **The window is the host's.** A back end draws surfaces and reads them back. The
  toolkit's window shows guest memory, so `present_sync` is all it takes to be
  seen: no window, no swap chain.

At a flip the order is `present_sync`, the window, a framebuffer dump if one was
asked for, then `flip`.

## Surfaces

- **A surface is its guest address and its shape.** A title reuses one block of
  memory for targets of several sizes. Keep one target for each address, pitch
  and pixel size, and do not resize one into another.
- **Take the width from the pitch.** `width` and `height` are the clip rectangle. A
  title narrows it to draw into a part of a surface, so a target of that size is
  too small for the next draw. `pitch / bytes_per_pixel` is the real width.
- **A new target starts from guest memory.** The title's CPU may have written it.
  Only a clear that covers all of it makes that unnecessary.
- **The title's CPU writes surfaces later too.** A hash of the guest bytes,
  compared once a frame before the target is drawn on or sampled, finds that.
- **Depth is 24 bits wide.** `z` is the depth buffer's own number, 0 to 16777215
  for `Z24S8` and 0 to 65535 for `Z16`. Divide both by 16777215 and the order is
  kept. Not every GPU has a D24S8 format. 32-bit float depth with stencil has
  room for the same 24 bits.
- **Depth is written whenever `depth_write` is on**, also with the depth test off.

## Vertices

- **Pixel centres are at 0.5**, as in Direct3D 11, Vulkan and Metal, so a position
  needs no half-pixel shift: `x / target width * 2 - 1`, and the same for `y`, which
  points down.
- **Give the GPU its w back.** `rhw` is 1/w. Put out `(x, y, z, 1) / rhw` as the clip
  position, so that colours and texture coordinates are interpolated in
  perspective. Passed with w = 1 they are linear on the screen, which bends the
  textures of large triangles.
- **Texture coordinates are in texels.** Divide them by the texture's size.
- **Clip z at `depth_min` and `depth_max`, not at 0..1.** The executor has clipped at
  the near plane, and the title's own range is the only other cut. Turn the API's
  depth clipping off (values clamp then) and cut with clip distances. Left on, it also
  cuts a flat quad drawn exactly at the far plane, when rounding puts it just past 1:
  that is where titles draw movies.

## Textures

- `nv2a_backend_decode_texture` turns any format the executor can sample into
  0xAARRGGBB. DXT1, DXT3 and DXT5 (`0x0C`, `0x0E`, `0x0F`) are BC1, BC2 and BC3 bytes as
  they lie in memory, so a GPU that has those can take them as they are.
- **Cache by address, size and format, and check the bytes.** Titles rewrite a
  texture in place, when they stream or animate one. The two back ends here hash
  each texture they use once a frame.
- **Look among the targets first.** A texture whose address lies inside a surface
  that was drawn is that picture (a glow, a reflection, a shadow), and guest memory
  has the old bytes until it is read back.
- **A target can be read while it is drawn to.** Sample a copy of it then.
- No texture (`texture` is NULL) draws the vertex colour alone.

## State

- **The alpha test is the shader's.** Compare `(int)(alpha * 255 + 0.5)` with
  `alpha_ref` as whole numbers. Compared as fractions, the edge of a cut-out moves.
- Blend factors, compare functions and stencil operations are OpenGL's numbers. A
  title can leave one unset: keep a default in the translation.
- Masks and the stencil reference are 8 bits. Cut them off at `0xFF`.
- For depth ranges, stencil and culling, see
  [Render Back Ends](pushbuffer-executor.md#render-back-ends), which also lists what is
  not passed on yet.

## Reading Back

Reading back is where a back end loses its time. apexJCL, Endlesscorpse and
Tzeentchnet measured it in
[#380](https://github.com/sp00nznet/xboxrecomp/issues/380) and #306: most of it is the
CPU waiting for the GPU, not the copy. How often a surface must be read back
is still open there. What the two back ends here do, as advice:

- At a flip, read back only the surface the window will show.
- Otherwise read a surface back when something needs its bytes: a texture that reads
  it in another layout, or another target over the same memory.
- Before reading back a target that was not drawn for a while, think of what the
  title may have put there since. Endlesscorpse traced a crash minutes into play to old
  pixels written over memory that the title had given to its sound (#380).

## Checking It

- `tests/nv2a_ffp_backend` has a fake back end that records every callback, and a test
  of the order they come in. Start there to see what a title's methods turn into.
- **Compare with the CPU rasteriser.** Send the same methods twice through
  `nv2a_pb_exec_method`, once without a back end and once with it, and compare the
  surface in guest memory after the flip. Allow a colour channel to be off by one or
  two, and a few pixels along an edge: GPUs round differently. A test that asks for
  equal pictures passes on one card and fails on the next.
- **Use a software device.** D3D11's WARP and Mesa's lavapipe draw without a
  graphics card, so the comparison runs on a build server too. Then run it on real
  cards of more than one maker.
- **Turn the API's validation on** in those runs. The pictures can be right on one
  driver by luck.
- **Test the poorest device you accept.** Switch off what only some cards have
  (D24S8, BC textures, depth clamp) and run the same pictures again.
- Then play a title with `RECOMP_FB_DUMP_FLIPS` both ways and look at the frames.
