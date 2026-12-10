/*
 * nv2a_host_image.h - host images for guest textures.
 *
 * A provider supplies the host image of a guest texture: given guest
 * memory, the stage (offset, format, size, palette) and the live
 * render.scale, it answers with a single-level A8R8G8B8 image of any size,
 * or declines. The Metal and D3D11 uploads ask the providers before the
 * texture pack (nv2a_tex_pack.h); an answer goes up at its own size and is
 * treated as a pack entry of that scale (nv2a_stage_pack_scale), so the LOD
 * and render.snap_2d see what they see for a pack. The guest texture and
 * the dump are untouched.
 *
 * Why it exists: a texture the game writes as it runs (Auto Modellista's
 * glyph-cache pages, the text of every menu) has no fixed bytes, so no
 * pack entry can key it; a provider that understands its content can still
 * draw it at the render scale (nv2a_glyph_pages.h is the first).
 *
 * With no provider (the default) nothing of this runs: the backends test
 * nv2a_host_image_count() and the upload is stock.
 *
 * An answer can change without the guest's bytes changing: a provider
 * added or removed, or a new render.scale. Both bump the pack generation
 * (nv2a_tex_pack_bump_gen), so every cached texture goes up again;
 * nv2a_host_image_flip, on the walker at each flip, notices the scale.
 *
 * Not thread-safe: add and remove before the guest starts or on the walker
 * at a flip; get is called from the thread that uploads textures. A
 * provider that comes and goes while the guest runs (a mod's, which follows
 * the mod's state from any thread) takes a slot before the guest starts and
 * says whether it wants to be in the table; nv2a_host_image_flip, on the
 * walker, adds or removes it there.
 */
#ifndef NV2A_HOST_IMAGE_H
#define NV2A_HOST_IMAGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nv2a_stage;

#define NV2A_HOST_IMAGE_MAX 4u

struct nv2a_host_image {
    uint32_t width, height;     /* the host texture's size, one level */
    const uint32_t *texels;     /* A8R8G8B8, width * height; the provider's
                                 * buffer, good until its next call */
};

/* Fill *out and return 1, or return 0 to decline. mem is guest address 0;
 * hash is the stage hash the backend computed (nv2a_stage_hash); scale is
 * nv2a_host_render_scale(). Never called for a cube map or a raw-YUV
 * stage. */
typedef int (*nv2a_host_image_fn)(const uint8_t *mem, const struct nv2a_stage *t,
                                  uint64_t hash, unsigned scale,
                                  struct nv2a_host_image *out, void *user);

/* Add a provider, asked after those already added. Returns 0 when the
 * table is full or fn is NULL. Bumps the pack generation. */
int nv2a_host_image_add(nv2a_host_image_fn fn, void *user);
/* Remove a provider (fn and user as added); bumps the generation when one
 * was there. */
void nv2a_host_image_remove(nv2a_host_image_fn fn, void *user);
unsigned nv2a_host_image_count(void);

/* The first provider's answer for stage t at `scale`, or 0. An answer of
 * no size or no texels, or a side past nv2a_host_max_dim, counts as a
 * decline; above NV2A_STAGE_LOD_SCALE_MAX no provider is asked. */
int nv2a_host_image_get(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                        unsigned scale, struct nv2a_host_image *out);

/* A provider switched from any thread: a slot (fn, user), taken before the
 * guest starts, and nv2a_host_image_want(slot, on), which the next
 * nv2a_host_image_flip applies as nv2a_host_image_add or _remove (each
 * bumps the pack generation, so the textures it answers, or answered, go
 * up again). The slot id, or -1 when NV2A_HOST_IMAGE_MAX slots are taken
 * or fn is NULL. A slot starts unwanted. */
int nv2a_host_image_slot(nv2a_host_image_fn fn, void *user);
void nv2a_host_image_want(int slot, int on);

/* At each flip (nv2a_pb_exec), with the live render.scale: the slots'
 * wants applied, then a scale change while a provider is registered bumps
 * the pack generation. A load and a compare or two otherwise. */
void nv2a_host_image_flip(unsigned scale);

/* Answers given so far, for the stats and the tests. */
uint64_t nv2a_host_image_answers(void);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_HOST_IMAGE_H */
