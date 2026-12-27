/**
 * The GLES backend's host: the EGL display and context nv2a_pb_gles.c draws
 * with, the driver's capabilities, and the clocks (gles-backend design D3).
 * The non-window half of d3d11_host.h: the backend owns no window, its
 * frames reach the SDL presenter as pixels (D9).
 *
 * Nothing links EGL or GLES. gles_host.c dlopen()s libEGL and libGLESv2
 * (libGLESv3 on Android) and resolves every entry point through the
 * vendored glad loaders (third_party/glad), so the backend builds on every
 * POSIX host, and on one with no EGL (the Mac) gles_host_init fails with a
 * reason and the run stays on the CPU rasteriser.
 *
 * The context is surfaceless (EGL_KHR_surfaceless_context), or current on a
 * 1x1 pbuffer where that is missing, and shares only with the warm-up's
 * compile context (gles_host_share_*). Every call is made on the thread
 * that called gles_host_init (the NV2A ack thread, or a test's main
 * thread), except gles_host_caps, which only reads, and the share
 * context's bind and unbind, which run on the compile thread.
 */
#ifndef GLES_HOST_H
#define GLES_HOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the driver offers past the GLES 3.0 floor (D2), after the
 * RECOMP_DEBUG=gles_caps mask: each feature the backend uses has a cheap
 * fallback, so a 0 here only picks the other path. */
struct gles_caps {
    int major, minor;          /* the context's ES version */
    int copy_image;            /* glCopyImageSubData: 3.2 core, EXT or OES */
    int border_clamp;          /* CLAMP_TO_BORDER with any colour */
    int clip_control;          /* EXT_clip_control: clip z in [0, 1] (D6) */
    int aniso;                 /* EXT_texture_filter_anisotropic */
    float max_aniso;
    int buffer_storage;        /* EXT_buffer_storage (P4's persistent rings) */
    int timer_query;           /* EXT_disjoint_timer_query (P4) */
    int parallel_compile;      /* KHR_parallel_shader_compile (P4) */
    int color_buffer_float;    /* EXT_color_buffer_float (P6's AO) */
    int frag_ssbo;             /* ES 3.1 with fragment SSBOs (P3's exact counts) */
    int fb_fetch;              /* EXT_ or ARM_shader_framebuffer_fetch (P4) */
    int astc;                  /* ASTC LDR textures: 3.2 core or KHR (textures.stock) */
    int robustness;            /* glGetGraphicsResetStatus: 3.2 core, KHR or EXT */
    int ubo_align;             /* GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT */
    int max_tex;               /* GL_MAX_TEXTURE_SIZE */
    int max_rb;                /* GL_MAX_RENDERBUFFER_SIZE */
    int max_vp[2];             /* GL_MAX_VIEWPORT_DIMS */
    int max_attribs;           /* GL_MAX_VERTEX_ATTRIBS */
    int binary_formats;        /* GL_NUM_PROGRAM_BINARY_FORMATS */
    int surfaceless;           /* 0: current on a 1x1 pbuffer */
    int robust_ctx;            /* made with a lose-on-reset notification */
    const char *mask;          /* "full", "mali" or "floor" (gles_caps) */
};

/* Loads EGL and GLES, makes the context current on this thread and reads
 * the caps. 0 on failure, with a reason in why (n bytes). Once: a second
 * call returns the first one's answer. */
int gles_host_init(char *why, size_t n);
const struct gles_caps *gles_host_caps(void);
/* The driver's identity for a program-binary cache key (shader_cache.h):
 * GL_VENDOR|GL_RENDERER|GL_VERSION, Mali's naming the driver build. */
int gles_host_compiler_id(char *out, size_t n);

/* ---- lifecycle and loss (D10) ------------------------------------------ */

/* Releases the context from this thread (the suspend), and makes it current
 * again (the resume). acquire returns 0 when the context is gone. */
void gles_host_release(void);
int  gles_host_acquire(void);
/* Nonzero when the context was lost: an EGL_CONTEXT_LOST make-current, or
 * a reset glGetGraphicsResetStatus reports (where robustness exists). */
int  gles_host_lost(void);
/* RECOMP_DEBUG=gles_lose: destroys the context as a driver reset would. */
void gles_host_force_loss(void);
/* A new context after a loss, current on this thread, the caps read again.
 * Every GL name of the old one is gone. 0 when none can be made. */
int  gles_host_recreate(void);

/* ---- a second context for a compile thread (gles-warmup D1) ------------ *
 *
 * A context in the backend context's share group, so programs linked on
 * another thread are the backend's to draw with. Made on the backend's
 * thread, while its context is up; bound and released on the worker,
 * surfaceless or on its own 1x1 pbuffer as the first one; freed on the
 * backend's thread once the worker has released it (and before
 * gles_host_recreate: a new context is a new share group). NULL when the
 * driver will not make one. */
void *gles_host_share_new(void);
int   gles_host_share_bind(void *share);
void  gles_host_share_unbind(void *share);
void  gles_host_share_free(void *share);

/* ---- clocks ---------------------------------------------------------- */

uint64_t gles_host_now_us(void);
double   gles_host_now_ms(void);

/* ---- entry points past the floor ---------------------------------------- */

/* glCopyImageSubData for two 2D textures, whichever of 3.2, EXT or OES the
 * driver has; only when caps.copy_image. */
void gles_host_copy_image(unsigned src, int sx, int sy, unsigned dst, int dx, int dy,
                          int w, int h);

/* ---- a texture the CPU reads through its cache (P4) --------------------- *
 *
 * On Mali a pixel-pack buffer maps uncached: copying a 640x480 frame out of
 * it took ~6 ms (p4-rdsplit). On Android a texture can instead be backed by
 * an AHardwareBuffer allocated for CPU_READ_OFTEN (cached; its lock does
 * the cache maintenance), through an EGLImage. Elsewhere there is none and
 * the backend keeps its pack buffers. */

/* Backs the 2D texture bound to GL_TEXTURE_2D on the active unit with a
 * w x h RGBA8 CPU-readable image. NULL when the host has none (not
 * Android, an entry point missing, an allocation refused). */
void       *gles_host_cpu_image_new(unsigned w, unsigned h);
/* The pixels, rows `*pitch` bytes apart, first row first, after the GPU's
 * writes the caller has waited for; NULL on failure. Unlock after. */
const void *gles_host_cpu_image_lock(void *img, uint32_t *pitch);
void        gles_host_cpu_image_unlock(void *img);
/* Frees the image (its texture is the caller's to delete). Safe after a
 * context loss: the buffer and the EGLImage are the display's. */
void        gles_host_cpu_image_free(void *img);
/* The same image for the GPU only (no CPU read usage), for the window's
 * zero-copy present: another context samples it through an
 * EGLImage of its own. Freed with gles_host_cpu_image_free. */
void       *gles_host_gpu_image_new(unsigned w, unsigned h);
/* The image's AHardwareBuffer (NULL when none). */
void       *gles_host_image_buffer(void *img);

#ifdef __cplusplus
}
#endif

#endif /* GLES_HOST_H */
