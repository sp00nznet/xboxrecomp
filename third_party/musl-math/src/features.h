/* xboxrecomp shim for musl's internal <features.h>: log2_data.h includes it
 * for `hidden` (empty, as in libm.h, this directory's shim), and here
 * __log2_data gets libm.h's recomp_musl_ name and __FP_FAST_FMA its 0, for log2_data.c, which
 * includes nothing else. Only macros: glibc's headers include this file
 * too (below), so it must not pull libm.h in the middle of math.h.
 *
 * This directory is on these files' include path, so glibc's own headers
 * (math.h includes <features.h>) find this file first on Linux: hand them
 * the system one before anything else. macOS and mingw have none. */
#if defined(__has_include_next)
#if __has_include_next(<features.h>)
#include_next <features.h>
#endif
#endif
#ifndef hidden
#define hidden
#endif
/* log2_data.h's table layout follows __FP_FAST_FMA: off here as in libm.h,
 * or log2_data.c (arm64 defines it) would leave out the table log2.c reads. */
#ifdef __FP_FAST_FMA
#undef __FP_FAST_FMA
#endif
#define __FP_FAST_FMA 0
#ifndef __log2_data
#define __log2_data recomp_musl_log2_data
#endif
