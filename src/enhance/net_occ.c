/*
 * net_occ.c - the visibility results a netplay session gives the title
 * (net_occ.h).
 */
#include "net_occ.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "guest_time.h"
#include "nv2a_backend_common.h"    /* nv2a_report_hook, nv2a_report_force */
#include "recomp_env.h"

/* Set before the first pushbuffer method and not changed after. The hook
 * runs on the walker (a forced result, the CPU backend) and on the GPU
 * backends' settle and poll threads; fprintf locks s_log, so lines do not
 * interleave. */
static FILE *s_log;
static int s_fixed = -1;            /* -1 off, 0 hidden, 1 visible */
static int s_forced;                /* occ_fixed given: a session leaves it alone */

static uint32_t occ_hook(uint32_t va, uint32_t count)
{
    uint32_t out = count;

    if (s_fixed >= 0)
        out = s_fixed ? 0x10000u : 0u;
    if (s_log) {
        fprintf(s_log, "%llu %08x %u %u\n", (unsigned long long)xbox_GuestTimeVblanks(),
                (unsigned)va, (unsigned)count, (unsigned)out);
        fflush(s_log);
    }
    return out;
}

/* A fixed rule goes in at GET_REPORT (no GPU query, the same point of the
 * stream on both peers) and the hook holds it on any other path. */
static void fix(int visible)
{
    s_fixed = visible;
    nv2a_report_force(1, visible ? 0x10000u : 0u);
    nv2a_report_hook = occ_hook;
}

void net_occ_configure(void)
{
    const char *v = recomp_env(RENV_OCC_LOG);

    if (v && *v) {
        s_log = fopen(v, "w");
        if (!s_log)
            fprintf(stderr, "[OCC] occ_log: cannot open %s\n", v);
    }
    v = recomp_env(RENV_OCC_FIXED);
    s_forced = v && (!strcmp(v, "visible") || !strcmp(v, "hidden") || !strcmp(v, "off")
                       || !strcmp(v, "shadow"));
    if (v && !s_forced)
        fprintf(stderr, "[OCC] occ_fixed=%s: want visible, hidden, shadow or off; ignored\n", v);
    /* shadow: the title gets visible as with visible, but the GPU still
     * counts every test and occ_log records its count, so runs at two
     * scales keep one guest state and their counts compare report by
     * report (occ_grid's A/B). */
    if (v && !strcmp(v, "shadow")) {
        s_forced = 1;
        s_fixed = 1;
        nv2a_report_hook = occ_hook;
    } else if (v && !strcmp(v, "visible"))
        fix(1);
    else if (v && !strcmp(v, "hidden"))
        fix(0);
    if (s_fixed >= 0)
        fprintf(stderr, "[OCC] occ_fixed: every visibility result %s\n",
                s_fixed ? "visible" : "hidden");
    if (s_log)
        nv2a_report_hook = occ_hook;
}

int net_occ_session_rule(int mixed)
{
    if (s_forced)
        return s_fixed >= 0;
    if (!mixed)
        return 0;
    /* The two peers may draw at different scales, so the GPU's answer is
     * no longer the same on both (1x against 3x: 80 of 14865 results in
     * clip2, the sun's queries). Visible everywhere: flares no longer hide
     * behind walls, but no draw decides a result. Set before the first
     * pushbuffer method, so the walker sees it from its first report. */
    fix(1);
    return 1;
}
