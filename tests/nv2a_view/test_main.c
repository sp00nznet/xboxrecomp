/*
 * The own-view layout and remap (nv2a_view.c).
 *
 * The layout: halves top/bottom (BLiNX 2's split screen, 640x480 with
 * clips y 0..240 and 240..480), halves left/right, quarters, an odd split,
 * a panel far from the middle and a lone half (no layout), the census only
 * on frame-sized targets and only with a local view, the layout used one
 * frame late and gone the frame after. The remap: the scene's transform at
 * 4:3 and at 16:9 Hor+ (the bottom half's centre onto the frame's, the
 * cropped sides still inside the view), the constants fold against a
 * hand-computed NDC, the HUD anchors by third (top, bottom, centre; x kept
 * on a full-width view, moved on a quarter), a tall 2D box scaled as the
 * scene, the band's scissor.
 */
#include "nv2a_view.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static int near(float a, float b)
{
    return fabsf(a - b) < 1e-3f;
}

static int box_is(const uint32_t b[4], uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    return b[0] == x0 && b[1] == y0 && b[2] == x1 && b[3] == y1;
}

static void test_tiling(void)
{
    uint32_t out[NV2A_VIEW_MAX][4];
    const uint32_t tb[3][4] = {{0, 0, 640, 480}, {0, 0, 640, 240}, {0, 240, 640, 480}};
    const uint32_t lr[2][4] = {{320, 0, 640, 480}, {0, 0, 320, 480}};
    const uint32_t q[5][4] = {{320, 240, 640, 480}, {0, 240, 320, 480}, {320, 0, 640, 240},
                              {0, 0, 320, 240}, {0, 0, 640, 480}};
    const uint32_t odd[2][4] = {{0, 241, 640, 481}, {0, 0, 640, 241}};
    const uint32_t panel[2][4] = {{0, 0, 640, 400}, {0, 400, 640, 480}};
    const uint32_t lone[2][4] = {{0, 0, 640, 480}, {0, 0, 640, 240}};
    int n;

    printf("tiling\n");
    n = nv2a_view_tiling(tb, 3, 640, 480, out);
    check(n == 2 && box_is(out[0], 0, 0, 640, 240) && box_is(out[1], 0, 240, 640, 480),
          "top/bottom halves, top first");
    n = nv2a_view_tiling(lr, 2, 640, 480, out);
    check(n == 2 && box_is(out[0], 0, 0, 320, 480) && box_is(out[1], 320, 0, 640, 480),
          "left/right halves, left first");
    n = nv2a_view_tiling(q, 5, 640, 480, out);
    check(n == 4 && box_is(out[0], 0, 0, 320, 240) && box_is(out[1], 320, 0, 640, 240)
              && box_is(out[2], 0, 240, 320, 480) && box_is(out[3], 320, 240, 640, 480),
          "quarters, by rows then columns");
    n = nv2a_view_tiling(odd, 2, 640, 481, out);
    check(n == 2 && box_is(out[0], 0, 0, 640, 241), "an odd height splits where the clips do");
    check(nv2a_view_tiling(panel, 2, 640, 480, out) == 0, "a panel far from the middle: none");
    check(nv2a_view_tiling(lone, 2, 640, 480, out) == 0, "one half alone: none");
    check(nv2a_view_tiling(tb, 0, 640, 480, out) == 0, "no clips: none");
}

static void frame(const uint32_t (*clips)[4], int n, uint32_t w, uint32_t h)
{
    int i;
    for (i = 0; i < n; i++)
        nv2a_view_census(w, h, clips[i]);
}

static void test_census(void)
{
    const uint32_t split[3][4] = {{0, 0, 640, 480}, {0, 0, 640, 240}, {0, 240, 640, 480}};
    const uint32_t full[1][4] = {{0, 0, 640, 480}};
    const uint32_t refl[1][4] = {{0, 0, 256, 256}};
    uint32_t view[4], w, h, rects[NV2A_VIEW_MAX][4];

    printf("census\n");
    nv2a_view_reset();
    nv2a_view_flip(640, 480);            /* the size is known from the first flip */
    frame(split, 3, 640, 480);
    nv2a_view_flip(640, 480);
    check(nv2a_view_layout(&w, &h, rects) == 0, "no local view: nothing counted");

    nv2a_view_set_local(1);
    frame(split, 3, 640, 480);
    frame(refl, 1, 256, 256);            /* another size: not counted */
    check(!nv2a_view_match(640, 480, split[2], view), "the split's first frame: not yet");
    nv2a_view_flip(640, 480);
    check(nv2a_view_layout(&w, &h, rects) == 2 && w == 640 && h == 480, "layout from the census");
    check(nv2a_view_match(640, 480, split[2], view) && box_is(view, 0, 240, 640, 480),
          "the joiner's view is the bottom half");
    check(!nv2a_view_match(640, 480, split[1], view), "the partner's half: not drawn again");
    check(!nv2a_view_match(640, 480, split[0], view), "the full clip: not drawn again");
    check(!nv2a_view_match(1280, 960, split[2], view), "another target size: no");
    nv2a_view_set_local(0);
    check(nv2a_view_match(640, 480, split[1], view), "the host's view is the top half");
    nv2a_view_set_local(3);
    check(!nv2a_view_match(640, 480, split[1], view), "an index past the layout: nothing");
    nv2a_view_set_local(0);
    frame(full, 1, 640, 480);
    nv2a_view_flip(640, 480);
    check(nv2a_view_layout(&w, &h, rects) == 0 && !nv2a_view_match(640, 480, split[1], view),
          "a frame without the split ends it");
    nv2a_view_set_local(-1);
    check(nv2a_view_local() == -1, "local view off");
    nv2a_view_set_local(7);
    check(nv2a_view_local() == -1, "an index past the views reads as off");
}

static void test_scene(void)
{
    const uint32_t top[4] = {0, 0, 640, 240}, bot[4] = {0, 240, 640, 480};
    const uint32_t quarter[4] = {320, 240, 640, 480}, left[4] = {0, 0, 320, 480};
    struct nv2a_view_xf xf;
    float c[12], pad = 107.0f, pw = 640.0f + 2.0f * 107.0f;

    printf("scene\n");
    nv2a_view_xf_scene(top, 640, 480, &xf);
    check(near(xf.sx, 2) && near(xf.sy, 2) && near(xf.tx, -320) && near(xf.ty, 0),
          "top half: x2 about its centre");
    nv2a_view_xf_scene(bot, 640, 480, &xf);
    check(near(xf.sy * 360.0f + xf.ty, 240.0f) && near(xf.sy * 240.0f + xf.ty, 0.0f)
              && near(xf.sy * 480.0f + xf.ty, 480.0f),
          "bottom half: its rows onto the whole height");
    /* 16:9 (pad 107): the window's x -pad..w+pad comes from inside 0..w. */
    check((-pad - xf.tx) / xf.sx >= 0.0f && (640.0f + pad - xf.tx) / xf.sx <= 640.0f,
          "16:9: the cropped sides stay inside the view");
    check((-320.0f - xf.tx) / xf.sx >= 0.0f, "pad = w / 2 (2.67:1): still inside");
    nv2a_view_xf_scene(quarter, 640, 480, &xf);
    check(near(xf.sx * 320.0f + xf.tx, 0.0f) && near(xf.sx * 640.0f + xf.tx, 640.0f),
          "a quarter fills the 4:3 frame");
    nv2a_view_xf_scene(left, 640, 480, &xf);
    check(near(xf.sx, 1) && near(xf.tx, 160), "a left half: unscaled, centred");

    /* The fold: the constants nv2a_vp_consts_fill makes for 16:9, then a
     * guest pixel through the transform must land where the constants put
     * the transformed pixel. */
    nv2a_view_xf_scene(bot, 640, 480, &xf);
    memset(c, 0, sizeof c);
    c[0] = 2.0f / pw;
    c[1] = -2.0f / 480.0f;
    c[4] = -640.0f / pw;
    c[5] = 1.0f;
    {
        float x = 400.0f, y = 300.0f;
        float want_x = c[0] * (xf.sx * x + xf.tx) + c[4];
        float want_y = c[1] * (xf.sy * y + xf.ty) + c[5];
        nv2a_view_fold(c, &xf);
        check(near(c[0] * x + c[4], want_x) && near(c[1] * y + c[5], want_y),
              "fold: the constants map a pixel as the transform does");
        check(near(c[0] * 320.0f + c[4], 0.0f) && near(c[1] * 360.0f + c[5], 0.0f),
              "fold: the bottom half's centre is the NDC origin");
    }
}

static void test_hud(void)
{
    const uint32_t top[4] = {0, 0, 640, 240}, bot[4] = {0, 240, 640, 480};
    const uint32_t quarter[4] = {320, 240, 640, 480};
    const float panel[4] = {-60, 20, 130, 60};      /* top-left panel, in the left pad */
    const float radar[4] = {20, 180, 80, 230};      /* bottom-left radar */
    const float note[4] = {200, 110, 440, 130};     /* a centred line */
    const float fade[4] = {-107, 240, 747, 480};    /* the whole bottom half */
    const float counter[4] = {560, 430, 620, 470};  /* bottom-right of a quarter */
    struct nv2a_view_xf xf, sc;

    printf("hud\n");
    nv2a_view_xf_2d(top, 640, 480, 107, panel, &xf);
    check(near(xf.sx, 1) && near(xf.tx, 0) && near(xf.ty, 0), "top view's panel stays");
    nv2a_view_xf_2d(top, 640, 480, 107, radar, &xf);
    check(near(xf.tx, 0) && near(xf.ty, 240), "top view's radar goes to the bottom edge");
    nv2a_view_xf_2d(top, 640, 480, 107, note, &xf);
    check(near(xf.ty, 120), "a centred line keeps its distance from the centre");
    {
        const float bpanel[4] = {-60, 260, 130, 300};
        const float bradar[4] = {20, 420, 80, 470};
        nv2a_view_xf_2d(bot, 640, 480, 107, bpanel, &xf);
        check(near(xf.ty, -240), "bottom view's panel goes to the top edge");
        nv2a_view_xf_2d(bot, 640, 480, 107, bradar, &xf);
        check(near(xf.ty, 0), "bottom view's radar stays");
    }
    nv2a_view_xf_2d(bot, 640, 480, 107, fade, &xf);
    nv2a_view_xf_scene(bot, 640, 480, &sc);
    check(!memcmp(&xf, &sc, sizeof xf), "a fill of the view is scaled with the scene");
    nv2a_view_xf_2d(quarter, 640, 480, 0, counter, &xf);
    check(near(xf.sx, 1) && near(xf.tx, 0) && near(xf.ty, 0),
          "a quarter's bottom-right counter stays at the frame's corner");
    {
        const float qpanel[4] = {330, 250, 400, 280};
        nv2a_view_xf_2d(quarter, 640, 480, 0, qpanel, &xf);
        check(near(xf.tx, -320) && near(xf.ty, -240),
              "a quarter's top-left panel goes to the frame's top-left");
    }
}

static void test_box(void)
{
    const uint32_t bot[4] = {0, 240, 640, 480};
    const uint32_t sub[4] = {0, 240, 320, 360};
    struct nv2a_view_xf xf;
    uint32_t out[4];

    printf("scissor\n");
    nv2a_view_xf_scene(bot, 640, 480, &xf);
    check(nv2a_view_box(&xf, bot, 640, 480, 107, 2, out) && box_is(out, 0, 0, 854 * 2, 960),
          "the view's clip covers the whole band (16:9, x2)");
    check(nv2a_view_box(&xf, sub, 640, 480, 0, 1, out) && box_is(out, 0, 0, 320, 240),
          "a clip inside the view: transformed and clamped");
    {
        /* A HUD element of the bottom view, moved up by its view's offset:
         * the clip's frame edges reach the pads, where the Hor+ HUD layer
         * put the element. */
        const struct nv2a_view_xf up = {1.0f, 1.0f, 0.0f, -240.0f};
        check(nv2a_view_box(&up, bot, 640, 480, 107, 2, out) && box_is(out, 0, 0, 854 * 2, 480),
              "a HUD clip on the frame's edges reaches the pads");
    }
    {
        const uint32_t off[4] = {0, 0, 640, 100};
        check(!nv2a_view_box(&xf, off, 640, 480, 0, 1, out), "a clip outside the band: empty");
    }
}

static void test_arm_pass(void)
{
    /* x, y, z, w then a colour: stride 8 floats */
    const float v[3 * 8] = {
        10, 20, 0, 1, 0, 0, 0, 0,
        50, 5, 0, 1, 0, 0, 0, 0,
        30, 40, 0, 1, 0, 0, 0, 0,
    };
    float box[4];
    float bad[8] = {0, NAN, 0, 1, 0, 0, 0, 0};

    printf("reset, pass-through box\n");
    nv2a_view_set_local(1);
    nv2a_view_reset();
    check(nv2a_view_local() < 0, "reset: no local view");
    check(nv2a_view_pass_box(v, 8, 3, box) && box[0] == 10 && box[1] == 5 && box[2] == 50
              && box[3] == 40,
          "the box of three vertices");
    check(!nv2a_view_pass_box(v, 8, 0, box), "no vertices: no box");
    check(!nv2a_view_pass_box(bad, 8, 1, box), "a NaN: no box");
}

int main(void)
{
    test_tiling();
    test_census();
    test_scene();
    test_hud();
    test_box();
    test_arm_pass();
    printf(failures ? "nv2a_view: %d FAIL\n" : "nv2a_view: all PASS\n", failures);
    return failures ? 1 : 0;
}
