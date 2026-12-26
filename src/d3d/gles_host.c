/**
 * gles_host.c - the GLES backend's EGL context, caps and clocks
 * (gles_host.h; gles-backend design D2, D3, D10).
 *
 * EGL and GLES are dlopen()ed and resolved through the vendored glad 2
 * loaders: nothing links them, so a build with XBOXRECOMP_PB_GLES links on
 * the Mac too, where init fails cleanly (no libEGL) and the run stays on
 * the CPU rasteriser.
 */
#include "gles_host.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <glad/egl.h>
#include <glad/gles2.h>

#include "recomp_env.h"

#define LOGP "[gles] "

/* EGL_MESA_platform_surfaceless: an ssh session on the Deck has no display
 * server, and the default display is then none. Not in the vendored glad
 * list, which names only what the backend needs on every driver. */
#define GLES_EGL_PLATFORM_SURFACELESS_MESA 0x31DD

static void *s_egl_lib, *s_gles_lib;
static EGLDisplay s_dpy = EGL_NO_DISPLAY;
static EGLConfig s_cfg;
static EGLContext s_ctx = EGL_NO_CONTEXT;
static EGLSurface s_pbuf = EGL_NO_SURFACE;
static struct gles_caps s_caps;
static int s_state;          /* 0 not tried, 1 up, -1 failed */
static int s_lost;           /* the context is gone (lost or forced) */
static char s_why[256];

static GLADapiproc egl_load(const char *name)
{
    void *p = s_egl_lib ? dlsym(s_egl_lib, name) : NULL;
    if (!p && eglGetProcAddress)
        p = (void *)eglGetProcAddress(name);
    return (GLADapiproc)p;
}

/* Core entry points from the GLES library first: EGL 1.4 without
 * EGL_KHR_get_all_proc_addresses returns only extension ones. */
static GLADapiproc gl_load(const char *name)
{
    void *p = s_gles_lib ? dlsym(s_gles_lib, name) : NULL;
    if (!p && eglGetProcAddress)
        p = (void *)eglGetProcAddress(name);
    return (GLADapiproc)p;
}

static void *open_first(const char *const *names)
{
    for (; *names; names++) {
        void *h = dlopen(*names, RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
    }
    return NULL;
}

static int has_ext(const char *name)
{
    GLint n = 0, i;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (i = 0; i < n; i++) {
        const char *e = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (e && !strcmp(e, name))
            return 1;
    }
    return 0;
}

/* The caps of the current context, then the gles_caps mask: `mali` is the
 * phone's measured set (design D2, P0's caps probe),
 * `floor` bare ES 3.0. A mask only turns features off: Mesa can then run
 * the phone's paths (no clip control: the 2z - w epilogue), never paths the
 * driver lacks. */
static void caps_read(void)
{
    struct gles_caps c;
    const char *m = recomp_env(RENV_GLES_CAPS);
    GLint v = 0;

    memset(&c, 0, sizeof c);
    glGetIntegerv(GL_MAJOR_VERSION, &c.major);
    glGetIntegerv(GL_MINOR_VERSION, &c.minor);
    if (GLAD_GL_ES_VERSION_3_2 && glCopyImageSubData)
        c.copy_image = 1;
    else if (GLAD_GL_EXT_copy_image && glCopyImageSubDataEXT)
        c.copy_image = 2;
    else if (GLAD_GL_OES_copy_image && glCopyImageSubDataOES)
        c.copy_image = 3;
    c.border_clamp = GLAD_GL_ES_VERSION_3_2 || GLAD_GL_EXT_texture_border_clamp
                     || GLAD_GL_OES_texture_border_clamp;
    c.clip_control = GLAD_GL_EXT_clip_control && glClipControlEXT;
    c.aniso = GLAD_GL_EXT_texture_filter_anisotropic;
    if (c.aniso)
        glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &c.max_aniso);
    c.buffer_storage = GLAD_GL_EXT_buffer_storage;
    c.timer_query = GLAD_GL_EXT_disjoint_timer_query;
    c.parallel_compile = GLAD_GL_KHR_parallel_shader_compile;
    c.color_buffer_float = GLAD_GL_EXT_color_buffer_float;
    if (GLAD_GL_ES_VERSION_3_1) {
        glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &v);
        c.frag_ssbo = v > 0;
    }
    c.fb_fetch = has_ext("GL_EXT_shader_framebuffer_fetch")
                 || has_ext("GL_ARM_shader_framebuffer_fetch");
    c.astc = GLAD_GL_ES_VERSION_3_2 || has_ext("GL_KHR_texture_compression_astc_ldr");
    if (GLAD_GL_ES_VERSION_3_2 && glGetGraphicsResetStatus)
        c.robustness = 1;
    else if (GLAD_GL_KHR_robustness && glGetGraphicsResetStatusKHR)
        c.robustness = 2;
    else if (GLAD_GL_EXT_robustness && glGetGraphicsResetStatusEXT)
        c.robustness = 3;
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &c.ubo_align);
    if (c.ubo_align < 16)
        c.ubo_align = 16;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &c.max_tex);
    glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &c.max_rb);
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, c.max_vp);
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &c.max_attribs);
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &c.binary_formats);
    c.surfaceless = s_pbuf == EGL_NO_SURFACE;
    c.robust_ctx = s_caps.robust_ctx;
    c.mask = "full";
    if (m && !strcasecmp(m, "mali")) {
        c.mask = "mali";
        c.clip_control = 0;
        c.parallel_compile = 0;
    } else if (m && !strcasecmp(m, "floor")) {
        c.mask = "floor";
        c.copy_image = c.border_clamp = c.clip_control = c.aniso = 0;
        c.buffer_storage = c.timer_query = c.parallel_compile = 0;
        c.color_buffer_float = c.frag_ssbo = c.fb_fetch = c.astc = 0;
    } else if (m && *m) {
        fprintf(stderr, LOGP "gles_caps=%s: not mali or floor, ignored\n", m);
    }
    s_caps = c;
}

static int fail(const char *fmt, const char *arg)
{
    snprintf(s_why, sizeof s_why, fmt, arg ? arg : "");
    return 0;
}

/* A display: the default one, else Mesa's surfaceless platform (no display
 * server), initialised. */
static int display_up(void)
{
    EGLint maj = 0, min = 0;
    const char *cext;

    s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (s_dpy != EGL_NO_DISPLAY && eglInitialize(s_dpy, &maj, &min))
        return 1;
    cext = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (cext && strstr(cext, "EGL_MESA_platform_surfaceless") && eglGetPlatformDisplay) {
        s_dpy = eglGetPlatformDisplay(GLES_EGL_PLATFORM_SURFACELESS_MESA,
                                      EGL_DEFAULT_DISPLAY, NULL);
        if (s_dpy != EGL_NO_DISPLAY && eglInitialize(s_dpy, &maj, &min))
            return 1;
    }
    s_dpy = EGL_NO_DISPLAY;
    return fail("no EGL display", NULL);
}

/* An ES 3 context with a lose-on-reset notification where the driver can
 * make one (D10), current on this thread with no surface, else on a 1x1
 * pbuffer. */
static int context_up(void)
{
    static const EGLint cfg_attr[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_NONE
    };
    EGLint robust[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0,
        EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT, EGL_LOSE_CONTEXT_ON_RESET_EXT,
        EGL_NONE
    };
    EGLint plain[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE };
    EGLint n = 0;

    if (!eglBindAPI(EGL_OPENGL_ES_API))
        return fail("eglBindAPI(OpenGL ES) failed", NULL);
    if (!eglChooseConfig(s_dpy, cfg_attr, &s_cfg, 1, &n) || n < 1)
        return fail("no ES 3 config", NULL);
    s_ctx = EGL_NO_CONTEXT;
    s_caps.robust_ctx = 0;
    if (GLAD_EGL_EXT_create_context_robustness) {
        s_ctx = eglCreateContext(s_dpy, s_cfg, EGL_NO_CONTEXT, robust);
        s_caps.robust_ctx = s_ctx != EGL_NO_CONTEXT;
    }
    if (s_ctx == EGL_NO_CONTEXT)
        s_ctx = eglCreateContext(s_dpy, s_cfg, EGL_NO_CONTEXT, plain);
    if (s_ctx == EGL_NO_CONTEXT)
        return fail("no ES 3 context", NULL);
    if (!GLAD_EGL_KHR_surfaceless_context
            || !eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s_ctx)) {
        static const EGLint pb[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        if (s_pbuf == EGL_NO_SURFACE)
            s_pbuf = eglCreatePbufferSurface(s_dpy, s_cfg, pb);
        if (s_pbuf == EGL_NO_SURFACE || !eglMakeCurrent(s_dpy, s_pbuf, s_pbuf, s_ctx))
            return fail("the context cannot be made current", NULL);
    }
    return 1;
}

static int init_body(void)
{
    static const char *const egl_names[] = {
#ifdef __ANDROID__
        "libEGL.so",
#else
        "libEGL.so.1", "libEGL.so",
#endif
        NULL
    };
    static const char *const gles_names[] = {
#ifdef __ANDROID__
        "libGLESv3.so", "libGLESv2.so",
#else
        "libGLESv2.so.2", "libGLESv2.so",
#endif
        NULL
    };
    int ver;

    if (!(s_egl_lib = open_first(egl_names)))
        return fail("no libEGL on this host", NULL);
    s_gles_lib = open_first(gles_names);
    eglGetProcAddress = (PFNEGLGETPROCADDRESSPROC)dlsym(s_egl_lib, "eglGetProcAddress");
    if (!eglGetProcAddress || !gladLoadEGL(EGL_NO_DISPLAY, egl_load))
        return fail("libEGL has no entry points", NULL);
    if (!display_up())
        return 0;
    /* Again with the display: its extensions (surfaceless, robustness). */
    gladLoadEGL(s_dpy, egl_load);
    if (!context_up())
        return 0;
    ver = gladLoadGLES2(gl_load);
    if (GLAD_VERSION_MAJOR(ver) < 3)
        return fail("the context is not OpenGL ES 3", NULL);
    caps_read();
    return 1;
}

int gles_host_init(char *why, size_t n)
{
    if (!s_state)
        s_state = init_body() ? 1 : -1;
    if (s_state < 0 && why && n)
        snprintf(why, n, "%s", s_why);
    return s_state > 0;
}

const struct gles_caps *gles_host_caps(void)
{
    return &s_caps;
}

int gles_host_compiler_id(char *out, size_t n)
{
    const char *v = (const char *)glGetString(GL_VENDOR);
    const char *r = (const char *)glGetString(GL_RENDERER);
    const char *s = (const char *)glGetString(GL_VERSION);
    if (s_state <= 0 || !v || !r || !s)
        return 0;
    return snprintf(out, n, "%s|%s|%s", v, r, s) < (int)n;
}

void gles_host_release(void)
{
    if (s_state > 0 && !s_lost)
        eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

int gles_host_acquire(void)
{
    EGLSurface s = s_pbuf;
    if (s_state <= 0 || s_lost)
        return 0;
    if (!eglMakeCurrent(s_dpy, s, s, s_ctx)) {
        if (eglGetError() == EGL_CONTEXT_LOST)
            s_lost = 1;
        return 0;
    }
    return 1;
}

int gles_host_lost(void)
{
    GLenum st = GL_NO_ERROR;
    if (s_lost)
        return 1;
    switch (s_caps.robustness) {
    case 1: st = glGetGraphicsResetStatus(); break;
    case 2: st = glGetGraphicsResetStatusKHR(); break;
    case 3: st = glGetGraphicsResetStatusEXT(); break;
    }
    if (st != GL_NO_ERROR)
        s_lost = 1;
    return s_lost;
}

void gles_host_force_loss(void)
{
    if (s_state <= 0 || s_lost)
        return;
    eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(s_dpy, s_ctx);
    s_ctx = EGL_NO_CONTEXT;
    s_lost = 1;
}

int gles_host_recreate(void)
{
    if (s_state <= 0)
        return 0;
    if (s_ctx != EGL_NO_CONTEXT) {
        eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(s_dpy, s_ctx);
        s_ctx = EGL_NO_CONTEXT;
    }
    s_lost = 0;
    if (!context_up()) {
        s_lost = 1;
        return 0;
    }
    /* The entry points stay valid (one driver); the caps are read again so
     * a mask and the version still hold for the new context. */
    gladLoadGLES2(gl_load);
    caps_read();
    return 1;
}

/* ---- the compile thread's context (gles-warmup D1) ------------------------ */

struct gles_share {
    EGLContext ctx;
    EGLSurface pbuf;
};

void *gles_host_share_new(void)
{
    EGLint robust[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0,
        EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT, EGL_LOSE_CONTEXT_ON_RESET_EXT,
        EGL_NONE
    };
    EGLint plain[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE };
    struct gles_share *sh;

    if (s_state <= 0 || s_lost || s_ctx == EGL_NO_CONTEXT)
        return NULL;
    if (!(sh = (struct gles_share *)calloc(1, sizeof *sh)))
        return NULL;
    /* EXT_create_context_robustness: contexts of one share group must ask
     * for the same reset strategy, so this one asks as the first did. */
    sh->ctx = eglCreateContext(s_dpy, s_cfg, s_ctx, s_caps.robust_ctx ? robust : plain);
    sh->pbuf = EGL_NO_SURFACE;
    if (sh->ctx == EGL_NO_CONTEXT) {
        free(sh);
        return NULL;
    }
    if (s_pbuf != EGL_NO_SURFACE) {
        /* A pbuffer is current on one thread at a time: its own. */
        static const EGLint pb[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        sh->pbuf = eglCreatePbufferSurface(s_dpy, s_cfg, pb);
        if (sh->pbuf == EGL_NO_SURFACE) {
            eglDestroyContext(s_dpy, sh->ctx);
            free(sh);
            return NULL;
        }
    }
    return sh;
}

int gles_host_share_bind(void *share)
{
    struct gles_share *sh = (struct gles_share *)share;
    if (!sh)
        return 0;
    /* The bound API is per thread. */
    if (!eglBindAPI(EGL_OPENGL_ES_API))
        return 0;
    return eglMakeCurrent(s_dpy, sh->pbuf, sh->pbuf, sh->ctx) == EGL_TRUE;
}

void gles_host_share_unbind(void *share)
{
    (void)share;
    eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglReleaseThread();
}

void gles_host_share_free(void *share)
{
    struct gles_share *sh = (struct gles_share *)share;
    if (!sh)
        return;
    if (sh->pbuf != EGL_NO_SURFACE)
        eglDestroySurface(s_dpy, sh->pbuf);
    eglDestroyContext(s_dpy, sh->ctx);
    free(sh);
}

uint64_t gles_host_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

double gles_host_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

void gles_host_copy_image(unsigned src, int sx, int sy, unsigned dst, int dx, int dy,
                          int w, int h)
{
    switch (s_caps.copy_image) {
    case 1:
        glCopyImageSubData(src, GL_TEXTURE_2D, 0, sx, sy, 0, dst, GL_TEXTURE_2D, 0, dx, dy, 0,
                           w, h, 1);
        break;
    case 2:
        glCopyImageSubDataEXT(src, GL_TEXTURE_2D, 0, sx, sy, 0, dst, GL_TEXTURE_2D, 0, dx, dy,
                              0, w, h, 1);
        break;
    case 3:
        glCopyImageSubDataOES(src, GL_TEXTURE_2D, 0, sx, sy, 0, dst, GL_TEXTURE_2D, 0, dx, dy,
                              0, w, h, 1);
        break;
    }
}

/* ---- a texture the CPU reads through its cache (gles_host.h) ------------- */

#ifdef __ANDROID__
#include <android/hardware_buffer.h>

#define GLES_EGL_NATIVE_BUFFER_ANDROID 0x3140
#define GLES_EGL_IMAGE_PRESERVED_KHR   0x30D2
#define GLES_EGL_NO_IMAGE ((EGLImageKHR)0)

/* Resolved at the first image: libnativewindow by dlsym (the APK links no
 * more libraries for it), the EGL and GL extensions through
 * eglGetProcAddress (not in the vendored glad lists). */
static struct {
    int tried, ok;
    int (*alloc)(const AHardwareBuffer_Desc *, AHardwareBuffer **);
    void (*describe)(const AHardwareBuffer *, AHardwareBuffer_Desc *);
    int (*lock)(AHardwareBuffer *, uint64_t, int32_t, const ARect *, void **);
    int (*unlock)(AHardwareBuffer *, int32_t *);
    void (*release)(AHardwareBuffer *);
    EGLClientBuffer (*client)(const AHardwareBuffer *);
    EGLImageKHR (*create)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
    EGLBoolean (*destroy)(EGLDisplay, EGLImageKHR);
    void (*target)(GLenum, void *);
} s_ahb;

struct cpu_image {
    AHardwareBuffer *buf;
    EGLImageKHR img;
    uint32_t stride;   /* pixels */
};

static int ahb_up(void)
{
    void *nw;
    if (s_ahb.tried)
        return s_ahb.ok;
    s_ahb.tried = 1;
    if (!(nw = dlopen("libnativewindow.so", RTLD_NOW)) || !eglGetProcAddress)
        return 0;
    *(void **)&s_ahb.alloc = dlsym(nw, "AHardwareBuffer_allocate");
    *(void **)&s_ahb.describe = dlsym(nw, "AHardwareBuffer_describe");
    *(void **)&s_ahb.lock = dlsym(nw, "AHardwareBuffer_lock");
    *(void **)&s_ahb.unlock = dlsym(nw, "AHardwareBuffer_unlock");
    *(void **)&s_ahb.release = dlsym(nw, "AHardwareBuffer_release");
    *(void **)&s_ahb.client = (void *)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    *(void **)&s_ahb.create = (void *)eglGetProcAddress("eglCreateImageKHR");
    *(void **)&s_ahb.destroy = (void *)eglGetProcAddress("eglDestroyImageKHR");
    *(void **)&s_ahb.target = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    s_ahb.ok = s_ahb.alloc && s_ahb.describe && s_ahb.lock && s_ahb.unlock && s_ahb.release
               && s_ahb.client && s_ahb.create && s_ahb.destroy && s_ahb.target;
    if (!s_ahb.ok)
        fprintf(stderr, LOGP "no AHardwareBuffer images: the readback stays on pack buffers\n");
    return s_ahb.ok;
}

static void *image_new(unsigned w, unsigned h, int cpu_read)
{
    static const EGLint attrs[] = { GLES_EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    AHardwareBuffer_Desc d;
    struct cpu_image *c;
    EGLClientBuffer cb;

    if (s_state <= 0 || !ahb_up() || !(c = (struct cpu_image *)calloc(1, sizeof *c)))
        return NULL;
    memset(&d, 0, sizeof d);
    d.width = w;
    d.height = h;
    d.layers = 1;
    d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    d.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE
              | (cpu_read ? AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN : 0u);
    if (s_ahb.alloc(&d, &c->buf) != 0 || !c->buf) {
        free(c);
        return NULL;
    }
    s_ahb.describe(c->buf, &d);
    c->stride = d.stride;
    cb = s_ahb.client(c->buf);
    c->img = cb ? s_ahb.create(s_dpy, EGL_NO_CONTEXT, GLES_EGL_NATIVE_BUFFER_ANDROID, cb, attrs)
                : GLES_EGL_NO_IMAGE;
    if (c->img == GLES_EGL_NO_IMAGE) {
        s_ahb.release(c->buf);
        free(c);
        return NULL;
    }
    s_ahb.target(GL_TEXTURE_2D, c->img);
    if (glGetError() != GL_NO_ERROR) {
        gles_host_cpu_image_free(c);
        return NULL;
    }
    return c;
}

void *gles_host_cpu_image_new(unsigned w, unsigned h)
{
    return image_new(w, h, 1);
}

void *gles_host_gpu_image_new(unsigned w, unsigned h)
{
    return image_new(w, h, 0);
}

void *gles_host_image_buffer(void *img)
{
    struct cpu_image *c = (struct cpu_image *)img;
    return c ? (void *)c->buf : NULL;
}

const void *gles_host_cpu_image_lock(void *img, uint32_t *pitch)
{
    struct cpu_image *c = (struct cpu_image *)img;
    void *p = NULL;
    if (!c || s_ahb.lock(c->buf, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &p) != 0)
        return NULL;
    *pitch = c->stride * 4u;
    return p;
}

void gles_host_cpu_image_unlock(void *img)
{
    struct cpu_image *c = (struct cpu_image *)img;
    if (c)
        s_ahb.unlock(c->buf, NULL);
}

void gles_host_cpu_image_free(void *img)
{
    struct cpu_image *c = (struct cpu_image *)img;
    if (!c)
        return;
    if (c->img != GLES_EGL_NO_IMAGE && s_dpy != EGL_NO_DISPLAY)
        s_ahb.destroy(s_dpy, c->img);
    s_ahb.release(c->buf);
    free(c);
}
#else
void *gles_host_cpu_image_new(unsigned w, unsigned h)
{
    (void)w;
    (void)h;
    return NULL;
}
void *gles_host_gpu_image_new(unsigned w, unsigned h)
{
    (void)w;
    (void)h;
    return NULL;
}
void *gles_host_image_buffer(void *img)
{
    (void)img;
    return NULL;
}
const void *gles_host_cpu_image_lock(void *img, uint32_t *pitch)
{
    (void)img;
    (void)pitch;
    return NULL;
}
void gles_host_cpu_image_unlock(void *img) { (void)img; }
void gles_host_cpu_image_free(void *img) { (void)img; }
#endif
