/* occ_grid (nv2a_backend_common.h): a visibility test above 1x
 * counts only the host pixels on guest pixel centres. nv2a_occ_grid_fit
 * moves a batch's placement so those centres are host pixel centres and
 * names the centre's index in its n x n block; the emitters' alpha_lo
 * variant gives an alpha-tested depth writer the alpha of the 1x mip.
 * One "[occ_grid] name: PASS|FAIL" line a case. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "nv2a_backend_common.h"
#include "d3d8_msl.h"
#include "d3d8_hlsl.h"
#include "d3d8_glsl.h"
#include "nv2a_basic_msl.h"
#include "nv2a_basic_hlsl.h"
#include "nv2a_basic_glsl.h"

#define CHECK(x) \
    do { if (!(x)) { printf("  line %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* The map nv2a_vp_consts_fill and nv2a_aspect_map leave for a w x h guest
 * target padded pad columns a side, held at n host pixels a guest pixel:
 * guest x 0 at host column pad * n, y 0 at host row 0. */
static void place(struct nv2a_vp_consts *o, uint32_t w, uint32_t h, uint32_t pad, unsigned n,
                  uint32_t *hw, uint32_t *hh)
{
    float pw = (float)(w + 2u * pad);
    memset(o, 0, sizeof *o);
    *hw = (w + 2u * pad) * n;
    *hh = h * n;
    o->c[0] = 2.0f / pw;
    o->c[1] = -2.0f / (float)h;
    o->c[4] = 2.0f * (float)pad / pw - 1.0f;
    o->c[5] = 1.0f;
}

/* The host x of guest x under o (the backends' NDC to viewport). */
static double host_x(const struct nv2a_vp_consts *o, double x, uint32_t hw)
{
    return ((double)x * o->c[0] + o->c[4] + 1.0) * 0.5 * hw;
}

static double host_y(const struct nv2a_vp_consts *o, double y, uint32_t hh)
{
    return (1.0 - ((double)y * o->c[1] + o->c[5])) * 0.5 * hh;
}

/* Every guest centre of the first columns and rows lands on a host centre,
 * at the block index the fit named. */
static int centres_ok(const struct nv2a_vp_consts *o, uint32_t hw, uint32_t hh,
                      const struct nv2a_occ_grid *g)
{
    int i;
    for (i = 0; i < 9; i++) {
        double x = host_x(o, i + 0.5, hw), y = host_y(o, i + 0.5, hh);
        double fx = x - floor(x), fy = y - floor(y);
        CHECK(fabs(fx - 0.5) < 1e-3 && fabs(fy - 0.5) < 1e-3);
        CHECK((unsigned)floor(x) % g->n == g->kx);
        CHECK((unsigned)floor(y) % g->n == g->ky);
    }
    return 0;
}

static int t_scales(void)
{
    struct nv2a_vp_consts o;
    struct nv2a_occ_grid g;
    uint32_t hw, hh;
    unsigned n;

    /* 1x: nothing to do, nothing moved */
    place(&o, 640, 480, 0, 1, &hw, &hh);
    CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == 0);
    CHECK(o.c[4] == -1.0f && o.c[5] == 1.0f);
    for (n = 2; n <= 6; n++) {
        place(&o, 640, 480, 0, n, &hw, &hh);
        CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == n);
        CHECK(g.n == n);
        /* odd: the middle pixel, unmoved; even: half a host pixel on */
        if (n & 1) {
            CHECK(o.c[4] == -1.0f && o.c[5] == 1.0f);
            CHECK(g.kx == n / 2 && g.ky == n / 2);
        } else {
            CHECK(fabs(host_x(&o, 0, hw) - 0.5) < 1e-3);
            CHECK(fabs(host_y(&o, 0, hh) - 0.5) < 1e-3);
            CHECK(g.kx == n / 2 && g.ky == n / 2);
        }
        if (centres_ok(&o, hw, hh, &g))
            return 1;
    }
    return 0;
}

static int t_horplus(void)
{
    struct nv2a_vp_consts o;
    struct nv2a_occ_grid g;
    uint32_t hw, hh;
    unsigned n;

    for (n = 2; n <= 4; n++) {
        place(&o, 640, 480, 107, n, &hw, &hh);
        CHECK(nv2a_occ_grid_scale(640, 480, 107, hw, hh, n) == n);
        CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == n);
        if (centres_ok(&o, hw, hh, &g))
            return 1;
    }
    /* an odd pad at an odd scale moves the block's centre column */
    place(&o, 640, 480, 3, 3, &hw, &hh);
    o.c[4] += 2.0f / (float)hw;   /* placed one host pixel on: index 2 */
    CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == 3);
    CHECK(g.kx == 2 && g.ky == 1);
    return centres_ok(&o, hw, hh, &g);
}

static int t_left_alone(void)
{
    struct nv2a_vp_consts o, keep;
    struct nv2a_occ_grid g;
    uint32_t hw, hh;

    /* a stretch: not a whole number of host pixels a guest pixel */
    place(&o, 640, 480, 0, 2, &hw, &hh);
    o.c[0] *= 1.25f;
    keep = o;
    CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == 0);
    CHECK(!memcmp(&o, &keep, sizeof o));
    /* unequal axes */
    place(&o, 640, 480, 0, 3, &hw, &hh);
    o.c[1] *= 2.0f / 3.0f;
    CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == 0);
    /* the target picks */
    CHECK(nv2a_occ_grid_scale(640, 480, 0, 1280, 960, 2) == 2);
    CHECK(nv2a_occ_grid_scale(640, 480, 0, 1280, 960, 1) == 0);
    CHECK(nv2a_occ_grid_scale(640, 480, 0, 1279, 960, 2) == 0);   /* a device fit */
    CHECK(nv2a_occ_grid_scale(640, 480, 10, 1280, 960, 2) == 0);  /* the pad not held */
    return 0;
}

/* SET_SURFACE_FORMAT's zeta field: 2 is Z24S8, the one with a stencil. */
#define Z24S8 0x20u

static int t_picks(void)
{
    struct nv2a_pb_vsh v;

    CHECK(nv2a_occ_grid_pick(NULL));
    CHECK(nv2a_occ_grid_pick("1"));
    CHECK(!nv2a_occ_grid_pick("0"));
    CHECK(!nv2a_occ_grid_pick("off"));
    /* ~det.occ_grid: untried counts as ready (the handshake comes first);
     * GLES says 0 while it counts stencil writers whole; a failed build 0 */
    CHECK(nv2a_occ_grid_advertise(NULL, 0));
    CHECK(!nv2a_occ_grid_advertise(NULL, 1));
    CHECK(!nv2a_occ_grid_advertise("0", 0));
    nv2a_occ_grid_built(1);
    CHECK(nv2a_occ_grid_advertise("1", 0) && !nv2a_occ_grid_advertise("1", 1));
    nv2a_occ_grid_built(0);
    CHECK(!nv2a_occ_grid_advertise(NULL, 0));
    nv2a_occ_grid_built(1);
    memset(&v, 0, sizeof v);
    CHECK(nv2a_occ_grid_batch(1, 0xFFFFFFFFu, &v));
    CHECK(!nv2a_occ_grid_batch(0, 0xFFFFFFFFu, &v));   /* no test open */
    CHECK(!nv2a_occ_grid_batch(1, 0, &v));             /* writes colour */
    v.depth_enable = v.depth_mask = 1;
    CHECK(!nv2a_occ_grid_batch(1, 0xFFFFFFFFu, &v));   /* writes depth */
    v.depth_mask = 0;
    CHECK(nv2a_occ_grid_batch(1, 0xFFFFFFFFu, &v));    /* tests depth only */
    v.atest_enable = 1;
    CHECK(!nv2a_occ_grid_batch(1, 0xFFFFFFFFu, &v));   /* drops fragments */
    v.atest_enable = 0;
    v.control0 = 1u << 16;
    CHECK(!nv2a_occ_grid_batch(1, 0xFFFFFFFFu, &v));   /* W-buffered */
    v.control0 = 0;
    /* a stencil writer stays on the grid, drawn again for its stencil */
    v.stencil_enable = 1;
    v.stencil_wmask = 0xFFu;
    v.stencil_op[2] = 0x1E01u;                         /* REPLACE on z-pass */
    CHECK(nv2a_occ_grid_batch(1, 0xFFFFFFFFu, &v));
    CHECK(nv2a_stencil_writes(&v, Z24S8));
    CHECK(!nv2a_stencil_writes(&v, 0x10u));            /* Z16: no stencil to write */
    v.stencil_op[0] = v.stencil_op[1] = v.stencil_op[2] = 0x1E00u;   /* KEEP */
    CHECK(!nv2a_stencil_writes(&v, Z24S8));            /* tests stencil, keeps it */
    v.stencil_op[0] = 0u;                              /* ZERO on stencil fail */
    CHECK(nv2a_stencil_writes(&v, Z24S8));
    v.stencil_wmask = 0x100u;
    CHECK(!nv2a_stencil_writes(&v, Z24S8));            /* no stencil bit written */
    v.stencil_wmask = 0x01u;
    v.stencil_enable = 0;
    CHECK(!nv2a_stencil_writes(&v, Z24S8));            /* the ops alone write nothing */
    memset(&v, 0, sizeof v);
    v.atest_enable = v.depth_enable = v.depth_mask = 1;
    CHECK(nv2a_occ_grid_alpha_lo(3, &v) == 3);
    CHECK(nv2a_occ_grid_alpha_lo(0, &v) == 0);
    CHECK(nv2a_occ_grid_alpha_lo(1, &v) == 0);
    v.depth_mask = 0;
    CHECK(nv2a_occ_grid_alpha_lo(3, &v) == 0);
    return 0;
}

/* nv2a_snap_uv's move along one axis, as the shader texts compute it: the
 * texture coordinate u at host pixel centre pos (u = (pos - u0) / n, one
 * guest texel a guest pixel) taken to its block's centre, pos less the
 * batch's move s. */
static double snap_axis(double pos, double u0, double s, unsigned n)
{
    double p = pos - s, du = 1.0 / n;
    double d = (floor(p / n) + 0.5) * n - p;
    return (pos - u0) / n + du * d;
}

static int t_registered(void)
{
    struct nv2a_vp_consts o;
    struct nv2a_occ_grid g;
    uint32_t hw, hh;
    unsigned n;
    int x;

    /* the read shift is the fit's move on every whole target (to float
     * rounding of the placement) */
    for (n = 2; n <= 8; n++) {
        place(&o, 640, 480, 0, n, &hw, &hh);
        CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == n);
        CHECK(fabsf(g.dx - nv2a_occ_grid_read_shift(1, 640, 480, 0, hw, hh)) < 1e-3f);
        CHECK(fabsf(g.dy - nv2a_occ_grid_read_shift(1, 640, 480, 0, hw, hh)) < 1e-3f);
        place(&o, 640, 480, 107, n, &hw, &hh);
        CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == n);
        CHECK(fabsf(g.dx - nv2a_occ_grid_read_shift(1, 640, 480, 107, hw, hh)) < 1e-3f);
        CHECK(nv2a_occ_grid_read_shift(0, 640, 480, 107, hw, hh) == 0.0f);
    }
    CHECK(nv2a_occ_grid_read_shift(1, 640, 480, 0, 640, 480) == 0.0f);    /* 1x */
    CHECK(nv2a_occ_grid_read_shift(1, 640, 480, 0, 1280, 961) == 0.0f);   /* not whole */
    CHECK(nv2a_occ_grid_read_shift(1, 640, 480, 10, 1280, 960) == 0.0f);  /* pad not held */
    CHECK(nv2a_occ_grid_read_shift(1, 64, 64, 0, 1024, 1024) == 0.0f);    /* 16x: no fit */
    /* the own view's band doubles both heights: the same shift */
    CHECK(nv2a_occ_grid_read_shift(1, 640, 960, 0, 1280, 1920) == 0.5f);
    /* the fit stops at 15, the alpha_lo nibble's limit */
    place(&o, 64, 64, 0, 15, &hw, &hh);
    CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == 15);
    place(&o, 64, 64, 0, 16, &hw, &hh);
    CHECK(nv2a_occ_grid_fit(&o, hw, hh, &g) == 0);
    /* the snap with pos - occ_sh samples each block's guest texel centre,
     * the 1x sample point, as unmoved: every host pixel of guest pixel x
     * (moved by s) reads u = x + 0.5 */
    for (n = 2; n <= 4; n++) {
        double s = (n & 1) ? 0.0 : 0.5;
        for (x = 0; x < 6; x++) {
            unsigned j;
            for (j = 0; j < n; j++) {
                double pos = x * (double)n + s + j + 0.5;   /* host centres in block x */
                if (pos - s >= (x + 1) * (double)n)
                    continue;
                /* the moved batch's u at pos is the stock one at pos - s */
                CHECK(fabs(snap_axis(pos, s, s, n) - (x + 0.5)) < 1e-9);
            }
        }
    }
    return 0;
}

static int t_write_back(void)
{
    /* A picture whose channels rise linearly, 10 a host pixel in x (byte
     * 0) and 20 in y (byte 1), over a 3 x 2 guest frame at 2x. Unmoved,
     * host pixel j holds the picture at its centre, j + 0.5; moved half a
     * host pixel (occ_grid), at j. A box over a linear picture is its value
     * at the box's centre, so the grid box of the moved frame is the plain
     * box of the unmoved one, exactly. One more host column and row than
     * the frame: no edge clamp. */
    uint8_t mv[5 * 7 * 4], st[4 * 6 * 4], out[2 * 3 * 4], ref[2 * 3 * 4];
    unsigned x, y;

    memset(mv, 0, sizeof mv);
    memset(st, 0, sizeof st);
    for (y = 0; y < 5; y++)
        for (x = 0; x < 7; x++) {
            mv[(y * 7 + x) * 4 + 0] = (uint8_t)(10 * x);
            mv[(y * 7 + x) * 4 + 1] = (uint8_t)(20 * y);
            if (x < 6 && y < 4) {
                st[(y * 6 + x) * 4 + 0] = (uint8_t)(10 * x + 5);
                st[(y * 6 + x) * 4 + 1] = (uint8_t)(20 * y + 10);
            }
        }
    nv2a_downscale_box32(st, 24, 3, 2, 2, ref, 12);
    nv2a_downscale_box32_grid(mv, 28, 3, 2, 2, 0.5f, 7, 5, out, 12);
    CHECK(!memcmp(out, ref, sizeof out));
    /* shift 0 is the plain box */
    nv2a_downscale_box32_grid(st, 24, 3, 2, 2, 0.0f, 6, 4, out, 12);
    CHECK(!memcmp(out, ref, sizeof out));
    /* one row at a time, as the 16-bit write-backs call it */
    for (y = 0; y < 2; y++) {
        nv2a_downscale_box32_grid(mv + y * 2 * 28, 28, 3, 1, 2, 0.5f, 7, 5 - y * 2, out, 12);
        CHECK(!memcmp(out, ref + y * 12, 12));
    }
    /* past the frame the last host pixel stands in: a flat frame stays flat */
    memset(st, 0x5A, sizeof st);
    nv2a_downscale_box32_grid(st, 24, 3, 2, 2, 0.5f, 6, 4, out, 12);
    for (x = 0; x < sizeof out; x++)
        CHECK(out[x] == 0x5A);
    /* the weights: a bright host column 2 (guest 0's far half and guest
     * 1's near half) gives each of the two a quarter */
    memset(st, 0, sizeof st);
    for (y = 0; y < 4; y++)
        st[(y * 6 + 2) * 4] = 200;
    nv2a_downscale_box32_grid(st, 24, 3, 2, 2, 0.5f, 6, 4, out, 12);
    CHECK(out[0] == 50 && out[4] == 50 && out[8] == 0);
    return 0;
}

/* Braces balance (the second run is a block of its own). */
static int balanced(const char *t)
{
    int d = 0;
    for (; *t; t++) {
        d += *t == '{';
        d -= *t == '}';
        if (d < 0)
            return 0;
    }
    return d == 0;
}

static int count(const char *t, const char *s)
{
    int n = 0;
    while ((t = strstr(t, s)) != NULL) {
        n++;
        t += strlen(s);
    }
    return n;
}

static void state(NV2ACombinerState *st, int mode0)
{
    static const uint32_t zero[8];
    memset(st, 0, sizeof *st);
    d3d8_combiners_from_regs(zero, zero, zero, zero, 1u, 0u, 0u, (uint32_t)mode0, st);
    st->fog_input = 1;
}

static int t_emitters(void)
{
    static char a[256 * 1024], b[256 * 1024];
    NV2ACombinerState st;
    int na, nb, snap;

    for (snap = 0; snap < 2; snap++) {
        state(&st, 1);   /* stage 0 2D */
        st.rect_snap = snap;
        st.snap_2d = snap;
        /* MSL: stock without the field; the run, then the stock body */
        na = d3d8_combiners_generate_msl(&st, a, (int)sizeof a);
        CHECK(na > 0 && !strstr(a, "occ_a") && !strstr(a, "occ_tb"));
        /* the snap's block is the batch's own, moved by occ_sh */
        CHECK(!snap == !strstr(a, "i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]"));
        st.alpha_lo = 4;
        nb = d3d8_combiners_generate_msl(&st, b, (int)sizeof b);
        CHECK(nb > na && balanced(b));
        CHECK(strstr(b, "float4 occ_tb = pc.tex_bias + log2(4.0);"));
        CHECK(strstr(b, "bias(occ_tb[0])") && strstr(b, "bias(pc.tex_bias[0])"));
        CHECK(strstr(b, "saturate(occ_a)") && !strstr(b, "saturate(res.a) * 255.0"));
        CHECK(strstr(b, "occ_a = res.a;"));
        CHECK(strstr(b, "float occ_a;") < strstr(b, "bias(occ_tb[0])"));
        CHECK(strstr(b, "bias(occ_tb[0])") < strstr(b, "bias(pc.tex_bias[0])"));
        /* a snapped 2D stage's gradients are the 1x render's in both runs */
        CHECK(count(b, ".xyxy * exp2(pc.tex_bias[0])") == 2 * snap);
        CHECK(!strstr(b, ".xyxy * exp2(occ_tb"));
        /* HLSL: SampleBias in the run, the stock Sample after */
        st.alpha_lo = 0;
        na = d3d8_combiners_generate_hlsl(&st, a, (int)sizeof a);
        CHECK(na > 0 && !strstr(a, "occ_lo") && !strstr(a, "occ_a"));
        CHECK(!snap == !strstr(a, "i.pos.xy - occ_sh.xy, tex_scale[0]"));
        st.alpha_lo = 2;
        nb = d3d8_combiners_generate_hlsl(&st, b, (int)sizeof b);
        CHECK(nb > na && balanced(b));
        CHECK(strstr(b, "float occ_lo = log2(2.0), occ_ls = exp2(occ_lo);"));
        CHECK(strstr(b, ".SampleBias(samp0, ") && strstr(b, ", occ_lo)"));
        CHECK(count(b, ".SampleBias(") == count(b, ".Sample(") );
        CHECK(strstr(b, "saturate(occ_a)"));
        CHECK(!strstr(b, "g.xy * occ_ls"));
        CHECK(count(b, "SampleGrad(samp0, uv, g.xy, g.zw)") == 2 * snap);
        /* GLSL: only a program keyed with the alpha test */
        st.alpha_lo = 0;
        na = d3d8_combiners_generate_glsl(&st, D3D8_GLSL_ALPHA_TEST, a, (int)sizeof a);
        CHECK(na > 0 && !strstr(a, "occ_a") && !strstr(a, "occ_tb"));
        CHECK(!snap == !strstr(a, "i.pos.xy - pc.occ_sh.xy, pc.tex_scale[0]"));
        st.alpha_lo = 3;
        nb = d3d8_combiners_generate_glsl(&st, 0, b, (int)sizeof b);
        CHECK(!strstr(b, "occ_a") && !strstr(b, "occ_tb"));
        nb = d3d8_combiners_generate_glsl(&st, D3D8_GLSL_ALPHA_TEST, b, (int)sizeof b);
        CHECK(nb > na && balanced(b));
        CHECK(strstr(b, "vec4 occ_tb = pc.tex_bias + log2(3.0);"));
        CHECK(strstr(b, "occ_tb[0]") && strstr(b, "clamp(occ_a, 0.0, 1.0)"));
        CHECK(count(b, ".xyxy * exp2(pc.tex_bias[0])") == 2 * snap);
    }
    /* the tex_mag trace keeps its single run (its atomics) */
    state(&st, 1);
    st.tex_mag = 1;
    st.alpha_lo = 2;
    CHECK(d3d8_combiners_generate_msl(&st, b, (int)sizeof b) > 0 && !strstr(b, "occ_a"));
    return 0;
}

static int t_basic(void)
{
    static const char msl[] = NV2A_MSL_BASIC, msl_snap[] = NV2A_MSL_BASIC_SNAP;
    static const char hlsl[] = NV2A_HLSL_PS_BASIC, hlsl_snap[] = NV2A_HLSL_PS_BASIC_SNAP;
    static const char glsl[] = NV2A_GLSL_FS_BASIC_KILL, glsl_snap[] = NV2A_GLSL_FS_BASIC_SNAP_KILL;
    static char out[256 * 1024];
    int n;

    n = d3d8_alo_basic_msl(msl, 2, out, (int)sizeof out);
    CHECK(n > (int)strlen(msl) && balanced(out));
    CHECK(strstr(out, "bias(occ_tb.x)") && strstr(out, "saturate(occ_a)"));
    CHECK(strstr(out, "fragment float4 fs_basic(") && strstr(out, "vertex VOut vs_pass("));
    CHECK(d3d8_alo_basic_msl(msl_snap, 3, out, (int)sizeof out) > 0 && balanced(out));
    CHECK(strstr(out, "bias(occ_tb.x)") && !strstr(out, "exp2(occ_tb.x)"));
    CHECK(count(out, ".xyxy * exp2(pc.tex_bias.x)") == 2);
    n = d3d8_alo_basic_hlsl(hlsl, 2, out, (int)sizeof out);
    CHECK(n > 0 && balanced(out) && strstr(out, "tex0.SampleBias(samp0, ") && strstr(out, "saturate(occ_a)"));
    CHECK(d3d8_alo_basic_hlsl(hlsl_snap, 4, out, (int)sizeof out) > 0 && balanced(out));
    CHECK(!strstr(out, "g.xy * occ_ls") && count(out, "SampleGrad(samp0, uv, g.xy, g.zw)") == 2);
    n = d3d8_alo_basic_glsl(glsl, 2, out, (int)sizeof out);
    CHECK(n > 0 && balanced(out) && strstr(out, "occ_tb.x") && strstr(out, "clamp(occ_a, 0.0, 1.0)"));
    CHECK(d3d8_alo_basic_glsl(glsl_snap, 2, out, (int)sizeof out) > 0 && balanced(out));
    /* the basic texts themselves are unchanged (tests/basic_shaders) */
    CHECK(!strstr(msl, "occ_a") && !strstr(hlsl, "occ_a") && !strstr(glsl, "occ_a"));
    CHECK(strstr(msl_snap, "i.pos.xy - pc.occ_sh.xy") && strstr(hlsl_snap, "i.oPos.xy - occ_sh.xy")
          && strstr(glsl_snap, "i.pos.xy - pc.occ_sh.xy"));
    CHECK(strstr(msl, "pc.tex_oy.x") && strstr(hlsl, "tex_oy.x") && strstr(glsl, "pc.tex_oy.x"));
    return 0;
}

int main(void)
{
    static const struct { const char *name; int (*fn)(void); } cases[] = {
        { "whole scales", t_scales },
        { "hor+ pads", t_horplus },
        { "left alone", t_left_alone },
        { "picks", t_picks },
        { "registered reads", t_registered },
        { "write-back box", t_write_back },
        { "emitters' alpha_lo", t_emitters },
        { "basic shaders' alpha_lo", t_basic },
    };
    int i, bad = 0;
    for (i = 0; i < (int)(sizeof cases / sizeof cases[0]); i++) {
        int r = cases[i].fn();
        printf("[occ_grid] %s: %s\n", cases[i].name, r ? "FAIL" : "PASS");
        bad |= r;
    }
    return bad;
}
