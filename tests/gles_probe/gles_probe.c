/* gles_probe: what an EGL + OpenGL ES 3.x driver really offers (gles-backend
 * P0, task 1.1). The GLES backend's caps (D2) and its `mali` mask preset are
 * written from this output, not from an extension list of a newer driver.
 *
 * Nothing links EGL or GLES: both are dlopen()ed and every entry point is
 * resolved at run time, as the backend's loader will (D3). So the probe
 * builds on every host, and on one with no EGL (the Mac) it says so and exits
 * 77, which ctest reports as a skip.
 *
 *   gles_probe [OUT_FILE]       (stdout when no file is given)
 *   gles_probe --corpus DIR [OUT_FILE]
 *
 * --corpus (P1, task 2.6): compile every text DIR/corpus.txt lists (`V` and
 * `F` lines, as tests/d3d8_glsl_split's GLSL_CORPUS writes them) on this
 * driver, link each `L vert frag` pair, and print each failure with the
 * driver's info log, then the compile times. Exit 1 if any failed.
 *
 * Exit: 0 a context was made and probed, 77 no EGL or no display, 1 EGL is
 * there but no ES 3 context could be made current.
 *
 * The enum values are spelled out here instead of coming from the Khronos
 * headers, which the toolkit does not vendor yet (3.2's loader adds them). */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean, EGLenum;
typedef unsigned int GLenum, GLuint;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte;

#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NONE 0x3038
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_CLIENT_APIS 0x308D
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT 0x0001
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT 0x30BF
#define EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT 0x3138
#define EGL_LOSE_CONTEXT_ON_RESET_EXT 0x31BF

#define GL_NO_ERROR 0
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define GL_EXTENSIONS 0x1F03
#define GL_NUM_EXTENSIONS 0x821D
#define GL_MAJOR_VERSION 0x821B
#define GL_MINOR_VERSION 0x821C
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE
#define GL_PROGRAM_BINARY_FORMATS 0x87FF
#define GL_NUM_COMPRESSED_TEXTURE_FORMATS 0x86A2
#define GL_COMPRESSED_TEXTURE_FORMATS 0x86A3
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_LOW_FLOAT 0x8DF0
#define GL_MEDIUM_FLOAT 0x8DF1
#define GL_HIGH_FLOAT 0x8DF2
#define GL_MEDIUM_INT 0x8DF4
#define GL_HIGH_INT 0x8DF5
#define GL_RESET_NOTIFICATION_STRATEGY 0x8256
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84

typedef void *(*PFN_eglGetProcAddress)(const char *);
typedef EGLDisplay (*PFN_eglGetDisplay)(void *);
typedef EGLBoolean (*PFN_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*PFN_eglTerminate)(EGLDisplay);
typedef const char *(*PFN_eglQueryString)(EGLDisplay, EGLint);
typedef EGLBoolean (*PFN_eglBindAPI)(EGLenum);
typedef EGLBoolean (*PFN_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*PFN_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLBoolean (*PFN_eglDestroyContext)(EGLDisplay, EGLContext);
typedef EGLSurface (*PFN_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLBoolean (*PFN_eglDestroySurface)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*PFN_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLint (*PFN_eglGetError)(void);

typedef const GLubyte *(*PFN_glGetString)(GLenum);
typedef const GLubyte *(*PFN_glGetStringi)(GLenum, GLuint);
typedef void (*PFN_glGetIntegerv)(GLenum, GLint *);
typedef void (*PFN_glGetFloatv)(GLenum, GLfloat *);
typedef GLenum (*PFN_glGetError)(void);
typedef void (*PFN_glGetShaderPrecisionFormat)(GLenum, GLenum, GLint *, GLint *);
typedef GLuint (*PFN_glCreateShader)(GLenum);
typedef void (*PFN_glShaderSource)(GLuint, GLsizei, const char *const *, const GLint *);
typedef void (*PFN_glCompileShader)(GLuint);
typedef void (*PFN_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, char *);
typedef void (*PFN_glDeleteShader)(GLuint);
typedef GLuint (*PFN_glCreateProgram)(void);
typedef void (*PFN_glAttachShader)(GLuint, GLuint);
typedef void (*PFN_glLinkProgram)(GLuint);
typedef void (*PFN_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, char *);
typedef void (*PFN_glDeleteProgram)(GLuint);

static struct {
    PFN_eglGetProcAddress GetProcAddress;
    PFN_eglGetDisplay GetDisplay;
    PFN_eglInitialize Initialize;
    PFN_eglTerminate Terminate;
    PFN_eglQueryString QueryString;
    PFN_eglBindAPI BindAPI;
    PFN_eglChooseConfig ChooseConfig;
    PFN_eglCreateContext CreateContext;
    PFN_eglDestroyContext DestroyContext;
    PFN_eglCreatePbufferSurface CreatePbufferSurface;
    PFN_eglDestroySurface DestroySurface;
    PFN_eglMakeCurrent MakeCurrent;
    PFN_eglGetError GetError;
} egl;

static struct {
    PFN_glGetString GetString;
    PFN_glGetStringi GetStringi;
    PFN_glGetIntegerv GetIntegerv;
    PFN_glGetFloatv GetFloatv;
    PFN_glGetError GetError;
    PFN_glGetShaderPrecisionFormat GetShaderPrecisionFormat;
    PFN_glCreateShader CreateShader;
    PFN_glShaderSource ShaderSource;
    PFN_glCompileShader CompileShader;
    PFN_glGetShaderiv GetShaderiv;
    PFN_glGetShaderInfoLog GetShaderInfoLog;
    PFN_glDeleteShader DeleteShader;
    PFN_glCreateProgram CreateProgram;
    PFN_glAttachShader AttachShader;
    PFN_glLinkProgram LinkProgram;
    PFN_glGetProgramiv GetProgramiv;
    PFN_glGetProgramInfoLog GetProgramInfoLog;
    PFN_glDeleteProgram DeleteProgram;
} gl;

static FILE *out;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
}

static void *open_first(const char *const *names, const char **which)
{
    for (; *names; names++) {
        void *h = dlopen(*names, RTLD_NOW | RTLD_LOCAL);
        if (h) {
            *which = *names;
            return h;
        }
    }
    return NULL;
}

/* Core GLES entry points come from the GLES library itself: Android's
 * eglGetProcAddress only promises extension functions unless the display
 * has EGL_KHR_get_all_proc_addresses. */
static void *gl_sym(void *lib, const char *name)
{
    void *p = lib ? dlsym(lib, name) : NULL;
    return p ? p : egl.GetProcAddress(name);
}

static int has_word(const char *list, const char *word)
{
    size_t n = strlen(word);
    for (const char *p = list; p && (p = strstr(p, word)); p += n)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
            return 1;
    return 0;
}

static void print_words(const char *title, const char *list)
{
    int count = 0;
    say("%s:\n", title);
    if (!list) {
        say("  (none)\n");
        return;
    }
    const char *p = list;
    while (*p) {
        while (*p == ' ')
            p++;
        const char *e = p;
        while (*e && *e != ' ')
            e++;
        if (e > p) {
            say("  %.*s\n", (int)(e - p), p);
            count++;
        }
        p = e;
    }
    say("  (%d)\n", count);
}

/* One limit per line; "n/a" when the query is an error on this context
 * (an ES 3.1 enum on a 3.0 context, an extension enum without it). */
static void limit_i(const char *name, GLenum e, int n)
{
    GLint v[4] = {0, 0, 0, 0};
    while (gl.GetError() != GL_NO_ERROR) {
    }
    gl.GetIntegerv(e, v);
    if (gl.GetError() != GL_NO_ERROR) {
        say("  %-40s n/a\n", name);
        return;
    }
    say("  %-40s", name);
    for (int i = 0; i < n; i++)
        say(" %d", v[i]);
    say("\n");
}

static void limit_f(const char *name, GLenum e, int n)
{
    GLfloat v[4] = {0, 0, 0, 0};
    while (gl.GetError() != GL_NO_ERROR) {
    }
    gl.GetFloatv(e, v);
    if (gl.GetError() != GL_NO_ERROR) {
        say("  %-40s n/a\n", name);
        return;
    }
    say("  %-40s", name);
    for (int i = 0; i < n; i++)
        say(" %g", v[i]);
    say("\n");
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* ---- --corpus: the GLSL corpus on this driver ---- */

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    if (b)
        b[n] = '\0';
    fclose(f);
    return b;
}

/* The compiled shaders by file name, for the links. */
#define CORPUS_MAX 8192
static struct {
    char name[96];
    GLuint sh;
    int ok;
} s_sh[CORPUS_MAX];
static int s_nsh;

static double s_ms_sum, s_ms_max;
static char s_ms_max_name[96];

static int compile_one(const char *dir, const char *name, GLenum stage)
{
    char path[1024];
    char *src;
    GLint ok = 0, len = 0;
    double t0, dt;
    if (s_nsh == CORPUS_MAX)
        return -1;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (!(src = read_file(path))) {
        say("FAIL compile %s: cannot read %s\n", name, path);
        return -1;
    }
    snprintf(s_sh[s_nsh].name, sizeof s_sh[s_nsh].name, "%s", name);
    t0 = now_ms();
    GLuint sh = gl.CreateShader(stage);
    const char *const srcs[1] = {src};
    gl.ShaderSource(sh, 1, srcs, NULL);
    gl.CompileShader(sh);
    gl.GetShaderiv(sh, GL_COMPILE_STATUS, &ok);   /* waits for the compile */
    dt = now_ms() - t0;
    s_ms_sum += dt;
    if (dt > s_ms_max) {
        s_ms_max = dt;
        snprintf(s_ms_max_name, sizeof s_ms_max_name, "%s", name);
    }
    if (!ok) {
        gl.GetShaderiv(sh, GL_INFO_LOG_LENGTH, &len);
        char *log = calloc(1, (size_t)(len > 0 ? len : 1) + 1);
        gl.GetShaderInfoLog(sh, len, NULL, log);
        say("FAIL compile %s:\n%s\n", name, log);
        free(log);
    }
    free(src);
    s_sh[s_nsh].sh = sh;
    s_sh[s_nsh].ok = ok != 0;
    return s_nsh++;
}

static int find_sh(const char *name)
{
    for (int i = 0; i < s_nsh; i++)
        if (!strcmp(s_sh[i].name, name))
            return i;
    return -1;
}

static int run_corpus(const char *dir)
{
    char path[1024], line[512], a[256], b[256];
    char k;
    FILE *f;
    int nc = 0, bc = 0, nl = 0, bl = 0;
    double t_start = now_ms(), link_ms = 0;
    snprintf(path, sizeof path, "%s/corpus.txt", dir);
    if (!(f = fopen(path, "r"))) {
        say("gles_probe: no %s\n", path);
        return 1;
    }
    if (!gl.CreateShader || !gl.ShaderSource || !gl.CompileShader || !gl.GetShaderiv
            || !gl.GetShaderInfoLog || !gl.CreateProgram || !gl.AttachShader || !gl.LinkProgram
            || !gl.GetProgramiv || !gl.GetProgramInfoLog || !gl.DeleteShader || !gl.DeleteProgram) {
        say("gles_probe: shader entry points missing\n");
        fclose(f);
        return 1;
    }
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%c %255s", &k, a) == 2 && (k == 'V' || k == 'F')) {
            int i = compile_one(dir, a, k == 'V' ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
            nc++;
            if (i < 0 || !s_sh[i].ok)
                bc++;
        }
    }
    rewind(f);
    while (fgets(line, sizeof line, f)) {
        int iv, ifr;
        GLint ok = 0, len = 0;
        if (sscanf(line, "%c %255s %255s", &k, a, b) != 3 || k != 'L')
            continue;
        nl++;
        iv = find_sh(a);
        ifr = find_sh(b);
        if (iv < 0 || ifr < 0 || !s_sh[iv].ok || !s_sh[ifr].ok) {
            say("FAIL link %s %s: a text did not compile\n", a, b);
            bl++;
            continue;
        }
        double t0 = now_ms();
        GLuint p = gl.CreateProgram();
        gl.AttachShader(p, s_sh[iv].sh);
        gl.AttachShader(p, s_sh[ifr].sh);
        gl.LinkProgram(p);
        gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
        link_ms += now_ms() - t0;
        if (!ok) {
            gl.GetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
            char *log = calloc(1, (size_t)(len > 0 ? len : 1) + 1);
            gl.GetProgramInfoLog(p, len, NULL, log);
            say("FAIL link %s %s:\n%s\n", a, b, log);
            free(log);
            bl++;
        }
        gl.DeleteProgram(p);
    }
    fclose(f);
    for (int i = 0; i < s_nsh; i++)
        gl.DeleteShader(s_sh[i].sh);
    say("corpus: %d texts, %d failed to compile; %d links, %d failed\n", nc, bc, nl, bl);
    say("corpus: compile %.0f ms in all, %.2f ms mean, max %.1f ms (%s); link %.0f ms in all,"
        " %.2f ms mean; %.1f s wall\n", s_ms_sum, nc ? s_ms_sum / nc : 0.0, s_ms_max,
        s_ms_max_name, link_ms, nl ? link_ms / nl : 0.0, (now_ms() - t_start) / 1e3);
    return bc || bl ? 1 : 0;
}

int main(int argc, char **argv)
{
    const char *corpus = NULL;
    out = stdout;
    if (argc > 2 && !strcmp(argv[1], "--corpus")) {
        corpus = argv[2];
        argv += 2;
        argc -= 2;
    }
    if (argc > 1 && !(out = fopen(argv[1], "w"))) {
        perror(argv[1]);
        return 1;
    }
    static const char *const egl_names[] = {"libEGL.so", "libEGL.so.1", NULL};
    static const char *const gles_names[] = {"libGLESv3.so", "libGLESv2.so", "libGLESv2.so.2", NULL};
    const char *egl_name = NULL, *gles_name = NULL;
    void *egl_lib = open_first(egl_names, &egl_name);
    if (!egl_lib) {
        say("gles_probe: no libEGL on this host (%s); skipped\n", dlerror());
        return 77;
    }
    void *gles_lib = open_first(gles_names, &gles_name);
    say("libEGL: %s\nlibGLES: %s\n", egl_name, gles_name ? gles_name : "(none; eglGetProcAddress only)");

#define EGL_SYM(n)                                                    \
    if (!(*(void **)&egl.n = dlsym(egl_lib, "egl" #n))) {             \
        say("gles_probe: libEGL has no egl" #n "; skipped\n");         \
        return 77;                                                    \
    }
    EGL_SYM(GetProcAddress)
    EGL_SYM(GetDisplay)
    EGL_SYM(Initialize)
    EGL_SYM(Terminate)
    EGL_SYM(QueryString)
    EGL_SYM(BindAPI)
    EGL_SYM(ChooseConfig)
    EGL_SYM(CreateContext)
    EGL_SYM(DestroyContext)
    EGL_SYM(CreatePbufferSurface)
    EGL_SYM(DestroySurface)
    EGL_SYM(MakeCurrent)
    EGL_SYM(GetError)
#undef EGL_SYM

    print_words("EGL client extensions", egl.QueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS));
    EGLDisplay dpy = egl.GetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (dpy == EGL_NO_DISPLAY || !egl.Initialize(dpy, &maj, &min)) {
        say("gles_probe: no EGL display (eglGetError 0x%x); skipped\n", egl.GetError());
        return 77;
    }
    const char *eext = egl.QueryString(dpy, EGL_EXTENSIONS);
    say("EGL_VERSION: %s (%d.%d)\n", egl.QueryString(dpy, EGL_VERSION), maj, min);
    say("EGL_VENDOR: %s\n", egl.QueryString(dpy, EGL_VENDOR));
    say("EGL_CLIENT_APIS: %s\n", egl.QueryString(dpy, EGL_CLIENT_APIS));
    print_words("EGL display extensions", eext);

    egl.BindAPI(EGL_OPENGL_ES_API);
    /* The backend's context never draws to a surface; the pbuffer bit is
     * asked for only so the fallback below can use the same config. */
    const EGLint cfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                               EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                               EGL_NONE};
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!egl.ChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
        say("gles_probe: no ES3 + pbuffer EGLConfig (eglGetError 0x%x)\n", egl.GetError());
        return 1;
    }

    /* Highest minor first: on Android the driver returns its highest
     * compatible version for 3.0 anyway, but Mesa honours the request. */
    EGLContext ctx = EGL_NO_CONTEXT;
    int asked_minor = -1;
    double t0 = now_ms();
    for (int m = 2; m >= 0 && ctx == EGL_NO_CONTEXT; m--) {
        const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, m, EGL_NONE};
        ctx = egl.CreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
        asked_minor = m;
    }
    double t_ctx = now_ms() - t0;
    if (ctx == EGL_NO_CONTEXT) {
        say("gles_probe: no ES 3.x context (eglGetError 0x%x)\n", egl.GetError());
        return 1;
    }
    say("context: asked ES 3.%d, created in %.1f ms\n", asked_minor, t_ctx);

    /* Surfaceless first (D3); a 1x1 pbuffer is the fallback. Tried even
     * when the extension is not listed, so a driver that works without
     * advertising it is visible here. */
    EGLSurface pbuf = EGL_NO_SURFACE;
    int surfaceless = egl.MakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx) ? 1 : 0;
    say("surfaceless: %s (KHR_surfaceless_context %s)\n", surfaceless ? "yes" : "no",
        has_word(eext, "EGL_KHR_surfaceless_context") ? "listed" : "not listed");
    if (!surfaceless) {
        const EGLint pb_attr[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        pbuf = egl.CreatePbufferSurface(dpy, cfg, pb_attr);
        if (pbuf == EGL_NO_SURFACE || !egl.MakeCurrent(dpy, pbuf, pbuf, ctx)) {
            say("pbuffer: failed (eglGetError 0x%x)\n", egl.GetError());
            return 1;
        }
        say("pbuffer: yes (1x1)\n");
    }

    *(void **)&gl.GetString = gl_sym(gles_lib, "glGetString");
    *(void **)&gl.GetStringi = gl_sym(gles_lib, "glGetStringi");
    *(void **)&gl.GetIntegerv = gl_sym(gles_lib, "glGetIntegerv");
    *(void **)&gl.GetFloatv = gl_sym(gles_lib, "glGetFloatv");
    *(void **)&gl.GetError = gl_sym(gles_lib, "glGetError");
    *(void **)&gl.GetShaderPrecisionFormat = gl_sym(gles_lib, "glGetShaderPrecisionFormat");
    if (!gl.GetString || !gl.GetStringi || !gl.GetIntegerv || !gl.GetFloatv || !gl.GetError) {
        say("gles_probe: GLES entry points missing\n");
        return 1;
    }

    say("GL_VERSION: %s\n", (const char *)gl.GetString(GL_VERSION));
    say("GL_RENDERER: %s\n", (const char *)gl.GetString(GL_RENDERER));
    say("GL_VENDOR: %s\n", (const char *)gl.GetString(GL_VENDOR));
    say("GL_SHADING_LANGUAGE_VERSION: %s\n", (const char *)gl.GetString(GL_SHADING_LANGUAGE_VERSION));
    GLint vmaj = 0, vmin = 0;
    gl.GetIntegerv(GL_MAJOR_VERSION, &vmaj);
    gl.GetIntegerv(GL_MINOR_VERSION, &vmin);
    say("GL version: %d.%d\n", vmaj, vmin);
    if (corpus) {
#define GL_SYM(n) *(void **)&gl.n = gl_sym(gles_lib, "gl" #n);
        GL_SYM(CreateShader)
        GL_SYM(ShaderSource)
        GL_SYM(CompileShader)
        GL_SYM(GetShaderiv)
        GL_SYM(GetShaderInfoLog)
        GL_SYM(DeleteShader)
        GL_SYM(CreateProgram)
        GL_SYM(AttachShader)
        GL_SYM(LinkProgram)
        GL_SYM(GetProgramiv)
        GL_SYM(GetProgramInfoLog)
        GL_SYM(DeleteProgram)
#undef GL_SYM
        int rc = run_corpus(corpus);
        egl.MakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (pbuf != EGL_NO_SURFACE)
            egl.DestroySurface(dpy, pbuf);
        egl.DestroyContext(dpy, ctx);
        egl.Terminate(dpy);
        if (out != stdout)
            fclose(out);
        return rc;
    }

    GLint next = 0;
    gl.GetIntegerv(GL_NUM_EXTENSIONS, &next);
    /* One space-separated copy for the summary lookups below. */
    size_t cap = 1, len = 0;
    for (GLint i = 0; i < next; i++) {
        const char *s = (const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)i);
        cap += s ? strlen(s) + 1 : 0;
    }
    char *gext = calloc(1, cap);
    for (GLint i = 0; i < next; i++) {
        const char *s = (const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)i);
        if (!s)
            continue;
        len += (size_t)sprintf(gext + len, "%s%s", len ? " " : "", s);
    }
    print_words("GL extensions", gext);

    say("limits:\n");
    limit_i("GL_MAX_TEXTURE_SIZE", 0x0D33, 1);
    limit_i("GL_MAX_3D_TEXTURE_SIZE", 0x8073, 1);
    limit_i("GL_MAX_ARRAY_TEXTURE_LAYERS", 0x88FF, 1);
    limit_i("GL_MAX_CUBE_MAP_TEXTURE_SIZE", 0x851C, 1);
    limit_i("GL_MAX_RENDERBUFFER_SIZE", 0x84E8, 1);
    limit_i("GL_MAX_VIEWPORT_DIMS", 0x0D3A, 2);
    limit_i("GL_MAX_VERTEX_ATTRIBS", 0x8869, 1);
    limit_i("GL_MAX_VERTEX_UNIFORM_VECTORS", 0x8DFB, 1);
    limit_i("GL_MAX_FRAGMENT_UNIFORM_VECTORS", 0x8DFD, 1);
    limit_i("GL_MAX_VARYING_VECTORS", 0x8DFC, 1);
    limit_i("GL_MAX_VERTEX_OUTPUT_COMPONENTS", 0x9122, 1);
    limit_i("GL_MAX_FRAGMENT_INPUT_COMPONENTS", 0x9125, 1);
    limit_i("GL_MAX_UNIFORM_BLOCK_SIZE", 0x8A30, 1);
    limit_i("GL_MAX_VERTEX_UNIFORM_BLOCKS", 0x8A2B, 1);
    limit_i("GL_MAX_FRAGMENT_UNIFORM_BLOCKS", 0x8A2D, 1);
    limit_i("GL_MAX_UNIFORM_BUFFER_BINDINGS", 0x8A2F, 1);
    limit_i("GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT", 0x8A34, 1);
    limit_i("GL_MAX_TEXTURE_IMAGE_UNITS", 0x8872, 1);
    limit_i("GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS", 0x8B4C, 1);
    limit_i("GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS", 0x8B4D, 1);
    limit_i("GL_MAX_DRAW_BUFFERS", 0x8824, 1);
    limit_i("GL_MAX_COLOR_ATTACHMENTS", 0x8CDF, 1);
    limit_i("GL_MAX_SAMPLES", 0x8D57, 1);
    limit_i("GL_MAX_ELEMENT_INDEX", 0x8D6B, 1);
    limit_i("GL_MAX_ELEMENTS_VERTICES", 0x80E8, 1);
    limit_i("GL_MAX_ELEMENTS_INDICES", 0x80E9, 1);
    limit_f("GL_MAX_TEXTURE_LOD_BIAS", 0x84FD, 1);
    limit_f("GL_ALIASED_POINT_SIZE_RANGE", 0x846D, 2);
    limit_f("GL_ALIASED_LINE_WIDTH_RANGE", 0x846E, 2);
    /* ES 3.1: fragment SSBOs decide P3's exact occlusion counts (D2, D8). */
    limit_i("GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS", 0x90DA, 1);
    limit_i("GL_MAX_COMBINED_SHADER_STORAGE_BLOCKS", 0x90DC, 1);
    limit_i("GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS", 0x90DD, 1);
    limit_i("GL_MAX_SHADER_STORAGE_BLOCK_SIZE", 0x90DE, 1);
    limit_i("GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT", 0x90DF, 1);
    limit_i("GL_MAX_FRAGMENT_ATOMIC_COUNTERS", 0x92D6, 1);
    limit_i("GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS", 0x90EB, 1);
    /* Extension limits: n/a unless the extension is there. */
    limit_f("GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT", 0x84FF, 1);
    limit_i("GL_MAX_CLIP_DISTANCES_EXT", 0x0D32, 1);
    limit_i("GL_MAX_CULL_DISTANCES_EXT", 0x82F9, 1);
    limit_i("GL_MAX_DUAL_SOURCE_DRAW_BUFFERS_EXT", 0x88FC, 1);
    limit_i("GL_MAX_SHADER_PIXEL_LOCAL_STORAGE_SIZE_EXT", 0x8F63, 1);
    limit_i("GL_RESET_NOTIFICATION_STRATEGY", GL_RESET_NOTIFICATION_STRATEGY, 1);

    GLint nbin = 0;
    gl.GetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nbin);
    say("program binary formats: %d", nbin);
    if (nbin > 0 && nbin < 64) {
        GLint f[64];
        gl.GetIntegerv(GL_PROGRAM_BINARY_FORMATS, f);
        for (GLint i = 0; i < nbin; i++)
            say(" 0x%x", (unsigned)f[i]);
    }
    say("\n");
    GLint ncomp = 0;
    gl.GetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &ncomp);
    say("compressed texture formats: %d\n", ncomp);
    if (ncomp > 0 && ncomp < 512) {
        GLint *f = calloc((size_t)ncomp, sizeof *f);
        gl.GetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, f);
        say(" ");
        for (GLint i = 0; i < ncomp; i++)
            say(" 0x%x", (unsigned)f[i]);
        say("\n");
        free(f);
    }

    /* Mali's mediump is real fp16 (D7: every float is highp). */
    if (gl.GetShaderPrecisionFormat) {
        static const struct {
            const char *name;
            GLenum shader, type;
        } pf[] = {
            {"vertex highp float", GL_VERTEX_SHADER, GL_HIGH_FLOAT},
            {"fragment highp float", GL_FRAGMENT_SHADER, GL_HIGH_FLOAT},
            {"fragment mediump float", GL_FRAGMENT_SHADER, GL_MEDIUM_FLOAT},
            {"fragment lowp float", GL_FRAGMENT_SHADER, GL_LOW_FLOAT},
            {"fragment highp int", GL_FRAGMENT_SHADER, GL_HIGH_INT},
            {"fragment mediump int", GL_FRAGMENT_SHADER, GL_MEDIUM_INT},
        };
        say("shader precision (range lo/hi, precision bits):\n");
        for (size_t i = 0; i < sizeof pf / sizeof pf[0]; i++) {
            GLint range[2] = {0, 0}, prec = 0;
            gl.GetShaderPrecisionFormat(pf[i].shader, pf[i].type, range, &prec);
            say("  %-24s %d/%d, %d\n", pf[i].name, range[0], range[1], prec);
        }
    }

    /* The spec's optional features (D2, D6, D8, P4, P6), each with what a
     * 3.2 context gives in core. */
    int es32 = vmaj > 3 || (vmaj == 3 && vmin >= 2);
    int es31 = vmaj > 3 || (vmaj == 3 && vmin >= 1);
    static const char *const keys[] = {
        "GL_EXT_clip_control", "GL_EXT_clip_cull_distance", "GL_EXT_depth_clamp",
        "GL_EXT_buffer_storage", "GL_EXT_copy_image", "GL_OES_copy_image",
        "GL_EXT_texture_border_clamp", "GL_OES_texture_border_clamp", "GL_EXT_texture_filter_anisotropic",
        "GL_EXT_disjoint_timer_query", "GL_KHR_parallel_shader_compile", "GL_EXT_color_buffer_float",
        "GL_EXT_color_buffer_half_float", "GL_EXT_blend_func_extended", "GL_EXT_shader_framebuffer_fetch",
        "GL_EXT_shader_framebuffer_fetch_non_coherent", "GL_ARM_shader_framebuffer_fetch",
        "GL_ARM_shader_framebuffer_fetch_depth_stencil", "GL_EXT_shader_pixel_local_storage",
        "GL_KHR_texture_compression_astc_ldr", "GL_KHR_texture_compression_astc_hdr",
        "GL_OES_texture_compression_astc", "GL_EXT_texture_compression_s3tc", "GL_EXT_texture_compression_bptc",
        "GL_EXT_texture_compression_rgtc", "GL_EXT_texture_format_BGRA8888", "GL_EXT_read_format_bgra",
        "GL_OES_texture_float_linear", "GL_EXT_texture_norm16", "GL_EXT_polygon_offset_clamp",
        "GL_EXT_multisampled_render_to_texture", "GL_EXT_discard_framebuffer", "GL_KHR_debug",
        "GL_EXT_robustness", "GL_KHR_robustness", "GL_OES_get_program_binary", "GL_EXT_shader_io_blocks",
        "GL_OES_sample_variables", "GL_OES_shader_multisample_interpolation",
        "GL_EXT_texture_sRGB_decode", "GL_EXT_sRGB_write_control", "GL_EXT_draw_buffers_indexed",
        "GL_OES_draw_buffers_indexed", "GL_EXT_shader_non_constant_global_initializers",
        "GL_NV_fbo_color_attachments", "GL_ARM_mali_shader_binary", "GL_ARM_mali_program_binary",
        "GL_EXT_logic_op", "GL_ANGLE_logic_op",
    };
    say("key features (ES %d.%d%s):\n", vmaj, vmin, es32 ? ", 3.2 core: copy_image, border_clamp, draw_buffers_indexed, KHR_debug, KHR_robustness" : "");
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        say("  %-48s %s\n", keys[i], has_word(gext, keys[i]) ? "yes" : "no");
    say("  %-48s %s\n", "ES 3.1 (fragment SSBOs, compute)", es31 ? "yes" : "no");
    say("  %-48s %s\n", "ES 3.2", es32 ? "yes" : "no");

    /* D10: a robust context reports resets instead of killing the app. */
    static const char *const ekeys[] = {
        "EGL_KHR_surfaceless_context", "EGL_KHR_create_context", "EGL_EXT_create_context_robustness",
        "EGL_KHR_no_config_context", "EGL_KHR_fence_sync", "EGL_KHR_wait_sync", "EGL_ANDROID_native_fence_sync",
        "EGL_KHR_image_base", "EGL_ANDROID_image_native_buffer", "EGL_ANDROID_get_native_client_buffer",
        "EGL_ANDROID_blob_cache", "EGL_ANDROID_presentation_time", "EGL_ANDROID_get_frame_timestamps",
        "EGL_IMG_context_priority", "EGL_KHR_gl_colorspace", "EGL_EXT_pixel_format_float",
        "EGL_KHR_partial_update", "EGL_KHR_swap_buffers_with_damage", "EGL_KHR_get_all_proc_addresses",
    };
    say("EGL key features:\n");
    for (size_t i = 0; i < sizeof ekeys / sizeof ekeys[0]; i++)
        say("  %-48s %s\n", ekeys[i], has_word(eext, ekeys[i]) ? "yes" : "no");
    if (has_word(eext, "EGL_EXT_create_context_robustness")) {
        const EGLint rattr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT, 1,
                                EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT,
                                EGL_LOSE_CONTEXT_ON_RESET_EXT, EGL_NONE};
        EGLContext rctx = egl.CreateContext(dpy, cfg, EGL_NO_CONTEXT, rattr);
        say("robust context (lose on reset): %s\n", rctx != EGL_NO_CONTEXT ? "yes" : "no");
        if (rctx != EGL_NO_CONTEXT)
            egl.DestroyContext(dpy, rctx);
    }

    egl.MakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (pbuf != EGL_NO_SURFACE)
        egl.DestroySurface(dpy, pbuf);
    egl.DestroyContext(dpy, ctx);
    egl.Terminate(dpy);
    free(gext);
    say("gles_probe: ok\n");
    if (out != stdout)
        fclose(out);
    return 0;
}
