/*
 * nv2a_host_image.c - host images for guest textures (nv2a_host_image.h).
 */
#include "nv2a_host_image.h"
#include "nv2a_tex_pack.h"

#include <stddef.h>

static struct {
    nv2a_host_image_fn fn;
    void *user;
} s_prov[NV2A_HOST_IMAGE_MAX];
static unsigned s_n;
static unsigned s_scale;        /* the scale of the last flip, 0 before one */
static uint64_t s_answers;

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
    for (i = 0; i < s_n; i++) {
        out->width = out->height = 0;
        out->texels = NULL;
        if (s_prov[i].fn(mem, t, hash, scale, out, s_prov[i].user)) {
            if (!out->width || !out->height || !out->texels)
                continue;
            s_answers++;
            return 1;
        }
    }
    return 0;
}

void nv2a_host_image_flip(unsigned scale)
{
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
