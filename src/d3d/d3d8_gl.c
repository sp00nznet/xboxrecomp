/*
 * d3d8_gl.c - OpenGL 3.3 backend for the D3D8 compat layer (Linux)
 *
 * The Windows build keeps using D3D11 (d3d8_device.c / d3d8_resources.c /
 * d3d8_states.c / d3d8_combiners.c / d3d8_vsh.c / d3d8_shaders.c). The
 * CMake split picks this file on POSIX.
 *
 * This is the FIRST cut of the real OpenGL backend:
 *   - SDL2 window + GL 3.3 core context
 *   - All Xbox D3D8 COM interfaces wired up (every vtable slot has a body)
 *   - Real Clear, Present, BeginScene/EndScene, viewport, scissor
 *   - Render-state caching with a small "apply" path for depth/blend/cull/etc.
 *   - CreateTexture / CreateVertexBuffer / CreateIndexBuffer with shadow
 *     memory + a GL handle ready for upload; the common 8, 16 and 32-bit
 *     texture formats and DXT1/3/5, swizzled or linear, with their mip levels
 *   - DrawPrimitive(UP) / DrawIndexedPrimitive(UP) with a fixed GLSL program
 *     supporting position + diffuse + UV (the FVF set the recompiled RW
 *     driver actually emits at this point)
 *
 * Next iterations: FVF-driven input layouts beyond pos/diffuse/UV, more than
 * one texture stage, alpha test, fog and lighting, render targets other than
 * the back buffer, cube and volume textures, Xbox VSH bytecode → GLSL,
 * register-combiner pixel programs → GLSL fragment. A title that asks for one
 * of these gets one line about it on stderr (NOT_SUPPORTED).
 */

#include "d3d8_xbox.h"
#include "d3d8_fvf.h"
#include "d3d8_swizzle.h"

#include <SDL.h>
#include <epoxy/gl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef D3D_OK
#define D3D_OK ((HRESULT)0)
#endif
#ifndef D3DERR_INVALIDCALL
#define D3DERR_INVALIDCALL ((HRESULT)0x8876086CL)
#endif

/* ======================================================================== */
/* Globals                                                                  */
/* ======================================================================== */

#define MAX_RS    256

/* Window title for the SDL window, configurable per title via
 * xbox_D3D8SetWindowTitle(). Default is a generic name. */
static const char *g_window_title = "Xbox Game";

void xbox_D3D8SetWindowTitle(const char *title)
{
    g_window_title = (title && title[0]) ? title : "Xbox Game";
}
#define MAX_TSS   33
#define MAX_TSU   8     /* texture stages */

typedef struct {
    /* Host */
    SDL_Window      *window;
    SDL_GLContext    glctx;
    int              backbuf_w;
    int              backbuf_h;

    /* D3D state cache */
    DWORD            rs[MAX_RS];
    DWORD            tss[MAX_TSU][MAX_TSS];
    D3DMATRIX        m_world, m_view, m_proj;
    D3DVIEWPORT8     viewport;
    D3DCOLOR         tex_factor;
    D3DGAMMARAMP     gamma;

    /* The surfaces of the window: what GetRenderTarget and the like return */
    IDirect3DSurface8 *screen;
    IDirect3DSurface8 *zbuffer;

    /* Current bindings; the device holds a reference to each */
    IDirect3DBaseTexture8 *textures[MAX_TSU];
    IDirect3DVertexBuffer8 *vb;
    UINT             vb_stride;
    IDirect3DIndexBuffer8 *ib;
    UINT             ib_base;
    DWORD            current_fvf;
    DWORD            current_vsh;
    DWORD            current_psh;

    /* Lighting */
    D3DMATERIAL8     material;
    D3DLIGHT8        lights[8];
    BOOL             light_enabled[8];

    /* GL draw resources */
    GLuint           vao;
    GLuint           stream_vbo;
    GLuint           stream_ibo;
    GLsizeiptr       stream_vbo_size;
    GLsizeiptr       stream_ibo_size;

    /* GL fixed shader program */
    GLuint           prog;
    GLint            u_mvp;
    GLint            u_use_tex;
    GLint            u_use_xform;
    GLint            u_view;
    GLint            u_tex0;
} D3DGL;

static D3DGL g;

/* Name something this file cannot do, the first time a title asks for it. */
#define NOT_SUPPORTED(what) do { \
        static int said; \
        if (!said) { said = 1; fprintf(stderr, "[d3d8_gl] not supported yet: %s\n", what); } \
    } while (0)

/* Bind obj in place of what slot holds. The device keeps a reference, so a
 * title may let go of a resource while it is still bound. */
#define BIND(slot, obj) do { \
        if (obj)  (obj)->lpVtbl->AddRef(obj); \
        if (slot) (slot)->lpVtbl->Release(slot); \
        (slot) = (obj); \
    } while (0)

/* ======================================================================== */
/* Tiny helpers                                                             */
/* ======================================================================== */

static void mat4_identity(D3DMATRIX *m)
{
    memset(m, 0, sizeof(*m));
    m->m[0][0] = m->m[1][1] = m->m[2][2] = m->m[3][3] = 1.0f;
}

static void mat4_mul(D3DMATRIX *r, const D3DMATRIX *a, const D3DMATRIX *b)
{
    D3DMATRIX t;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            t.m[i][j] = a->m[i][0]*b->m[0][j] + a->m[i][1]*b->m[1][j]
                      + a->m[i][2]*b->m[2][j] + a->m[i][3]*b->m[3][j];
    *r = t;
}

static GLenum gl_prim(D3DPRIMITIVETYPE t, UINT prim_count, UINT *out_vcount)
{
    switch (t) {
    case D3DPT_POINTLIST:     *out_vcount = prim_count;       return GL_POINTS;
    case D3DPT_LINELIST:      *out_vcount = prim_count * 2;   return GL_LINES;
    case D3DPT_LINESTRIP:     *out_vcount = prim_count + 1;   return GL_LINE_STRIP;
    case D3DPT_TRIANGLELIST:  *out_vcount = prim_count * 3;   return GL_TRIANGLES;
    case D3DPT_TRIANGLESTRIP: *out_vcount = prim_count + 2;   return GL_TRIANGLE_STRIP;
    case D3DPT_TRIANGLEFAN:   *out_vcount = prim_count + 2;   return GL_TRIANGLE_FAN;
    case D3DPT_QUADLIST:      *out_vcount = prim_count * 4;   return GL_TRIANGLES;
    default:                  *out_vcount = 0;                return GL_TRIANGLES;
    }
}

/* GL core has no quads: two triangles each, as an index list. idx is the
 * title's own list, or NULL for vertices taken in order. */
static uint32_t *quad_indices(UINT quads, const void *idx, BOOL idx32)
{
    static const BYTE corner[6] = { 0, 1, 2, 0, 2, 3 };
    uint32_t *out = (uint32_t *)malloc((size_t)quads * sizeof(corner) * sizeof(*out));
    for (UINT i = 0; out && i < quads * 6; i++) {
        UINT v = i / 6 * 4 + corner[i % 6];
        out[i] = !idx ? v : idx32 ? ((const uint32_t *)idx)[v] : ((const uint16_t *)idx)[v];
    }
    return out;
}

static GLenum gl_blend(DWORD b)
{
    switch (b) {
    case D3DBLEND_ZERO:         return GL_ZERO;
    case D3DBLEND_ONE:          return GL_ONE;
    case D3DBLEND_SRCCOLOR:     return GL_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR:  return GL_ONE_MINUS_SRC_COLOR;
    case D3DBLEND_SRCALPHA:     return GL_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA:  return GL_ONE_MINUS_SRC_ALPHA;
    case D3DBLEND_DESTALPHA:    return GL_DST_ALPHA;
    case D3DBLEND_INVDESTALPHA: return GL_ONE_MINUS_DST_ALPHA;
    case D3DBLEND_DESTCOLOR:    return GL_DST_COLOR;
    case D3DBLEND_INVDESTCOLOR: return GL_ONE_MINUS_DST_COLOR;
    case D3DBLEND_SRCALPHASAT:  return GL_SRC_ALPHA_SATURATE;
    default:                    return GL_ONE;
    }
}

static GLenum gl_blend_op(DWORD op)
{
    switch (op) {
    case 2:  return GL_FUNC_SUBTRACT;
    case 3:  return GL_FUNC_REVERSE_SUBTRACT;
    case 4:  return GL_MIN;
    case 5:  return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

static GLenum gl_cmp(DWORD f)
{
    switch (f) {
    case D3DCMP_NEVER:        return GL_NEVER;
    case D3DCMP_LESS:         return GL_LESS;
    case D3DCMP_EQUAL:        return GL_EQUAL;
    case D3DCMP_LESSEQUAL:    return GL_LEQUAL;
    case D3DCMP_GREATER:      return GL_GREATER;
    case D3DCMP_NOTEQUAL:     return GL_NOTEQUAL;
    case D3DCMP_GREATEREQUAL: return GL_GEQUAL;
    case D3DCMP_ALWAYS:       return GL_ALWAYS;
    default:                  return GL_LESS;
    }
}

/* ======================================================================== */
/* Fixed GLSL program (position + diffuse + UV, optional MVP transform)     */
/* ======================================================================== */

static const char *VS_SRC =
    "#version 330 core\n"
    "layout(location=0) in vec4 a_pos;\n"
    "layout(location=1) in vec4 a_color;\n"
    "layout(location=2) in vec2 a_uv;\n"
    "uniform mat4 u_mvp;\n"
    "uniform int  u_use_xform;\n"
    "uniform vec4 u_view;\n"      /* viewport: x, y, width, height */
    "out vec4 v_color;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  if (u_use_xform != 0) {\n"
    "    gl_Position = u_mvp * vec4(a_pos.xyz, 1.0);\n"
    "  } else {\n"
    "    /* XYZRHW: pixels from the top left corner, and 1/w. */\n"
    "    vec2 p = (a_pos.xy - u_view.xy) / u_view.zw;\n"
    "    gl_Position = vec4(2.0 * p.x - 1.0, 1.0 - 2.0 * p.y, a_pos.z, 1.0);\n"
    "    if (a_pos.w != 0.0) gl_Position /= a_pos.w;\n"
    "  }\n"
    "  /* D3D keeps z in 0..w and has pixel centres on whole numbers; GL has\n"
    "     -w..w, and centres half a pixel further right and down. */\n"
    "  gl_Position.z = 2.0 * gl_Position.z - gl_Position.w;\n"
    "  gl_Position.xy += vec2(1.0, -1.0) / u_view.zw * gl_Position.w;\n"
    "  v_color = a_color;\n"
    "  v_uv    = a_uv;\n"
    "}\n";

static const char *FS_SRC =
    "#version 330 core\n"
    "in  vec4 v_color;\n"
    "in  vec2 v_uv;\n"
    "uniform int       u_use_tex;\n"
    "uniform sampler2D u_tex0;\n"
    "out vec4 frag_color;\n"
    "void main() {\n"
    "  vec4 c = v_color;\n"
    "  if (u_use_tex != 0) c *= texture(u_tex0, v_uv);\n"
    "  frag_color = c;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]; GLsizei n = 0;
        glGetShaderInfoLog(s, sizeof(log), &n, log);
        fprintf(stderr, "[d3d8_gl] shader compile failed: %.*s\n", n, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_program(GLuint vs, GLuint fs)
{
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024]; GLsizei n = 0;
        glGetProgramInfoLog(p, sizeof(log), &n, log);
        fprintf(stderr, "[d3d8_gl] program link failed: %.*s\n", n, log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void init_gl_pipeline(void)
{
    glGenVertexArrays(1, &g.vao);
    glBindVertexArray(g.vao);

    glGenBuffers(1, &g.stream_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g.stream_vbo);
    g.stream_vbo_size = 1 << 20;
    glBufferData(GL_ARRAY_BUFFER, g.stream_vbo_size, NULL, GL_STREAM_DRAW);

    glGenBuffers(1, &g.stream_ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.stream_ibo);
    g.stream_ibo_size = 1 << 18;
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, g.stream_ibo_size, NULL, GL_STREAM_DRAW);

    GLuint vs = compile_shader(GL_VERTEX_SHADER,   VS_SRC);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS_SRC);
    g.prog = link_program(vs, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);

    g.u_mvp       = glGetUniformLocation(g.prog, "u_mvp");
    g.u_use_tex   = glGetUniformLocation(g.prog, "u_use_tex");
    g.u_use_xform = glGetUniformLocation(g.prog, "u_use_xform");
    g.u_view      = glGetUniformLocation(g.prog, "u_view");
    g.u_tex0      = glGetUniformLocation(g.prog, "u_tex0");

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);      /* rows of texels are not padded */
}

/* ======================================================================== */
/* Apply current render-state cache to GL                                   */
/* ======================================================================== */

static void apply_render_states(void)
{
    /* Depth */
    if (g.rs[D3DRS_ZENABLE])       glEnable(GL_DEPTH_TEST);
    else                            glDisable(GL_DEPTH_TEST);
    glDepthMask(g.rs[D3DRS_ZWRITEENABLE] ? GL_TRUE : GL_FALSE);
    glDepthFunc(gl_cmp(g.rs[D3DRS_ZFUNC]));

    /* Blend */
    if (g.rs[D3DRS_ALPHABLENDENABLE]) {
        glEnable(GL_BLEND);
        glBlendFunc(gl_blend(g.rs[D3DRS_SRCBLEND]),
                    gl_blend(g.rs[D3DRS_DESTBLEND]));
        glBlendEquation(gl_blend_op(g.rs[D3DRS_BLENDOP]));
    } else {
        glDisable(GL_BLEND);
    }

    /* Cull */
    switch (g.rs[D3DRS_CULLMODE]) {
    case D3DCULL_NONE: glDisable(GL_CULL_FACE); break;
    case D3DCULL_CW:   glEnable(GL_CULL_FACE); glFrontFace(GL_CCW); glCullFace(GL_BACK); break;
    case D3DCULL_CCW:  glEnable(GL_CULL_FACE); glFrontFace(GL_CW);  glCullFace(GL_BACK); break;
    }

    /* Color write */
    DWORD cw = g.rs[D3DRS_COLORWRITEENABLE];
    glColorMask((cw & 1) != 0, (cw & 2) != 0, (cw & 4) != 0, (cw & 8) != 0);
}

/* ======================================================================== */
/* VB / IB / Texture wrapper structs (defined here, not in d3d8_internal.h) */
/* ======================================================================== */

typedef struct {
    IDirect3DVertexBuffer8 iface;
    LONG     ref;
    GLuint   gl_buf;
    UINT     size;
    DWORD    fvf;
    DWORD    usage;
    BYTE    *sys_mem;
    BOOL     dirty;
} GLVertexBuffer;

typedef struct {
    IDirect3DIndexBuffer8 iface;
    LONG     ref;
    GLuint   gl_buf;
    UINT     size;
    D3DFORMAT format;
    BYTE    *sys_mem;
    BOOL     dirty;
} GLIndexBuffer;

typedef struct {
    IDirect3DTexture8 iface;
    LONG     ref;
    GLuint   gl_tex;
    UINT     width, height, levels;
    D3DFORMAT format;
    const struct GLTexFormat *gl;   /* how GL reads the format; NULL: it cannot */
    BYTE    *sys_mem;        /* Every mip level, back to back, as the title wrote it */
} GLTexture;

typedef struct {
    IDirect3DSurface8 iface;
    LONG     ref;
    UINT     width, height;
    D3DFORMAT format;
    GLTexture *tex;          /* Where the pixels live; NULL for a depth buffer */
    UINT     level;          /* The mip level of tex this surface is */
} GLSurface;

/* ======================================================================== */
/* IDirect3DVertexBuffer8                                                   */
/* ======================================================================== */

static HRESULT __stdcall vb_QueryInterface(IDirect3DVertexBuffer8 *self, const IID *iid, void **pp)
{ (void)self;(void)iid;(void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall vb_AddRef(IDirect3DVertexBuffer8 *self)
{ GLVertexBuffer *v=(GLVertexBuffer*)self; return (ULONG)__atomic_add_fetch(&v->ref,1,__ATOMIC_SEQ_CST); }
static ULONG __stdcall vb_Release(IDirect3DVertexBuffer8 *self)
{
    GLVertexBuffer *v=(GLVertexBuffer*)self;
    LONG r=__atomic_sub_fetch(&v->ref,1,__ATOMIC_SEQ_CST);
    if (r<=0) { if (v->gl_buf) glDeleteBuffers(1,&v->gl_buf); free(v->sys_mem); free(v); }
    return (ULONG)r;
}
static HRESULT __stdcall vb_GetDevice(IDirect3DVertexBuffer8 *s, IDirect3DDevice8 **pp)
{ (void)s; *pp=xbox_GetD3DDevice(); return D3D_OK; }
static DWORD __stdcall vb_SetPriority(IDirect3DVertexBuffer8 *s, DWORD p) { (void)s;(void)p; return 0; }
static DWORD __stdcall vb_GetPriority(IDirect3DVertexBuffer8 *s) { (void)s; return 0; }
static void  __stdcall vb_PreLoad(IDirect3DVertexBuffer8 *s) { (void)s; }
static DWORD __stdcall vb_GetType(IDirect3DVertexBuffer8 *s) { (void)s; return 0; }
static HRESULT __stdcall vb_Lock(IDirect3DVertexBuffer8 *self, UINT off, UINT sz, BYTE **pp, DWORD flags)
{
    GLVertexBuffer *v=(GLVertexBuffer*)self; (void)sz; (void)flags;
    if (!v->sys_mem || !pp || off > v->size) return D3DERR_INVALIDCALL;
    *pp = v->sys_mem + off;
    v->dirty = TRUE;
    return D3D_OK;
}
static HRESULT __stdcall vb_Unlock(IDirect3DVertexBuffer8 *self) { (void)self; return D3D_OK; }
static HRESULT __stdcall vb_GetDesc(IDirect3DVertexBuffer8 *s, void *p) { (void)s;(void)p; return E_NOTIMPL; }

static const IDirect3DVertexBuffer8Vtbl g_vb_vtbl = {
    vb_QueryInterface, vb_AddRef, vb_Release,
    vb_GetDevice, vb_SetPriority, vb_GetPriority, vb_PreLoad, vb_GetType,
    vb_Lock, vb_Unlock, vb_GetDesc,
};

/* ======================================================================== */
/* IDirect3DIndexBuffer8                                                    */
/* ======================================================================== */

static HRESULT __stdcall ib_QueryInterface(IDirect3DIndexBuffer8 *s, const IID *iid, void **pp)
{ (void)s;(void)iid;(void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall ib_AddRef(IDirect3DIndexBuffer8 *s)
{ GLIndexBuffer *v=(GLIndexBuffer*)s; return (ULONG)__atomic_add_fetch(&v->ref,1,__ATOMIC_SEQ_CST); }
static ULONG __stdcall ib_Release(IDirect3DIndexBuffer8 *s)
{
    GLIndexBuffer *v=(GLIndexBuffer*)s;
    LONG r=__atomic_sub_fetch(&v->ref,1,__ATOMIC_SEQ_CST);
    if (r<=0) { if (v->gl_buf) glDeleteBuffers(1,&v->gl_buf); free(v->sys_mem); free(v); }
    return (ULONG)r;
}
static HRESULT __stdcall ib_GetDevice(IDirect3DIndexBuffer8 *s, IDirect3DDevice8 **pp)
{ (void)s; *pp=xbox_GetD3DDevice(); return D3D_OK; }
static DWORD __stdcall ib_SetPriority(IDirect3DIndexBuffer8 *s, DWORD p) { (void)s;(void)p; return 0; }
static DWORD __stdcall ib_GetPriority(IDirect3DIndexBuffer8 *s) { (void)s; return 0; }
static void  __stdcall ib_PreLoad(IDirect3DIndexBuffer8 *s) { (void)s; }
static DWORD __stdcall ib_GetType(IDirect3DIndexBuffer8 *s) { (void)s; return 0; }
static HRESULT __stdcall ib_Lock(IDirect3DIndexBuffer8 *self, UINT off, UINT sz, BYTE **pp, DWORD flags)
{
    GLIndexBuffer *v=(GLIndexBuffer*)self; (void)sz; (void)flags;
    if (!v->sys_mem || !pp || off > v->size) return D3DERR_INVALIDCALL;
    *pp = v->sys_mem + off;
    v->dirty = TRUE;
    return D3D_OK;
}
static HRESULT __stdcall ib_Unlock(IDirect3DIndexBuffer8 *s) { (void)s; return D3D_OK; }
static HRESULT __stdcall ib_GetDesc(IDirect3DIndexBuffer8 *s, void *p) { (void)s;(void)p; return E_NOTIMPL; }

static const IDirect3DIndexBuffer8Vtbl g_ib_vtbl = {
    ib_QueryInterface, ib_AddRef, ib_Release,
    ib_GetDevice, ib_SetPriority, ib_GetPriority, ib_PreLoad, ib_GetType,
    ib_Lock, ib_Unlock, ib_GetDesc,
};

/* ======================================================================== */
/* Texture formats and mip levels                                           */
/* ======================================================================== */

#define RGBA { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA }
#define RGBX { GL_RED, GL_GREEN, GL_BLUE, GL_ONE }

typedef struct GLTexFormat {
    BYTE   swizzled, linear;        /* D3DFMT_x and D3DFMT_LIN_x */
    BYTE   bytes;                   /* a texel, as GL is given it */
    GLenum internal, format, type;
    GLint  rgba[4];                 /* the stored channel each colour comes from */
} GLTexFormat;

static const GLTexFormat g_tex_formats[] = {
    { D3DFMT_A8R8G8B8, D3DFMT_LIN_A8R8G8B8, 4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,   RGBA },
    { D3DFMT_X8R8G8B8, D3DFMT_LIN_X8R8G8B8, 4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,   RGBX },
    { D3DFMT_A8B8G8R8, D3DFMT_LIN_A8B8G8R8, 4, GL_RGBA8, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8_REV,   RGBA },
    { D3DFMT_B8G8R8A8, D3DFMT_LIN_B8G8R8A8, 4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8,       RGBA },
    { D3DFMT_R8G8B8A8, D3DFMT_LIN_R8G8B8A8, 4, GL_RGBA8, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8,       RGBA },
    { D3DFMT_R5G6B5,   D3DFMT_LIN_R5G6B5,   2, GL_RGBA8, GL_RGB,  GL_UNSIGNED_SHORT_5_6_5,       RGBX },
    { D3DFMT_A1R5G5B5, D3DFMT_LIN_A1R5G5B5, 2, GL_RGBA8, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, RGBA },
    { D3DFMT_X1R5G5B5, D3DFMT_LIN_X1R5G5B5, 2, GL_RGBA8, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, RGBX },
    { D3DFMT_A4R4G4B4, D3DFMT_LIN_A4R4G4B4, 2, GL_RGBA8, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV, RGBA },
    { D3DFMT_A8L8,     D3DFMT_LIN_A8L8,     2, GL_RG8,   GL_RG,   GL_UNSIGNED_BYTE, { GL_RED, GL_RED, GL_RED, GL_GREEN } },
    { D3DFMT_L8,       D3DFMT_LIN_L8,       1, GL_R8,    GL_RED,  GL_UNSIGNED_BYTE, { GL_RED, GL_RED, GL_RED, GL_ONE } },
    { D3DFMT_AL8,      D3DFMT_LIN_AL8,      1, GL_R8,    GL_RED,  GL_UNSIGNED_BYTE, { GL_RED, GL_RED, GL_RED, GL_RED } },
    { D3DFMT_A8,       D3DFMT_LIN_A8,       1, GL_R8,    GL_RED,  GL_UNSIGNED_BYTE, { GL_ONE, GL_ONE, GL_ONE, GL_RED } },
    /* 4x4 blocks, decoded to 32 bits by tex_upload */
    { D3DFMT_DXT1,     D3DFMT_DXT1,         4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,   RGBA },
    { D3DFMT_DXT3,     D3DFMT_DXT3,         4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,   RGBA },
    { D3DFMT_DXT5,     D3DFMT_DXT5,         4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,   RGBA },
};
#undef RGBA
#undef RGBX

static const GLTexFormat *tex_format(D3DFORMAT fmt)
{
    static BYTE said[256];
    for (size_t i = 0; i < sizeof(g_tex_formats) / sizeof(g_tex_formats[0]); i++)
        if (g_tex_formats[i].swizzled == fmt || g_tex_formats[i].linear == fmt)
            return &g_tex_formats[i];
    if (!said[(BYTE)fmt]) {
        said[(BYTE)fmt] = 1;
        fprintf(stderr, "[d3d8_gl] not supported yet: texture format 0x%02X;"
                        " its textures are left out of the picture\n", (unsigned)fmt);
    }
    return NULL;
}

static UINT mip_dim(UINT v, UINT lvl) { v >>= lvl; return v ? v : 1; }

/* Bytes of a row, or of a row of blocks. A format GL cannot be given gets room
 * for the widest texel there is, so that whatever the title writes fits. */
static UINT tex_pitch(const GLTexture *t, UINT lvl)
{
    UINT w = mip_dim(t->width, lvl), block = d3d8_format_dxt_block_bytes(t->format);
    return block ? (w + 3) / 4 * block : w * (t->gl ? t->gl->bytes : 16);
}

/* Where a level starts in sys_mem; for lvl == levels, the size of them all. */
static size_t tex_offset(const GLTexture *t, UINT lvl)
{
    size_t off = 0;
    for (UINT l = 0; l < lvl; l++) {
        UINT h = mip_dim(t->height, l);
        off += (size_t)tex_pitch(t, l) * (d3d8_format_dxt_block_bytes(t->format) ? (h + 3) / 4 : h);
    }
    return off;
}

/* Only a power of two can be swizzled; anything else was written row by row. */
static BOOL tex_swizzled(const GLTexture *t)
{
    return d3d8_format_is_swizzled(t->format)
        && !(t->width & (t->width - 1)) && !(t->height & (t->height - 1));
}

/* Hand a mip level to GL. */
static void tex_upload(const GLTexture *t, UINT lvl)
{
    UINT w = mip_dim(t->width, lvl), h = mip_dim(t->height, lvl);
    const BYTE *src = t->sys_mem + tex_offset(t, lvl);
    BOOL dxt = d3d8_format_dxt_block_bytes(t->format) != 0;
    uint32_t *tmp = NULL;

    if (!t->gl) return;
    if (dxt || tex_swizzled(t)) {
        tmp = (uint32_t *)malloc((size_t)w * h * sizeof(*tmp));
        if (!tmp) return;
        if (!dxt)
            xbox_unswizzle_rect(tmp, src, w, h, t->gl->bytes);
        else
            for (UINT i = 0; i < w * h; i++)
                d3d8_dxt_decode_texel(src, t->format, i % w, i / w, w, &tmp[i]);
        src = (const BYTE *)tmp;
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->gl_tex);
    glTexImage2D(GL_TEXTURE_2D, (GLint)lvl, (GLint)t->gl->internal, (GLsizei)w, (GLsizei)h, 0,
                 t->gl->format, t->gl->type, src);
    free(tmp);
}

static HRESULT surface_new(GLTexture *tex, UINT lvl, UINT w, UINT h, D3DFORMAT fmt,
                           IDirect3DSurface8 **pp);

/* ======================================================================== */
/* IDirect3DTexture8                                                        */
/* ======================================================================== */

static HRESULT __stdcall tex_QueryInterface(IDirect3DTexture8 *s, const IID *iid, void **pp)
{ (void)s;(void)iid;(void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall tex_AddRef(IDirect3DTexture8 *s)
{ GLTexture *t=(GLTexture*)s; return (ULONG)__atomic_add_fetch(&t->ref,1,__ATOMIC_SEQ_CST); }
static ULONG __stdcall tex_Release(IDirect3DTexture8 *s)
{
    GLTexture *t=(GLTexture*)s;
    LONG r=__atomic_sub_fetch(&t->ref,1,__ATOMIC_SEQ_CST);
    if (r<=0) { if (t->gl_tex) glDeleteTextures(1,&t->gl_tex); free(t->sys_mem); free(t); }
    return (ULONG)r;
}
static HRESULT __stdcall tex_GetDevice(IDirect3DTexture8 *s, IDirect3DDevice8 **pp)
{ (void)s; *pp=xbox_GetD3DDevice(); return D3D_OK; }
static DWORD __stdcall tex_SetPriority(IDirect3DTexture8 *s, DWORD p) { (void)s;(void)p; return 0; }
static DWORD __stdcall tex_GetPriority(IDirect3DTexture8 *s) { (void)s; return 0; }
static void  __stdcall tex_PreLoad(IDirect3DTexture8 *s) { (void)s; }
static DWORD __stdcall tex_GetType(IDirect3DTexture8 *s) { (void)s; return 0; }
static DWORD __stdcall tex_GetLevelCount(IDirect3DTexture8 *s)
{ GLTexture *t=(GLTexture*)s; return t->levels; }
static HRESULT __stdcall tex_GetLevelDesc(IDirect3DTexture8 *s, UINT lvl, D3DSURFACE_DESC *pD)
{
    GLTexture *t=(GLTexture*)s;
    if (!pD || lvl>=t->levels) return D3DERR_INVALIDCALL;
    memset(pD,0,sizeof(*pD));
    pD->Format = t->format;
    pD->Width  = t->width  >> lvl;  if (pD->Width  == 0) pD->Width  = 1;
    pD->Height = t->height >> lvl;  if (pD->Height == 0) pD->Height = 1;
    return D3D_OK;
}
static HRESULT __stdcall tex_GetSurfaceLevel(IDirect3DTexture8 *s, UINT lvl, IDirect3DSurface8 **pp)
{
    GLTexture *t=(GLTexture*)s;
    if (!pp || lvl>=t->levels) return D3DERR_INVALIDCALL;
    return surface_new(t, lvl, mip_dim(t->width, lvl), mip_dim(t->height, lvl), t->format, pp);
}
static HRESULT __stdcall tex_LockRect(IDirect3DTexture8 *self, UINT lvl, D3DLOCKED_RECT *pLR,
                                       const RECT *r, DWORD flags)
{
    GLTexture *t=(GLTexture*)self; (void)flags;
    if (!pLR || lvl>=t->levels) return D3DERR_INVALIDCALL;
    UINT pitch = tex_pitch(t, lvl), block = d3d8_format_dxt_block_bytes(t->format);
    BYTE *bits = t->sys_mem + tex_offset(t, lvl);
    if (r && (r->left < 0 || r->top < 0 || (UINT)r->left >= mip_dim(t->width, lvl)
              || (UINT)r->top >= mip_dim(t->height, lvl)))
        return D3DERR_INVALIDCALL;
    if (r && block)
        bits += (size_t)(r->top / 4) * pitch + (size_t)(r->left / 4) * block;
    else if (r && !tex_swizzled(t))         /* a swizzled level has no rows to point into */
        bits += (size_t)r->top * pitch + (size_t)r->left * (t->gl ? t->gl->bytes : 16);
    pLR->Pitch = (INT)pitch;
    pLR->pBits = bits;
    return D3D_OK;
}
static HRESULT __stdcall tex_UnlockRect(IDirect3DTexture8 *self, UINT lvl)
{
    GLTexture *t=(GLTexture*)self;
    if (lvl>=t->levels) return D3DERR_INVALIDCALL;
    tex_upload(t, lvl);
    return D3D_OK;
}

static const IDirect3DTexture8Vtbl g_tex_vtbl = {
    tex_QueryInterface, tex_AddRef, tex_Release,
    tex_GetDevice, tex_SetPriority, tex_GetPriority, tex_PreLoad, tex_GetType,
    tex_GetLevelCount,
    tex_GetLevelDesc, tex_GetSurfaceLevel, tex_LockRect, tex_UnlockRect,
};

/* ======================================================================== */
/* IDirect3DSurface8: a mip level of a texture, or the window               */
/* ======================================================================== */

static HRESULT __stdcall sf_QueryInterface(IDirect3DSurface8 *s, const IID *iid, void **pp)
{ (void)s;(void)iid;(void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall sf_AddRef(IDirect3DSurface8 *s)
{ GLSurface *t=(GLSurface*)s; return (ULONG)__atomic_add_fetch(&t->ref,1,__ATOMIC_SEQ_CST); }
static ULONG __stdcall sf_Release(IDirect3DSurface8 *s)
{
    GLSurface *t=(GLSurface*)s;
    LONG r=__atomic_sub_fetch(&t->ref,1,__ATOMIC_SEQ_CST);
    if (r<=0) { if (t->tex) tex_Release(&t->tex->iface); free(t); }
    return (ULONG)r;
}
static HRESULT __stdcall sf_GetDevice(IDirect3DSurface8 *s, IDirect3DDevice8 **pp)
{ (void)s; *pp=xbox_GetD3DDevice(); return D3D_OK; }
static HRESULT __stdcall sf_GetDesc(IDirect3DSurface8 *s, D3DSURFACE_DESC *pD)
{
    GLSurface *t=(GLSurface*)s;
    if (!pD) return D3DERR_INVALIDCALL;
    memset(pD,0,sizeof(*pD));
    pD->Format=t->format; pD->Width=t->width; pD->Height=t->height;
    return D3D_OK;
}

/* Copy between the window and the texture behind g.screen. GL counts the
 * window's rows from the bottom, so the copy turns the picture over. */
static void screen_copy(BOOL to_window)
{
    GLTexture *t = ((GLSurface *)g.screen)->tex;
    GLenum side = to_window ? GL_READ_FRAMEBUFFER : GL_DRAW_FRAMEBUFFER;
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(side, fbo);
    glFramebufferTexture2D(side, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl_tex, 0);
    glBlitFramebuffer(0, 0, g.backbuf_w, g.backbuf_h, 0, g.backbuf_h, g.backbuf_w, 0,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(side, 0);
    glDeleteFramebuffers(1, &fbo);
    if (!to_window) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t->gl_tex);
        glGetTexImage(GL_TEXTURE_2D, 0, t->gl->format, t->gl->type, t->sys_mem);
    }
}
static HRESULT __stdcall sf_LockRect(IDirect3DSurface8 *s, D3DLOCKED_RECT *pL, const RECT *r, DWORD f)
{
    GLSurface *t=(GLSurface*)s;
    if (!t->tex) return D3DERR_INVALIDCALL;
    if (s == g.screen) screen_copy(FALSE);
    return tex_LockRect(&t->tex->iface, t->level, pL, r, f);
}
static HRESULT __stdcall sf_UnlockRect(IDirect3DSurface8 *s)
{
    GLSurface *t=(GLSurface*)s;
    if (!t->tex) return D3DERR_INVALIDCALL;
    tex_UnlockRect(&t->tex->iface, t->level);
    if (s == g.screen) screen_copy(TRUE);
    return D3D_OK;
}

static const IDirect3DSurface8Vtbl g_sf_vtbl = {
    sf_QueryInterface, sf_AddRef, sf_Release,
    sf_GetDevice, sf_GetDesc, sf_LockRect, sf_UnlockRect,
};

static HRESULT surface_new(GLTexture *tex, UINT lvl, UINT w, UINT h, D3DFORMAT fmt,
                           IDirect3DSurface8 **pp)
{
    GLSurface *t = (GLSurface *)calloc(1, sizeof(*t));
    if (!t) return E_OUTOFMEMORY;
    t->iface.lpVtbl = &g_sf_vtbl;
    t->ref = 1; t->width = w; t->height = h; t->format = fmt;
    t->tex = tex; t->level = lvl;
    if (tex) tex_AddRef(&tex->iface);
    *pp = &t->iface;
    return D3D_OK;
}

/* ======================================================================== */
/* IDirect3DDevice8                                                         */
/* ======================================================================== */

static IDirect3DDevice8 g_device;   /* singleton, vtable set at init */
static IDirect3D8 g_d3d8;

static HRESULT __stdcall dev_QueryInterface(IDirect3DDevice8 *s, const IID *iid, void **pp)
{ (void)s;(void)iid;(void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall dev_AddRef(IDirect3DDevice8 *s) { (void)s; return 1; }
static ULONG __stdcall dev_Release(IDirect3DDevice8 *s) { (void)s; return 0; }

static HRESULT __stdcall dev_GetDirect3D(IDirect3DDevice8 *s, IDirect3D8 **pp)
{ (void)s; if (!pp) return D3DERR_INVALIDCALL; *pp=&g_d3d8; return D3D_OK; }
static HRESULT __stdcall dev_GetDeviceCaps(IDirect3DDevice8 *s, void *pC) { (void)s;(void)pC; return D3D_OK; }
static HRESULT __stdcall dev_GetDisplayMode(IDirect3DDevice8 *s, void *pM) { (void)s;(void)pM; return D3D_OK; }
static HRESULT __stdcall dev_GetCreationParameters(IDirect3DDevice8 *s, void *pP) { (void)s;(void)pP; return D3D_OK; }

static HRESULT __stdcall dev_Reset(IDirect3DDevice8 *s, D3DPRESENT_PARAMETERS *pPP)
{ (void)s;(void)pPP; return D3D_OK; }

static HRESULT __stdcall dev_Present(IDirect3DDevice8 *s, const RECT *src, const RECT *dst,
                                     HWND hwnd, void *dirty)
{
    (void)s;(void)src;(void)dst;(void)hwnd;(void)dirty;
    if (!g.window) return D3DERR_INVALIDCALL;
    SDL_GL_SwapWindow(g.window);
    /* Pump events so the window stays responsive. Quit closes the window
     * but leaves the process running until the game's loop notices. */
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            fprintf(stderr, "[d3d8_gl] window close requested\n");
        }
    }
    return D3D_OK;
}

/* Give out something the device holds, with a reference for the caller. */
#define HAND_OUT(pp, obj) do { \
        if (!(pp)) return D3DERR_INVALIDCALL; \
        *(pp) = (obj); \
        if (*(pp)) (*(pp))->lpVtbl->AddRef(*(pp)); \
    } while (0)

static HRESULT __stdcall dev_GetBackBuffer(IDirect3DDevice8 *s, INT i, DWORD t,
                                            IDirect3DSurface8 **pp)
{ (void)s;(void)i;(void)t; HAND_OUT(pp, g.screen); return D3D_OK; }

static HRESULT __stdcall dev_BeginScene(IDirect3DDevice8 *s) { (void)s; return D3D_OK; }
static HRESULT __stdcall dev_EndScene(IDirect3DDevice8 *s)   { (void)s; return D3D_OK; }

static HRESULT __stdcall dev_Clear(IDirect3DDevice8 *s, DWORD count, const D3DRECT *rects,
                                    DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    (void)s;
    const D3DRECT all = { (LONG)g.viewport.X, (LONG)g.viewport.Y,
                          (LONG)(g.viewport.X + g.viewport.Width),
                          (LONG)(g.viewport.Y + g.viewport.Height) };
    GLbitfield m = 0;
    if (!count || !rects) { count = 1; rects = &all; }
    if (flags & D3DCLEAR_TARGET) {
        float a = ((color >> 24) & 0xFF) / 255.0f;
        float r = ((color >> 16) & 0xFF) / 255.0f;
        float gr= ((color >>  8) & 0xFF) / 255.0f;
        float b = ((color      ) & 0xFF) / 255.0f;
        glClearColor(r, gr, b, a);
        m |= GL_COLOR_BUFFER_BIT;
    }
    if (flags & D3DCLEAR_ZBUFFER)  { glClearDepth(z);           m |= GL_DEPTH_BUFFER_BIT;   }
    if (flags & D3DCLEAR_STENCIL)  { glClearStencil((GLint)stencil); m |= GL_STENCIL_BUFFER_BIT; }
    if (m) {
        glDepthMask(GL_TRUE);         /* depth writes must be enabled to clear */
        glColorMask(1,1,1,1);
        glEnable(GL_SCISSOR_TEST);    /* D3D clears the viewport, or the rectangles inside it */
        for (DWORD i = 0; i < count; i++) {
            LONG x1 = rects[i].x1 > all.x1 ? rects[i].x1 : all.x1;
            LONG y1 = rects[i].y1 > all.y1 ? rects[i].y1 : all.y1;
            LONG x2 = rects[i].x2 < all.x2 ? rects[i].x2 : all.x2;
            LONG y2 = rects[i].y2 < all.y2 ? rects[i].y2 : all.y2;
            if (x1 >= x2 || y1 >= y2) continue;
            glScissor(x1, g.backbuf_h - y2, x2 - x1, y2 - y1);
            glClear(m);
        }
        glDisable(GL_SCISSOR_TEST);
        apply_render_states();        /* restore caller's masks */
    }
    return D3D_OK;
}

static HRESULT __stdcall dev_SetTransform(IDirect3DDevice8 *s, D3DTRANSFORMSTATETYPE st,
                                          const D3DMATRIX *m)
{
    (void)s; if (!m) return D3DERR_INVALIDCALL;
    switch (st) {
    case D3DTS_WORLD:      g.m_world = *m; break;
    case D3DTS_VIEW:       g.m_view  = *m; break;
    case D3DTS_PROJECTION: g.m_proj  = *m; break;
    default: break;
    }
    return D3D_OK;
}
static HRESULT __stdcall dev_GetTransform(IDirect3DDevice8 *s, D3DTRANSFORMSTATETYPE st,
                                          D3DMATRIX *m)
{
    (void)s; if (!m) return D3DERR_INVALIDCALL;
    switch (st) {
    case D3DTS_WORLD:      *m = g.m_world; break;
    case D3DTS_VIEW:       *m = g.m_view;  break;
    case D3DTS_PROJECTION: *m = g.m_proj;  break;
    default: mat4_identity(m); break;
    }
    return D3D_OK;
}

static HRESULT __stdcall dev_SetRenderState(IDirect3DDevice8 *s, D3DRENDERSTATETYPE st, DWORD v)
{
    (void)s;
    if ((unsigned)st < MAX_RS) g.rs[st] = v;
    if (st == D3DRS_TEXTUREFACTOR) g.tex_factor = v;
    if (v && st == D3DRS_ALPHATESTENABLE) NOT_SUPPORTED("alpha test");
    if (v && st == D3DRS_STENCILENABLE)   NOT_SUPPORTED("stencil test");
    if (v && st == D3DRS_FOGENABLE)       NOT_SUPPORTED("fog");
    if (v && st == D3DRS_LIGHTING)        NOT_SUPPORTED("lighting");
    return D3D_OK;
}
static HRESULT __stdcall dev_GetRenderState(IDirect3DDevice8 *s, D3DRENDERSTATETYPE st, DWORD *pv)
{
    (void)s; if (!pv) return D3DERR_INVALIDCALL;
    *pv = ((unsigned)st < MAX_RS) ? g.rs[st] : 0;
    return D3D_OK;
}

static HRESULT __stdcall dev_SetTextureStageState(IDirect3DDevice8 *s, DWORD st,
                                                  D3DTEXTURESTAGESTATETYPE ty, DWORD v)
{
    (void)s;
    if (st < MAX_TSU && (unsigned)ty < MAX_TSS) g.tss[st][ty] = v;
    return D3D_OK;
}
static HRESULT __stdcall dev_GetTextureStageState(IDirect3DDevice8 *s, DWORD st,
                                                  D3DTEXTURESTAGESTATETYPE ty, DWORD *pv)
{
    (void)s; if (!pv) return D3DERR_INVALIDCALL;
    *pv = (st < MAX_TSU && (unsigned)ty < MAX_TSS) ? g.tss[st][ty] : 0;
    return D3D_OK;
}

static HRESULT __stdcall dev_SetTexture(IDirect3DDevice8 *s, DWORD st, IDirect3DBaseTexture8 *t)
{
    (void)s;
    if (st >= MAX_TSU) return D3DERR_INVALIDCALL;
    BIND(g.textures[st], t);
    if (t && st > 0) NOT_SUPPORTED("texture stages past the first");
    return D3D_OK;
}
static HRESULT __stdcall dev_GetTexture(IDirect3DDevice8 *s, DWORD st, IDirect3DBaseTexture8 **pp)
{ (void)s; if (st >= MAX_TSU) return D3DERR_INVALIDCALL; HAND_OUT(pp, g.textures[st]); return D3D_OK; }

static HRESULT __stdcall dev_SetStreamSource(IDirect3DDevice8 *s, UINT sn,
                                             IDirect3DVertexBuffer8 *pVB, UINT stride)
{ (void)s; if (sn) return D3D_OK; /* one stream, as on Windows */ BIND(g.vb, pVB); g.vb_stride = stride; return D3D_OK; }
static HRESULT __stdcall dev_GetStreamSource(IDirect3DDevice8 *s, UINT sn,
                                             IDirect3DVertexBuffer8 **pp, UINT *st)
{ (void)s; if (sn) return D3DERR_INVALIDCALL; HAND_OUT(pp, g.vb); if(st) *st=g.vb_stride; return D3D_OK; }
static HRESULT __stdcall dev_SetIndices(IDirect3DDevice8 *s, IDirect3DIndexBuffer8 *pIB, UINT base)
{ (void)s; BIND(g.ib, pIB); g.ib_base = base; return D3D_OK; }
static HRESULT __stdcall dev_GetIndices(IDirect3DDevice8 *s, IDirect3DIndexBuffer8 **pp, UINT *pb)
{ (void)s; HAND_OUT(pp, g.ib); if(pb) *pb=g.ib_base; return D3D_OK; }

/* Vertex layout setup for the FVF the recompiled RW driver actually emits at
 * this point: XYZ (or XYZRHW) + DIFFUSE + optional TEX1. */
static void setup_fvf_attribs(DWORD fvf, UINT stride)
{
    GLboolean xyzrhw = d3d8_fvf_transformed(fvf) ? GL_TRUE : GL_FALSE;
    GLboolean has_diff = (fvf & D3DFVF_DIFFUSE) ? GL_TRUE : GL_FALSE;
    GLboolean has_tex  = ((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT) > 0;
    UINT off = 0;
    /* Position: 3 floats (XYZ) or 4 floats (XYZRHW) */
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, xyzrhw ? 4 : 3, GL_FLOAT, GL_FALSE, stride,
                          (const void *)(uintptr_t)off);
    off = d3d8_fvf_position_bytes(fvf);
    if (fvf & D3DFVF_NORMAL) off += 12;
    /* Diffuse: D3DCOLOR (BGRA byte order, normalised to 0..1) */
    if (has_diff) {
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, GL_BGRA, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                              (const void *)(uintptr_t)off);
        off += 4;
    } else {
        glDisableVertexAttribArray(1);
        glVertexAttrib4f(1, 1.f, 1.f, 1.f, 1.f);
    }
    /* Specular */
    if (fvf & D3DFVF_SPECULAR) off += 4;
    /* Texcoord 0 */
    if (has_tex) {
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride,
                              (const void *)(uintptr_t)off);
    } else {
        glDisableVertexAttribArray(2);
        glVertexAttrib2f(2, 0.f, 0.f);
    }
}

static GLint gl_wrap(DWORD address)
{
    switch (address) {
    case D3DTADDRESS_MIRROR: return GL_MIRRORED_REPEAT;
    case D3DTADDRESS_CLAMP:  return GL_CLAMP_TO_EDGE;
    case D3DTADDRESS_BORDER: return GL_CLAMP_TO_BORDER;
    default:                 return GL_REPEAT;
    }
}

static void bind_texture0(void)
{
    const DWORD *ts = g.tss[0];
    GLTexture *t = (GLTexture *)g.textures[0];
    int use_tex = t && t->gl;
    if (use_tex) {
        BOOL smooth = ts[D3DTSS_MINFILTER] > D3DTEXF_POINT;
        DWORD mip = t->levels > 1 ? ts[D3DTSS_MIPFILTER] : D3DTEXF_NONE;
        GLint min = mip == D3DTEXF_NONE  ? (smooth ? GL_LINEAR : GL_NEAREST)
                  : mip == D3DTEXF_POINT ? (smooth ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST)
                                         : (smooth ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t->gl_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                        ts[D3DTSS_MAGFILTER] > D3DTEXF_POINT ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gl_wrap(ts[D3DTSS_ADDRESSU]));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gl_wrap(ts[D3DTSS_ADDRESSV]));
    }
    glUniform1i(g.u_tex0, 0);
    glUniform1i(g.u_use_tex, use_tex);
}

static void update_mvp(DWORD fvf)
{
    D3DMATRIX wv, mvp;
    mat4_mul(&wv, &g.m_world, &g.m_view);
    mat4_mul(&mvp, &wv, &g.m_proj);
    /* GL is column-major; D3D MATRIX is row-major. Tell GL to transpose. */
    glUniformMatrix4fv(g.u_mvp, 1, GL_TRUE, (const GLfloat *)mvp.m);
    glUniform1i(g.u_use_xform, d3d8_fvf_transformed(fvf) ? 0 : 1);
    glUniform4f(g.u_view, (float)g.viewport.X, (float)g.viewport.Y,
                (float)g.viewport.Width, (float)g.viewport.Height);
}

static void stream(GLenum target, GLuint buf, GLsizeiptr *cap, const void *data, GLsizeiptr size)
{
    glBindBuffer(target, buf);
    if (size > *cap) { glBufferData(target, size, data, GL_STREAM_DRAW); *cap = size; }
    else glBufferSubData(target, 0, size, data);
}

/* Draw from the vertices at verts, of which avail bytes may be read. idx is
 * the index list, or NULL for vertices taken in order. */
static HRESULT draw(D3DPRIMITIVETYPE pt, UINT prim_count, const void *idx, BOOL idx32,
                    const BYTE *verts, size_t avail, UINT stride)
{
    UINT count = 0, first = 0, last;
    GLenum mode = gl_prim(pt, prim_count, &count);
    uint32_t *quads = NULL;

    if (prim_count == 0) return D3D_OK;
    if (!verts || !stride || !count) return D3DERR_INVALIDCALL;
    if (pt == D3DPT_QUADLIST) {
        idx = quads = quad_indices(prim_count, idx, idx32);
        if (!quads) return E_OUTOFMEMORY;
        idx32 = TRUE;
        count = prim_count * 6;
    }

    /* The vertices to upload are the ones the indices reach: a title may leave
     * MinVertexIndex and NumVertices at anything, the Xbox does not read them. */
    last = count - 1;
    if (idx) {
        first = 0xFFFFFFFFu; last = 0;
        for (UINT i = 0; i < count; i++) {
            UINT v = idx32 ? ((const uint32_t *)idx)[i] : ((const uint16_t *)idx)[i];
            if (v < first) first = v;
            if (v > last)  last = v;
        }
    }
    if (((uint64_t)last + 1) * stride > avail) { free(quads); return D3DERR_INVALIDCALL; }

    glUseProgram(g.prog);
    glBindVertexArray(g.vao);
    stream(GL_ARRAY_BUFFER, g.stream_vbo, &g.stream_vbo_size,
           verts + (size_t)first * stride, (GLsizeiptr)(last - first + 1) * stride);
    setup_fvf_attribs(g.current_fvf, stride);
    bind_texture0();
    update_mvp(g.current_fvf);
    apply_render_states();
    if (idx) {
        stream(GL_ELEMENT_ARRAY_BUFFER, g.stream_ibo, &g.stream_ibo_size,
               idx, (GLsizeiptr)count * (idx32 ? 4 : 2));
        glDrawElementsBaseVertex(mode, (GLsizei)count, idx32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                 NULL, -(GLint)first);
    } else {
        glDrawArrays(mode, 0, (GLsizei)count);
    }
    free(quads);
    return D3D_OK;
}

static HRESULT __stdcall dev_DrawPrimitiveUP(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
                                              UINT prim_count, const void *verts, UINT stride)
{
    (void)s;
    return draw(pt, prim_count, NULL, FALSE, (const BYTE *)verts, SIZE_MAX, stride);
}

static HRESULT __stdcall dev_DrawIndexedPrimitiveUP(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
        UINT min_vi, UINT nv, UINT prim_count, const void *idx, D3DFORMAT idx_fmt,
        const void *verts, UINT stride)
{
    (void)s; (void)min_vi; (void)nv;
    if (!idx) return D3DERR_INVALIDCALL;
    return draw(pt, prim_count, idx, idx_fmt == D3DFMT_INDEX32, (const BYTE *)verts, SIZE_MAX, stride);
}

static HRESULT __stdcall dev_DrawPrimitive(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
                                            UINT start, UINT prim_count)
{
    (void)s;
    GLVertexBuffer *vb = (GLVertexBuffer *)g.vb;
    size_t off = (size_t)start * g.vb_stride;
    if (!vb || off > vb->size) return D3DERR_INVALIDCALL;
    return draw(pt, prim_count, NULL, FALSE, vb->sys_mem + off, vb->size - off, g.vb_stride);
}

static HRESULT __stdcall dev_DrawIndexedPrimitive(IDirect3DDevice8 *s, D3DPRIMITIVETYPE pt,
        UINT min_vi, UINT nv, UINT start_idx, UINT prim_count)
{
    (void)s; (void)min_vi; (void)nv;
    GLVertexBuffer *vb = (GLVertexBuffer *)g.vb;
    GLIndexBuffer  *ib = (GLIndexBuffer  *)g.ib;
    size_t off = (size_t)g.ib_base * g.vb_stride;
    UINT icount = 0;
    if (!vb || !ib || off > vb->size) return D3DERR_INVALIDCALL;
    BOOL idx32 = ib->format == D3DFMT_INDEX32;
    gl_prim(pt, prim_count, &icount);
    if (((uint64_t)start_idx + icount) * (idx32 ? 4 : 2) > ib->size) return D3DERR_INVALIDCALL;
    return draw(pt, prim_count, ib->sys_mem + (size_t)start_idx * (idx32 ? 4 : 2), idx32,
                vb->sys_mem + off, vb->size - off, g.vb_stride);
}

static HRESULT __stdcall dev_CreateTexture(IDirect3DDevice8 *s, UINT w, UINT h, UINT lvls,
        DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture8 **pp)
{
    (void)s; (void)usage; (void)pool;
    if (!pp || !w || !h) return D3DERR_INVALIDCALL;
    UINT chain = 1;                                /* levels down to 1x1 */
    while ((w > h ? w : h) >> chain) chain++;
    GLTexture *t = (GLTexture *)calloc(1, sizeof(*t));
    if (!t) return E_OUTOFMEMORY;
    t->iface.lpVtbl = &g_tex_vtbl;
    t->ref = 1; t->width = w; t->height = h; t->format = fmt;
    t->levels = lvls && lvls < chain ? lvls : chain;    /* 0 asks for the whole chain */
    t->gl = tex_format(fmt);
    t->sys_mem = (BYTE *)calloc(1, tex_offset(t, t->levels));
    if (!t->sys_mem) { free(t); return E_OUTOFMEMORY; }
    glGenTextures(1, &t->gl_tex);
    if (t->gl) {
        for (UINT l = 0; l < t->levels; l++) tex_upload(t, l);
        glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, t->gl->rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)t->levels - 1);
    }
    *pp = &t->iface;
    return D3D_OK;
}
static HRESULT __stdcall dev_CreateCubeTexture(IDirect3DDevice8 *s, UINT edge, UINT lvls,
        DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture8 **pp)
{
    (void)s; (void)edge; (void)lvls; (void)usage; (void)fmt; (void)pool;
    NOT_SUPPORTED("cube textures");
    if (pp) *pp = NULL;
    return D3DERR_INVALIDCALL;
}
static HRESULT __stdcall dev_CreateVolumeTexture(IDirect3DDevice8 *s, UINT w, UINT h, UINT d, UINT lvls,
        DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture8 **pp)
{
    (void)s; (void)w; (void)h; (void)d; (void)lvls; (void)usage; (void)fmt; (void)pool;
    NOT_SUPPORTED("volume textures");
    if (pp) *pp = NULL;
    return D3DERR_INVALIDCALL;
}

static HRESULT __stdcall dev_CreateVertexBuffer(IDirect3DDevice8 *s, UINT len, DWORD usage,
                                                 DWORD fvf, D3DPOOL pool,
                                                 IDirect3DVertexBuffer8 **pp)
{
    (void)s; (void)pool;
    if (!pp) return D3DERR_INVALIDCALL;
    GLVertexBuffer *v = (GLVertexBuffer *)calloc(1, sizeof(*v));
    v->iface.lpVtbl = &g_vb_vtbl;
    v->ref = 1; v->size = len; v->fvf = fvf; v->usage = usage;
    v->sys_mem = (BYTE *)calloc(1, len ? len : 1);
    glGenBuffers(1, &v->gl_buf);
    *pp = &v->iface;
    return D3D_OK;
}

static HRESULT __stdcall dev_CreateIndexBuffer(IDirect3DDevice8 *s, UINT len, DWORD usage,
                                                D3DFORMAT fmt, D3DPOOL pool,
                                                IDirect3DIndexBuffer8 **pp)
{
    (void)s; (void)usage; (void)pool;
    if (!pp) return D3DERR_INVALIDCALL;
    GLIndexBuffer *v = (GLIndexBuffer *)calloc(1, sizeof(*v));
    v->iface.lpVtbl = &g_ib_vtbl;
    v->ref = 1; v->size = len; v->format = fmt;
    v->sys_mem = (BYTE *)calloc(1, len ? len : 1);
    glGenBuffers(1, &v->gl_buf);
    *pp = &v->iface;
    return D3D_OK;
}

static HRESULT __stdcall dev_CreateImageSurface(IDirect3DDevice8 *s, UINT w, UINT h,
        D3DFORMAT fmt, IDirect3DSurface8 **pp)
{
    IDirect3DTexture8 *t = NULL;
    if (!pp) return D3DERR_INVALIDCALL;
    HRESULT hr = dev_CreateTexture(s, w, h, 1, 0, fmt, D3DPOOL_DEFAULT, &t);
    if (FAILED(hr)) return hr;
    hr = tex_GetSurfaceLevel(t, 0, pp);
    tex_Release(t);                 /* the surface keeps it */
    return hr;
}
static HRESULT __stdcall dev_CreateRenderTarget(IDirect3DDevice8 *s, UINT w, UINT h,
        D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, BOOL lockable, IDirect3DSurface8 **pp)
{ (void)ms; (void)lockable; return dev_CreateImageSurface(s, w, h, fmt, pp); }
static HRESULT __stdcall dev_CreateDepthStencilSurface(IDirect3DDevice8 *s, UINT w, UINT h,
        D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, IDirect3DSurface8 **pp)
{ (void)s; (void)ms; if (!pp || !w || !h) return D3DERR_INVALIDCALL; return surface_new(NULL, 0, w, h, fmt, pp); }

static HRESULT __stdcall dev_SetRenderTarget(IDirect3DDevice8 *s, IDirect3DSurface8 *rt,
                                              IDirect3DSurface8 *zs)
{
    (void)s; (void)zs;
    if (!rt || rt == g.screen) return D3D_OK;
    NOT_SUPPORTED("render targets other than the back buffer; it is drawn to instead");
    return D3DERR_INVALIDCALL;
}
static HRESULT __stdcall dev_GetRenderTarget(IDirect3DDevice8 *s, IDirect3DSurface8 **pp)
{ (void)s; HAND_OUT(pp, g.screen); return D3D_OK; }
static HRESULT __stdcall dev_GetDepthStencilSurface(IDirect3DDevice8 *s, IDirect3DSurface8 **pp)
{ (void)s; HAND_OUT(pp, g.zbuffer); return D3D_OK; }

static HRESULT __stdcall dev_SetViewport(IDirect3DDevice8 *s, const D3DVIEWPORT8 *vp)
{
    (void)s; if (!vp) return D3DERR_INVALIDCALL;
    g.viewport = *vp;
    glViewport((GLint)vp->X, (GLint)(g.backbuf_h - vp->Y - vp->Height),
               (GLsizei)vp->Width, (GLsizei)vp->Height);
    glDepthRange(vp->MinZ, vp->MaxZ);
    return D3D_OK;
}
static HRESULT __stdcall dev_GetViewport(IDirect3DDevice8 *s, D3DVIEWPORT8 *vp)
{ (void)s; if (!vp) return D3DERR_INVALIDCALL; *vp = g.viewport; return D3D_OK; }

static HRESULT __stdcall dev_SetMaterial(IDirect3DDevice8 *s, const D3DMATERIAL8 *m)
{ (void)s; if (m) g.material = *m; return D3D_OK; }
static HRESULT __stdcall dev_GetMaterial(IDirect3DDevice8 *s, D3DMATERIAL8 *m)
{ (void)s; if (m) *m = g.material; return D3D_OK; }
static HRESULT __stdcall dev_SetLight(IDirect3DDevice8 *s, DWORD i, const D3DLIGHT8 *l)
{ (void)s; if (i < 8 && l) g.lights[i] = *l; return D3D_OK; }
static HRESULT __stdcall dev_GetLight(IDirect3DDevice8 *s, DWORD i, D3DLIGHT8 *l)
{ (void)s; if (i < 8 && l) *l = g.lights[i]; return D3D_OK; }
static HRESULT __stdcall dev_LightEnable(IDirect3DDevice8 *s, DWORD i, BOOL en)
{ (void)s; if (i < 8) g.light_enabled[i] = en; return D3D_OK; }

static HRESULT __stdcall dev_SetVertexShader(IDirect3DDevice8 *s, DWORD h)
{
    (void)s; g.current_vsh = h;
    /* Handle is either a real shader ID (high bit set) or an FVF code. */
    if (!(h & 0x80000000u)) g.current_fvf = h;
    else NOT_SUPPORTED("vertex shader programs; the last vertex format is drawn with");
    return D3D_OK;
}
static HRESULT __stdcall dev_GetVertexShader(IDirect3DDevice8 *s, DWORD *p)
{ (void)s; if (p) *p = g.current_vsh; return D3D_OK; }
static HRESULT __stdcall dev_SetVertexShaderConstant(IDirect3DDevice8 *s, INT reg,
                                                      const void *p, DWORD n)
{ (void)s;(void)reg;(void)p;(void)n; return D3D_OK; }
static HRESULT __stdcall dev_SetPixelShader(IDirect3DDevice8 *s, DWORD h)
{ (void)s; g.current_psh = h; if (h) NOT_SUPPORTED("pixel shaders"); return D3D_OK; }
static HRESULT __stdcall dev_GetPixelShader(IDirect3DDevice8 *s, DWORD *p)
{ (void)s; if (p) *p = g.current_psh; return D3D_OK; }
static HRESULT __stdcall dev_SetPixelShaderConstant(IDirect3DDevice8 *s, INT reg,
                                                     const void *p, DWORD n)
{ (void)s;(void)reg;(void)p;(void)n; return D3D_OK; }

static void __stdcall dev_SetGammaRamp(IDirect3DDevice8 *s, DWORD f, const D3DGAMMARAMP *r)
{ (void)s;(void)f; if (r) g.gamma = *r; NOT_SUPPORTED("gamma ramps; one is kept but has no effect"); }
static void __stdcall dev_GetGammaRamp(IDirect3DDevice8 *s, D3DGAMMARAMP *r)
{ (void)s; if (r) *r = g.gamma; }

static HRESULT __stdcall dev_SetPalette(IDirect3DDevice8 *s, DWORD pn, const void *e)
{ (void)s;(void)pn;(void)e; return D3D_OK; }

static HRESULT __stdcall dev_BeginPush(IDirect3DDevice8 *s, DWORD c, DWORD **pp)
{ (void)s;(void)c; if (pp) *pp = NULL; NOT_SUPPORTED("push buffers"); return E_NOTIMPL; }
static HRESULT __stdcall dev_EndPush(IDirect3DDevice8 *s, DWORD *p)
{ (void)s;(void)p; return E_NOTIMPL; }

static HRESULT __stdcall dev_Swap(IDirect3DDevice8 *s, DWORD flags)
{ return dev_Present(s, NULL, NULL, NULL, NULL); (void)flags; }

static const IDirect3DDevice8Vtbl g_device_vtbl = {
    dev_QueryInterface, dev_AddRef, dev_Release,
    dev_GetDirect3D, dev_GetDeviceCaps, dev_GetDisplayMode, dev_GetCreationParameters,
    dev_Reset, dev_Present, dev_GetBackBuffer,
    dev_BeginScene, dev_EndScene, dev_Clear,
    dev_SetTransform, dev_GetTransform,
    dev_SetRenderState, dev_GetRenderState,
    dev_SetTextureStageState, dev_GetTextureStageState,
    dev_SetTexture, dev_GetTexture,
    dev_SetStreamSource, dev_GetStreamSource,
    dev_SetIndices, dev_GetIndices,
    dev_DrawPrimitive, dev_DrawIndexedPrimitive,
    dev_DrawPrimitiveUP, dev_DrawIndexedPrimitiveUP,
    dev_CreateTexture, dev_CreateVertexBuffer, dev_CreateIndexBuffer,
    dev_CreateRenderTarget, dev_CreateDepthStencilSurface,
    dev_SetRenderTarget, dev_GetRenderTarget, dev_GetDepthStencilSurface,
    dev_SetViewport, dev_GetViewport,
    dev_SetMaterial, dev_GetMaterial,
    dev_SetLight, dev_GetLight, dev_LightEnable,
    dev_SetVertexShader, dev_GetVertexShader, dev_SetVertexShaderConstant,
    dev_SetPixelShader, dev_GetPixelShader, dev_SetPixelShaderConstant,
    dev_SetGammaRamp, dev_GetGammaRamp,
    dev_SetPalette,
    dev_BeginPush, dev_EndPush,
    dev_Swap,
    dev_CreateImageSurface, dev_CreateCubeTexture, dev_CreateVolumeTexture,
};

/* ======================================================================== */
/* IDirect3D8 (factory)                                                     */
/* ======================================================================== */

static HRESULT __stdcall d3d_QueryInterface(IDirect3D8 *s, const IID *iid, void **pp)
{ (void)s;(void)iid;(void)pp; return D3DERR_INVALIDCALL; }
static ULONG __stdcall d3d_AddRef(IDirect3D8 *s)  { (void)s; return 1; }
static ULONG __stdcall d3d_Release(IDirect3D8 *s) { (void)s; return 0; }

static HRESULT __stdcall d3d_CreateDevice(IDirect3D8 *s, UINT adapter, DWORD devtype,
        HWND hwnd, DWORD flags, D3DPRESENT_PARAMETERS *pPP, IDirect3DDevice8 **pp)
{
    (void)s; (void)adapter; (void)devtype; (void)hwnd; (void)flags;
    if (!pp || !pPP) return D3DERR_INVALIDCALL;

    /* Initialise SDL video + GL 3.3 core context. Default SIGINT/SIGTERM
     * stay: SDL's own handlers only post an SDL_QUIT. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_VIDEO)) SDL_InitSubSystem(SDL_INIT_VIDEO);

    g.backbuf_w = (int)pPP->BackBufferWidth;
    g.backbuf_h = (int)pPP->BackBufferHeight;
    if (g.backbuf_w <= 0) g.backbuf_w = 640;
    if (g.backbuf_h <= 0) g.backbuf_h = 480;

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,  SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE,  24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    g.window = SDL_CreateWindow(g_window_title,
                                SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                g.backbuf_w, g.backbuf_h,
                                SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
    if (!g.window) {
        fprintf(stderr, "[d3d8_gl] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return D3DERR_INVALIDCALL;
    }
    g.glctx = SDL_GL_CreateContext(g.window);
    if (!g.glctx) {
        fprintf(stderr, "[d3d8_gl] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(g.window);
        g.window = NULL;
        return D3DERR_INVALIDCALL;
    }
    SDL_GL_MakeCurrent(g.window, g.glctx);
    SDL_GL_SetSwapInterval(1);

    fprintf(stderr, "[d3d8_gl] GL %s / GLSL %s\n",
            glGetString(GL_VERSION), glGetString(GL_SHADING_LANGUAGE_VERSION));

    init_gl_pipeline();

    /* Reasonable default states */
    mat4_identity(&g.m_world);
    mat4_identity(&g.m_view);
    mat4_identity(&g.m_proj);
    g.rs[D3DRS_ZENABLE]            = 1;
    g.rs[D3DRS_ZWRITEENABLE]       = 1;
    g.rs[D3DRS_ZFUNC]              = D3DCMP_LESSEQUAL;
    g.rs[D3DRS_ALPHABLENDENABLE]   = 0;
    g.rs[D3DRS_SRCBLEND]           = D3DBLEND_ONE;
    g.rs[D3DRS_DESTBLEND]          = D3DBLEND_ZERO;
    g.rs[D3DRS_CULLMODE]           = D3DCULL_CCW;
    g.rs[D3DRS_COLORWRITEENABLE]   = 0x0F;

    for (int i = 0; i < 256; i++)
        g.gamma.red[i] = g.gamma.green[i] = g.gamma.blue[i] = (WORD)(i * 257);

    const D3DVIEWPORT8 whole = { 0, 0, (DWORD)g.backbuf_w, (DWORD)g.backbuf_h, 0.0f, 1.0f };
    dev_SetViewport(&g_device, &whole);

    HRESULT hr = dev_CreateImageSurface(&g_device, whole.Width, whole.Height, D3DFMT_LIN_X8R8G8B8, &g.screen);
    if (SUCCEEDED(hr))
        hr = surface_new(NULL, 0, whole.Width, whole.Height, D3DFMT_D24S8, &g.zbuffer);
    if (FAILED(hr)) return hr;

    g_device.lpVtbl = &g_device_vtbl;
    *pp = &g_device;
    return D3D_OK;
}

static const IDirect3D8Vtbl g_d3d8_vtbl = {
    d3d_QueryInterface, d3d_AddRef, d3d_Release,
    d3d_CreateDevice,
};

static IDirect3D8 g_d3d8 = { &g_d3d8_vtbl };

/* ======================================================================== */
/* Public API                                                               */
/* ======================================================================== */

IDirect3D8 *xbox_Direct3DCreate8(UINT SDKVersion)
{
    (void)SDKVersion;
    return &g_d3d8;
}

IDirect3DDevice8 *xbox_GetD3DDevice(void)
{
    return g_device.lpVtbl ? &g_device : NULL;      /* NULL until there is one */
}

void d3d8_PresentFrame(void)
{
    dev_Present(&g_device, NULL, NULL, NULL, NULL);
}

/* Alias used by recomp_manual.c via d3d8_internal.h on both backends. */
IDirect3DDevice8 *d3d8_GetDevice(void)
{
    return xbox_GetD3DDevice();
}

/* Used by nv2a_pb_replay to skip Present when it owns the frame. The
 * Windows backend defines this in d3d8_device.c; we mirror it here. */
volatile int g_suppress_present = 0;
