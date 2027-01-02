/*
 * Which pixels an NV2A line covers.
 *
 * A line is a rectangle around the segment between its two ends, which the
 * hardware cuts to sixteenths of a pixel. It is square at both ends, and a
 * pixel is drawn when its middle is inside. SET_LINE_WIDTH is the width in
 * eighths of a pixel, but the hardware takes
 * max(|dx|, |dy|) + min(|dx|, |dy|) / 2 for the segment's length, so a slanted
 * line is a little wider than that. A middle exactly on a side counts on the
 * right, or on top of a level line.
 *
 * All of it is read off the pictures a console drew for nxdk_pgraph_tests' "Line
 * width" (https://abaire.github.io/nxdk_pgraph_tests_golden_results).
 * tests/nv2a_lines has them as checksums, and every pixel agrees.
 *
 * Plain arithmetic, for any renderer.
 */
#ifndef XBOXRECOMP_NV2A_LINE_H
#define XBOXRECOMP_NV2A_LINE_H

#include <math.h>
#include <stdint.h>

#define NV2A_LINE_WIDTH_MAX 0x1FFu       /* nine bits; a larger value is ignored */

/* From the first end (x, y) to the second, (dx, dy) further on, in the title's
 * own pixels. sx, sy: how many of those one pixel of the surface is, less than
 * 1 on an anti-aliased one. half: the half width, times what the hardware
 * takes for the length. */
typedef struct Nv2aLine {
    double x, y, dx, dy, len2, half, sx, sy;
} Nv2aLine;

/* The line between two positions in surface pixels; 0 if it has no length.
 * `aa_x`, `aa_y`: surface pixels to one of the title's. */
static inline int nv2a_line_set(Nv2aLine *ln, const float a[2], const float b[2],
                                uint32_t width, float aa_x, float aa_y)
{
    double ax, ay;

    ln->sx = 1.0 / aa_x;
    ln->sy = 1.0 / aa_y;
    ln->x = floor(a[0] * ln->sx * 16.0) / 16.0;
    ln->y = floor(a[1] * ln->sy * 16.0) / 16.0;
    ln->dx = floor(b[0] * ln->sx * 16.0) / 16.0 - ln->x;
    ln->dy = floor(b[1] * ln->sy * 16.0) / 16.0 - ln->y;
    ln->len2 = ln->dx * ln->dx + ln->dy * ln->dy;
    ax = fabs(ln->dx);
    ay = fabs(ln->dy);
    ln->half = width / 16.0 * (fmax(ax, ay) + 0.5 * fmin(ax, ay));
    return ln->len2 > 0.0 && ln->len2 < 1e18;
}

/* Does a pixel count whose middle is exactly on the side that faces (nx, ny)? */
static inline int nv2a_line_side_counts(double nx, double ny)
{
    return nx > 0.0 || (nx == 0.0 && ny < 0.0);
}

/* Is the surface pixel with its middle at (px, py) part of the line? */
static inline int nv2a_line_covers(const Nv2aLine *ln, double px, double py)
{
    double x = px * ln->sx - ln->x, y = py * ln->sy - ln->y;
    double along = x * ln->dx + y * ln->dy, across = y * ln->dx - x * ln->dy;

    if (along < 0.0 || along > ln->len2 || across < -ln->half || across > ln->half)
        return 0;
    return (across != ln->half  || nv2a_line_side_counts(-ln->dy, ln->dx))
        && (across != -ln->half || nv2a_line_side_counts(ln->dy, -ln->dx))
        && (along != ln->len2   || nv2a_line_side_counts(ln->dx, ln->dy))
        && (along != 0.0        || nv2a_line_side_counts(-ln->dx, -ln->dy));
}

#endif
