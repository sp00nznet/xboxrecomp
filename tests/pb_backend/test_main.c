/* The executor backend for a run (pb_backend.h): the variable outranks the
 * build's default, an empty variable is unset, and a GPU run (d3d11,
 * gles) is demoted to cpu, once; cpu and null never are. */
#include <stdio.h>
#include <string.h>
#include "pb_backend.h"
#include "recomp_env.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define SAME(a, b) (!strcmp((a), (b)))

int main(void)
{
#ifdef XBOXRECOMP_DXVK_NATIVE
    const char *dflt = "d3d11";
#elif defined(__ANDROID__) && defined(XBOXRECOMP_PB_GLES)
    const char *dflt = "gles";
#else
    const char *dflt = "cpu";
#endif
    CHECK(SAME(pb_backend_default(), dflt));

    /* Pure: the variable, else the default; demoted turns a GPU backend
     * into cpu. */
    CHECK(SAME(pb_backend_resolve(NULL, "d3d11", 0), "d3d11"));
    CHECK(SAME(pb_backend_resolve("", "d3d11", 0), "d3d11"));
    CHECK(SAME(pb_backend_resolve("cpu", "d3d11", 0), "cpu"));
    CHECK(SAME(pb_backend_resolve("metal", "cpu", 0), "metal"));
    CHECK(SAME(pb_backend_resolve("D3D11", "cpu", 0), "D3D11"));
    CHECK(SAME(pb_backend_resolve("D3D11", "cpu", 1), "cpu"));
    CHECK(SAME(pb_backend_resolve(NULL, "d3d11", 1), "cpu"));
    CHECK(SAME(pb_backend_resolve("null", "d3d11", 1), "null"));
    CHECK(SAME(pb_backend_resolve("metal", "cpu", 1), "cpu"));
    CHECK(SAME(pb_backend_resolve("GLES", "cpu", 1), "cpu"));
    CHECK(SAME(pb_backend_resolve(NULL, "gles", 1), "cpu"));
    CHECK(SAME(pb_backend_resolve("cpu", "gles", 1), "cpu"));

    /* Through the variable. */
    recomp_env_set(RENV_PB_BACKEND, NULL);
    CHECK(SAME(pb_backend(), dflt));
    recomp_env_set(RENV_PB_BACKEND, "Null");
    CHECK(pb_backend_is("null"));
    CHECK(!pb_backend_is("d3d11"));
    /* The backends this binary has: gles only with XBOXRECOMP_PB_GLES. */
    CHECK(pb_backend_built("cpu") && pb_backend_built("CPU") && pb_backend_built("null"));
#if defined(XBOXRECOMP_PB_GLES)
    CHECK(pb_backend_built("gles") && pb_backend_built("GLES"));
#else
    CHECK(!pb_backend_built("gles"));
#endif
    CHECK(!pb_backend_built(NULL) && !pb_backend_built("vulkan"));
#if defined(__APPLE__)
    CHECK(pb_backend_built("metal"));
#else
    CHECK(!pb_backend_built("metal"));
#endif
#if defined(_WIN32) || defined(XBOXRECOMP_DXVK_NATIVE)
    CHECK(pb_backend_built("d3d11"));
#else
    CHECK(!pb_backend_built("d3d11"));
#endif
    CHECK(pb_backend_known("gles") && pb_backend_known("D3D11") && !pb_backend_known("vulkan"));
    /* A known backend this binary lacks becomes cpu; an unknown name is
     * kept, as before. */
#if defined(XBOXRECOMP_PB_GLES)
    CHECK(SAME(pb_backend_resolve_built("gles"), "gles"));
#else
    CHECK(SAME(pb_backend_resolve_built("gles"), "cpu"));
#endif
    CHECK(SAME(pb_backend_resolve_built("cpu"), "cpu"));
    CHECK(SAME(pb_backend_resolve_built("vulkan"), "vulkan"));
    recomp_env_set(RENV_PB_BACKEND, "gles");
#if defined(XBOXRECOMP_PB_GLES)
    CHECK(pb_backend_is("gles"));
    CHECK(!pb_backend_is("cpu"));
#else
    CHECK(pb_backend_is("cpu"));
    CHECK(!pb_backend_is("gles"));
    CHECK(pb_backend_is("cpu"));   /* said once */
#endif

    /* A cpu run is never demoted, and the call leaves no mark. */
    recomp_env_set(RENV_PB_BACKEND, "cpu");
    pb_backend_demote("test");
    recomp_env_set(RENV_PB_BACKEND, "d3d11");
    if (pb_backend_built("d3d11")) {
        CHECK(pb_backend_is("d3d11"));
        /* A d3d11 run is, and stays so. */
        pb_backend_demote("test");
        CHECK(pb_backend_is("cpu"));
        CHECK(!pb_backend_is("d3d11"));
        pb_backend_demote("again");   /* said once */
    } else {
        /* No d3d11 here: the run is a cpu run before any demotion. */
        CHECK(pb_backend_is("cpu"));
    }
    recomp_env_set(RENV_PB_BACKEND, "metal");
    if (!pb_backend_built("d3d11"))
        CHECK(pb_backend_is(pb_backend_built("metal") ? "metal" : "cpu"));
    else
        CHECK(pb_backend_is("cpu"));   /* the d3d11 demotion holds for the run */
#if defined(XBOXRECOMP_PB_GLES) && !defined(XBOXRECOMP_DXVK_NATIVE)
    /* A gles run that loses its context for good is a cpu run, and stays
     * so (nv2a_pb_gles's loss_rebuild and its register failure). */
    recomp_env_set(RENV_PB_BACKEND, "gles");
    CHECK(pb_backend_is("gles"));
    pb_backend_demote("test");
    CHECK(pb_backend_is("cpu"));
    CHECK(!pb_backend_is("gles"));
    pb_backend_demote("again");   /* said once */
    recomp_env_set(RENV_PB_BACKEND, "metal");
    CHECK(pb_backend_is("cpu"));
#endif

    /* The caps (the launch page's row filter): by name, any case, before
     * any backend registers. GLES has what PB_GLES_CAPS gives it, never
     * more than the GPU backends. */
    CHECK(pb_backend_caps_of("metal") == PB_CAP_ALL);
    CHECK(pb_backend_caps_of("D3D11") == PB_CAP_ALL);
    CHECK(pb_backend_caps_of("cpu") == 0 && pb_backend_caps_of("null") == 0);
    CHECK(pb_backend_caps_of("vulkan") == 0 && pb_backend_caps_of(NULL) == 0);
    CHECK((pb_backend_caps_of("gles") & ~PB_CAP_ALL) == 0);
#ifdef XBOXRECOMP_PB_GLES
    /* gles-backend 7.1: scale, Hor+, snap_2d and aniso; not AO. */
    CHECK(pb_backend_caps_of("gles")
          == (PB_CAP_SCALE | PB_CAP_ASPECT | PB_CAP_ANISO | PB_CAP_SNAP_2D));
#endif
    CHECK(pb_backend_caps() == pb_backend_caps_of(pb_backend()));

    printf("pb_backend: ok (default %s)\n", dflt);
    return 0;
}
