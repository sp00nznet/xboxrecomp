/*
 * portable_math.h - the switch for the host-independent float helpers
 * (portable_math.c; the helpers themselves are in recomp_types.h).
 */
#ifndef XBOXRECOMP_PORTABLE_MATH_H
#define XBOXRECOMP_PORTABLE_MATH_H

/* On: musl's transcendentals, the exact SSE estimates and the x86 NaNs on
 * every host. guest_time.c sets it from the deterministic mode. */
void recomp_portable_fp_set(int on);

#endif
