/**
 * The window's zero-copy present of the GLES backend's frames on Android
 * (gles-backend 6.1).
 *
 * The backend draws the window's frame into an AHardwareBuffer of its own
 * per presenter slot (gles_host_gpu_image_new) and publishes the buffer
 * (xbox_FramebufferWindowImagePublish). The SDL renderer's GLES context
 * makes an EGLImage and a GL texture of the same buffer here, and SDL wraps
 * that texture (SDL_PROP_TEXTURE_CREATE_OPENGLES2_TEXTURE_NUMBER), so the
 * overlay, the filters, the letterbox and the window shots run as for an
 * uploaded frame. What goes: the CPU lock and copy of the frame on the ack
 * thread (0.37 ms a frame at 1x, 1.27 at 2x on the phone)
 * and the texture upload on the main thread.
 *
 * The buffer holds what the readback hands over now: X8R8G8B8 bytes in an
 * RGBA8 image, which the renderer's XRGB8888 texture reads as it reads an
 * uploaded frame. Its pixels are finished when published (the backend
 * waits on its own fence first, a flip later, as the readback did); the
 * main thread's draws of it are followed by a release fence (fbg_fence)
 * that the ack thread waits for before drawing into it again.
 *
 * Nothing links EGL or GLES: the entry points come from SDL, as the backend
 * takes its own through its loader, and libnativewindow by dlopen as in
 * gles_host.c. Elsewhere every call is a stub that says no.
 */
#include "fb_present_gles.h"
#include "host_mobile.h"

#if XBOX_HOST_ANDROID

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>

static struct {
    int ok;
    EGLDisplay dpy;
    void (*acquire)(AHardwareBuffer *);
    void (*release)(AHardwareBuffer *);
    EGLClientBuffer (*client)(const AHardwareBuffer *);
    EGLImageKHR (*create)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
    EGLBoolean (*destroy)(EGLDisplay, EGLImageKHR);
    EGLSyncKHR (*sync_new)(EGLDisplay, EGLenum, const EGLint *);
    EGLint (*sync_wait)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
    EGLBoolean (*sync_free)(EGLDisplay, EGLSyncKHR);
    void (*target)(GLenum, GLeglImageOES);
    void (*gen)(GLsizei, GLuint *);
    void (*del)(GLsizei, const GLuint *);
    void (*bind)(GLenum, GLuint);
    void (*active)(GLenum);
    void (*get_int)(GLenum, GLint *);
    GLenum (*error)(void);
    void (*flush)(void);
} s_g;

int fbg_init(SDL_Renderer *ren, char *why, size_t n)
{
    const char *rn = ren ? SDL_GetRendererName(ren) : NULL;
    void *nw;

    memset(&s_g, 0, sizeof s_g);
    if (!rn || strcmp(rn, "opengles2") != 0) {
        snprintf(why, n, "renderer %s, not opengles2", rn ? rn : "none");
        return 0;
    }
    s_g.dpy = (EGLDisplay)SDL_EGL_GetCurrentDisplay();
    if (s_g.dpy == EGL_NO_DISPLAY) {
        snprintf(why, n, "no EGL display");
        return 0;
    }
    if (!(nw = dlopen("libnativewindow.so", RTLD_NOW))) {
        snprintf(why, n, "no libnativewindow");
        return 0;
    }
    *(void **)&s_g.acquire = dlsym(nw, "AHardwareBuffer_acquire");
    *(void **)&s_g.release = dlsym(nw, "AHardwareBuffer_release");
#define EGLP(f, name) (*(void **)&s_g.f = (void *)SDL_EGL_GetProcAddress(name))
#define GLP(f, name)  (*(void **)&s_g.f = (void *)SDL_GL_GetProcAddress(name))
    EGLP(client, "eglGetNativeClientBufferANDROID");
    EGLP(create, "eglCreateImageKHR");
    EGLP(destroy, "eglDestroyImageKHR");
    EGLP(sync_new, "eglCreateSyncKHR");
    EGLP(sync_wait, "eglClientWaitSyncKHR");
    EGLP(sync_free, "eglDestroySyncKHR");
    GLP(target, "glEGLImageTargetTexture2DOES");
    GLP(gen, "glGenTextures");
    GLP(del, "glDeleteTextures");
    GLP(bind, "glBindTexture");
    GLP(active, "glActiveTexture");
    GLP(get_int, "glGetIntegerv");
    GLP(error, "glGetError");
    GLP(flush, "glFlush");
#undef EGLP
#undef GLP
    s_g.ok = s_g.acquire && s_g.release && s_g.client && s_g.create && s_g.destroy
             && s_g.sync_new && s_g.sync_wait && s_g.sync_free && s_g.target && s_g.gen
             && s_g.del && s_g.bind && s_g.active && s_g.get_int && s_g.error && s_g.flush;
    if (!s_g.ok)
        snprintf(why, n, "an EGL, GLES or AHardwareBuffer entry point missing");
    return s_g.ok;
}

int fbg_on(void) { return s_g.ok; }

void fbg_buf_acquire(void *buf)
{
    if (buf && s_g.ok)
        s_g.acquire((AHardwareBuffer *)buf);
}

void fbg_buf_release(void *buf)
{
    if (buf && s_g.ok)
        s_g.release((AHardwareBuffer *)buf);
}

void fbg_drop(struct fbg_import *imp, int gl)
{
    if (imp->stex)
        SDL_DestroyTexture(imp->stex);
    if (gl && imp->tex)
        s_g.del(1, (const GLuint *)&imp->tex);
    if (imp->img)
        s_g.destroy(s_g.dpy, (EGLImageKHR)imp->img);
    fbg_buf_release(imp->buf);
    memset(imp, 0, sizeof *imp);
}

/* The image as imp->tex's storage, with the binding SDL believes in put
 * back: it binds a texture only when the SDL_Texture differs from its last. */
static int image_attach(struct fbg_import *imp)
{
    GLint unit = 0, was = 0;
    int i;

    /* An error SDL left behind is not this attach's (bounded: a lost
     * context can report one for ever). */
    for (i = 0; i < 16 && s_g.error() != GL_NO_ERROR; i++)
        ;
    s_g.get_int(GL_ACTIVE_TEXTURE, &unit);
    s_g.active(GL_TEXTURE0);
    s_g.get_int(GL_TEXTURE_BINDING_2D, &was);
    s_g.bind(GL_TEXTURE_2D, imp->tex);
    s_g.target(GL_TEXTURE_2D, (GLeglImageOES)imp->img);
    s_g.bind(GL_TEXTURE_2D, (GLuint)was);
    s_g.active((GLenum)unit);
    return s_g.error() == GL_NO_ERROR;
}

SDL_Texture *fbg_import(SDL_Renderer *ren, struct fbg_import *imp, void *buf,
                        uint32_t w, uint32_t h)
{
    static const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    EGLClientBuffer cb;
    SDL_PropertiesID p;

    if (imp->buf == buf && imp->stex)
        return imp->stex;
    fbg_drop(imp, 1);
    if (!s_g.ok || !buf)
        return NULL;
    /* SDL's queued draws first: the bindings change under them. */
    SDL_FlushRenderer(ren);
    fbg_buf_acquire(buf);
    imp->buf = buf;
    cb = s_g.client((const AHardwareBuffer *)buf);
    imp->img = cb ? (void *)s_g.create(s_g.dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb,
                                       attrs)
                  : NULL;
    if (!imp->img) {
        fbg_drop(imp, 1);
        return NULL;
    }
    s_g.gen(1, (GLuint *)&imp->tex);
    if (!image_attach(imp)) {
        fbg_drop(imp, 1);
        return NULL;
    }
    p = SDL_CreateProperties();
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_XRGB8888);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, w);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, h);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_OPENGLES2_TEXTURE_NUMBER, imp->tex);
    imp->stex = SDL_CreateTextureWithProperties(ren, p);
    SDL_DestroyProperties(p);
    /* SDL 3.4's GLES2 renderer gives even a texture it was handed fresh
     * storage (glTexImage2D), which cuts it from the image: a black frame
     * on the phone. The image goes back on after it. */
    if (imp->stex && !image_attach(imp)) {
        SDL_DestroyTexture(imp->stex);
        imp->stex = NULL;
    }
    if (!imp->stex) {
        fbg_drop(imp, 1);
        return NULL;
    }
    return imp->stex;
}

void *fbg_fence(void)
{
    EGLSyncKHR f;
    if (!s_g.ok)
        return NULL;
    f = s_g.sync_new(s_g.dpy, EGL_SYNC_FENCE_KHR, NULL);
    if (f == EGL_NO_SYNC_KHR)
        return NULL;
    /* Submitted now, so another thread's wait on it can end: a fence still
     * in this context's queue never signals there. */
    s_g.flush();
    return (void *)f;
}

int fbg_wait(void *sync, uint64_t timeout_ns)
{
    if (!sync || !s_g.ok)
        return 1;
    return s_g.sync_wait(s_g.dpy, (EGLSyncKHR)sync, 0, (EGLTimeKHR)timeout_ns)
           == EGL_CONDITION_SATISFIED_KHR;
}

void fbg_fence_free(void *sync)
{
    if (sync && s_g.ok)
        s_g.sync_free(s_g.dpy, (EGLSyncKHR)sync);
}

#else /* !XBOX_HOST_ANDROID */

int fbg_init(SDL_Renderer *ren, char *why, size_t n)
{
    (void)ren;
    SDL_snprintf(why, n, "not Android");
    return 0;
}
int  fbg_on(void) { return 0; }
void fbg_buf_acquire(void *buf) { (void)buf; }
void fbg_buf_release(void *buf) { (void)buf; }
SDL_Texture *fbg_import(SDL_Renderer *ren, struct fbg_import *imp, void *buf,
                        uint32_t w, uint32_t h)
{
    (void)ren;
    (void)imp;
    (void)buf;
    (void)w;
    (void)h;
    return NULL;
}
void  fbg_drop(struct fbg_import *imp, int gl)
{
    (void)imp;
    (void)gl;
}
void *fbg_fence(void) { return NULL; }
int   fbg_wait(void *sync, uint64_t timeout_ns)
{
    (void)sync;
    (void)timeout_ns;
    return 1;
}
void  fbg_fence_free(void *sync) { (void)sync; }

#endif
