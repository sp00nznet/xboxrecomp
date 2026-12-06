/*
 * nv2a_xbr.c - the integer xBR scaler (nv2a_xbr.h), a port of
 * xboxrecomp-cli enhance/scaler.py.
 */
#include "nv2a_xbr.h"

#include <stdlib.h>
#include <string.h>

/* Distance weights (Y, U, V, alpha like luma) on channels scaled by 1000,
 * and the equality threshold: scaler.py's. */
#define WY 48
#define WU 7
#define WV 6
#define WA 48
#define EQ 300000LL

/* Lines in E's unit square beyond which the corner colour wins,
 * a*x + b*y > c: lv1 through (1, .5) and (.5, 1); left through (0, 1) and
 * (1, .5); up through (1, 0) and (.5, 1). */
static const int k_lines[3][3] = { { 2, 2, 3 }, { 1, 2, 2 }, { 2, 1, 2 } };

struct cut {
    uint8_t x, y;
    uint32_t w;     /* fraction of the output pixel beyond the line, of 65536 */
};
/* Per scale (2..4), line kind and corner: the output pixels cut. */
static struct cut s_cut[3][3][4][16];
static uint8_t s_ncut[3][3][4];
static int s_tables_done[3];

/* Area of the rectangle where a*x + b*y > c (Sutherland-Hodgman against
 * one half-plane, then the shoelace). */
static double clip_area(double x0, double y0, double x1, double y1, int a, int b, int c)
{
    double px[4] = { x0, x1, x1, x0 }, py[4] = { y0, y0, y1, y1 };
    double ox[8], oy[8], area = 0;
    int n = 0, i;
    for (i = 0; i < 4; i++) {
        int j = (i + 1) % 4;
        double fp = a * px[i] + b * py[i] - c, fq = a * px[j] + b * py[j] - c;
        if (fp > 0) {
            ox[n] = px[i];
            oy[n++] = py[i];
        }
        if ((fp > 0) != (fq > 0) && fp != fq) {
            double t = fp / (fp - fq);
            ox[n] = px[i] + (px[j] - px[i]) * t;
            oy[n++] = py[i] + (py[j] - py[i]) * t;
        }
    }
    if (n < 3)
        return 0;
    for (i = 0; i < n; i++) {
        int j = (i + 1) % n;
        area += ox[i] * oy[j] - ox[j] * oy[i];
    }
    return area < 0 ? -area / 2 : area / 2;
}

static void tables(unsigned s)
{
    unsigned kind, k, px, py;
    if (s_tables_done[s - 2])
        return;
    for (kind = 0; kind < 3; kind++) {
        for (k = 0; k < 4; k++)
            s_ncut[s - 2][kind][k] = 0;
        for (py = 0; py < s; py++)
            for (px = 0; px < s; px++) {
                double a = clip_area((double)px / s, (double)py / s, (double)(px + 1) / s,
                                     (double)(py + 1) / s, k_lines[kind][0], k_lines[kind][1],
                                     k_lines[kind][2]) * s * s;
                uint32_t w = (uint32_t)(a * 65536.0 + 0.5);
                if (a <= 1e-9)
                    continue;
                for (k = 0; k < 4; k++) {
                    /* Rotate the bottom-right corner's pixel clockwise k
                     * times: BR -> BL -> TL -> TR. */
                    unsigned x = px, y = py, r, t;
                    for (r = 0; r < k; r++) {
                        t = x;
                        x = s - 1 - y;
                        y = t;
                    }
                    struct cut *c = &s_cut[s - 2][kind][k][s_ncut[s - 2][kind][k]++];
                    c->x = (uint8_t)x;
                    c->y = (uint8_t)y;
                    c->w = w;
                }
            }
    }
    s_tables_done[s - 2] = 1;
}

/* Neighbour offsets, bottom-right orientation: B C D F G H I F4 I4 H5 I5. */
enum { N_B, N_C, N_D, N_F, N_G, N_H, N_I, N_F4, N_I4, N_H5, N_I5, N_COUNT };
static const int k_off[N_COUNT][2] = {
    { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 },
    { 2, 0 }, { 2, 1 }, { 0, 2 }, { 1, 2 },
};

/* The planes and the padded source, kept and grown: a glyph page scales
 * up to 121 cells per upload. */
static uint8_t *s_scratch;
static size_t s_scratch_cap;

int nv2a_xbr_scale(const uint32_t *in, uint32_t w, uint32_t h, unsigned s, int level,
                   uint32_t *out, uint32_t out_pitch)
{
    uint32_t pw = w + 4, ph = h + 4, x, y;
    int64_t *ys, *us, *vs, *as;
    uint32_t *src;
    int d[4][N_COUNT];
    unsigned k, n;

    if (s < 2 || s > 4 || !w || !h)
        return 0;
    tables(s);
    {
        size_t need = (sizeof(int64_t) * 4 + sizeof(uint32_t)) * pw * ph;
        if (need > s_scratch_cap) {
            uint8_t *p = (uint8_t *)realloc(s_scratch, need);
            if (!p)
                return 0;
            s_scratch = p;
            s_scratch_cap = need;
        }
    }
    ys = (int64_t *)s_scratch;
    src = (uint32_t *)(ys + (size_t)pw * ph * 4);
    us = ys + pw * ph;
    vs = us + pw * ph;
    as = vs + pw * ph;
    /* Edge-replicated padding of two pixels, so every neighbour exists. */
    for (y = 0; y < ph; y++) {
        uint32_t sy = y < 2 ? 0 : y - 2 >= h ? h - 1 : y - 2;
        for (x = 0; x < pw; x++) {
            uint32_t sx = x < 2 ? 0 : x - 2 >= w ? w - 1 : x - 2;
            uint32_t p = in[sy * w + sx], i = y * pw + x;
            int64_t r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255, a = p >> 24;
            src[i] = p;
            ys[i] = 299 * r + 587 * g + 114 * b;
            us[i] = -169 * r - 331 * g + 500 * b;
            vs[i] = 500 * r - 419 * g - 81 * b;
            as[i] = a * 1000;
        }
    }
#define DF(i, j) (llabs(ys[i] - ys[j]) * WY + llabs(us[i] - us[j]) * WU \
                  + llabs(vs[i] - vs[j]) * WV + llabs(as[i] - as[j]) * WA)
    for (k = 0; k < 4; k++)
        for (n = 0; n < N_COUNT; n++) {
            int ox = k_off[n][0], oy = k_off[n][1], r, t;
            for (r = 0; r < (int)k; r++) {
                t = ox;
                ox = -oy;
                oy = t;
            }
            d[k][n] = oy * (int)pw + ox;
        }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int e = (int)((y + 2) * pw + x + 2);
            uint32_t ep = in[y * w + x], bx, by;
            uint32_t *o = out + (size_t)y * s * out_pitch + (size_t)x * s;
            for (by = 0; by < s; by++)
                for (bx = 0; bx < s; bx++)
                    o[by * out_pitch + bx] = ep;
            for (k = 0; k < 4; k++) {
                int B = e + d[k][N_B], C = e + d[k][N_C], D = e + d[k][N_D];
                int F = e + d[k][N_F], G = e + d[k][N_G], H = e + d[k][N_H];
                int II = e + d[k][N_I], F4 = e + d[k][N_F4], I4 = e + d[k][N_I4];
                int H5 = e + d[k][N_H5], I5 = e + d[k][N_I5];
                int fb, fc, hd, hg, ei, left, up, kind, srci;
                int64_t edge, inner;
                const struct cut *ct;
                uint32_t nc;
                if (DF(e, F) < EQ && DF(e, H) < EQ)
                    continue;
                /* The lv2 restriction: not across a corner two equal
                 * neighbours already make flat. */
                fb = DF(F, B) < EQ;
                fc = DF(F, C) < EQ;
                hd = DF(H, D) < EQ;
                hg = DF(H, G) < EQ;
                ei = DF(e, II) < EQ;
                if (!((!fb && !fc) || (!hd && !hg)
                      || (ei && ((DF(F, F4) >= EQ && DF(F, I4) >= EQ)
                                 || (DF(H, H5) >= EQ && DF(H, I5) >= EQ)))
                      || DF(e, G) < EQ || DF(e, C) < EQ))
                    continue;
                edge = DF(e, C) + DF(e, G) + DF(II, H5) + DF(II, F4) + 4 * DF(H, F);
                inner = DF(H, D) + DF(H, I5) + DF(F, I4) + DF(F, B) + 4 * DF(e, II);
                if (edge >= inner)
                    continue;
                left = level > 1 && 2 * DF(F, G) <= DF(H, C) && DF(e, G) >= EQ && DF(D, G) >= EQ;
                up = level > 1 && 2 * DF(H, C) <= DF(F, G) && DF(e, C) >= EQ && DF(B, C) >= EQ;
                kind = left && !up ? 1 : up && !left ? 2 : 0;
                srci = DF(e, F) <= DF(e, H) ? F : H;
                nc = src[srci];
                ct = s_cut[s - 2][kind][k];
                for (n = 0; n < s_ncut[s - 2][kind][k]; n++) {
                    uint32_t *po = &o[ct[n].y * out_pitch + ct[n].x];
                    uint32_t cur = *po, wv = ct[n].w, inv = 65536u - wv, res = 0;
                    int sh;
                    for (sh = 0; sh < 32; sh += 8) {
                        uint64_t cc = (cur >> sh) & 255u, nn = (nc >> sh) & 255u;
                        res |= (uint32_t)((cc * inv + nn * wv + 32768u) >> 16) << sh;
                    }
                    *po = res;
                }
            }
        }
    }
#undef DF
    return 1;
}
