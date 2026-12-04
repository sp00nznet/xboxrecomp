/*
 * pb_backend.c - the executor backend for this run (pb_backend.h).
 */
#include "pb_backend.h"

#include <stdio.h>

#include "recomp_env.h"

#if defined(_WIN32)
#include <string.h>
#define pbb_strcasecmp _stricmp
#else
#include <strings.h>
#define pbb_strcasecmp strcasecmp
#endif

/* Set once, never cleared: on the main thread before the guest starts (a
 * d3d11 run with no window), or on the ack thread when a GPU backend gives
 * up mid-run (a gles context that cannot be made again). Every later
 * pb_backend() reads cpu. */
static volatile int s_demoted;

/* A backend that draws on a GPU, so one a demotion turns into cpu. */
static int pbb_gpu(const char *b)
{
    return b && pbb_strcasecmp(b, "cpu") && pbb_strcasecmp(b, "null");
}

const char *pb_backend_default(void)
{
#ifdef XBOXRECOMP_DXVK_NATIVE
    return "d3d11";
#elif defined(__ANDROID__) && defined(XBOXRECOMP_PB_GLES)
    /* gles-backend P3 (Open question 9): the phone's GPU path; a device
     * with no ES 3 context stays on the CPU rasteriser (one [GPU] line). */
    return "gles";
#else
    return "cpu";
#endif
}

const char *pb_backend_resolve(const char *env, const char *dflt, int demoted)
{
    const char *b = env && *env ? env : dflt;
    if (demoted && pbb_gpu(b))
        return "cpu";
    return b;
}

int pb_backend_built(const char *name)
{
    if (!name)
        return 0;
    if (!pbb_strcasecmp(name, "cpu") || !pbb_strcasecmp(name, "null"))
        return 1;
#if defined(__APPLE__)
    if (!pbb_strcasecmp(name, "metal"))
        return 1;
#endif
#if defined(_WIN32) || defined(XBOXRECOMP_DXVK_NATIVE)
    if (!pbb_strcasecmp(name, "d3d11"))
        return 1;
#endif
#if defined(XBOXRECOMP_PB_GLES)
    /* The OpenGL ES backend (src/d3d/nv2a_pb_gles.c): POSIX builds with
     * XBOXRECOMP_PB_GLES=ON. */
    if (!pbb_strcasecmp(name, "gles"))
        return 1;
#endif
    return 0;
}

int pb_backend_known(const char *name)
{
    static const char *const known[] = { "cpu", "null", "metal", "d3d11", "gles" };
    size_t i;
    if (!name)
        return 0;
    for (i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!pbb_strcasecmp(name, known[i]))
            return 1;
    return 0;
}

const char *pb_backend_resolve_built(const char *b)
{
    return pb_backend_known(b) && !pb_backend_built(b) ? "cpu" : b;
}

/* Said once per run: pb_backend is asked on every flip. */
static volatile int s_missing_said;

const char *pb_backend(void)
{
    const char *b = pb_backend_resolve(recomp_env(RENV_PB_BACKEND), pb_backend_default(),
                                       s_demoted);
    const char *r = pb_backend_resolve_built(b);
    if (r != b && !s_missing_said) {
        s_missing_said = 1;
        fprintf(stderr, "[GPU] %s backend not in this build: drawing with the CPU"
                        " rasteriser\n", b);
    }
    return r;
}

int pb_backend_is(const char *name)
{
    const char *b = pb_backend();
    return b && name && !pbb_strcasecmp(b, name);
}

void pb_backend_demote(const char *why)
{
    const char *b;
    if (s_demoted)
        return;
    b = pb_backend();
    if (!pbb_gpu(b))
        return;
    s_demoted = 1;
    if (!pbb_strcasecmp(b, "d3d11"))
        fprintf(stderr, "[GPU] d3d11 backend has no window (%s): drawing with the"
                        " CPU rasteriser instead\n", why ? why : "unknown");
    else
        fprintf(stderr, "[GPU] %s backend gave up (%s): drawing with the CPU"
                        " rasteriser instead\n", b, why ? why : "unknown");
}

/* The GLES backend's drawn options (gles-backend 7.1: scale, Hor+,
 * snap_2d, aniso where the driver has the extension; no AO, pack,
 * overscan or detile). nv2a_pb_gles.c turns off at its first
 * draw what this leaves out (opts_drop) and the executor names the rest
 * "ignored on gles" at start: a bit set here goes with the backend
 * drawing it and opts_drop no longer dropping it. */
#define PB_GLES_CAPS (PB_CAP_SCALE | PB_CAP_ASPECT | PB_CAP_ANISO | PB_CAP_SNAP_2D)

unsigned pb_backend_caps_of(const char *name)
{
    if (!name)
        return 0;
    if (!pbb_strcasecmp(name, "metal") || !pbb_strcasecmp(name, "d3d11"))
        return PB_CAP_ALL;
    if (!pbb_strcasecmp(name, "gles"))
        return PB_GLES_CAPS;
    return 0;
}

unsigned pb_backend_caps(void)
{
    return pb_backend_caps_of(pb_backend());
}
