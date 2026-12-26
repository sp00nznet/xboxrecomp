/*
 * nv2a_host_image.c - host images for guest textures (nv2a_host_image.h).
 */
#include "nv2a_host_image.h"
#include "nv2a_backend_common.h"
#include "nv2a_tex_pack.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>

static struct {
    nv2a_host_image_fn fn;
    void *user;
} s_prov[NV2A_HOST_IMAGE_MAX];
static unsigned s_n;
static unsigned s_scale;        /* the scale of the last flip, 0 before one */
static uint64_t s_answers;

/* The switched providers (nv2a_host_image_slot): want is written from any
 * thread, have only on the walker. s_nslots grows before the guest starts
 * and is never read past by another thread before that. */
static struct {
    nv2a_host_image_fn fn;
    void *user;
    atomic_int want;
    int have;
    int said_full;              /* the table was full for it, said once */
} s_slot[NV2A_HOST_IMAGE_MAX];
static unsigned s_nslots;
static atomic_uint s_slot_gen;      /* bumped by each want, so a flip with
                                     * nothing new costs one load */
static unsigned s_slot_seen;

int nv2a_host_image_add(nv2a_host_image_fn fn, void *user)
{
    if (!fn || s_n >= NV2A_HOST_IMAGE_MAX)
        return 0;
    s_prov[s_n].fn = fn;
    s_prov[s_n].user = user;
    s_n++;
    nv2a_tex_pack_bump_gen();
    return 1;
}

void nv2a_host_image_remove(nv2a_host_image_fn fn, void *user)
{
    unsigned i, j;
    for (i = 0; i < s_n; i++) {
        if (s_prov[i].fn == fn && s_prov[i].user == user) {
            for (j = i + 1; j < s_n; j++)
                s_prov[j - 1] = s_prov[j];
            s_n--;
            nv2a_tex_pack_bump_gen();
            return;
        }
    }
}

unsigned nv2a_host_image_count(void)
{
    return s_n;
}

int nv2a_host_image_get(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                        unsigned scale, struct nv2a_host_image *out)
{
    unsigned i;
    /* render.scale has no top of its own, so the bounds every
     * answer needs are kept here, for every provider (a mod's too): past
     * the scale a stage's LOD key carries the image would sample as a
     * stock-size texture, and past the GPU's texture side it cannot be
     * made. The guest texture goes up instead, as with no provider. */
    if (scale > NV2A_STAGE_LOD_SCALE_MAX)
        return 0;
    for (i = 0; i < s_n; i++) {
        out->width = out->height = 0;
        out->texels = NULL;
        if (s_prov[i].fn(mem, t, hash, scale, out, s_prov[i].user)) {
            if (!out->width || !out->height || !out->texels
                    || out->width > nv2a_host_max_dim() || out->height > nv2a_host_max_dim())
                continue;
            s_answers++;
            return 1;
        }
    }
    return 0;
}

int nv2a_host_image_slot(nv2a_host_image_fn fn, void *user)
{
    if (!fn || s_nslots >= NV2A_HOST_IMAGE_MAX)
        return -1;
    s_slot[s_nslots].fn = fn;
    s_slot[s_nslots].user = user;
    atomic_init(&s_slot[s_nslots].want, 0);
    s_slot[s_nslots].have = 0;
    s_slot[s_nslots].said_full = 0;
    return (int)s_nslots++;
}

void nv2a_host_image_want(int slot, int on)
{
    if (slot < 0 || (unsigned)slot >= s_nslots)
        return;
    atomic_store_explicit(&s_slot[slot].want, on ? 1 : 0, memory_order_release);
    atomic_fetch_add_explicit(&s_slot_gen, 1u, memory_order_release);
}

/* On the walker: each slot's want into the table. */
static void slots_apply(void)
{
    unsigned i, gen = atomic_load_explicit(&s_slot_gen, memory_order_acquire);
    if (gen == s_slot_seen)
        return;
    s_slot_seen = gen;
    for (i = 0; i < s_nslots; i++) {
        int want = atomic_load_explicit(&s_slot[i].want, memory_order_acquire);
        if (want == s_slot[i].have)
            continue;
        if (want) {
            if (!nv2a_host_image_add(s_slot[i].fn, s_slot[i].user)) {
                /* The table is full (it is shared with the run-time text's
                 * glyph pages): asked again at the next want. Said once,
                 * or the slot's images are silently never drawn. */
                if (!s_slot[i].said_full) {
                    s_slot[i].said_full = 1;
                    fprintf(stderr, "[HOST_IMAGE] the table is full (%d providers): switched"
                            " slot %u is not drawn until one goes\n", NV2A_HOST_IMAGE_MAX, i);
                }
                continue;
            }
        } else {
            nv2a_host_image_remove(s_slot[i].fn, s_slot[i].user);
        }
        s_slot[i].have = want;
    }
}

void nv2a_host_image_flip(unsigned scale)
{
    if (s_nslots)
        slots_apply();
    /* The first flip only records: the textures uploaded before it were
     * uploaded at this scale already. */
    if (scale != s_scale) {
        if (s_scale && s_n)
            nv2a_tex_pack_bump_gen();
        s_scale = scale;
    }
}

uint64_t nv2a_host_image_answers(void)
{
    return s_answers;
}
