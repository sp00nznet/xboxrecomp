/* W-buffers: depth is the clip w instead of the window z.
 *
 * SET_CONTROL0 (0x0290) bit 16, Z_PERSPECTIVE_ENABLE, turns it on; Direct3D
 * calls it D3DZB_USEW. 1/w is what is linear on the screen, so a pixel's depth
 * is 1 / (l0/w0 + l1/w1 + l2/w2), rounded down to a whole depth step.
 *
 * Kept apart from the executor so that the software rasteriser and a back end
 * can share the one part that is easy to get wrong, the slope of the polygon
 * offset. Pure functions: any thread may call them.
 *
 * The rules were read off pictures of a real console, the W_buffering suite of
 * abaire's nxdk_pgraph_tests:
 * https://abaire.github.io/nxdk_pgraph_tests_golden_results/results/W_buffering/ */
#ifndef NV2A_WBUFFER_H
#define NV2A_WBUFFER_H

#include <math.h>

/* The steeper of w's slopes per pixel, which SET_POLYGON_OFFSET_SCALE_FACTOR
 * multiplies. w is curved on the screen (dw/dx = -w * w * d(1/w)/dx), yet the
 * console uses a single slope for the whole triangle: the one at the 2x2 pixel
 * block its rasteriser starts from.
 *
 * x, y: the corners in surface pixels; iw: their 1/w, all above 0.
 * minx..maxy: the rectangle that is drawn, upper bounds exclusive.
 *
 * ponytail: the starting block is taken to be the one at the topmost corner
 * (the leftmost of two), moved into the rectangle. That gives the console's
 * number for its walls, floors and roofs. For thin slivers the console starts
 * a few pixels away, and for some at another corner; the order in which it
 * walks those is not known. */
static inline double nv2a_wbuffer_slope(const float x[3], const float y[3],
                                        const float iw[3],
                                        int minx, int miny, int maxx, int maxy)
{
    double x1 = (double)x[1] - x[0], y1 = (double)y[1] - y[0];
    double x2 = (double)x[2] - x[0], y2 = (double)y[2] - y[0];
    double d1 = (double)iw[1] - iw[0], d2 = (double)iw[2] - iw[0];
    double area = x1 * y2 - x2 * y1, gx, gy, rx, ry, at, lo, hi;
    int k, top = 0;

    if (area == 0.0 || area != area)
        return 0.0;
    gx = (d1 * y2 - d2 * y1) / area;
    gy = (d2 * x1 - d1 * x2) / area;
    for (k = 1; k < 3; k++)
        if (y[k] < y[top] || (y[k] == y[top] && x[k] < x[top]))
            top = k;
    rx = fmin(fmax(floor((double)x[top]), (double)minx), (double)maxx - 1.0);
    ry = fmin(fmax(floor((double)y[top]), (double)miny), (double)maxy - 1.0);
    rx = 2.0 * floor(rx / 2.0) + 1.0;        /* the middle of the 2x2 block */
    ry = 2.0 * floor(ry / 2.0) + 1.0;
    at = iw[0] + gx * (rx - x[0]) + gy * (ry - y[0]);
    lo = fmin(iw[0], fmin(iw[1], iw[2]));    /* never beyond the triangle's own */
    hi = fmax(iw[0], fmax(iw[1], iw[2]));
    at = at < lo ? lo : (at > hi ? hi : at);
    return fmax(fabs(gx), fabs(gy)) / (at * at);
}

#endif
