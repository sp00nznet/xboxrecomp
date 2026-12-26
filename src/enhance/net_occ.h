/*
 * net_occ.h - the visibility results a netplay session gives the title
 * (each player on their own render settings).
 *
 * Every occlusion result reaches guest memory through nv2a_report_write,
 * which asks nv2a_report_hook first; a fixed rule is also written at
 * GET_REPORT (nv2a_report_force), with no GPU query. With the session's visible/hidden
 * rule (occ_bool) two machines that draw the same frame at different
 * scales still disagree now and then: a sliver of a flare that covers no
 * pixel centre at 1x covers some at 3x. This file is where the canonical
 * answer lives; for now it carries the measurements' two debug keys:
 *
 *   RECOMP_DEBUG=occ_log=<path>        every result: vblank, address, the
 *                                      count asked, the value written
 *   RECOMP_DEBUG=occ_fixed=visible|hidden|off  the fixed rule: every
 *                                      result the same, whatever was
 *                                      drawn; off: none, even in a session
 *                                      whose peers differ (an A/B)
 *   RECOMP_DEBUG=occ_fixed=shadow      visible to the title, while the GPU
 *                                      still counts and occ_log records it:
 *                                      one guest state across runs, so two
 *                                      scales' counts compare
 *
 * Above 1x the GPU backends count a test on guest pixel centres only
 * (occ_grid, nv2a_backend_common.h), so a pair where both do keeps the
 * GPU's answer at mixed scales; the visible rule is for the other pairs.
 */
#ifndef NET_OCC_H
#define NET_OCC_H

#ifdef __cplusplus
extern "C" {
#endif

/* From enhance_net_configure, before any guest code: installs the report
 * hook when a key asks for it. Says nothing otherwise. */
void net_occ_configure(void);

/* At a session's start, before any guest code: mixed is
 * net_info_scales_mixed's answer (the peers may draw at different
 * scales), and then every result is made visible on both, written at
 * GET_REPORT (nv2a_report_force) until results come from one peer.
 * occ_fixed, when given, wins either way. 1 when a fixed rule is in force. */
int net_occ_session_rule(int mixed);

#ifdef __cplusplus
}
#endif

#endif /* NET_OCC_H */
