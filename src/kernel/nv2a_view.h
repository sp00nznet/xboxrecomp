/*
 * nv2a_view.h - each online player's own full-screen view (BLiNX 2
 * openspec change coop-p4-fullscreen-view).
 *
 * In a netplay session both peers run the game's own split screen, so the
 * guest frame must stay exactly what the game drew: its occlusion tests and
 * frame copies read it, and the lockstep hash covers what they write. The
 * backends therefore leave the frame alone and draw the local player's view
 * a second time, remapped to the whole frame, into a band of the same size
 * below it (the frame target's texture is twice as tall), and present that
 * band. This file holds what the two GPU backends share:
 *
 *   - the local view: the session's port (host 0, joiner 1), or -1 (off);
 *   - the layout: per flip, the surface clips the frame-sized targets were
 *     drawn with (nv2a_view_census) and, at the flip, the tiling they form
 *     (two halves or four quarters), ordered by rows then columns, used for
 *     the next frame;
 *   - the transforms: a batch of the local view is drawn in the band through
 *     x' = sx x + tx, y' = sy y + ty in guest pixels, folded into the
 *     pixel-to-NDC constants (nv2a_view_fold), and its scissor through the
 *     same (nv2a_view_box).
 *
 * Game-agnostic: only the surface clip is read. Pure apart from the local
 * view and the census, so the ctest drives it alone.
 *
 * Threads: nv2a_view_set_local on any thread; the census, the flip and the
 * per-draw calls on the walker (the backends' on_draw and on_flip).
 */
#ifndef NV2A_VIEW_H
#define NV2A_VIEW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NV2A_VIEW_MAX 4

/* A 2D batch at least this share of its view's height is part of the
 * picture (a fill, a composite, a fade of the view) and is scaled with the
 * scene; a shorter one is a HUD element and is moved, not scaled. */
#define NV2A_VIEW_FILL_SHARE 0.75f

struct nv2a_view_xf {
    float sx, sy, tx, ty;
};

/* Armed for the run, the backends make every render target and depth
 * buffer twice as tall so a view can be drawn below the frame: that factor
 * is nv2a_host_view_band (nv2a_backend_common.h), set before the backend
 * makes its first target. */

/* The local view (-1: off). A session sets it when it starts running with
 * net.own_view on, and clears it when it stops; RECOMP_DEBUG=own_view=<n>
 * sets it for a run. */
void nv2a_view_set_local(int index);
int  nv2a_view_local(void);

/* One batch drawn on a w x h guest target under the surface clip box
 * (x0, y0, x1, y1, exclusive ends). Counts only on targets the size of the
 * last presented frame (nv2a_view_flip), and only while a local view is
 * set; anything else returns at its first test. */
void nv2a_view_census(uint32_t w, uint32_t h, const uint32_t clip[4]);

/* At a flip that presented a frame_w x frame_h target: this frame's census
 * becomes the layout the next frame's batches are matched against, and a
 * new census starts on that size. */
void nv2a_view_flip(uint32_t frame_w, uint32_t frame_h);

/* The current layout: the number of views (0: none) and their boxes, in
 * player order, on a *w x *h target. */
int nv2a_view_layout(uint32_t *w, uint32_t *h, uint32_t rects[NV2A_VIEW_MAX][4]);

/* 1 when a batch on a w x h target under clip belongs to the local view of
 * the current layout: the backend draws it a second time into the band.
 * view gets the view's box. */
int nv2a_view_match(uint32_t w, uint32_t h, const uint32_t clip[4], uint32_t view[4]);

/* The tiling a set of distinct clip boxes forms on a w x h target: all four
 * quarters, else both halves of a top/bottom split, else of a left/right
 * one. The views in player order into out; their count, 0 when none. */
int nv2a_view_tiling(const uint32_t (*boxes)[4], int nboxes, uint32_t w, uint32_t h,
                     uint32_t out[NV2A_VIEW_MAX][4]);

/* The scene's transform for a view of a w x h target padded by pad (Hor+):
 * scaled by h / view height about the view's centre, onto the target's
 * centre. The view's own vertical field of view fills the height; its
 * sides beyond the window are cropped (a top/bottom half of a 4:3 frame
 * is 8:3). */
void nv2a_view_xf_scene(const uint32_t view[4], uint32_t w, uint32_t h,
                        struct nv2a_view_xf *o);

/* A 2D batch's transform from its box (guest pixels, x0 y0 x1 y1): the
 * scene's when the box is at least NV2A_VIEW_FILL_SHARE of the view's
 * height, else the HUD's: unscaled, each axis keeping the distance from
 * the edge (or the centre) of the third the box's centre sits in, from the
 * view's visible extent to the scene's on the window. A view edge on the
 * frame's edge counts out to the pad, where the Hor+ HUD layer puts its
 * elements. */
void nv2a_view_xf_2d(const uint32_t view[4], uint32_t w, uint32_t h, uint32_t pad,
                     const float box[4], struct nv2a_view_xf *o);

/* Fold a transform into the pixel-to-NDC constants (nv2a_vp_consts c[]:
 * ndc.x = c[0] x + c[4], ndc.y = c[1] y + c[5]), after any Hor+
 * placement and before the tie shift. */
void nv2a_view_fold(float c[12], const struct nv2a_view_xf *xf);

/* The band's scissor for a batch under clip, through xf, in host pixels of
 * a band (w + 2 pad) n x h n: the transformed box clamped to the band,
 * x0 y0 x1 y1, a clip edge on the frame's edge reaching the pad (the Hor+
 * HUD layer places elements there). 0 when nothing is left. The caller adds the band's offset
 * (the frame's host height) to y. */
int nv2a_view_box(const struct nv2a_view_xf *xf, const uint32_t clip[4], uint32_t w,
                  uint32_t h, uint32_t pad, unsigned n, uint32_t out[4]);

/* The box (x0, y0, x1, y1) of n pass-through positions, x and y the first
 * two floats of each vertex, `stride` floats apart. 0 when n is 0 or a
 * coordinate is not finite. */
int nv2a_view_pass_box(const float *v, unsigned stride, uint32_t n, float box[4]);

/* A program batch's 2D test and box (nv2a_aspect.c, with the vertex
 * interpreter): 1 when its oPos has one w and one z over the batch (as
 * nv2a_aspect_batch_2d decides) with the box of its x and y, 0 when it is
 * 3D, -1 when the program cannot be run. Inputs as nv2a_aspect_scan's. */
int nv2a_view_scan(const uint32_t prog[][4], uint32_t start, float c[][4], const float *vf,
                   unsigned nf4, const int *slot, uint32_t count, int depth_test,
                   float box[4]);

/* Tests: forget the census, the layout and the local view. */
void nv2a_view_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_VIEW_H */
