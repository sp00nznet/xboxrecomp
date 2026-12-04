/**
 * The pushbuffer executor's backend for this run, chosen in one place.
 *
 * RECOMP_PB_BACKEND names it when set and not empty; otherwise the build's
 * default: d3d11 in the dxvk-native Linux build (XBOXRECOMP_DXVK_NATIVE,
 * where it is the reason for the build), cpu everywhere else. The
 * executor's registration, the presenter's window and the menu all ask
 * here, so an unset variable cannot mean d3d11 to one and cpu to another.
 *
 * pb_backend_demote turns a GPU run into a cpu run: a d3d11 run before the
 * executor's first method, when the window the D3D11 backend needs cannot
 * exist (the Vulkan window failed, SDL video is unavailable,
 * RECOMP_HEADLESS), so the frame is drawn, not left black; a gles run when
 * it has no OpenGL ES context (none at the first method, or none again
 * after a loss), so the menu and every pb_backend_is() name the CPU that
 * now draws.
 */
#ifndef PB_BACKEND_H
#define PB_BACKEND_H

#ifdef __cplusplus
extern "C" {
#endif

/* "d3d11" in the dxvk-native build, "gles" in an Android GLES build, else
 * "cpu". */
const char *pb_backend_default(void);

/* The backend for env (RECOMP_PB_BACKEND's value, may be NULL) with
 * dflt as the default and demoted set by pb_backend_demote: env when set
 * and not empty, else dflt; "cpu" instead of a GPU backend (anything but
 * cpu and null) when demoted. The returned text is env's own (any case) or a literal. Pure,
 * for the test. */
const char *pb_backend_resolve(const char *env, const char *dflt, int demoted);

/* Whether this binary has the backend name (any case): cpu and null
 * always, metal on Apple, d3d11 on Windows and in the dxvk-native build,
 * gles only under XBOXRECOMP_PB_GLES, which nothing defines yet (the
 * OpenGL ES backend's seam). */
int pb_backend_built(const char *name);

/* Whether name is one of the backends any build may have (cpu, null, metal,
 * d3d11, gles), built here or not. */
int pb_backend_known(const char *name);

/* b, or "cpu" when b is a known backend this binary lacks. Pure. */
const char *pb_backend_resolve_built(const char *b);

/* The backend for this run (pb_backend_resolve over RECOMP_PB_BACKEND),
 * then a known backend this binary lacks becomes cpu with one line ("[GPU]
 * gles backend not in this build: ..."). An unknown name is kept, as
 * before. */
const char *pb_backend(void);

/* Whether this run's backend is name, in any case ("d3d11", "metal", ...). */
int pb_backend_is(const char *name);

/* A GPU run (d3d11, metal, gles) becomes a cpu run, with one line saying
 * why; once per run. A no-op on cpu and null. The caller also moves the
 * executor to the CPU rasteriser if it was drawing on the GPU. */
void pb_backend_demote(const char *why);

#ifdef __cplusplus
}
#endif

#endif /* PB_BACKEND_H */
