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

/* Set on the main thread before the guest (and so the ack thread that
 * reads it) starts; never cleared. */
static volatile int s_demoted;

const char *pb_backend_default(void)
{
#ifdef XBOXRECOMP_DXVK_NATIVE
    return "d3d11";
#else
    return "cpu";
#endif
}

const char *pb_backend_resolve(const char *env, const char *dflt, int demoted)
{
    const char *b = env && *env ? env : dflt;
    if (demoted && b && !pbb_strcasecmp(b, "d3d11"))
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
    /* Reserved for the OpenGL ES backend (Android, and any GLES host); no
     * build defines it yet. */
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
    if (s_demoted || !pb_backend_is("d3d11"))
        return;
    s_demoted = 1;
    fprintf(stderr, "[GPU] d3d11 backend has no window (%s): drawing with the"
                    " CPU rasteriser instead\n", why ? why : "unknown");
}
