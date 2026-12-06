/* The renderer census (RECOMP_TRACE=pb_census, the [PB-CENSUS] lines).
 *
 * What a scene asks of a GPU backend, measured on one that draws it: the
 * batches a frame, the distinct vertex and pixel shader keys, which register
 * combiner and fixed-function features the batches use, the texture bytes
 * decoded a frame and their formats, render-to-texture and its copies, the
 * write-backs to guest memory and what triggered each, and the occlusion
 * counts the title is handed. A new backend's scope is the features a game
 * uses, not the whole NV2A (gles-backend P0, task 1.3).
 *
 * The backends call the hooks; the walker calls nv2a_census_flip at each
 * flip, and the summary prints every 300 flips (=all: a line every flip
 * too). Off, each hook is one load and a branch. */
#ifndef NV2A_CENSUS_H
#define NV2A_CENSUS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nv2a_pb_draw;

extern int nv2a_census_on;

/* What made a backend copy a render target into guest memory. */
enum nv2a_census_wb {
    NV2A_WB_FLIP,       /* the presented target, at the flip */
    NV2A_WB_DECODE,     /* a texture decoded from guest bytes a target holds */
    NV2A_WB_EVICT,      /* the target pool was full */
    NV2A_WB_OVERLAP,    /* a new surface overlaps the target */
    NV2A_WB_GROW,       /* the target grew */
    NV2A_WB_FREE,       /* the target was freed */
    NV2A_WB_BLIT,       /* a 2D blit reads or partly writes it */
    NV2A_WB_SYNC,       /* the walker asked (a dump, a CPU read) */
    NV2A_WB_SCALE,      /* render.scale changed */
    NV2A_WB_N
};

/* Render-target events a backend reports. */
enum nv2a_census_ev {
    NV2A_EV_RTT,        /* a stage bound a render target as its texture */
    NV2A_EV_SELF_COPY,  /* ... the one being drawn into: bound as a copy */
    NV2A_EV_WIN_COPY,   /* ... a window inside a target: bound as a copy */
    NV2A_EV_DEPTH_TEX,  /* a stage bound a depth buffer (shadow maps) */
    NV2A_EV_BLIT_GPU,   /* a 2D blit copied between targets */
    NV2A_EV_BLIT_GUEST, /* a 2D blit copied in guest memory */
    NV2A_EV_CLEAR,      /* a colour or depth clear */
    NV2A_EV_N
};

void nv2a_census_init(void);
/* One draw as the backend issues it. ps_key: the 39-word combiner key
 * (Metal's and D3D11's layout), NULL for the basic shader. vs_hash: the
 * transform program's hash, 0 for fixed function. counting: an occlusion
 * test is open around it. */
void nv2a_census_draw(const struct nv2a_pb_draw *d, const uint32_t *ps_key, uint32_t vs_hash,
                      int counting);
/* A texture decoded on the CPU: its NV097 colour format and bytes out. */
void nv2a_census_tex(uint32_t color, uint64_t bytes);
void nv2a_census_wb(enum nv2a_census_wb why, uint64_t bytes);
void nv2a_census_event(enum nv2a_census_ev ev);
/* An occlusion report the title reads: the count written. */
void nv2a_census_occ(uint32_t count);
/* At each flip, from the walker. */
void nv2a_census_flip(uint32_t flip);

#ifdef __cplusplus
}
#endif

#endif
