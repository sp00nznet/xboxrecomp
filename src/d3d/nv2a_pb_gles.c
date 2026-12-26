/**
 * An OpenGL ES 3 backend for the pushbuffer executor (struct nv2a_pb_backend),
 * the Android and Linux sibling of nv2a_pb_metal.m (openspec gles-backend).
 *
 * The executor (src/kernel/nv2a_pb_exec.c) decodes the title's pushbuffer
 * into the state in nv2a_pb_state.h and calls the hooks of struct
 * nv2a_pb_backend; this file answers them with GLES 3.0, offscreen, on a
 * surfaceless EGL context (gles_host.c) current on the NV2A ack thread:
 *
 *   on_clear  -> glClearBuffer on the surface's framebuffer (one RGBA8
 *                texture per guest surface, grown to its largest clip),
 *                under a scissor for a clear of part of it
 *   on_draw   -> vertex programs as GLSL ES (d3d8_vsh_glsl.c), pre-
 *                transformed batches through vs_pass, the register
 *                combiners as GLSL ES (d3d8_combiners_glsl.c) or fs_basic
 *                (nv2a_basic_glsl.h); textures from the shared CPU decode
 *   on_flip   -> on Android the frame blitted into an image the SDL
 *                presenter samples itself, a frame late (window_present_image);
 *                else, or with RECOMP_DEBUG=gles_present set, read
 *                back through two images or pixel buffers, a frame late, for
 *                it (xbox_FramebufferWindowPresentPixels; gles_present=sync
 *                reads it at its own flip)
 *   sync_guest -> the lazy write-back of a target into guest memory, as
 *                Metal's: only what something is about to read
 *
 * Its functions are Metal's, by name and in the same order, each marked
 * with the one it twins, so a fix to one backend finds its place in the
 * other. render.scale, display.aspect (hor+, through the shared
 * nv2a_aspect_* rules), render.snap_2d and render.aniso are drawn as
 * Metal draws them (P6 7.1). What the Metal backend does for the other
 * enhancements (textures.pack and detile, render.ao, the tex_dump and
 * tex_mag traces) this one does not do yet: such options are turned off
 * here at each flip (opts_drop) and the executor logs them "ignored on
 * gles".
 *
 * The rules (gles-backend design):
 *  - D4: every texture and target is GL_RGBA8 storage holding the guest's
 *    BGRA bytes, as uploaded and as read back, with the R and B swizzle on
 *    every texture: shaders read guest rgba, and write .bgra. Colour masks,
 *    the blend constant, clear colours and border colours swap R and B.
 *  - D5: targets are drawn upside down (the vertex epilogue negates y), so
 *    framebuffer row 0 is guest row 0: uploads, copies, scissors and read
 *    backs need no flip, and the front face is the guest's flipped.
 *  - D6: z in [0, 1] through EXT_clip_control where the driver has it,
 *    else the epilogue's 2z - w; a define in the shader text.
 *  - Depth/stencil is GL_DEPTH32F_STENCIL8: the normalised float z the CPU
 *    path keeps, and Z24S8's 8 stencil bits.
 *  - One buffer, mapped once per draw, carries its vertices, indices and
 *    uniform blocks (a ring fenced in four segments); the vertices sit at a
 *    multiple of their stride so the attribute pointers only move with the
 *    layout. A state shadow keeps GL calls per draw low.
 *
 * Everything runs on the NV2A ack thread (or the smoke test's main thread),
 * except gles_lifecycle, which only sets flags for it.
 *
 * Built with XBOXRECOMP_PB_GLES (POSIX hosts); RECOMP_PB_BACKEND=gles picks
 * it. The CPU rasteriser stays the default and the oracle.
 */
#if defined(XBOXRECOMP_PB_GLES)

#include <glad/gles2.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#if defined(__ANDROID__)
#include <unistd.h>
#endif

#include "recomp_env.h"
#include "pb_backend.h"
#include "gles_host.h"
#include "host_lifecycle.h"
#include "host_time.h"

#include "nv2a_pb_state.h"
#include "nv2a_2d.h"
#include "nv2a_backend_common.h"
#include "nv2a_tex_pack.h"
#include "nv2a_census.h"
#include "nv2a_pb_cost.h"
#include "shader_cache.h"
#include "gles_warm.h"
#include "nv2a_stats.h"
#include "nv2a_scene_ao.h"
#include "d3d8_glsl.h"
#include "nv2a_basic_glsl.h"
#include "img_dump.h"

ptrdiff_t xbox_GetMemoryOffset(void);
extern uint32_t xbox_ContiguousAllocatedBytes(void);

#define LOGP "[gles] "

extern void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch);
extern int  xbox_FramebufferWindowRunning(void);
extern void xbox_FramebufferWindowPresentPixels(const void *px, uint32_t w, uint32_t h,
                                                uint32_t pitch, uint32_t bpp);
/* The presenter slot for the next window image, -1 when the window takes
 * none, -2 when an image could not be imported (the readback from then). */
extern int  xbox_FramebufferWindowImageSlot(void);
extern void xbox_FramebufferWindowImagePublish(int k, void *buf, uint32_t w, uint32_t h);

/* ---- shader ABI --------------------------------------------------------------
 *
 * The std140 blocks of d3d8_glsl.h are vec4/uvec4 members only, so their
 * layout is the C struct's, as Metal's buffers are. */
_Static_assert(sizeof(struct nv2a_vp_consts) == 80, "nv2a_vp_consts is not 5 x 16 bytes");
_Static_assert(sizeof(((struct nv2a_pb_vsh *)0)->c) == NV2A_VS_MAX_CONSTANTS * 16,
               "vertex constants are not 192 vec4");
_Static_assert(sizeof(struct nv2a_ps_consts) == 592, "nv2a_ps_consts size changed");
_Static_assert(sizeof(struct nv2a_wdepth_consts) == 32, "nv2a_wdepth_consts is not 2 x 16");

/* PsConsts: the shared constants plus tex_bias, Metal's MsPsConsts. */
typedef struct {
    struct nv2a_ps_consts b;
    float tex_bias[4];
} GlPsConsts;
_Static_assert(offsetof(GlPsConsts, tex_bias) == 592 && sizeof(GlPsConsts) == 608,
               "GlPsConsts.tex_bias moved");

/* Uniform block binding points, set at link. */
enum { UB_VSHC, UB_VP, UB_PS, UB_WD, UB_N };
static const char *const s_ub_name[UB_N] = { "VshC", "VpConsts", "PsConsts", "WDepth" };

/* vs_pass's inputs: attributes 0, 3, 4, 9..12 at locations 0..6. */
#define VTX_F4 7
static const int s_vtx_attr[VTX_F4] = {0, 3, 4, 9, 10, 11, 12};

/* The basic texts, with and without the clip-control define (D6). */
static const char s_vs_pass_src[]    = NV2A_GLSL_VS_PASS("");
static const char s_vs_pass_src01[]  = NV2A_GLSL_VS_PASS(D3D8_GLSL_DEF_CLIP01);
static const char s_fs_basic_src[]   = NV2A_GLSL_FS_BASIC;
static const char s_fs_kill_src[]    = NV2A_GLSL_FS_BASIC_KILL;
static const char s_fs_snap_src[]    = NV2A_GLSL_FS_BASIC_SNAP;
static const char s_fs_snapk_src[]   = NV2A_GLSL_FS_BASIC_SNAP_KILL;

/* ---- device ---------------------------------------------------------------- */

static int      s_up;        /* init done and the context current */
static int      s_failed;
static int      s_clip01;    /* EXT_clip_control on: the texts take the define */
static char     s_why[256];  /* why init failed */
static GLuint   s_vs_pass, s_fs_basic, s_fs_kill;
/* render.snap_2d's fs_basic_snap and its kill twin, built the first time
 * the setting draws (Metal's fs_basic), so a stock run never compiles
 * them; -1u when they did not compile (fs_basic stays). */
static GLuint   s_fs_snap[2];
/* occ_grid (nv2a_backend_common.h): the basic kill texts'
 * alpha_lo variants by [snap][scale], and the test's grid texts by fit
 * (0: not built yet, ~0: failed); both made the first time asked for. */
static GLuint   s_fs_alo[2][16];
#define GRID_SH_MAX 16
static struct { unsigned n, kx, ky; GLuint sh; } s_grid_sh[GRID_SH_MAX];
static int      s_grid_sh_n;
static GLuint   s_vao;
static uint64_t s_glc;       /* GL calls through the state shadow and the draw path */
static unsigned s_ctx_gen;   /* moves with every context: the shader memos check it */
static uint64_t s_vs_plans[4];   /* draws by stream plan: one copy, packed, constants;
                                   * [3] the copies with inputs decoded after the vertex */
static uint64_t s_vs_verts, s_vs_bytes, s_vs_idx;   /* vertices and bytes written, indices */

static uint64_t s_presents, s_clears, s_draws, s_draws_skipped, s_draws_prog,
                s_draws_culled, s_draws_tex, s_tex_uploads, s_tex_rehash,
                s_tex_changed, s_writebacks, s_zclears, s_draws_z, s_rtt_binds,
                s_self_copies, s_win_copies, s_stale_drops, s_retired, s_evict_lost,
                s_blits_gpu, s_blits_guest, s_grows, s_partial_clears, s_decode_syncs,
                s_pitch_alias_binds, s_compile_errors, s_vs_compiled, s_fs_compiled,
                s_progs_linked, s_ring_waits, s_losses, s_window_presents,
                s_draws_stretch;   /* hor+: batches placed off-centre (nv2a_aspect_place) */
/* textures.stock: uploads from the transcode cache, their payload bytes, and
 * entries found but not uploaded (no ASTC, a footprint or size refused). */
static uint64_t s_stock_uploads, s_stock_bytes, s_stock_refused;

static void gles_backend_objects_forget(void);

/* ---- the state shadow ---------------------------------------------------------
 *
 * What the context holds, so a draw sets only what moved. Cleared (valid 0)
 * when the context is made again; every setter then sets once. */
static struct {
    int      valid;
    GLuint   prog, draw_fbo, read_fbo, pack_buf;
    int      blend;
    GLenum   bf[4], beq;
    float    bcol[4];
    unsigned cmask;           /* bit 0..3: storage R G B A */
    int      depth_test, depth_mask;
    GLenum   depth_func;
    int      stencil_test;
    GLenum   sfunc, sop[3];
    GLint    sref;
    GLuint   srmask, swmask;
    int      cull;
    GLenum   cull_face, front;
    int      scissor;
    GLint    sc[4], vp[4];
    int      pofs;
    float    pofs_v[2];
    int      unit;
    GLuint   tex[4], smp[4];
    GLenum   tgt[4];
    GLintptr ub_off[UB_N];
    GLsizeiptr ub_size[UB_N];
    GLint    pack_row, unpack_row;
} s_st;

/* The state-call audit (P4 5.1): every GL call counted by kind, so the
 * present line says which kinds a flip's calls go to. */
enum {
    GK_DRAW, GK_MAP, GK_UB, GK_PROG, GK_TEX, GK_SMP, GK_FBO, GK_RASTER, GK_BLEND, GK_DS,
    GK_VAO, GK_UPLOAD, GK_COPY, GK_CLEAR, GK_QUERY, GK_COMPILE, GK_PRESENT, GK_OTHER, GK_N
};
static const char *const k_gk_name[GK_N] = {
    "draw", "map", "ubo", "prog", "tex", "smp", "fbo", "raster", "blend", "ds", "vao",
    "upload", "copy", "clear", "query", "compile", "present", "other"
};
static uint64_t s_glk[GK_N];
static double   s_comp_flip;   /* ms in shader compiles and links this flip */
static double   s_rd_ms[3];    /* the window readback's read, map and hand-off, ms */
/* RECOMP_TRACE=pb_cost: the visibility tests' own GL time, in cycle-counter
 * ticks (begin, close, fence, result, report flush, settle wait), on the GPU
 * line. close is the GL query's end, fence the barrier and fence after it. */
enum { OT_BEGIN, OT_CLOSE, OT_FENCE, OT_RESULT, OT_FLUSH, OT_WAIT, OT_N };
static uint64_t s_ot[OT_N];
#define GLCK(k, n) (s_glc += (n), s_glk[k] += (n))

static void st_reset(void)
{
    memset(&s_st, 0, sizeof s_st);
    s_st.valid = 1;
    s_st.unit = -1;
    s_st.depth_mask = -1;
    s_st.cmask = 0xFFu + 1u;   /* none of the 16 values: the first set sets */
    s_st.sc[2] = s_st.vp[2] = -1;
    s_st.swmask = 0xFFFFFFFFu;
    s_st.cull = -1;
    s_st.scissor = -1;
    s_st.blend = -1;
    s_st.depth_test = -1;
    s_st.stencil_test = -1;
    s_st.pofs = -1;
    s_st.pack_row = s_st.unpack_row = -1;
    s_st.pack_buf = 0xFFFFFFFFu;
    s_st.draw_fbo = s_st.read_fbo = 0xFFFFFFFFu;
    s_st.prog = 0xFFFFFFFFu;
    {
        int k;
        for (k = 0; k < 4; k++)
            s_st.tex[k] = s_st.smp[k] = 0xFFFFFFFFu;
        for (k = 0; k < UB_N; k++)
            s_st.ub_off[k] = -1;
    }
}

static void st_enable(GLenum cap, int on, int *cur)
{
    if (*cur == on)
        return;
    if (on)
        glEnable(cap);
    else
        glDisable(cap);
    *cur = on;
    GLCK(cap == GL_BLEND ? GK_BLEND : cap == GL_DEPTH_TEST || cap == GL_STENCIL_TEST ? GK_DS : GK_RASTER, 1);
}

static void st_prog(GLuint p)
{
    if (s_st.prog != p) {
        glUseProgram(p);
        s_st.prog = p;
        GLCK(GK_PROG, 1);
    }
}

static void occ_pass_end(void);

static void st_draw_fbo(GLuint f)
{
    if (s_st.draw_fbo != f) {
        occ_pass_end();
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f);
        s_st.draw_fbo = f;
        GLCK(GK_FBO, 1);
    }
}

static void st_read_fbo(GLuint f)
{
    if (s_st.read_fbo != f) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, f);
        s_st.read_fbo = f;
        GLCK(GK_FBO, 1);
    }
}

static void st_pack_buf(GLuint b)
{
    if (s_st.pack_buf != b) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, b);
        s_st.pack_buf = b;
        GLCK(GK_PRESENT, 1);
    }
}

static void st_pack_row(GLint n)
{
    if (s_st.pack_row != n) {
        glPixelStorei(GL_PACK_ROW_LENGTH, n);
        s_st.pack_row = n;
        GLCK(GK_PRESENT, 1);
    }
}

static void st_unpack_row(GLint n)
{
    if (s_st.unpack_row != n) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, n);
        s_st.unpack_row = n;
        GLCK(GK_UPLOAD, 1);
    }
}

/* Storage channel bits: R G B A in bits 0..3; storage R holds guest B. */
static void st_cmask(unsigned m)
{
    if (s_st.cmask != m) {
        glColorMask((m & 1u) != 0, (m & 2u) != 0, (m & 4u) != 0, (m & 8u) != 0);
        s_st.cmask = m;
        GLCK(GK_BLEND, 1);
    }
}

static void st_depth_mask(int on)
{
    if (s_st.depth_mask != on) {
        glDepthMask(on ? GL_TRUE : GL_FALSE);
        s_st.depth_mask = on;
        GLCK(GK_DS, 1);
    }
}

static void st_stencil_wmask(GLuint m)
{
    if (s_st.swmask != m) {
        glStencilMask(m);
        s_st.swmask = m;
        GLCK(GK_DS, 1);
    }
}

/* box: x0 y0 x1 y1 in framebuffer rows (= guest rows, D5); NULL: off. */
static void st_scissor(const uint32_t *box)
{
    st_enable(GL_SCISSOR_TEST, box != NULL, &s_st.scissor);
    if (box) {
        GLint s[4] = { (GLint)box[0], (GLint)box[1], (GLint)(box[2] - box[0]),
                       (GLint)(box[3] - box[1]) };
        if (memcmp(s, s_st.sc, sizeof s)) {
            glScissor(s[0], s[1], s[2], s[3]);
            memcpy(s_st.sc, s, sizeof s);
            GLCK(GK_RASTER, 1);
        }
    }
}

static void st_viewport(GLint w, GLint h)
{
    if (s_st.vp[2] != w || s_st.vp[3] != h) {
        glViewport(0, 0, w, h);
        s_st.vp[0] = s_st.vp[1] = 0;
        s_st.vp[2] = w;
        s_st.vp[3] = h;
        GLCK(GK_RASTER, 1);
    }
}

static void st_unit(int u)
{
    if (s_st.unit != u) {
        glActiveTexture(GL_TEXTURE0 + (GLenum)u);
        s_st.unit = u;
        GLCK(GK_TEX, 1);
    }
}

static void st_tex(int u, GLenum tgt, GLuint t)
{
    if (s_st.tex[u] != t || s_st.tgt[u] != tgt) {
        st_unit(u);
        glBindTexture(tgt, t);
        s_st.tex[u] = t;
        s_st.tgt[u] = tgt;
        GLCK(GK_TEX, 1);
    }
}

static void st_smp(int u, GLuint s)
{
    if (s_st.smp[u] != s) {
        glBindSampler((GLuint)u, s);
        s_st.smp[u] = s;
        GLCK(GK_SMP, 1);
    }
}

/* A deleted name leaves every binding of it: the shadow must too, or a new
 * object given the same name would be taken as bound. */
static void st_forget_tex(GLuint t)
{
    int k;
    for (k = 0; k < 4; k++)
        if (s_st.tex[k] == t)
            s_st.tex[k] = 0xFFFFFFFFu;
}

static void tex_delete(GLuint t)
{
    if (t) {
        st_forget_tex(t);
        glDeleteTextures(1, &t);
    }
}

static void fbo_delete(GLuint f)
{
    if (f) {
        if (s_st.draw_fbo == f)
            s_st.draw_fbo = 0xFFFFFFFFu;
        if (s_st.read_fbo == f)
            s_st.read_fbo = 0xFFFFFFFFu;
        glDeleteFramebuffers(1, &f);
    }
}

/* The upload unit: past the four stages, so an upload leaves their
 * bindings as the shadow has them. */
#define UNIT_UPLOAD 7

/* ---- the ring ----------------------------------------------------------------
 *
 * One buffer for a draw's vertices, indices and uniform blocks, mapped
 * unsynchronised: four segments, each fenced when the writer leaves it and
 * waited for when it comes back a lap later. A batch never spans more than
 * a segment. The vertex ring of the Metal backend is 16 MB and its index
 * ring one batch's worst case; this one holds both and the constants.
 *
 * With EXT_buffer_storage (P4 5.2) the ring is mapped once, persistent and
 * coherent, and a draw writes straight into it: the segment fences already
 * keep the writer off bytes the GPU may still read. On Mali the map and
 * unmap of every draw were 2 of its ~9 GL calls (p4-occmap). */
#define RING_SIZE (32u << 20)
#define RING_SEGS 4u
#define RING_SEG  (RING_SIZE / RING_SEGS)
static GLuint   s_ring;
static uint32_t s_ring_pos, s_ring_seg;
static uint64_t s_ring_lap;   /* a range written in an earlier lap may be gone */
static GLsync   s_ring_fence[RING_SEGS];
static uint8_t *s_ring_ptr;   /* the persistent mapping, or NULL: map per draw */

/* A fence wait that ends. A context lost without robustness (or a hung
 * GPU) may never signal, and a bare `while (r == GL_TIMEOUT_EXPIRED)`
 * spun the ack thread for good: give up once gles_host_lost() says so, or
 * after FENCE_WAIT_TRIES seconds, and mark the context stuck so the next
 * flip makes a new one (loss_rebuild), as after a driver reset. What the
 * caller does next touches only memory a lost context no longer writes. */
#define FENCE_WAIT_TRIES 5
static int s_gpu_stuck;

static GLenum fence_wait(GLsync f)
{
    GLenum r;
    int tries = 0;
    for (;;) {
        r = glClientWaitSync(f, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        if (r != GL_TIMEOUT_EXPIRED)
            return r;
        if (gles_host_lost() || ++tries >= FENCE_WAIT_TRIES)
            break;
    }
    if (!s_gpu_stuck && gles_host_lost())
        fprintf(stderr, LOGP "a fence wait gave up (context lost): a new context at the"
                " next flip\n");
    else if (!s_gpu_stuck)
        fprintf(stderr, LOGP "a fence wait gave up (no signal in %d s): a new context at"
                " the next flip\n", FENCE_WAIT_TRIES);
    s_gpu_stuck = 1;
    return r;
}

static void ring_enter(uint32_t seg)
{
    if (!s_ring_fence[s_ring_seg])
        s_ring_fence[s_ring_seg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    s_ring_seg = seg;
    if (s_ring_fence[seg]) {
        GLenum r = fence_wait(s_ring_fence[seg]);
        if (r == GL_CONDITION_SATISFIED)
            s_ring_waits++;
        glDeleteSync(s_ring_fence[seg]);
        s_ring_fence[seg] = 0;
    }
    GLCK(GK_MAP, 2);
}

/* `need` bytes of the ring, mapped for writing; *at their offset. NULL if
 * they can never fit. Unmap with ring_unmap before the draw. */
static uint8_t *ring_map(uint32_t need, uint32_t *at)
{
    uint32_t start = s_ring_pos, end;
    void *p;

    if (need > RING_SEG)
        return NULL;
    if (start + need > RING_SIZE) {
        start = 0;
        s_ring_lap++;
        while (s_ring_seg != 0)
            ring_enter((s_ring_seg + 1u) % RING_SEGS);
    }
    end = start + need;
    while (s_ring_seg != (end - 1u) / RING_SEG)
        ring_enter(s_ring_seg + 1u);
    if (s_ring_ptr) {
        s_ring_pos = end;
        *at = start;
        return s_ring_ptr + start;
    }
    p = glMapBufferRange(GL_ARRAY_BUFFER, start, need,
                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT
                         | GL_MAP_INVALIDATE_RANGE_BIT);
    GLCK(GK_MAP, 1);
    if (!p)
        return NULL;
    s_ring_pos = end;
    *at = start;
    return (uint8_t *)p;
}

static int ring_unmap(void)
{
    if (s_ring_ptr)
        return 1;
    GLCK(GK_MAP, 1);
    return glUnmapBuffer(GL_ARRAY_BUFFER) == GL_TRUE;
}

static uint32_t align_up(uint32_t x, uint32_t a)
{
    return (x + a - 1u) / a * a;
}

/* ---- the vertex layout --------------------------------------------------------
 *
 * One vertex array: the ring at ARRAY_BUFFER and ELEMENT_ARRAY_BUFFER, each
 * input a float4 at k * 16 of a stride of nf4 * 16. Locations: a program's
 * input registers, vs_pass's 0..6. */
static uint32_t s_vao_key = 0xFFFFFFFFu;   /* nf4 << 16 | the locations */
static uint32_t s_vao_on;                  /* locations enabled */

/* The stream planner's layout (5.4): each location's format, size and
 * offset at the plan's stride, a constant input as the location's current
 * value with its array off. Only what changed is set. */
static uint32_t s_lay[16];      /* fmt | size << 8 | off << 16; 0: off */
static uint32_t s_lay_stride;
static float    s_lay_val[16][4];

static void vao_layout_plan(const struct nv2a_vstream_plan *p, const int *loc)
{
    uint32_t want[16] = {0}, mask = 0, k;
    static const GLenum ty[] = {
        [NV2A_VFMT_F32] = GL_FLOAT, [NV2A_VFMT_U8N] = GL_UNSIGNED_BYTE,
        [NV2A_VFMT_RGBA8N] = GL_UNSIGNED_BYTE, [NV2A_VFMT_BGRA8N] = GL_UNSIGNED_BYTE,
        [NV2A_VFMT_S16N] = GL_SHORT,
        [NV2A_VFMT_S16] = GL_SHORT, [NV2A_VFMT_F32X4] = GL_FLOAT,
    };
    for (k = 0; k < p->n; k++) {
        const struct nv2a_vstream_in *q = &p->in[k];
        int l = loc[k];
        if (q->fmt == NV2A_VFMT_CONST) {
            if (memcmp(s_lay_val[l], q->value, sizeof q->value)) {
                glVertexAttrib4fv((GLuint)l, q->value);
                memcpy(s_lay_val[l], q->value, sizeof q->value);
                GLCK(GK_VAO, 1);
            }
            continue;
        }
        want[l] = (uint32_t)q->fmt | (uint32_t)q->size << 8 | (uint32_t)q->off << 16;
        mask |= 1u << l;
    }
    if (s_vao_key != 0xFFFFFFFEu) {   /* from vao_layout: every location anew */
        memset(s_lay, 0, sizeof s_lay);
        s_lay_stride = 0;
        s_vao_key = 0xFFFFFFFEu;
    }
    for (k = 0; k < 16; k++)
        if ((s_vao_on >> k & 1u) && !(mask >> k & 1u)) {
            glDisableVertexAttribArray(k);
            s_lay[k] = 0;
            GLCK(GK_VAO, 1);
        }
    for (k = 0; k < p->n; k++) {
        const struct nv2a_vstream_in *q = &p->in[k];
        int l = loc[k];
        if (q->fmt == NV2A_VFMT_CONST || (want[l] == s_lay[l] && p->stride == s_lay_stride))
            continue;
        glVertexAttribPointer((GLuint)l, q->size, ty[q->fmt],
                              q->fmt == NV2A_VFMT_U8N || q->fmt == NV2A_VFMT_RGBA8N
                              || q->fmt == NV2A_VFMT_BGRA8N || q->fmt == NV2A_VFMT_S16N,
                              (GLsizei)p->stride, (const void *)(uintptr_t)q->off);
        if (!(s_vao_on >> l & 1u))
            glEnableVertexAttribArray((GLuint)l);
        s_lay[l] = want[l];
        GLCK(GK_VAO, 2);
    }
    s_lay_stride = p->stride;
    s_vao_on = mask;
}

static void vao_layout(unsigned nf4, const int *loc)
{
    uint32_t mask = 0, key, k;
    for (k = 0; k < nf4; k++)
        mask |= 1u << loc[k];
    key = (uint32_t)nf4 << 16 | mask;
    if (key == s_vao_key)
        return;
    for (k = 0; k < 16; k++)
        if ((s_vao_on >> k & 1u) && !(mask >> k & 1u)) {
            glDisableVertexAttribArray(k);
            GLCK(GK_VAO, 1);
        }
    for (k = 0; k < nf4; k++) {
        glVertexAttribPointer((GLuint)loc[k], 4, GL_FLOAT, GL_FALSE, (GLsizei)(nf4 * 16u),
                              (const void *)(uintptr_t)(k * 16u));
        if (!(s_vao_on >> loc[k] & 1u))
            glEnableVertexAttribArray((GLuint)loc[k]);
        GLCK(GK_VAO, 2);
    }
    s_vao_on = mask;
    s_vao_key = key;
}

/* ---- options outside P6's 7.1 ----------------------------------------------------
 *
 * The enhancements the Metal backend draws and this one does not yet
 * (gles-backend tasks, P6): their options are turned off here, at the
 * first draw and after every flip's nv2a_host_opts_apply, so every shared
 * helper (the combiner key, the constants) sees stock values. The executor
 * says so once at start ("ignored on gles"); a change made later in the
 * menu is said here. render.scale, display.aspect (hor+), render.snap_2d
 * and render.aniso are drawn (7.1); render.aniso needs
 * EXT_texture_filter_anisotropic. textures.detile marks texture-pack
 * entries, and packs are not uploaded here. */
static void opts_drop(int say)
{
    struct nv2a_host_opts o = *nv2a_host_opts();
    int drop = 0;
    if (o.aniso && !gles_host_caps()->aniso) {
        if (say)
            fprintf(stderr, "[ENHANCE] render.aniso=%u ignored on gles: no"
                    " EXT_texture_filter_anisotropic\n", o.aniso);
        o.aniso = 0;
        drop = 1;
    }
    if (o.detile) {
        if (say)
            fprintf(stderr, "[ENHANCE] textures.detile ignored on gles: no texture pack\n");
        o.detile = 0;
        drop = 1;
    }
    if (drop) {
        /* The player's scale, not the device fit nv2a_host_opts holds:
         * set as asked, it is fitted again (and a later limit refits it). */
        o.render_scale = nv2a_host_render_scale_asked();
        nv2a_host_opts_set(&o);
    }
}

/* ---- init ---------------------------------------------------------------------- */

static GLuint compile_sh(GLenum type, const char *src, const char *what, const char *desc);
static void gl_errors_clear(void);
static uint32_t max_dim(void);

/* The objects every draw needs, made again after a loss. */
static int base_objects(void)
{
    const struct gles_caps *c = gles_host_caps();

    st_reset();
    s_clip01 = c->clip_control;
    if (s_clip01)
        glClipControlEXT(GL_LOWER_LEFT_EXT, GL_ZERO_TO_ONE_EXT);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glDisable(GL_DITHER);
    gl_errors_clear();
    s_vs_pass = compile_sh(GL_VERTEX_SHADER, s_clip01 ? s_vs_pass_src01 : s_vs_pass_src,
                           "vs_pass", "pass");
    s_fs_basic = compile_sh(GL_FRAGMENT_SHADER, s_fs_basic_src, "fs_basic", "b0");
    s_fs_kill = compile_sh(GL_FRAGMENT_SHADER, s_fs_kill_src, "fs_basic_kill", "b1");
    if (!s_vs_pass || !s_fs_basic || !s_fs_kill) {
        snprintf(s_why, sizeof s_why, "the basic shaders do not compile");
        return 0;
    }
    glGenVertexArrays(1, &s_vao);
    glBindVertexArray(s_vao);
    glGenBuffers(1, &s_ring);
    glBindBuffer(GL_ARRAY_BUFFER, s_ring);
    s_ring_ptr = NULL;
    if (c->buffer_storage) {
        glBufferStorageEXT(GL_ARRAY_BUFFER, RING_SIZE, NULL,
                           GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT);
        s_ring_ptr = (uint8_t *)glMapBufferRange(GL_ARRAY_BUFFER, 0, RING_SIZE,
                                                 GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT
                                                 | GL_MAP_COHERENT_BIT_EXT);
        if (!s_ring_ptr)
            fprintf(stderr, LOGP "no persistent ring mapping: mapped per draw\n");
    } else {
        glBufferData(GL_ARRAY_BUFFER, RING_SIZE, NULL, GL_STREAM_DRAW);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ring);
    s_ring_pos = s_ring_seg = 0;
    s_ring_lap++;
    memset(s_ring_fence, 0, sizeof s_ring_fence);
    s_vao_key = 0xFFFFFFFFu;
    s_vao_on = 0;
    memset(s_lay_val, 0, sizeof s_lay_val);
    for (int l = 0; l < 16; l++)
        s_lay_val[l][3] = 1.0f;   /* GL's current value: (0,0,0,1) */
    if (glGetError() != GL_NO_ERROR) {
        snprintf(s_why, sizeof s_why, "the vertex ring cannot be made");
        return 0;
    }
    return 1;
}

static void gles_lifecycle(int suspend, uint64_t deadline_ns);

static int init(void)
{
    static int tried;
    char id[256];

    if (tried)
        return !s_failed;
    tried = 1;
    s_failed = 1;
    if (!gles_host_init(s_why, sizeof s_why))
        return 0;
    if (!base_objects())
        return 0;
    xbox_HostLifecycleHook(gles_lifecycle);
    {
        const struct gles_caps *c = gles_host_caps();
        if (!gles_host_compiler_id(id, sizeof id))
            snprintf(id, sizeof id, "?");
        fprintf(stderr, LOGP "context up: %s; ES %d.%d, caps %s (copy image %d, border %d,"
                " clip control %d, robustness %d, %s), UBO align %d, max texture %d\n",
                id, c->major, c->minor, c->mask, c->copy_image != 0, c->border_clamp,
                c->clip_control, c->robustness != 0,
                c->surfaceless ? "surfaceless" : "1x1 pbuffer", c->ubo_align, c->max_tex);
        if (!c->clip_control)
            fprintf(stderr, LOGP "no clip control: clip z is 2z - w (D6)\n");
    }
    /* render.scale's limit: the frame at the scale within the device's
     * texture, renderbuffer and viewport sides (max_dim, which the targets
     * use). */
#if defined(__ANDROID__)
    /* And on a phone, memory: the GPU draws in the system's RAM, and the
     * texture side alone let the menu offer 14. Set first,
     * so the texture side's refit below sees both. */
    {
        long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
        if (pages > 0 && page > 0)
            nv2a_host_set_mem_budget(nv2a_host_mem_budget_for_ram((uint64_t)pages
                                                                  * (uint64_t)page));
    }
#endif
    nv2a_host_set_max_dim(max_dim());
    s_failed = 0;
    s_up = 1;
    return 1;
}

/* ---- lifecycle and loss (design D10) --------------------------------------------
 *
 * Android pauses the app with its window gone; the context is offscreen and
 * survives, but its GPU work must stop: the hook (SDL's thread) asks, and
 * the ack thread, at its next poll or flip, finishes the GPU and releases
 * the context. While the app stays suspended every hook finds the backend
 * not ready and skips its GPU work (a blit goes to guest memory, a flip
 * presents from it); the first hook after Resume makes the context current
 * again. A context
 * lost to a driver reset (or RECOMP_DEBUG=gles_lose) is made again at the
 * flip: every GL object goes, the targets with their pixels, and the next
 * frame reseeds from guest memory, as a new target does. If no context can
 * be made the executor goes back to the CPU rasteriser. */
static volatile uint32_t s_life_seq, s_life_done_seq;
static uint32_t s_life_served;
static int      s_released;

static void gles_lifecycle(int suspend, uint64_t deadline_ns)
{
    uint32_t seq;
    if (!suspend)
        return;
    seq = __atomic_add_fetch(&s_life_seq, 1u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_life_done_seq, __ATOMIC_ACQUIRE) != seq
           && xbox_HostNowNs() < deadline_ns)
        xbox_HostSleepNs(1000000);
}

static void life_service(void)
{
    uint32_t seq = __atomic_load_n(&s_life_seq, __ATOMIC_ACQUIRE);
    if (seq == s_life_served || !s_up)
        return;
    s_life_served = seq;
    if (!s_released) {
        /* No compiles while Android has the app paused: the worker's
         * program in hand ends first, then its GPU work with the fence it
         * flushed behind it (glFinish covers this context only). */
        GLsync wf;
        if (!gles_warm_pause(1) && !s_gpu_stuck) {
            fprintf(stderr, LOGP "suspend: the warm-up's compile did not end in %d s: a new"
                    " context at resume\n", FENCE_WAIT_TRIES);
            s_gpu_stuck = 1;
        }
        if (!s_gpu_stuck && (wf = (GLsync)gles_warm_last_fence()) != NULL)
            fence_wait(wf);
        glFinish();
        gles_host_release();
        s_released = 1;
        fprintf(stderr, LOGP "suspend: GPU finished, context released\n");
    }
    __atomic_store_n(&s_life_done_seq, seq, __ATOMIC_RELEASE);
}

static void loss_rebuild(const char *why);

/* Every hook's gate: init, the lifecycle's requests, the context current.
 * 0 while suspended: life_service has just released the context, and
 * taking it again at once would carry on the GPU work Android paused. */
static int ready(void)
{
    if (!init())
        return 0;
    life_service();
    if (s_released) {
        if (xbox_HostSuspended())
            return 0;
        s_released = 0;
        if (!gles_host_acquire()) {
            loss_rebuild("the context could not be made current again");
            return !s_failed;
        }
        gles_warm_pause(0);
        fprintf(stderr, LOGP "resume: context current again\n");
    }
    return 1;
}

/* ---- render targets: one per guest surface ------------------------------------- */

#define DT_MAX 4
typedef struct {
    uint32_t zeta, w, h;
    uint32_t hw, hh;      /* host size: (w + 2 pad) x h at render.scale */
    uint32_t pad;         /* hor+ padding, guest pixels a side (nv2a_host_pad) */
    unsigned n;           /* the render.scale factor used */
    GLuint   rb;          /* GL_DEPTH32F_STENCIL8 */
    uint64_t last_use;
    int      fresh;       /* contents undefined: cleared to far and 0 when attached */
} DepthTarget;

#define RT_MAX 16
typedef struct {
    uint32_t       offset, addr, w, h;
    uint32_t       hw, hh;    /* host size: the texture, (w + 2 pad) * n x h * n */
    uint32_t       pad;       /* hor+ padding, guest pixels a side (nv2a_host_pad) */
    unsigned       n;         /* the render.scale factor used */
    GLuint         tex, fbo;
    uint64_t       last_use;
    DepthTarget   *dt;        /* the depth buffer its draws attach, or NULL */
    DepthTarget   *att;       /* the one attached to fbo now */
    uint32_t       pitch, fmt;
    int            dirty, presented;
    struct nv2a_rt_own own;
    uint32_t       bar_flip[2]; /* hor+ band bars per third (nv2a_aspect_bar_mark) */
    int            copy;      /* made by a 2D blit (on_blit), not drawn since */
    uint32_t       copy_flip;
    float          squeeze;   /* hor+: holds the wide frame squeezed (nv2a_rt_squeeze_src) */
} RenderTarget;

/* Render targets at render.scale stay within the device's limits
 * (nv2a_host_size lowers the factor for a larger surface), as Metal's
 * METAL_MAX_DIM: a colour target is a texture (GL_MAX_TEXTURE_SIZE), its
 * depth a renderbuffer (GL_MAX_RENDERBUFFER_SIZE), and the draw's viewport
 * covers it (GL_MAX_VIEWPORT_DIMS). ES only promises 2048 for each and
 * drivers may differ, so the smallest of the four bounds them all. */
static uint32_t max_dim(void)
{
    const struct gles_caps *c = gles_host_caps();
    const int lim[4] = { c->max_tex, c->max_rb, c->max_vp[0], c->max_vp[1] };
    int m = 0, i;
    for (i = 0; i < 4; i++)
        if (lim[i] > 0 && (!m || lim[i] < m))
            m = lim[i];
    return m > 0 ? (uint32_t)m : 4096u;
}

static RenderTarget s_rt[RT_MAX];
static DepthTarget  s_dt[DT_MAX];
static uint64_t     s_tick;

static void rt_sync(RenderTarget *rt, uint32_t pitch, enum nv2a_census_wb why);
static void rt_free(RenderTarget *rt);

/* twin of nv2a_pb_metal.m alias_check_on */
static int alias_check_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_RT_ALIAS_CHECK);
        on = !(e && e[0] == '0');
    }
    return on;
}

/* twin of nv2a_pb_metal.m rt_own_reset */
static void rt_own_reset(RenderTarget *rt)
{
    if (!alias_check_on() || !rt->pitch)
        return;
    nv2a_rt_own_reset(&rt->own, (const uint8_t *)xbox_GetMemoryOffset(), rt->addr,
                      rt->pitch, rt->h, (uint32_t)s_presents);
}

/* twin of nv2a_pb_metal.m rt_drop_if_stale */
static int rt_drop_if_stale(RenderTarget *rt, const char *why)
{
    static int said;
    if (!alias_check_on() || !rt->tex || !rt->pitch)
        return 0;
    if (!nv2a_rt_own_stale(&rt->own, (const uint8_t *)xbox_GetMemoryOffset(), rt->addr,
                           rt->pitch, rt->h, (uint32_t)s_presents))
        return 0;
    s_stale_drops++;
    if (said < 20) {
        said++;
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target dropped (%s): the title"
                " rewrote its %u bytes; last drawn at flip %u, now %llu\n",
                rt->offset, rt->w, rt->h, why, rt->pitch * rt->h, rt->own.draw_flip,
                (unsigned long long)s_presents);
    }
    rt->dirty = 0;
    rt_free(rt);
    return 1;
}

/* twin of nv2a_pb_metal.m rt_free */
static void rt_free(RenderTarget *rt)
{
    if (rt->dirty && rt->presented && rt_drop_if_stale(rt, "evict"))
        return;
    if (rt->dirty && rt->presented)
        rt_sync(rt, rt->pitch, NV2A_WB_FREE);
    fbo_delete(rt->fbo);
    tex_delete(rt->tex);
    memset(rt, 0, sizeof *rt);
}

/* twin of nv2a_pb_metal.m depth_target */
static DepthTarget *depth_target(uint32_t w, uint32_t h)
{
    uint32_t zeta = nv2a_pb_vsh_state()->zeta_offset;
    DepthTarget *e = NULL, *lru = &s_dt[0];
    int i;

    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (d->rb && d->zeta == zeta && d->w == w && d->h == h) {
            d->last_use = s_tick;
            return d;
        }
        if (!d->rb && !e)
            e = d;
        if (d->last_use < lru->last_use)
            lru = d;
    }
    if (!e) {
        e = lru;
        for (i = 0; i < RT_MAX; i++) {
            if (s_rt[i].dt == e)
                s_rt[i].dt = NULL;
            if (s_rt[i].att == e)
                s_rt[i].att = NULL;   /* the renderbuffer goes; its attachment with it */
        }
        glDeleteRenderbuffers(1, &e->rb);
        memset(e, 0, sizeof *e);
    }
    e->pad = nv2a_host_pad(w, h);
    e->n = nv2a_host_size(w + 2u * e->pad, h, nv2a_host_render_scale(), max_dim(), &e->hw,
                          &e->hh);
    gl_errors_clear();
    glGenRenderbuffers(1, &e->rb);
    glBindRenderbuffer(GL_RENDERBUFFER, e->rb);
    {
        /* RECOMP_DEBUG=gles_d24s8 (P4 5.7): half the depth bytes a sample,
         * measured against the stock float depth */
        static int d24 = -1;
        if (d24 < 0) {
            d24 = recomp_env(RENV_GLES_D24S8) != NULL;
            if (d24)
                fprintf(stderr, LOGP "gles_d24s8: depth buffers are DEPTH24_STENCIL8\n");
        }
        glRenderbufferStorage(GL_RENDERBUFFER, d24 ? GL_DEPTH24_STENCIL8 : GL_DEPTH32F_STENCIL8,
                              (GLsizei)e->hw, (GLsizei)e->hh);
    }
    GLCK(GK_FBO, 3);
    if (glGetError() != GL_NO_ERROR) {
        nv2a_host_target_fail("depth buffer", e->hw, e->hh, e->n);
        glDeleteRenderbuffers(1, &e->rb);
        memset(e, 0, sizeof *e);
        return NULL;
    }
    e->zeta = zeta;
    e->w = w;
    e->h = h;
    e->last_use = s_tick;
    e->fresh = 1;
    if (e->hw != w)
        fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer (%ux%u host)\n", zeta, w, h,
                e->hw, e->hh);
    else
        fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer\n", zeta, w, h);
    return e;
}

/* Errors left by earlier calls, cleared before a call whose own error is
 * checked (a bounded loop: a lost context reports once). */
static void gl_errors_clear(void)
{
    int n = 8;
    while (n-- && glGetError() != GL_NO_ERROR)
        ;
}

/* An RGBA8 texture holding BGRA bytes (D4): the R and B swizzle. */
/* `fmt` storage; the A8R8G8B8 texels (fmt GL_RGBA8) are BGRA bytes, read
 * back in order by the swizzle, while a compressed payload is RGBA. */
static GLuint tex_new_fmt(GLenum tgt, uint32_t w, uint32_t h, uint32_t levels, GLenum fmt)
{
    GLuint t = 0;
    gl_errors_clear();
    glGenTextures(1, &t);
    st_unit(UNIT_UPLOAD);
    glBindTexture(tgt, t);
    glTexStorage2D(tgt, (GLsizei)levels, fmt, (GLsizei)w, (GLsizei)h);
    if (fmt == GL_RGBA8) {
        glTexParameteri(tgt, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
        glTexParameteri(tgt, GL_TEXTURE_SWIZZLE_B, GL_RED);
    }
    GLCK(GK_UPLOAD, 5);
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &t);
        return 0;
    }
    return t;
}

static GLuint tex_new(GLenum tgt, uint32_t w, uint32_t h, uint32_t levels)
{
    return tex_new_fmt(tgt, w, h, levels, GL_RGBA8);
}

/* twin of nv2a_pb_metal.m rt_texture_new: the texture and its framebuffer,
 * w x h host pixels. */
static int rt_texture_new(RenderTarget *rt, uint32_t w, uint32_t h)
{
    GLenum st;
    rt->tex = tex_new(GL_TEXTURE_2D, w, h, 1);
    if (!rt->tex)
        return 0;
    glGenFramebuffers(1, &rt->fbo);
    st_draw_fbo(rt->fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt->tex, 0);
    st = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
    GLCK(GK_FBO, 3);
    rt->att = NULL;
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, LOGP "%ux%u target framebuffer incomplete (0x%04X)\n", w, h, st);
        fbo_delete(rt->fbo);
        tex_delete(rt->tex);
        rt->fbo = rt->tex = 0;
        return 0;
    }
    return 1;
}

/* rt's framebuffer bound for drawing, with rt->dt attached; a fresh depth
 * buffer cleared to the far plane and stencil 0, where the CPU path
 * starts its own (Metal's begin_pass). */
static void fbo_use(RenderTarget *rt)
{
    st_draw_fbo(rt->fbo);
    if (rt->att != rt->dt) {
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                  GL_RENDERBUFFER, rt->dt ? rt->dt->rb : 0);
        rt->att = rt->dt;
        GLCK(GK_FBO, 1);
    }
    if (rt->dt && rt->dt->fresh) {
        st_scissor(NULL);
        st_depth_mask(1);
        st_stencil_wmask(0xFFu);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
        GLCK(GK_FBO, 1);
        rt->dt->fresh = 0;
    }
    rt->dirty = 1;
    nv2a_rt_own_drawn(&rt->own, (uint32_t)s_presents);
}

/* twin of nv2a_pb_metal.m rt_seed: the guest's bytes at addr when the
 * surface is 32-bit, straight from guest memory (no flip, D5); 0 when not.
 * Scaled or padded (hw x hh host pixels), each guest pixel an n x n block,
 * centred between pads that start black, as Metal's. */
static int rt_seed(GLuint tex, uint32_t addr, uint32_t pitch, uint32_t w, uint32_t h,
                   uint32_t pad, uint32_t hw, uint32_t hh)
{
    const uint8_t *src = (const uint8_t *)xbox_GetMemoryOffset() + addr;
    if (pitch < w * 4u || (pitch & 3u))
        return 0;
    st_unit(UNIT_UPLOAD);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (hw == w) {
        st_unpack_row((GLint)(pitch / 4u));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA,
                        GL_UNSIGNED_BYTE, src);
        st_unpack_row(0);
    } else {
        unsigned n = hw / (w + 2u * pad);
        uint8_t *up = (uint8_t *)calloc((size_t)hw * hh, 4u);
        if (!up)
            return 0;
        nv2a_upscale_nearest32(src, pitch, w, h, n, up + (size_t)pad * n * 4u, hw * 4u);
        st_unpack_row(0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)hw, (GLsizei)hh, GL_RGBA,
                        GL_UNSIGNED_BYTE, up);
        free(up);
    }
    GLCK(GK_UPLOAD, 2);
    return 1;
}

/* A copy of w x h texels between two targets' textures: glCopyImageSubData
 * where the driver has it (ES 3.2, EXT or OES), else a framebuffer blit. */
static void rt_copy(RenderTarget *src, uint32_t sx, uint32_t sy, RenderTarget *dst,
                    uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    if (gles_host_caps()->copy_image) {
        gles_host_copy_image(src->tex, (int)sx, (int)sy, dst->tex, (int)dx, (int)dy, (int)w,
                             (int)h);
        GLCK(GK_COPY, 1);
        return;
    }
    st_read_fbo(src->fbo);
    st_draw_fbo(dst->fbo);
    st_scissor(NULL);
    st_cmask(0xFu);
    glBlitFramebuffer((GLint)sx, (GLint)sy, (GLint)(sx + w), (GLint)(sy + h), (GLint)dx,
                      (GLint)dy, (GLint)(dx + w), (GLint)(dy + h), GL_COLOR_BUFFER_BIT,
                      GL_NEAREST);
    GLCK(GK_COPY, 1);
}

/* A texture's contents are undefined when made: black where nothing seeds
 * it, as Metal's 16-bit margin. */
static void rt_clear_black(RenderTarget *rt)
{
    static const GLfloat z[4] = {0, 0, 0, 0};
    st_draw_fbo(rt->fbo);
    st_scissor(NULL);
    st_cmask(0xFu);
    glClearBufferfv(GL_COLOR, 0, z);
    GLCK(GK_CLEAR, 1);
}

/* twin of nv2a_pb_metal.m rt_grow: a copy cannot rescale, so when the
 * larger size takes another host factor or pad, rt is written back first
 * and the whole texture seeded. */
static int rt_grow(RenderTarget *rt, uint32_t w, uint32_t h)
{
    static int said;
    RenderTarget nt;
    uint32_t hw, hh, pad;
    unsigned n;
    int keep;

    pad = nv2a_host_pad(w, h);
    n = nv2a_host_size(w + 2u * pad, h, nv2a_host_render_scale(), max_dim(), &hw, &hh);
    keep = rt->pad == pad && rt->hw == (rt->w + 2u * pad) * n && rt->hh == rt->h * n;
    if (!keep)
        rt_sync(rt, rt->pitch, NV2A_WB_GROW);
    memset(&nt, 0, sizeof nt);
    if (!rt_texture_new(&nt, hw, hh)) {
        nv2a_host_target_fail("render target", hw, hh, n);
        return 0;
    }
    if (!rt_seed(nt.tex, rt->addr, rt->pitch, w, h, pad, hw, hh))
        rt_clear_black(&nt);
    if (keep)   /* after the seed: the old image wins */
        rt_copy(rt, 0, 0, &nt, 0, 0, rt->hw, rt->hh);
    if (said++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target grown to %ux%u\n",
                rt->offset, rt->w, rt->h, w, h);
    fbo_delete(rt->fbo);
    tex_delete(rt->tex);
    rt->tex = nt.tex;
    rt->fbo = nt.fbo;
    rt->att = NULL;
    rt->w = w;
    rt->h = h;
    rt->hw = hw;
    rt->hh = hh;
    rt->pad = pad;
    rt->n = n;
    rt->squeeze = 0.0f;   /* grown, it holds a frame of its own (nv2a_rt_squeeze_src) */
    rt->dt = NULL;
    rt_own_reset(rt);
    s_grows++;
    return 1;
}

/* twin of nv2a_pb_metal.m zonly_surface: the colour side of a depth-only
 * pass, never in s_rt, its colour writes masked. */
#define ZONLY_MAX 2
static RenderTarget s_zonly[ZONLY_MAX];

static int is_zonly(const RenderTarget *rt)
{
    return rt >= s_zonly && rt < s_zonly + ZONLY_MAX;
}

static void zonly_free(RenderTarget *z)
{
    fbo_delete(z->fbo);
    tex_delete(z->tex);
    memset(z, 0, sizeof *z);
}

static RenderTarget *zonly_surface(uint32_t w, uint32_t h)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    unsigned n;
    RenderTarget *z = NULL;
    int i;

    if (!v->zeta_offset || !w || !h || w > 4096 || h > 4096)
        return NULL;
    /* The key is the scale the surface is made at, which nv2a_host_size
     * lowers past the texture limit: z->n holds that, never render.scale. */
    n = nv2a_host_scale_fit(nv2a_host_render_scale(), w + 2u * nv2a_host_pad(w, h), h,
                            max_dim());
    s_tick++;
    for (i = 0; i < ZONLY_MAX; i++) {
        RenderTarget *c = &s_zonly[i];
        if (c->tex && c->w == w && c->h == h && c->n == n) {
            z = c;
            break;
        }
        if (!z || !c->tex || (z->tex && c->last_use < z->last_use))
            z = c;
    }
    if (z->tex && (z->w != w || z->h != h || z->n != n))
        zonly_free(z);
    if (!z->tex) {
        static int said;
        uint32_t pad = nv2a_host_pad(w, h), hw, hh;
        unsigned zn = nv2a_host_size(w + 2u * pad, h, n, max_dim(), &hw, &hh);
        if (!rt_texture_new(z, hw, hh)) {
            nv2a_host_target_fail("depth-only surface", hw, hh, zn);
            return NULL;
        }
        z->pad = pad;
        z->n = zn;
        z->hw = hw;
        z->hh = hh;
        z->w = w;
        z->h = h;
        if (said++ < 4)
            fprintf(stderr, LOGP "depth-only pass: zeta 0x%08X drawn %ux%u with no colour"
                    " surface\n", v->zeta_offset, w, h);
    }
    z->fmt = g->format;
    z->last_use = s_tick;
    return z;
}

/* twin of nv2a_pb_metal.m surface */
static RenderTarget *surface(void)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t w = g->clip_x + g->clip_w, h = g->clip_y + g->clip_h;
    RenderTarget *free_rt = NULL, *lru = &s_rt[0];
    uint32_t hw, hh, pad;
    unsigned n;
    int i;

    if (!g->color_offset)
        return zonly_surface(w, h);
    if (!w || !h || w > 4096 || h > 4096 || w > max_dim() || h > max_dim())
        return NULL;
    s_tick++;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && rt->offset == g->color_offset && rt->w == w && rt->h == h) {
            if (rt_drop_if_stale(rt, "reuse"))
                break;
            rt->last_use = s_tick;
            rt->fmt = g->format;
            rt->copy = 0;
            return rt;
        }
    }
    /* The same surface under another clip extent: one target per surface,
     * as large as any clip it was drawn with (Metal's rule). */
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->tex || rt->offset != g->color_offset || rt->pitch != g->pitch)
            continue;
        if (rt_drop_if_stale(rt, "reuse"))
            break;
        if ((rt->w >= w && rt->h >= h)
                || rt_grow(rt, rt->w > w ? rt->w : w, rt->h > h ? rt->h : h)) {
            rt->last_use = s_tick;
            rt->fmt = g->format;
            rt->copy = 0;
            return rt;
        }
        break;
    }
    /* No two live targets share memory. */
    if (alias_check_on()) {
        uint32_t addr = nv2a_pb_dma_resolve(g->color_offset);
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            if (!rt->tex || !nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, addr, g->pitch * h))
                continue;
            if (rt_drop_if_stale(rt, "overlap"))
                continue;
            rt_sync(rt, rt->pitch, NV2A_WB_OVERLAP);
            if (s_retired++ < 20)
                fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target retired:"
                        " 0x%08X %ux%u overlaps it\n", rt->offset, rt->w, rt->h,
                        g->color_offset, w, h);
            rt_free(rt);
        }
    }
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->tex && !free_rt)
            free_rt = rt;
        if (rt->last_use < lru->last_use)
            lru = rt;
    }
    if (!free_rt) {
        free_rt = lru;
        if (!rt_drop_if_stale(free_rt, "evict")) {
            rt_sync(free_rt, free_rt->pitch, NV2A_WB_EVICT);
            if (free_rt->dirty && s_evict_lost++ < 20)
                fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target evicted for"
                        " 0x%08X with no write-back (pitch %u), its pixels lost\n",
                        free_rt->offset, free_rt->w, free_rt->h, g->color_offset,
                        free_rt->pitch);
            rt_free(free_rt);
        }
    }
    pad = nv2a_host_pad(w, h);
    n = nv2a_host_size(w + 2u * pad, h, nv2a_host_render_scale(), max_dim(), &hw, &hh);
    if (!rt_texture_new(free_rt, hw, hh)) {
        nv2a_host_target_fail("render target", hw, hh, n);
        return NULL;
    }
    free_rt->offset = g->color_offset;
    free_rt->addr = nv2a_pb_dma_resolve(g->color_offset);
    free_rt->w = w;
    free_rt->h = h;
    free_rt->hw = hw;
    free_rt->hh = hh;
    free_rt->pad = pad;
    free_rt->n = n;
    free_rt->pitch = g->pitch;
    free_rt->fmt = g->format;
    free_rt->last_use = s_tick;
    rt_own_reset(free_rt);
    if (!rt_seed(free_rt->tex, free_rt->addr, g->pitch, w, h, pad, hw, hh))
        rt_clear_black(free_rt);
    if (hw != w)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host)\n",
                g->color_offset, w, h, hw, hh);
    else
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target\n", g->color_offset, w, h);
    return free_rt;
}

/* twin of nv2a_pb_metal.m metal_on_clear: the clear rect, else the clip
 * (nv2a_clear_box), every channel; a box smaller than the target is the
 * scissor. A clear is no visibility sample in GL, so a query runs on. */
static void gles_on_clear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    RenderTarget *rt;
    uint32_t argb, b[4];
    GLfloat c[4];

    if (!(param & 0xF0) || !ready())
        return;
    rt = surface();
    if (!rt || !nv2a_clear_box(g, rt->w, rt->h, b))
        return;
    argb = nv2a_clear_argb(g);
    /* storage R holds guest B (D4) */
    c[0] = (GLfloat)(argb & 0xFF) / 255.0f;
    c[1] = (GLfloat)((argb >> 8) & 0xFF) / 255.0f;
    c[2] = (GLfloat)((argb >> 16) & 0xFF) / 255.0f;
    c[3] = (GLfloat)(argb >> 24) / 255.0f;
    s_clears++;
    nv2a_census_event(NV2A_EV_CLEAR);
    fbo_use(rt);
    st_cmask(0xFu);
    if (b[0] == 0 && b[1] == 0 && b[2] == rt->w && b[3] == rt->h) {
        /* A whole clear: the old pixels are not loaded (a tiler's saving;
         * a no-op elsewhere). Masked channels keep theirs. The hor+ pads
         * go with it, as Metal's load action. */
        static const GLenum att = GL_COLOR_ATTACHMENT0;
        rt->squeeze = 0.0f;   /* no squeezed frame left (nv2a_rt_squeeze_mark) */
        st_scissor(NULL);
        if (s_st.cmask == 0xFu) {
            glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &att);
            GLCK(GK_CLEAR, 1);
        }
    } else {
        /* As a 3D draw's clip: an edge at 0 or w reaches the pads. */
        uint32_t hb[4];
        nv2a_aspect_box(b, rt->w, rt->h, rt->pad, rt->n, NV2A_PLACE_CENTRE, 0, 0, hb);
        st_scissor(hb);
        s_partial_clears++;
    }
    glClearBufferfv(GL_COLOR, 0, c);
    GLCK(GK_CLEAR, 1);
}

/* twin of nv2a_pb_metal.m metal_on_zclear: the whole depth buffer, as
 * Metal's load action. */
static void gles_on_zclear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    RenderTarget *rt;
    DepthTarget *dt;
    int zc, sc;
    float z = nv2a_zclear_depth(g->format, v->zclear);
    GLint s = (GLint)(v->zclear & 0xFFu);

    if (!(param & 3u) || !ready())
        return;
    rt = surface();
    if (!rt)
        return;
    dt = depth_target(rt->w, rt->h);
    if (!dt)
        return;
    rt->dt = dt;
    zc = (param & 1u) || dt->fresh;
    sc = (param & 2u) || dt->fresh;
    if (!(param & 1u))
        z = 1.0f;
    if (!(param & 2u))
        s = 0;
    dt->fresh = 0;
    fbo_use(rt);
    st_scissor(NULL);
    st_depth_mask(1);
    st_stencil_wmask(0xFFu);
    if (zc && sc)
        glClearBufferfi(GL_DEPTH_STENCIL, 0, z, s);
    else if (zc)
        glClearBufferfv(GL_DEPTH, 0, &z);
    else
        glClearBufferiv(GL_STENCIL, 0, &s);
    GLCK(GK_CLEAR, 1);
    if (param & 1u)
        s_zclears++;
    nv2a_census_event(NV2A_EV_CLEAR);
}

/* ---- vertices ------------------------------------------------------------------- */

/* twin of nv2a_pb_metal.m fetch */
static int fetch(const struct nv2a_pb_draw *d, const VertexAttr *a, uint32_t index,
                 float out[4])
{
    const uint8_t *p;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (d->inline_data) {
        size_t at = (size_t)a->offset + (size_t)index * a->stride;
        uint32_t comp;
        if (at + nv2a_vtx_bytes(a->type, a->size, &comp) > d->inline_bytes)
            return 0;
        p = (const uint8_t *)d->inline_buf + at;
    } else {
        if (!a->offset)
            return 0;
        p = (const uint8_t *)xbox_GetMemoryOffset() + a->offset + (size_t)index * a->stride;
    }
    return nv2a_vtx_decode(a->type, a->size, p, out);
}

/* ---- blend ----------------------------------------------------------------------- */

static GLenum blend_eq(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return GL_FUNC_SUBTRACT;
    case 0x800B:
    case 0xF005: return GL_FUNC_REVERSE_SUBTRACT;
    case 0x8007: return GL_MIN;
    case 0x8008: return GL_MAX;
    default:     return GL_FUNC_ADD;
    }
}

static GLenum blend_factor(uint32_t gl, int alpha)
{
    /* As Metal's: one RGBA constant for _COLOR and _ALPHA, which
     * nv2a_blend_constant fills. */
    static const GLenum map[NV2A_BF_UNKNOWN + 1] = {
        GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
        GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA,
        GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE,
        GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR,
        GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR,
        GL_ONE,
    };
    uint32_t bf = nv2a_blend_from_gl(gl);
    return map[alpha ? nv2a_blend_for_alpha(bf) : bf];
}

/* twin of nv2a_pb_metal.m pipeline: the blend and the colour mask, which
 * Metal bakes into its pipelines, set on the context. `masked`: every
 * colour write off (s_zonly). */
static void blend_state(int masked)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t keep = masked ? 0xFFFFFFFFu : g->color_keep;   /* SET_COLOR_MASK, inverted */
    /* storage R G B A = guest B G R A (D4) */
    unsigned m = ((keep & 0x000000FFu) ? 0u : 1u) | ((keep & 0x0000FF00u) ? 0u : 2u)
               | ((keep & 0x00FF0000u) ? 0u : 4u) | ((keep & 0xFF000000u) ? 0u : 8u);
    st_cmask(m);
    st_enable(GL_BLEND, g->blend_enable ? 1 : 0, &s_st.blend);
    if (g->blend_enable) {
        GLenum f[4] = { blend_factor(g->blend_sfactor, 0), blend_factor(g->blend_dfactor, 0),
                        blend_factor(g->blend_sfactor, 1), blend_factor(g->blend_dfactor, 1) };
        GLenum eq = blend_eq(g->blend_equation);
        float bf[4], sw[4];
        if (memcmp(f, s_st.bf, sizeof f)) {
            glBlendFuncSeparate(f[0], f[1], f[2], f[3]);
            memcpy(s_st.bf, f, sizeof f);
            GLCK(GK_BLEND, 1);
        }
        if (eq != s_st.beq) {
            glBlendEquation(eq);
            s_st.beq = eq;
            GLCK(GK_BLEND, 1);
        }
        (void)nv2a_blend_constant(g->blend_enable, g->blend_sfactor, g->blend_dfactor,
                                  g->blend_color, bf, &(int){0});
        sw[0] = bf[2];
        sw[1] = bf[1];
        sw[2] = bf[0];
        sw[3] = bf[3];
        if (memcmp(sw, s_st.bcol, sizeof sw)) {
            glBlendColor(sw[0], sw[1], sw[2], sw[3]);
            memcpy(s_st.bcol, sw, sizeof sw);
            GLCK(GK_BLEND, 1);
        }
    }
}

/* ---- textures -------------------------------------------------------------------
 *
 * As Metal's: decoded to A8R8G8B8 by the shared decode (nv2a_tex_decode),
 * uploaded as they are (BGRA bytes, D4); keyed on offset, format, size,
 * pitch, palette and levels, rehashed once a flip, and a changed one gets a
 * new texture, so a draw already made keeps its texels. */
typedef struct nv2a_stage Stage;
static Stage s_stage[4];

#define TEX_MAX_TEXELS (2048u * 2048u)
#define TEX_CACHE 512
typedef struct {
    uint32_t offset, color, width, height, pitch, palette, levels;
    int      cube;
    uint32_t bytes;
    uint32_t gen;
    uint64_t used;
    int      sgn, biased;
    uint64_t hash;
    int      live;
    GLuint   tex;
} TexEntry;

static TexEntry s_tc[TEX_CACHE];
static uint16_t s_tc_hint[NV2A_TEX_CACHE_HINTS];
static uint64_t s_tc_clock;

/* twin of nv2a_pb_metal.m tex_cache_n */
static uint32_t tex_cache_n(void)
{
    static long n = -1;
    /* Metal's 256 on a phone too. P3 halved it for the phone's memory, and
     * BLiNX 1's snow stage (rd12) then thrashed: about 129 misses a flip,
     * each a decode and an upload, 5.3 flips/s against 15.4 at 256. */
    if (n < 0)
        n = nv2a_tex_cache_entries(recomp_env_int(RENV_TEX_CACHE, 256), TEX_CACHE);
    return (uint32_t)n;
}

/* twin of nv2a_pb_metal.m tex_cache_stale */
static void tex_cache_stale(uint32_t addr, uint32_t bytes)
{
    uint32_t n = tex_cache_n(), lo = addr & 0x07FFFFFFu, hi = lo + bytes, i;
    for (i = 0; i < n; i++) {
        TexEntry *c = &s_tc[i];
        uint32_t clo = c->offset & 0x07FFFFFFu;
        if (c->live && clo < hi && lo < clo + c->bytes)
            c->gen = nv2a_pb_gpu_state()->flips - 1u;
    }
}

static uint32_t *s_texels;
static size_t    s_texels_cap;
static GLuint    s_black, s_magenta, s_black_cube;

/* twin of nv2a_pb_metal.m solid_texture */
static GLuint solid_texture(uint32_t argb)
{
    GLuint t = tex_new(GL_TEXTURE_2D, 1, 1, 1);
    if (t) {
        st_unpack_row(0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &argb);
    }
    return t;
}

/* twin of nv2a_pb_metal.m solid_cube */
static GLuint solid_cube(uint32_t argb)
{
    GLuint t = tex_new(GL_TEXTURE_CUBE_MAP, 1, 1, 1);
    uint32_t f;
    if (t) {
        st_unpack_row(0);
        for (f = 0; f < 6; f++)
            glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, GL_RGBA,
                            GL_UNSIGNED_BYTE, &argb);
    }
    return t;
}

/* twin of nv2a_pb_metal.m build_stages */
static void build_stages(void)
{
    const uint32_t *regs = nv2a_pb_tex_regs();
    const uint8_t  *sets = nv2a_pb_tex_regs_set();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    static struct { uint32_t gen, prog, contig; int set, ok; } memo;
    uint32_t gen = nv2a_pb_tex_regs_gen(), contig = xbox_ContiguousAllocatedBytes();
    int n;

    if (memo.ok && memo.gen == gen && memo.prog == v->shader_prog
        && memo.set == v->shader_set && memo.contig == contig)
        return;
    memo.gen = gen;
    memo.prog = v->shader_prog;
    memo.set = v->shader_set;
    memo.contig = contig;
    memo.ok = 1;
    for (n = 0; n < 4; n++) {
        Stage *t = &s_stage[n];
        nv2a_stage_decode(n, &regs[(0x40u * n) / 4], &sets[(0x40u * n) / 4],
                          v->shader_set, v->shader_prog, nv2a_pb_dma_resolve,
                          NV2A_STAGE_P8_PALETTE | NV2A_STAGE_PITCH_LINEAR | NV2A_STAGE_MIPS, t);
        if (t->mode == 5)
            t->mode = 0;
    }
}

/* twin of nv2a_pb_metal.m stages_cube_rt */
static void stages_cube_rt(void)
{
    int n, i;
    for (n = 0; n < 4; n++) {
        Stage *t = &s_stage[n];
        t->cube_rt = 0;
        for (i = 0; t->cube && i < RT_MAX && !t->cube_rt; i++)
            t->cube_rt = s_rt[i].tex
                         && nv2a_stage_cube_over_rt(t, s_rt[i].addr, s_rt[i].pitch * s_rt[i].h)
                         && !rt_drop_if_stale(&s_rt[i], "cube");
    }
}

/* twin of nv2a_pb_metal.m tex_make: `levels` levels of A8R8G8B8 texels. */
static GLuint tex_make(uint32_t width, uint32_t height, uint32_t levels, const uint32_t *src)
{
    GLuint t;
    const uint8_t *p = (const uint8_t *)src;
    uint32_t l;
    if ((int)width > gles_host_caps()->max_tex || (int)height > gles_host_caps()->max_tex)
        return 0;
    t = tex_new(GL_TEXTURE_2D, width, height, levels);
    if (!t)
        return 0;
    st_unpack_row(0);
    for (l = 0; l < levels; l++) {
        uint32_t w = nv2a_tex_level_dim(width, l), h = nv2a_tex_level_dim(height, l);
        glTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA,
                        GL_UNSIGNED_BYTE, p);
        p += (size_t)w * h * 4u;
    }
    GLCK(GK_UPLOAD, levels);
    return t;
}

/* twin of nv2a_pb_metal.m tex_make_cube: six faces in the NV2A's order
 * (+X -X +Y -Y +Z -Z), GL's too. */
static GLuint tex_make_cube(uint32_t size, uint32_t levels, const uint32_t *src)
{
    GLuint t = tex_new(GL_TEXTURE_CUBE_MAP, size, size, levels);
    const uint8_t *p = (const uint8_t *)src;
    uint32_t f, l;
    if (!t)
        return 0;
    st_unpack_row(0);
    for (f = 0; f < 6; f++)
        for (l = 0; l < levels; l++) {
            uint32_t w = nv2a_tex_level_dim(size, l);
            glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, (GLint)l, 0, 0, (GLsizei)w,
                            (GLsizei)w, GL_RGBA, GL_UNSIGNED_BYTE, p);
            p += (size_t)w * w * 4u;
        }
    GLCK(GK_UPLOAD, 6 * levels);
    return t;
}

/* The signed channels and raw-YUV bit the next tex_bind uploads with
 * (Metal's s_tex_sgn), and what the last upload did with them. */
static int s_tex_sgn, s_up_biased;

/* twin of nv2a_pb_metal.m tex_decode_guest */
static int tex_decode_guest(const Stage *t, uint32_t faces)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    size_t n = nv2a_tex_texels(t->width, t->height, t->levels);
    const uint32_t *pal = NULL;
    uint32_t f, stride = faces > 1 ? nv2a_stage_face_stride(t) : 0;
    if (n * faces > s_texels_cap) {
        uint32_t *p = (uint32_t *)realloc(s_texels, n * faces * 4);
        if (!p)
            return 0;
        s_texels = p;
        s_texels_cap = n * faces;
    }
    if (t->color == NV2A_TEX_P8)
        pal = (const uint32_t *)(mem + t->palette);
    if (s_tex_sgn & NV2A_TEX_YUV_RAW) {
        nv2a_tex_decode_yuv_raw(mem + t->offset, t->color, t->width, t->height, t->pitch,
                                s_texels);
        nv2a_census_tex(t->color, (uint64_t)n * 4u);
        return 1;
    }
    for (f = 0; f < faces; f++)
        nv2a_tex_decode(mem + t->offset + f * stride, t->color, t->width, t->height, t->pitch,
                        t->levels, pal, pal ? t->pal_len : 0, s_texels + n * f);
    nv2a_census_tex(t->color, (uint64_t)n * faces * 4u);
    return 1;
}

/* The GL format of an ASTC footprint's side, 0 for none. */
static GLenum astc_format(uint32_t side)
{
    switch (side) {
    case 4:  return GL_COMPRESSED_RGBA_ASTC_4x4;
    case 5:  return GL_COMPRESSED_RGBA_ASTC_5x5;
    case 6:  return GL_COMPRESSED_RGBA_ASTC_6x6;
    case 8:  return GL_COMPRESSED_RGBA_ASTC_8x8;
    default: return 0;
    }
}

/* The stock transcode cache's entry for t (textures.stock), uploaded as its
 * ASTC blocks: no CPU decode, and a quarter of the RGBA8 bytes or less in
 * video memory and per sample. The guest's own levels, at most: a level-0
 * entry carries the file's whole chain, and the draw may bind fewer. 0 when
 * there is none, or it cannot go up (the guest texels then do). */
static GLuint tex_stock(const Stage *t, uint64_t hash)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    struct nv2a_tex_pack_entry *e;
    const uint8_t *p;
    GLenum fmt;
    GLuint tex;
    uint32_t l, levels;
    size_t bytes = 0;

    if (!gles_host_caps()->astc) {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "textures.stock: this GPU has no ASTC; the guest's textures"
                                 " are decoded as without it\n");
        return 0;
    }
    if (!(e = nv2a_stage_stock_find(mem, t, hash)))
        return 0;
    fmt = e->bc == XRTP_BC_ASTC ? astc_format(e->astc) : 0;
    if (!fmt || (int)e->width > gles_host_caps()->max_tex
            || (int)e->height > gles_host_caps()->max_tex
            || !(p = (const uint8_t *)nv2a_tex_pack_texels(e))) {
        s_stock_refused++;
        return 0;
    }
    /* find_stock passed over a shorter chain than the guest binds, so this
     * is the guest's own count; a longer one goes up cut to it. */
    levels = e->levels < t->levels ? e->levels : t->levels;
    if (!levels)
        levels = 1;
    tex = tex_new_fmt(GL_TEXTURE_2D, e->width, e->height, levels, fmt);
    if (tex) {
        for (l = 0; l < levels; l++) {
            uint32_t w = nv2a_tex_level_dim(e->width, l), h = nv2a_tex_level_dim(e->height, l);
            size_t n = (size_t)((w + e->astc - 1u) / e->astc) * ((h + e->astc - 1u) / e->astc)
                       * 16u;
            glCompressedTexSubImage2D(GL_TEXTURE_2D, (GLint)l, 0, 0, (GLsizei)w, (GLsizei)h, fmt,
                                      (GLsizei)n, p);
            p += n;
            bytes += n;
        }
        GLCK(GK_UPLOAD, levels);
        if (glGetError() != GL_NO_ERROR) {
            tex_delete(tex);
            tex = 0;
        }
    }
    nv2a_tex_pack_release(e);
    if (!tex) {
        s_stock_refused++;
        return 0;
    }
    s_stock_uploads++;
    s_stock_bytes += bytes;
    return tex;
}

/* twin of nv2a_pb_metal.m tex_upload_body: the guest's texels, or the stock
 * transcode cache's blocks (no HD pack on gles yet, P6). */
static GLuint tex_upload(const Stage *t, int cube, uint64_t hash)
{
    GLuint tex;
    uint32_t faces = cube ? 6u : 1u;
    s_up_biased = 0;
    /* Unsigned RGB only: the signed bias and raw YUV work on decoded
     * texels. */
    if (!cube && !s_tex_sgn && nv2a_tex_pack_stock_count() && (tex = tex_stock(t, hash))) {
        s_tex_uploads++;
        nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
        return tex;
    }
    if (!tex_decode_guest(t, faces))
        return 0;
    nv2a_tex_signed_bias(s_texels, nv2a_tex_texels(t->width, t->height, t->levels) * faces,
                         s_tex_sgn & 0xF);
    tex = cube ? tex_make_cube(t->width, t->levels, s_texels)
               : tex_make(t->width, t->height, t->levels, s_texels);
    if (!tex)
        return 0;
    s_up_biased = (s_tex_sgn & 0xF) != 0;
    s_tex_uploads++;
    nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
    return tex;
}

static TexEntry *s_tex_last;

/* twin of nv2a_pb_metal.m tex_bind_body */
static GLuint tex_bind_body(const Stage *t, int cube)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes = 0, i, n, slot;
    TexEntry *e = NULL, *victim = &s_tc[0];

    s_tex_last = NULL;
    if (t->valid && (uint64_t)t->width * t->height <= TEX_MAX_TEXELS)
        bytes = cube ? nv2a_stage_cube_extent(t)
                     : nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    /* A render target over the bytes about to be decoded is written back
     * first, unless the read restacks its rows (nv2a_rt_pitch_alias). */
    if (bytes) {
        uint32_t lo = t->offset & 0x07FFFFFFu, hi = lo + bytes;
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            uint32_t rlo = rt->addr & 0x07FFFFFFu;
            if (rt->tex && rt->dirty && rt->pitch && lo < rlo + rt->pitch * rt->h && rlo < hi) {
                if (rt_drop_if_stale(rt, "sync"))
                    continue;
                if (nv2a_rt_pitch_alias(t->color, t->pitch, t->height, rt->fmt, rt->pitch)) {
                    s_pitch_alias_binds++;
                    continue;
                }
                s_decode_syncs++;
                rt_sync(rt, rt->pitch, NV2A_WB_DECODE);
            }
        }
    }
    if (!bytes) {
        static uint8_t said[256];
        if ((uint64_t)t->width * t->height > TEX_MAX_TEXELS)
            return s_black;
        if (!said[t->color & 0xFF]) {
            said[t->color & 0xFF] = 1;
            fprintf(stderr, LOGP "texture format 0x%02X (%ux%u at 0x%08X) not decoded:"
                    " drawn magenta\n", t->color, t->width, t->height, t->offset);
        }
        return s_magenta;
    }
    n = tex_cache_n();
    slot = nv2a_tex_cache_slot(t->offset, t->color, t->width, t->height, t->pitch, t->palette,
                               t->levels, cube);
    if (s_tc_hint[slot]) {
        TexEntry *c = &s_tc[s_tc_hint[slot] - 1];
        if (c->live && c->offset == t->offset && c->color == t->color && c->width == t->width
                && c->height == t->height && c->pitch == t->pitch && c->palette == t->palette
                && c->levels == t->levels && c->cube == cube && c->sgn == s_tex_sgn)
            e = c;
    }
    for (i = 0; !e && i < n; i++) {
        TexEntry *c = &s_tc[i];
        if (c->live && c->offset == t->offset && c->color == t->color && c->width == t->width
                && c->height == t->height && c->pitch == t->pitch && c->palette == t->palette
                && c->levels == t->levels && c->cube == cube && c->sgn == s_tex_sgn) {
            e = c;
            break;
        }
        if (nv2a_tex_cache_older(c->live, c->used, victim->live, victim->used))
            victim = c;
    }
    if (e) {
        if (e->gen != g->flips) {
            uint64_t h = nv2a_stage_hash(mem, t, bytes);
            s_tex_rehash++;
            e->gen = g->flips;
            if (h != e->hash) {
                GLuint nt = tex_upload(t, cube, h);
                s_tex_changed++;
                if (!nt)
                    return s_black;
                e->hash = h;
                e->biased = s_up_biased;
                tex_delete(e->tex);
                e->tex = nt;
            }
        }
    } else {
        GLuint nt;
        uint64_t h = nv2a_stage_hash(mem, t, bytes);
        e = victim;
        tex_delete(e->tex);
        e->tex = 0;
        e->live = 0;
        nt = tex_upload(t, cube, h);
        if (!nt)
            return s_black;
        e->offset = t->offset;
        e->color = t->color;
        e->width = t->width;
        e->height = t->height;
        e->pitch = t->pitch;
        e->palette = t->palette;
        e->levels = t->levels;
        e->cube = cube;
        e->sgn = s_tex_sgn;
        e->biased = s_up_biased;
        e->bytes = bytes;
        e->gen = g->flips;
        e->hash = h;
        e->tex = nt;
        e->live = 1;
    }
    e->used = ++s_tc_clock;
    s_tc_hint[slot] = (uint16_t)(e - s_tc + 1);
    s_tex_last = e;
    return e->tex;
}

/* twin of nv2a_pb_metal.m tex_bind: a cube stage's fallbacks are the
 * black cube. *cube_out: the texture is a cube map. */
static GLuint tex_bind(const Stage *t, int cube)
{
    GLuint tex = tex_bind_body(t, cube);
    if (cube && (!s_tex_last || s_tex_last->tex != tex))
        return s_black_cube;
    return tex;
}

/* ---- samplers -------------------------------------------------------------------- */

#define SMP_MAX 256
static struct { uint64_t key; uint32_t border; GLuint s; } s_smp[SMP_MAX];
static int s_smp_n;

static GLenum address_mode(uint32_t m, int border)
{
    switch (m) {
    case 1:  return GL_REPEAT;
    case 2:  return GL_MIRRORED_REPEAT;
    case NV2A_ADDR_BORDER:
        return border ? GL_CLAMP_TO_BORDER_EXT : GL_CLAMP_TO_EDGE;
    default: return GL_CLAMP_TO_EDGE;
    }
}

/* twin of nv2a_pb_metal.m sampler: GLES takes any border colour (ES 3.2,
 * EXT or OES_texture_border_clamp), given in storage order (D4); without
 * the extension a border clamps to the edge. The LOD bias is the
 * shader's (PsConsts.tex_bias). */
static GLuint sampler(const Stage *t, int bump_source)
{
    uint32_t u = t->addr_u & 0xF, v = t->addr_v & 0xF;
    int mn, mg, mip, guest_mip, i, border;
    unsigned an;
    uint64_t key;
    struct nv2a_stage_lod lod;
    GLuint s;

    border = gles_host_caps()->border_clamp && (u == NV2A_ADDR_BORDER || v == NV2A_ADDR_BORDER);
    mn = nv2a_tex_filter_linear(t->filter, 0);
    mg = nv2a_tex_filter_linear(t->filter, 1);
    guest_mip = t->levels > 1 ? nv2a_tex_filter_mip(t->filter) : 0;
    lod = nv2a_stage_lod(guest_mip, t->lod_min, t->lod_max, 1, t->levels, 0, 0.0f);
    mip = lod.mip;
    /* render.aniso, on the D3D11 sampler's rule (nv2a_stage_aniso) and key
     * bit, where the driver has EXT_texture_filter_anisotropic; capped at
     * its maximum. */
    an = gles_host_caps()->aniso ? nv2a_stage_aniso(t, guest_mip, mn, bump_source) : 0u;
    if (an && (float)an > gles_host_caps()->max_aniso)
        an = (unsigned)gles_host_caps()->max_aniso;
    if (an < 2)
        an = 0;
    key = u | v << 4 | (uint64_t)mn << 8 | (uint64_t)mg << 9 | (uint64_t)mip << 10
        | (uint64_t)an << 35 | lod.key | (uint64_t)border << 40;
    if (guest_mip)
        key |= (uint64_t)t->lod_min << 25 | (uint64_t)t->lod_max << 29;
    for (i = 0; i < s_smp_n; i++)
        if (s_smp[i].key == key && (!border || s_smp[i].border == t->border))
            return s_smp[i].s;
    glGenSamplers(1, &s);
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER,
                        mip == 2 ? (mn ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
                        : mip == 1 ? (mn ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST)
                        : (mn ? GL_LINEAR : GL_NEAREST));
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, mg ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, (GLint)address_mode(u, border));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, (GLint)address_mode(v, border));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, lod.min);
    glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, lod.max);
    if (an) {
        /* D3D11_FILTER_ANISOTROPIC filters min, mag and mip linearly, as
         * Metal's sampler sets too. */
        glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY_EXT, (GLfloat)an);
        GLCK(GK_SMP, 3);
    }
    if (border) {
        uint32_t c = t->border;
        GLfloat bc[4] = { (GLfloat)(c & 0xFF) / 255.0f, (GLfloat)((c >> 8) & 0xFF) / 255.0f,
                          (GLfloat)((c >> 16) & 0xFF) / 255.0f, (GLfloat)(c >> 24) / 255.0f };
        glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR_EXT, bc);
    }
    GLCK(GK_SMP, 8);
    if (s_smp_n < SMP_MAX) {
        i = s_smp_n++;
    } else {
        static unsigned next;
        i = (int)(next++ % SMP_MAX);
        for (int k = 0; k < 4; k++)
            if (s_st.smp[k] == s_smp[i].s)
                s_st.smp[k] = 0xFFFFFFFFu;
        glDeleteSamplers(1, &s_smp[i].s);
    }
    s_smp[i].key = key;
    s_smp[i].border = border ? t->border : 0;
    s_smp[i].s = s;
    return s;
}

/* ---- shaders: vertex programs and register combiners -----------------------------
 *
 * As Metal's: a program parsed from its start slot and emitted as GLSL ES
 * (d3d8_vsh_generate_glsl), keyed by nv2a_vsh_program_hash; the combiners
 * from their key (nv2a_ps_key_build) as GLSL ES, keyed by the state's bytes
 * and the alpha-test flag. GLSL links a vertex and a fragment text into a
 * program: a third cache, by the pair. A text that fails is logged with
 * itself, counted and remembered as bad.
 *
 * The program-binary cache (P4 5.3, RECOMP_GLES_CACHE): on Mali a shader's
 * compile was ~24 ms and a link up to 130 ms, 6.5 s at the attract demo's
 * start on every launch (worst flip 2.5 s, p4-prof0). A linked program's
 * binary is kept through shader_cache, keyed by the driver's compiler id
 * and both texts, and handed to glProgramBinary at the next launch. A text
 * that compiled on this driver gets a marker entry; such a text is only
 * given its source (glCreateShader, glShaderSource) and compiled when a
 * program needs linking after all (no binary, or the driver refused it).
 * A text with no marker compiles at once, as before, so a bad text still
 * takes its fallback at the same point. */
#define SHS_MAX 4096
/* desc: the text's settings-independent identity for the warm list
 * (gles-warmup D3), NULL when it has none. */
static struct { GLuint sh; char *src; int pending; char *desc; } s_shs[SHS_MAX];
static int          s_shs_n;
static shader_cache s_pbc;           /* dir "" = off */
static char         s_pbc_id[256];
static int          s_pbc_tried;
static unsigned     s_pbc_hits, s_pbc_misses, s_pbc_refused;

int xbox_path_shader_cache(char *out, size_t n);

/* As nv2a_pb_d3d11.c shader_cache_setup: at the first shader, once the HDD
 * root is known. */
static int pbc_on(void)
{
    const char *e;
    shader_cache_env_kind kind;
    char dir[1024];
    if (s_pbc_tried)
        return s_pbc.dir[0] != 0;
    s_pbc_tried = 1;
    e = recomp_env(RENV_GLES_CACHE);
    kind = shader_cache_env(e);
    if (kind == SHADER_CACHE_ENV_OFF || kind == SHADER_CACHE_ENV_RELATIVE) {
        fprintf(stderr, LOGP "program cache: off (RECOMP_GLES_CACHE=%s%s)\n", e,
                kind == SHADER_CACHE_ENV_RELATIVE ? " is not an absolute directory" : "");
        return 0;
    }
    if (!gles_host_compiler_id(s_pbc_id, sizeof s_pbc_id) || !s_pbc_id[0]) {
        fprintf(stderr, LOGP "program cache: off (no compiler identity)\n");
        return 0;
    }
    if (kind == SHADER_CACHE_ENV_DIR) {
        snprintf(dir, sizeof dir, "%s", e);
    } else if (xbox_path_shader_cache(dir, sizeof dir - 8)) {
        strcat(dir, "/gles");
    } else {
        s_pbc_tried = 0;   /* no HDD root yet: ask again at the next shader */
        return 0;
    }
    if (shader_cache_init(&s_pbc, dir)) {
        unsigned pruned = shader_cache_prune(&s_pbc, SHADER_CACHE_DEFAULT_CAP);
        fprintf(stderr, LOGP "program cache: %s (%u old files removed)\n", s_pbc.dir, pruned);
    } else {
        fprintf(stderr, LOGP "program cache: off (cannot make or write %s)\n", dir);
    }
    return s_pbc.dir[0] != 0;
}

static shader_cache_key pbc_key(const char *target, const char *src, size_t len)
{
    shader_cache_key k;
    memset(&k, 0, sizeof k);
    k.compiler = s_pbc_id;
    k.target = target;
    k.entry = "";
    k.src = src;
    k.src_len = len;
    return k;
}

static const char *sh_target(GLenum type)
{
    return type == GL_VERTEX_SHADER ? "gles-vs-ok" : "gles-fs-ok";
}

/* The record of shader sh, or NULL (a name from before the table filled). */
static int sh_find(GLuint sh)
{
    int i;
    for (i = s_shs_n - 1; i >= 0; i--)
        if (s_shs[i].sh == sh)
            return i;
    return -1;
}

static void sh_note(GLuint sh, const char *src, int pending, const char *desc)
{
    size_t n = strlen(src) + 1;
    char *c;
    if (s_shs_n == SHS_MAX || !(c = (char *)malloc(n)))
        return;
    memcpy(c, src, n);
    s_shs[s_shs_n].sh = sh;
    s_shs[s_shs_n].src = c;
    s_shs[s_shs_n].desc = desc ? strdup(desc) : NULL;
    s_shs[s_shs_n++].pending = pending;
}

static void sh_forget_all(void)
{
    int i;
    for (i = 0; i < s_shs_n; i++) {
        free(s_shs[i].src);
        free(s_shs[i].desc);
    }
    s_shs_n = 0;
}

static void compile_failed(GLuint sh, const char *src, const char *what)
{
    static int said;
    char log[2048];
    log[0] = 0;
    glGetShaderInfoLog(sh, sizeof log, NULL, log);
    s_compile_errors++;
    if (said++ < 8)
        fprintf(stderr, LOGP "%s: compile failed:\n%s\n---- text ----\n%s\n", what, log, src);
    else
        fprintf(stderr, LOGP "%s: compile failed: %s\n", what, log);
}

/* A deferred shader compiled now, for a link the cache could not spare. */
static int sh_compile_now(GLuint sh)
{
    int i = sh_find(sh);
    double t0;
    GLint ok = 0;
    if (i < 0 || !s_shs[i].pending)
        return 1;
    t0 = gles_host_now_ms();
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    GLCK(GK_COMPILE, 2);
    s_comp_flip += gles_host_now_ms() - t0;
    s_shs[i].pending = 0;
    if (!ok)
        compile_failed(sh, s_shs[i].src, "a cached text");
    return ok != 0;
}

static int warm_on(void);

/* RECOMP_DEBUG=gles_salt=<word>: a comment line after #version in every
 * text, so neither the program cache nor the driver's own cache (Android's
 * EGL blob cache, keyed by text) has it: a first-time compile at will, to
 * measure the warm-up on a device that has compiled the stock texts. The
 * line goes in once (a counting variant of a salted text keeps its one).
 * NULL when off or already salted; else the salted copy, malloc'd. */
static char *salted(const char *src)
{
    static int read;
    static const char *salt;
    const char *nl;
    char *t;
    size_t n;
    if (!read) {
        read = 1;
        salt = recomp_env(RENV_GLES_SALT);
        if (salt && (!*salt || strchr(salt, '\n')))
            salt = NULL;
        if (salt)
            fprintf(stderr, LOGP "gles_salt=%s: every shader text salted (no cache has it)\n",
                    salt);
    }
    if (!salt || strstr(src, "// xbr-salt ") || !(nl = strchr(src, '\n')))
        return NULL;
    n = strlen(src) + strlen(salt) + 16;
    if (!(t = (char *)malloc(n)))
        return NULL;
    snprintf(t, n, "%.*s// xbr-salt %s\n%s", (int)(nl - src + 1), src, salt, nl + 1);
    return t;
}

static GLuint compile_sh_body(GLenum type, const char *src, const char *what, const char *desc);

static GLuint compile_sh(GLenum type, const char *src, const char *what, const char *desc)
{
    char *own = salted(src);
    GLuint sh = compile_sh_body(type, own ? own : src, what, desc);
    free(own);
    return sh;
}

static GLuint compile_sh_body(GLenum type, const char *src, const char *what, const char *desc)
{
    double t0 = gles_host_now_ms();
    GLuint sh = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(sh, 1, &src, NULL);
    GLCK(GK_COMPILE, 2);
    if (!warm_on())
        desc = NULL;
    /* A text the warm-up's worker compiled here is deferred as a marked
     * one: a program from the worker needs no compile of its own. */
    if (desc && gles_warm_text_ok(src)) {
        sh_note(sh, src, 1, desc);
        s_comp_flip += gles_host_now_ms() - t0;
        return sh;
    }
    if (pbc_on()) {
        shader_cache_key k = pbc_key(sh_target(type), src, strlen(src));
        size_t len = 0;
        void *mark = shader_cache_load(&s_pbc, &k, &len);
        if (mark) {
            free(mark);
            sh_note(sh, src, 1, desc);
            s_comp_flip += gles_host_now_ms() - t0;
            return sh;
        }
    }
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    GLCK(GK_COMPILE, 2);
    s_comp_flip += gles_host_now_ms() - t0;
    if (ok) {
        sh_note(sh, src, 0, desc);
        if (s_pbc.dir[0]) {
            shader_cache_key k = pbc_key(sh_target(type), src, strlen(src));
            shader_cache_store(&s_pbc, &k, "1", 1);
        }
    }
    if (!ok) {
        compile_failed(sh, src, what);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

/* A warm-list identity (gles-warmup D3): tag, then 8 lower-case hex
 * digits a word. Malloc'd; NULL when out of memory. */
static char *desc_words(const char *tag, const uint32_t *w, size_t n)
{
    size_t t = strlen(tag), i;
    char *d = (char *)malloc(t + n * 8 + 1);
    if (!d)
        return NULL;
    memcpy(d, tag, t);
    for (i = 0; i < n; i++)
        snprintf(d + t + i * 8, 9, "%08x", (unsigned)w[i]);
    d[t + n * 8] = 0;
    return d;
}

#define VS_MAX 512
typedef struct {
    uint32_t hash;
    uint16_t inputs;
    int      used, bad;
    struct nv2a_aspect_gate hp;   /* hor+: is this program 2D */
    GLuint   sh;
} VsEntry;
static VsEntry s_vs[VS_MAX];

/* twin of nv2a_pb_metal.m vs_cache */
static VsEntry *vs_cache(void)
{
    static NV2AVshProgram parsed;
    static char glsl[65536];
    static struct { int valid; uint32_t dwords, start; unsigned gen; VsEntry *e; } memo;
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t hash, slots = 0;
    VsEntry *e = NULL;
    char what[32];
    int i;

    if (memo.valid && memo.dwords == v->prog_dwords && memo.start == v->start
            && memo.gen == s_ctx_gen)
        return memo.e;
    hash = nv2a_vsh_program_hash(v, &slots);
    if (!hash)
        hash = 1;
    for (i = 0; i < VS_MAX; i++)
        if (s_vs[i].used && s_vs[i].hash == hash) {
            e = &s_vs[i];
            break;
        }
    if (!e) {
        for (i = 0; i < VS_MAX && s_vs[i].used; i++)
            ;
        if (i == VS_MAX)
            return NULL;
        e = &s_vs[i];
        e->used = 1;
        e->hash = hash;
        e->bad = 1;
        e->sh = 0;
        e->hp.two_d = -1;
        e->hp.n = 0;
        d3d8_vsh_parse(&v->prog[v->start][0], NV2A_VSH_SLOTS - (int)v->start, &parsed);
        snprintf(what, sizeof what, "program %08X", hash);
        if (d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE | D3D8_GLSL_VIN_SWZ
                                   | (s_clip01 ? D3D8_GLSL_CLIP01 : 0u),
                                   glsl, (int)sizeof glsl) <= 0) {
            s_compile_errors++;
            fprintf(stderr, LOGP "%s: no GLSL\n", what);
        } else {
            /* Its identity: the microcode up to FINAL, what parse reads. */
            char *desc = warm_on() ? desc_words("v", &v->prog[v->start][0], (size_t)slots * 4u)
                                   : NULL;
            e->sh = compile_sh(GL_VERTEX_SHADER, glsl, what, desc);
            free(desc);
        }
        if (e->sh) {
            e->inputs = parsed.inputs_read;
            e->bad = 0;
            s_vs_compiled++;
        }
    }
    memo.valid = 1;
    memo.dwords = v->prog_dwords;
    memo.start = v->start;
    memo.gen = s_ctx_gen;
    memo.e = e->bad ? NULL : e;
    return memo.e;
}

#define FS_MAX 512
typedef struct {
    uint32_t          hash;
    unsigned          flags;
    int               bad;
    NV2ACombinerState st;
    GLuint            sh;
} FsEntry;
static FsEntry *s_fs;
static int      s_fs_n;

static uint32_t fnv(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t h = 0x811c9dc5u;
    while (n--) {
        h ^= *b++;
        h *= 0x01000193u;
    }
    return h;
}

/* What fs_select picked: the combiners' text (cube maps, signed and YUV
 * stages bind for it only), and its W variant. */
static int      s_fs_comb, s_fs_w;
static unsigned s_fs_sraw, s_fs_ycvt;
static uint32_t s_census_key[NV2A_PS_KEY_WORDS];
static int      s_census_rc;

/* The basic text: with its kills only for a batch that can kill (a
 * CLIPPLANE stage 0, the alpha test), so the rest keep early depth (D7). */
/* occ_grid's alpha_lo for this batch (nv2a_occ_grid_alpha_lo, 0 none):
 * the combiners' key takes it, and fs_basic its variant. */
static unsigned s_fs_alo_n;

/* fs_basic's kill text's alpha_lo variant (d3d8_alo_basic_glsl); 0 when it
 * cannot be built (the stock one draws). */
static GLuint fs_basic_alo(int snap, unsigned n)
{
    static char text[sizeof s_fs_snapk_src + 4096];
    if (n >= 16)
        return 0;
    if (!s_fs_alo[snap][n]) {
        char what[40];
        GLuint sh = 0;
        snprintf(what, sizeof what, "fs_basic%s_kill_alo%u", snap ? "_snap" : "", n);
        if (d3d8_alo_basic_glsl(snap ? s_fs_snapk_src : s_fs_kill_src, n, text,
                                (int)sizeof text) > 0)
            sh = compile_sh(GL_FRAGMENT_SHADER, text, what, NULL);
        s_fs_alo[snap][n] = sh ? sh : 0xFFFFFFFFu;
    }
    return s_fs_alo[snap][n] != 0xFFFFFFFFu ? s_fs_alo[snap][n] : 0;
}

static GLuint fs_basic(const GlPsConsts *pc)
{
    int kill = pc->b.clip_mode[0] || pc->b.alpha_test_enable;
    GLuint lo;
    if (kill && s_fs_alo_n && pc->b.alpha_test_enable
            && (lo = fs_basic_alo(nv2a_snap_2d_on(nv2a_host_render_scale()), s_fs_alo_n)) != 0)
        return lo;
    if (nv2a_snap_2d_on(nv2a_host_render_scale())) {
        if (!s_fs_snap[kill]) {
            GLuint sh = compile_sh(GL_FRAGMENT_SHADER, kill ? s_fs_snapk_src : s_fs_snap_src,
                                   kill ? "fs_basic_snap_kill" : "fs_basic_snap",
                                   kill ? "b1" : "b0");
            s_fs_snap[kill] = sh ? sh : 0xFFFFFFFFu;
        }
        if (s_fs_snap[kill] != 0xFFFFFFFFu)
            return s_fs_snap[kill];
    }
    return kill ? s_fs_kill : s_fs_basic;
}

static int is_basic(GLuint sh)
{
    int i, j;
    if (sh == s_fs_basic || sh == s_fs_kill || sh == s_fs_snap[0] || sh == s_fs_snap[1])
        return 1;
    for (i = 0; i < 2; i++)
        for (j = 2; j < 16; j++)
            if (sh && sh == s_fs_alo[i][j])
                return 1;
    return 0;
}

/* ---- occ_grid (nv2a_backend_common.h), twin of metal_on_draw's ----
 *
 * Above 1x every batch on a target scaled by a whole factor is placed with
 * guest pixel centres on host pixel centres, and a visibility test's
 * bounding draw keeps only those pixels (the grid text, its fit baked in):
 * a boolean query then answers 1x's question, and a counting one counts
 * 1x's samples. */
static GLuint grid_fs(const struct nv2a_occ_grid *g);

/* On (RECOMP_DEBUG=occ_grid) and a grid text built, which the first batch
 * tries (2x's; the others differ only in their constants): without it
 * nothing is moved or counted on the grid. */
static int occ_grid_on(void)
{
    static int on = -1, built = -1;
    if (on < 0)
        on = nv2a_occ_grid_pick(recomp_env(RENV_OCC_GRID));
    if (on && built < 0) {
        struct nv2a_occ_grid probe = { 2, 1, 1, 0.5f, 0.5f };
        built = grid_fs(&probe) != 0;
        nv2a_occ_grid_built(built);
    }
    return on && built;
}

static uint64_t s_grid_draws, s_grid_whole;

/* The grid text for the fit g, built on first use; 0 when it cannot be. */
static GLuint grid_fs(const struct nv2a_occ_grid *g)
{
    char text[512];
    int i;
    GLuint sh;
    for (i = 0; i < s_grid_sh_n; i++)
        if (s_grid_sh[i].n == g->n && s_grid_sh[i].kx == g->kx && s_grid_sh[i].ky == g->ky)
            return s_grid_sh[i].sh != 0xFFFFFFFFu ? s_grid_sh[i].sh : 0;
    if (s_grid_sh_n == GRID_SH_MAX)
        return 0;
    snprintf(text, sizeof text,
             "%s"
             "void main() {\n"
             "    uvec2 k = uvec2(gl_FragCoord.xy) %% uvec2(%uu);\n"
             "    if (k.x != %uu || k.y != %uu) discard;\n"
             "    o_c = vec4(0.0);\n"
             "}\n", NV2A_GLSL_FS_OCC_GRID_HEAD, g->n, g->kx, g->ky);
    sh = compile_sh(GL_FRAGMENT_SHADER, text, "fs_occ_grid", NULL);
    s_grid_sh[s_grid_sh_n].n = g->n;
    s_grid_sh[s_grid_sh_n].kx = g->kx;
    s_grid_sh[s_grid_sh_n].ky = g->ky;
    s_grid_sh[s_grid_sh_n].sh = sh ? sh : 0xFFFFFFFFu;
    s_grid_sh_n++;
    return sh;
}

static GLuint fs_select_body(const struct nv2a_pb_vsh *v, int w, const GlPsConsts *pc);

/* twin of nv2a_pb_metal.m fs_select */
static GLuint fs_select(const struct nv2a_pb_vsh *v, int w, const GlPsConsts *pc)
{
    GLuint sh = fs_select_body(v, w, pc);
    s_fs_comb = !is_basic(sh);
    s_fs_w = w && s_fs_comb;
    return sh;
}

/* twin of nv2a_pb_metal.m fs_select_body */
static GLuint fs_select_body(const struct nv2a_pb_vsh *v, int w, const GlPsConsts *pc)
{
    static char glsl[65536];
    /* The last keys and what they picked, newest first: a flip alternates
     * among a few combiner setups, and each miss rebuilt the combiner state
     * and hashed its 1.5 KB a byte at a time (p4d: rd12's draws switch keys
     * about 400 times a flip). */
    enum { MEMO_N = 8 };
    static struct {
        int valid;
        uint32_t r[NV2A_PS_KEY_WORDS];
        unsigned flags, gen;
        int bad;
        GLuint sh;
    } memos[MEMO_N], memo;
    NV2ACombinerState st;
    uint32_t key[NV2A_PS_KEY_WORDS], hash;
    struct nv2a_ps_key_var var;
    unsigned flags = v->atest_enable ? D3D8_GLSL_ALPHA_TEST : 0u;
    FsEntry *e = NULL;
    char what[32];
    int n;

    s_census_rc = 0;
    if (!(v->rc_set && (v->rc_ctl & 0xFF)))
        return fs_basic(pc);
    memset(&var, 0, sizeof var);
    var.w = w;
    var.yraw = (nv2a_ps_yuv_key(s_stage, v->control0) & ~s_fs_ycvt) != 0;
    var.sraw = s_fs_sraw;
    var.alo = s_fs_alo_n;
    nv2a_ps_key_build(key, v, s_stage, &var);
    if (nv2a_census_on) {
        memcpy(s_census_key, key, sizeof key);
        s_census_rc = 1;
    }
    for (n = 0; n < MEMO_N; n++)
        if (memos[n].valid && memos[n].flags == flags && memos[n].gen == s_ctx_gen
                && (!n || !memos[n].bad) && !memcmp(memos[n].r, key, sizeof key)) {
            if (n) {
                memo = memos[n];
                memmove(&memos[1], &memos[0], (size_t)n * sizeof memos[0]);
                memos[0] = memo;
            }
            return memos[0].sh;
        }
    nv2a_ps_key_state(key, &st);
    hash = fnv(&st, sizeof st) ^ flags;
    if (!s_fs && !(s_fs = (FsEntry *)calloc(FS_MAX, sizeof *s_fs)))
        return fs_basic(pc);
    for (n = 0; n < s_fs_n; n++)
        if (s_fs[n].hash == hash && s_fs[n].flags == flags
                && !memcmp(&s_fs[n].st, &st, sizeof st)) {
            e = &s_fs[n];
            break;
        }
    if (!e) {
        if (s_fs_n == FS_MAX)
            return fs_basic(pc);
        e = &s_fs[s_fs_n++];
        e->hash = hash;
        e->flags = flags;
        e->st = st;
        e->bad = 1;
        e->sh = 0;
        if (st.csc)
            nv2a_csc_note("gles", v->control0,
                          nv2a_ps_yuv_key(s_stage, v->control0) & ~s_fs_ycvt, v->rc_fcw0,
                          v->rc_fcw1);
        snprintf(what, sizeof what, "combiners %08X", hash);
        if (d3d8_combiners_generate_glsl(&st, flags, glsl, (int)sizeof glsl) <= 0) {
            s_compile_errors++;
            fprintf(stderr, LOGP "%s: no GLSL\n", what);
        } else {
            /* Its identity: the flags and the key without the settings'
             * bits, which the warm-up sets again from the settings it
             * compiles for. */
            char *desc = NULL;
            if (warm_on()) {
                uint32_t w[1 + NV2A_PS_KEY_WORDS];
                w[0] = flags;
                memcpy(w + 1, key, sizeof key);
                w[1 + 36] &= ~NV2A_PS_KEY_SETTINGS;
                desc = desc_words("c", w, 1 + NV2A_PS_KEY_WORDS);
            }
            e->sh = compile_sh(GL_FRAGMENT_SHADER, glsl, what, desc);
            free(desc);
        }
        if (e->sh) {
            e->bad = 0;
            s_fs_compiled++;
        }
    }
    memcpy(memo.r, key, sizeof key);
    memo.flags = flags;
    memo.gen = s_ctx_gen;
    memo.valid = 1;
    /* A bad text falls back to the basic one, as Metal's; the memo keeps
     * it, so the kill choice is the first batch's. */
    memo.sh = e->bad ? fs_basic(pc) : e->sh;
    memo.bad = e->bad;   /* its basic pick holds only while the key does */
    memmove(&memos[1], &memos[0], (MEMO_N - 1) * sizeof memos[0]);
    memos[0] = memo;
    return memo.sh;
}

/* The linked programs, by their two shaders. */
#define PROG_MAX 2048
static struct { GLuint vs, fs, prog; } s_prog[PROG_MAX];
static int s_prog_n, s_prog_last;

/* The two texts of a program, as one cache key's source: NULL if either
 * shader has no record. */
static char *prog_key_src(GLuint vs, GLuint fs, size_t *len)
{
    int a = sh_find(vs), b = sh_find(fs);
    size_t la, lb;
    char *k;
    if (a < 0 || b < 0)
        return NULL;
    la = strlen(s_shs[a].src);
    lb = strlen(s_shs[b].src);
    if (!(k = (char *)malloc(la + lb + 2)))
        return NULL;
    memcpy(k, s_shs[a].src, la);
    k[la] = 0;   /* no text holds a NUL: the split is unambiguous */
    memcpy(k + la + 1, s_shs[b].src, lb + 1);
    *len = la + lb + 1;
    return k;
}

/* A cached binary for the pair, loaded into a new program; 0 if none or
 * the driver refused it (a new driver, a damaged entry). No counters: the
 * warm-up's worker loads through it too, with its own cache handle. */
static GLuint prog_load(shader_cache *c, const char *ksrc, size_t klen, int *refused)
{
    shader_cache_key k = pbc_key("gles-program", ksrc, klen);
    size_t len = 0;
    uint8_t *blob = (uint8_t *)shader_cache_load(c, &k, &len);
    GLuint p;
    GLint ok = 0;
    uint32_t fmt;
    *refused = 0;
    if (!blob)
        return 0;
    if (len <= 4) {
        free(blob);
        return 0;
    }
    memcpy(&fmt, blob, 4);
    p = glCreateProgram();
    glProgramBinary(p, (GLenum)fmt, blob + 4, (GLsizei)(len - 4));
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    free(blob);
    gl_errors_clear();   /* a refused binary may leave an error */
    if (!ok) {
        glDeleteProgram(p);
        *refused = 1;
        return 0;
    }
    return p;
}

static GLuint prog_from_cache(const char *ksrc, size_t klen)
{
    int refused;
    GLuint p = prog_load(&s_pbc, ksrc, klen, &refused);
    GLCK(GK_COMPILE, 3);
    if (refused)
        s_pbc_refused++;
    return p;
}

static void prog_store(shader_cache *c, GLuint p, const char *ksrc, size_t klen)
{
    shader_cache_key k = pbc_key("gles-program", ksrc, klen);
    GLint n = 0;
    GLenum fmt = 0;
    uint8_t *blob;
    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &n);
    if (n <= 0 || !(blob = (uint8_t *)malloc((size_t)n + 4)))
        return;
    glGetProgramBinary(p, n, &n, &fmt, blob + 4);
    if (n > 0) {
        uint32_t f = (uint32_t)fmt;
        memcpy(blob, &f, 4);
        shader_cache_store(c, &k, blob, (size_t)n + 4);
    }
    free(blob);
}

static void prog_to_cache(GLuint p, const char *ksrc, size_t klen)
{
    prog_store(&s_pbc, p, ksrc, klen);
    GLCK(GK_COMPILE, 2);
}

static unsigned s_warm_hits;
static double   s_warm_wait;
static void warm_record(GLuint vs, GLuint fs);

static GLuint program(GLuint vs, GLuint fs)
{
    double t0;
    GLuint p = 0;
    GLint ok = 0;
    int i, k;
    char *ksrc = NULL;
    size_t klen = 0;

    if (s_prog_last < s_prog_n && s_prog[s_prog_last].vs == vs && s_prog[s_prog_last].fs == fs)
        return s_prog[s_prog_last].prog;
    for (i = 0; i < s_prog_n; i++)
        if (s_prog[i].vs == vs && s_prog[i].fs == fs) {
            s_prog_last = i;
            return s_prog[i].prog;
        }
    if (s_prog_n == PROG_MAX)
        return 0;
    t0 = gles_host_now_ms();
    if (s_pbc.dir[0] || warm_on())
        ksrc = prog_key_src(vs, fs, &klen);
    /* The warm-up's program for these two texts: made already (or being
     * made, then waited for), the same program a link here would make. */
    if (ksrc && warm_on()) {
        unsigned wp = 0;
        void *wf = NULL;
        double wms = 0.0;
        int took = gles_warm_take(ksrc, ksrc + strlen(ksrc) + 1, &wp, &wf, &wms);
        if (took == GLES_WARM_STUCK && !s_gpu_stuck) {
            /* Linked here as before; the worker's context goes with this one
             * at the next flip (loss_rebuild joins the worker). */
            fprintf(stderr, LOGP "warm-up: a compile did not end in %d s: a new context at"
                    " the next flip\n", FENCE_WAIT_TRIES);
            s_gpu_stuck = 1;
        }
        if (took == GLES_WARM_READY) {
            if (wf) {
                fence_wait((GLsync)wf);   /* its link, flushed on the worker */
                glDeleteSync((GLsync)wf);
            }
            p = wp;
            ok = 1;
            s_warm_hits++;
            s_warm_wait += wms;
        }
    }
    if (!p && ksrc && s_pbc.dir[0]) {
        p = prog_from_cache(ksrc, klen);
        if (p) {
            s_pbc_hits++;
            ok = 1;
        } else {
            s_pbc_misses++;
        }
    }
    if (!p) {
        if (!sh_compile_now(vs) || !sh_compile_now(fs)) {
            free(ksrc);
            s_comp_flip += gles_host_now_ms() - t0;
            i = s_prog_n++;   /* remembered as bad, as a failed link */
            s_prog[i].vs = vs;
            s_prog[i].fs = fs;
            s_prog[i].prog = 0;
            s_prog_last = i;
            return 0;
        }
        p = glCreateProgram();
        glAttachShader(p, vs);
        glAttachShader(p, fs);
        if (ksrc && s_pbc.dir[0])
            glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(p);
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        GLCK(GK_COMPILE, 5);
        if (ok && ksrc && s_pbc.dir[0])
            prog_to_cache(p, ksrc, klen);
    }
    free(ksrc);
    s_comp_flip += gles_host_now_ms() - t0;
    if (!ok) {
        static int said;
        char log[2048];
        log[0] = 0;
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        s_compile_errors++;
        if (said++ < 8)
            fprintf(stderr, LOGP "link failed: %s\n", log);
        glDeleteProgram(p);
        p = 0;
    } else {
        /* GLES 3.0 has no layout(binding): blocks and samplers by name. */
        for (k = 0; k < UB_N; k++) {
            GLuint bi = glGetUniformBlockIndex(p, s_ub_name[k]);
            if (bi != GL_INVALID_INDEX)
                glUniformBlockBinding(p, bi, (GLuint)k);
        }
        st_prog(p);
        for (k = 0; k < 4; k++) {
            char name[8] = { 't', 'e', 'x', (char)('0' + k), 0 };
            GLint loc = glGetUniformLocation(p, name);
            if (loc >= 0)
                glUniform1i(loc, k);
        }
        GLCK(GK_COMPILE, 12);
        s_progs_linked++;
    }
    i = s_prog_n++;
    s_prog[i].vs = vs;
    s_prog[i].fs = fs;
    s_prog[i].prog = p;
    s_prog_last = i;
    if (p)
        warm_record(vs, fs);
    return p;
}

/* ---- shader warm-up (gles-warmup) ----------------------------------------------------
 *
 * The program-binary cache spares a later launch at the same settings; a
 * first launch, a settings change (render.scale, render.snap_2d: other
 * texts) and a new area still compiled and linked on the ack thread, a
 * 75-194 ms flip per program on Mali and 2.1 s at a cold stage entry
 * (the phone's profile). So (gles_warm.h):
 *
 * - every program the game links is noted in the warm list by its two
 *   identities (settings-independent: the vertex microcode, the combiner
 *   key without the settings' bits, "pass", "b0"/"b1", "o" for a counting
 *   variant), beside the program cache, driver-independent;
 * - at the first flip, and again when the settings' part of the texts
 *   changes (warm_sig), each listed program's texts are made at the
 *   settings in force and queued for the compile thread, which loads or
 *   compiles and links them in a context of this one's share group (and
 *   stores the binaries and markers in the cache as program() does);
 * - program() takes a made program for its two texts, waits for one being
 *   made, and otherwise links as before. A program is the same whichever
 *   thread linked it, so frames do not change, and nothing is skipped.
 *
 * RECOMP_GLES_WARM=off leaves all of it out (the path before, exactly). */
static int   s_warm_mode = -1;   /* -1 unread, 0 off, 1 on */
static char  s_warm_path[1024];
static int   s_warm_open;        /* the list is read (once the HDD root is known) */
static int   s_warm_dead;        /* no compile thread: the list is still kept */
static void *s_warm_share;
static uint32_t     s_warm_sig = 0xFFFFFFFFu;
static shader_cache s_wpbc;      /* the worker's handle on the program cache */

static int warm_on(void)
{
    if (s_warm_mode < 0) {
        const char *e = recomp_env(RENV_GLES_WARM);
        shader_cache_env_kind kind = shader_cache_env(e);
        s_warm_mode = 1;
        if (kind == SHADER_CACHE_ENV_OFF || kind == SHADER_CACHE_ENV_RELATIVE) {
            s_warm_mode = 0;
            fprintf(stderr, LOGP "warm-up: off (RECOMP_GLES_WARM=%s%s)\n", e,
                    kind == SHADER_CACHE_ENV_RELATIVE ? " is not an absolute path" : "");
        } else if (kind == SHADER_CACHE_ENV_DIR) {
            snprintf(s_warm_path, sizeof s_warm_path, "%s", e);
        }
    }
    return s_warm_mode > 0;
}

/* ---- the compile thread (gles_warm_ops) ---- */

static int warm_bind(void *ctx)
{
#if defined(__linux__) || defined(__ANDROID__)
    pthread_setname_np(pthread_self(), "gles-warm");
#endif
    return gles_host_share_bind(ctx);
}

static void warm_unbind(void *ctx)
{
    gles_host_share_unbind(ctx);
}

static GLuint warm_compile(GLenum type, const char *src)
{
    GLuint sh = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(sh);
        return 0;
    }
    if (s_wpbc.dir[0]) {
        shader_cache_key k = pbc_key(sh_target(type), src, strlen(src));
        shader_cache_store(&s_wpbc, &k, "1", 1);
    }
    return sh;
}

/* On the worker: the program of vs and fs, as program() makes it (from
 * the cache, else compiled and linked, then stored), with a fence after
 * it. A failure is only counted: program() fails the text again with its
 * own log and fallback. Uniform bindings are program state program() sets
 * on the ack thread, after the fence. */
static unsigned warm_build(void *ctx, const char *vs, const char *fs, void **fence,
                           int *from_cache)
{
    size_t la = strlen(vs), lb = strlen(fs);
    char *k = NULL;
    GLuint p = 0, a, b;
    GLint ok = 0;
    int refused;
    (void)ctx;
    *from_cache = 0;
    if (s_wpbc.dir[0] && (k = (char *)malloc(la + lb + 2)) != NULL) {
        memcpy(k, vs, la + 1);
        memcpy(k + la + 1, fs, lb + 1);
        if ((p = prog_load(&s_wpbc, k, la + lb + 1, &refused)) != 0)
            *from_cache = 1;
    }
    if (!p) {
        a = warm_compile(GL_VERTEX_SHADER, vs);
        b = a ? warm_compile(GL_FRAGMENT_SHADER, fs) : 0;
        if (a && b) {
            p = glCreateProgram();
            glAttachShader(p, a);
            glAttachShader(p, b);
            if (k)
                glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
            glLinkProgram(p);
            glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (!ok) {
                glDeleteProgram(p);
                p = 0;
            } else if (k) {
                prog_store(&s_wpbc, p, k, la + lb + 1);
            }
        }
        if (a)
            glDeleteShader(a);   /* a linked program keeps what it needs */
        if (b)
            glDeleteShader(b);
    }
    free(k);
    gl_errors_clear();
    if (p)
        *fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();   /* the link and the fence reach the share group */
    return p;
}

/* ---- identities to texts, at the settings in force ---- */

static int hex_words(const char *h, uint32_t *w, size_t max, size_t *n)
{
    size_t len = strlen(h), i, j;
    if (!len || len % 8u || len / 8u > max)
        return 0;
    for (i = 0; i < len / 8u; i++) {
        uint32_t v = 0;
        for (j = 0; j < 8; j++) {
            char c = h[i * 8u + j];
            v <<= 4;
            if (c >= '0' && c <= '9')
                v |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f')
                v |= (uint32_t)(c - 'a' + 10);
            else
                return 0;
        }
        w[i] = v;
    }
    *n = len / 8u;
    return 1;
}

static char *occ_text(GLenum type, const char *src);

/* The text an identity stands for now (malloc'd), NULL when it does not
 * parse or the emitter makes none: the text vs_cache, fs_select and
 * occ_variant would make at these settings. */
static char *warm_text_leaf(const char *d, GLenum type);

static char *warm_text(const char *d, GLenum type)
{
    char *t, *s;
    if (d[0] == 'o') {
        /* From the salted base, as occ_variant reads the base's source. */
        if (!(t = warm_text(d + 1, type)))
            return NULL;
        s = occ_text(type, t);
        free(t);
        return s;
    }
    if ((t = warm_text_leaf(d, type)) != NULL && (s = salted(t)) != NULL) {
        free(t);
        return s;
    }
    return t;
}

static char *warm_text_leaf(const char *d, GLenum type)
{
    static uint32_t w[NV2A_VSH_SLOTS * 4];
    char *glsl;
    size_t n;
    if (type == GL_VERTEX_SHADER && !strcmp(d, "pass"))
        return strdup(s_clip01 ? s_vs_pass_src01 : s_vs_pass_src);
    if (type == GL_FRAGMENT_SHADER && (!strcmp(d, "b0") || !strcmp(d, "b1"))) {
        int kill = d[1] == '1';
        if (nv2a_snap_2d_on(nv2a_host_render_scale()))
            return strdup(kill ? s_fs_snapk_src : s_fs_snap_src);
        return strdup(kill ? s_fs_kill_src : s_fs_basic_src);
    }
    if (!(glsl = (char *)malloc(65536)))
        return NULL;
    if (type == GL_VERTEX_SHADER && d[0] == 'v' && hex_words(d + 1, w, NV2A_VSH_SLOTS * 4, &n)
            && !(n % 4u)) {
        static NV2AVshProgram parsed;
        d3d8_vsh_parse(w, (int)(n / 4u), &parsed);
        if (d3d8_vsh_generate_glsl(&parsed, D3D8_GLSL_SCREEN_SPACE | D3D8_GLSL_VIN_SWZ
                                   | (s_clip01 ? D3D8_GLSL_CLIP01 : 0u), glsl, 65536) > 0)
            return glsl;
    } else if (type == GL_FRAGMENT_SHADER && d[0] == 'c'
               && hex_words(d + 1, w, 1 + NV2A_PS_KEY_WORDS, &n) && n == 1 + NV2A_PS_KEY_WORDS) {
        NV2ACombinerState st;
        w[1 + 36] = (w[1 + 36] & ~NV2A_PS_KEY_SETTINGS) | nv2a_ps_key_settings();
        nv2a_ps_key_state(w + 1, &st);
        if (d3d8_combiners_generate_glsl(&st, w[0], glsl, 65536) > 0)
            return glsl;
    }
    free(glsl);
    return NULL;
}

/* A program the game linked, into the list (new ones only reach the
 * file). Before the list is open, warm_flip notes the table instead. */
static void warm_record(GLuint vs, GLuint fs)
{
    int a, b;
    if (!s_warm_open || !warm_on())
        return;
    a = sh_find(vs);
    b = sh_find(fs);
    if (a >= 0 && b >= 0 && s_shs[a].desc && s_shs[b].desc)
        gles_warm_list_note(s_shs[a].desc, s_shs[b].desc);
}

/* A program the worker made for texts of the old settings, never taken:
 * its link done, then gone. */
static void warm_free(void *arg, unsigned prog, void *fence)
{
    (void)arg;
    if (fence) {
        if (!s_gpu_stuck)
            fence_wait((GLsync)fence);
        glDeleteSync((GLsync)fence);
    }
    glDeleteProgram(prog);
}

static void warm_down(void)
{
    gles_warm_stop();
    gles_host_share_free(s_warm_share);
    s_warm_share = NULL;
    s_warm_dead = 0;
    s_warm_sig = 0xFFFFFFFFu;   /* the next flip queues the list again */
}

/* At each flip, on the ack thread with the context current: the list read
 * once the HDD root is known, the worker up, and the list queued when the
 * settings' part of the texts moved. */
/* A program the ack thread already has, made from these two texts: the list
 * repeats the programs linked before it opened, and a settings change back
 * to an earlier signature repeats every one. */
static int warm_have(const char *tv, const char *tf)
{
    int i, a, b;
    for (i = 0; i < s_prog_n; i++) {
        if (!s_prog[i].prog || (a = sh_find(s_prog[i].vs)) < 0 || (b = sh_find(s_prog[i].fs)) < 0)
            continue;
        if (!strcmp(s_shs[a].src, tv) && !strcmp(s_shs[b].src, tf))
            return 1;
    }
    return 0;
}

/* The warm list's format word (gles_warm_list_open): the combiner key's
 * size and the identity version. Bump WARM_ID_VERSION when an identity's
 * encoding or meaning changes (desc_words, the key's settings bits); a
 * list of another format is replaced whole. The texts are made from the
 * identities at every launch, so an emitter change needs no bump. */
#define WARM_ID_VERSION 1
#define WARM_STR_(x) #x
#define WARM_STR(x) WARM_STR_(x)
#define WARM_FORMAT "k" WARM_STR(NV2A_PS_KEY_WORDS) " i" WARM_STR(WARM_ID_VERSION)

static void warm_flip(void)
{
    static const struct gles_warm_ops ops0 = { warm_bind, warm_unbind, warm_build, NULL };
    uint32_t sig;
    int i, n = 0, bad = 0;
    double t0;

    if (!warm_on() || !s_up || s_released || s_failed)
        return;
    if (!s_warm_open) {
        if (!s_warm_path[0]) {
            char dir[1024];
            if (!xbox_path_shader_cache(dir, sizeof dir - 16))
                return;   /* no HDD root yet */
            snprintf(s_warm_path, sizeof s_warm_path, "%s/gles-warm.txt", dir);
        }
        n = gles_warm_list_open(s_warm_path, WARM_FORMAT);
        s_warm_open = 1;
        for (i = 0; i < s_prog_n; i++)
            if (s_prog[i].prog)
                warm_record(s_prog[i].vs, s_prog[i].fs);
        fprintf(stderr, LOGP "warm-up: list %s, %d programs\n", s_warm_path, n);
    }
    if (!s_warm_dead && !s_warm_share) {
        struct gles_warm_ops ops = ops0;
        s_warm_share = gles_host_share_new();
        ops.ctx = s_warm_share;
        if (!s_warm_share || !gles_warm_start(&ops)) {
            fprintf(stderr, LOGP "warm-up: no compile thread (%s): programs are made at"
                    " their first draw, the list is still kept\n",
                    s_warm_share ? "no thread" : "no shared context");
            gles_host_share_free(s_warm_share);
            s_warm_share = NULL;
            s_warm_dead = 1;
            return;
        }
    } else if (!s_warm_dead && !gles_warm_running()) {
        /* The thread could not make its context current: it has ended. */
        fprintf(stderr, LOGP "warm-up: the compile thread's context cannot be made current:"
                " programs are made at their first draw, the list is still kept\n");
        gles_warm_stop();
        gles_host_share_free(s_warm_share);
        s_warm_share = NULL;
        s_warm_dead = 1;
        return;
    }
    sig = nv2a_ps_key_settings() | (s_clip01 ? 0x100u : 0u);
    if (sig == s_warm_sig || s_warm_dead)
        return;
    /* The old settings' programs: made but unused ones freed, queued ones
     * dropped. */
    if (s_warm_sig != 0xFFFFFFFFu && !gles_warm_drop(warm_free, NULL) && !s_gpu_stuck) {
        fprintf(stderr, LOGP "warm-up: a compile did not end in %d s: a new context at the"
                " next flip\n", FENCE_WAIT_TRIES);
        s_gpu_stuck = 1;
        return;
    }
    s_warm_sig = sig;
    if (pbc_on() && !s_wpbc.dir[0] && shader_cache_init(&s_wpbc, s_pbc.dir))
        s_wpbc.seq = 0x40000000u;   /* its temporaries never meet the ack thread's */
    t0 = gles_host_now_ms();
    n = 0;
    for (i = 0; i < gles_warm_list_count(); i++) {
        const char *dv, *df;
        char *tv, *tf;
        if (!gles_warm_list_get(i, &dv, &df))
            break;
        tv = warm_text(dv, GL_VERTEX_SHADER);
        tf = warm_text(df, GL_FRAGMENT_SHADER);
        if (tv && tf) {
            if (!warm_have(tv, tf))
                n += gles_warm_submit(tv, tf);
        } else {
            /* An identity this build cannot read: off the list. */
            gles_warm_list_drop(i--);
            bad++;
        }
        free(tv);
        free(tf);
    }
    if (n || bad)
        fprintf(stderr, LOGP "warm-up: %d programs queued for the compile thread (render"
                " scale class %u, hor+ %u, snap_2d %u)%s%.1f ms\n", n, sig & 1u, sig >> 1 & 1u,
                sig >> 2 & 1u, bad ? ", some identities not readable; " : "; ",
                gles_host_now_ms() - t0);
}

static void warm_log(void)
{
    struct gles_warm_stats w;
    if (!warm_on() || !s_warm_open)
        return;
    gles_warm_stats_get(&w);
    fprintf(stderr, LOGP "present #%llu: warm-up %u queued (%u waiting), %u made on the"
            " compile thread (%u from the cache, %u failed, %.0f ms), %u handed to draws"
            " (%u waited for, %.1f ms), %u made here instead; list %d programs\n",
            (unsigned long long)s_presents, w.submitted, w.pending, w.built + w.cached,
            w.cached, w.failed, w.work_ms, s_warm_hits, w.waited, s_warm_wait, w.claimed,
            gles_warm_list_count());
}

/* ---- exact visibility counts (gles-backend 4.2a) ----------------------------------
 *
 * GLES's occlusion queries say visible or not; BLiNX 1's lens flare and glare
 * scale by how many samples passed (P0). Where ES 3.1 has fragment SSBOs
 * (caps.frag_ssbo), a draw inside a visibility test runs a variant of its
 * program that adds 1 to the test's counter per fragment, under
 * early_fragment_tests, so a fragment counts only once it passed depth and
 * stencil: Metal's counting visibility result. Helper invocations' atomics
 * have no effect, so derivatives cost no counts. The variant is the
 * program's own two texts at #version 310 es (a program's stages share one
 * version), the fragment main renamed and called from a wrapper that counts
 * after it, so a discard still counts nothing. Only draws inside a test take
 * it, so the rest keep Mali's early ZS and Forward Pixel Kill.
 *
 * Early tests write depth and stencil before the shader runs. A text that
 * can discard (alpha test, clip planes) while the draw writes either would
 * then write for the killed fragments, and a W-buffer text's gl_FragDepth
 * would be ignored: those draws keep their own program and mark the test
 * inexact (occ_result's fallback). */
#define OVAR_MAX 1024
typedef struct {
    GLuint base, var;     /* var 0: no variant (a failed text) */
    uint8_t kills, fdepth;
} OccVariant;
static OccVariant s_ovar[OVAR_MAX];
static int        s_ovar_n;

/* The counting variant's text of src (malloc'd), NULL when src is not one
 * of the emitters' texts; also what the warm-up compiles for an "o"
 * identity. */
static char *occ_text(GLenum type, const char *src)
{
    static const char ver[] = D3D8_GLSL_VERSION;
    static const char fs_head[] = "#version 310 es\n#define main nv2a_occ_main\n";
    static const char fs_tail[] =
        "\n#undef main\n"
        "layout(early_fragment_tests) in;\n"
        "layout(std430, binding = 0) buffer NvOcc { highp uint nv2a_occ_n; };\n"
        "void main()\n{\n    nv2a_occ_main();\n    atomicAdd(nv2a_occ_n, 1u);\n}\n";
    size_t vl = sizeof ver - 1, len = strlen(src);
    char *txt;
    if (len <= vl || strncmp(src, ver, vl))
        return NULL;
    if (!(txt = (char *)malloc(len + sizeof fs_head + sizeof fs_tail)))
        return NULL;
    if (type == GL_FRAGMENT_SHADER)
        sprintf(txt, "%s%s%s", fs_head, src + vl, fs_tail);
    else
        sprintf(txt, "#version 310 es\n%s", src + vl);
    return txt;
}

static const OccVariant *occ_variant(GLuint base, GLenum type)
{
    OccVariant *e;
    GLint len = 0;
    char *src, *txt, *desc = NULL;
    int i;

    for (i = 0; i < s_ovar_n; i++)
        if (s_ovar[i].base == base)
            return &s_ovar[i];
    if (s_ovar_n == OVAR_MAX)
        return NULL;
    e = &s_ovar[s_ovar_n++];
    memset(e, 0, sizeof *e);
    e->base = base;
    glGetShaderiv(base, GL_SHADER_SOURCE_LENGTH, &len);
    GLCK(GK_COMPILE, 1);
    if (len <= 1 || !(src = (char *)malloc((size_t)len + 1)))
        return e;
    glGetShaderSource(base, len, NULL, src);
    GLCK(GK_COMPILE, 1);
    src[len] = 0;
    if ((txt = occ_text(type, src)) != NULL) {
        if (type == GL_FRAGMENT_SHADER) {
            e->kills = strstr(src, "discard") != NULL;
            e->fdepth = strstr(src, "gl_FragDepth") != NULL;
        }
        if ((i = sh_find(base)) >= 0 && s_shs[i].desc
                && (desc = (char *)malloc(strlen(s_shs[i].desc) + 2)) != NULL)
            sprintf(desc, "o%s", s_shs[i].desc);
        e->var = compile_sh(type, txt, type == GL_FRAGMENT_SHADER ? "counting fragment variant"
                                                                  : "counting vertex variant",
                            desc);
    }
    free(desc);
    free(txt);
    free(src);
    return e;
}

/* The counting program for vs and fs, or 0 with why: the draw then counts
 * through its own program as a boolean (zs: it writes depth or stencil). */
static GLuint occ_program(GLuint vs, GLuint fs, int zs, const char **why)
{
    const OccVariant *v = occ_variant(vs, GL_VERTEX_SHADER);
    const OccVariant *f = occ_variant(fs, GL_FRAGMENT_SHADER);
    if (!v || !f || !v->var || !f->var) {
        *why = "no counting variant of its program";
        return 0;
    }
    if (f->fdepth) {
        *why = "a W-buffer program (gl_FragDepth)";
        return 0;
    }
    if (f->kills && zs) {
        *why = "a discarding program writing depth or stencil";
        return 0;
    }
    return program(v->var, f->var);
}

/* ---- depth / stencil state ------------------------------------------------------- */

static GLenum stencil_op(uint32_t gl)
{
    static const GLenum map[8] = {
        GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP
    };
    return map[nv2a_stencil_op_from_gl(gl) & 7u];
}

/* twin of nv2a_pb_metal.m depth_state: depth and stencil each only when
 * enabled, on a target with a depth buffer attached. */
static void depth_state(int has_dt, int depth, int stencil)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    st_enable(GL_DEPTH_TEST, has_dt && depth, &s_st.depth_test);
    if (has_dt && depth) {
        GLenum f = GL_NEVER + nv2a_cmp_from_gl(v->depth_func);
        if (f != s_st.depth_func) {
            glDepthFunc(f);
            s_st.depth_func = f;
            GLCK(GK_DS, 1);
        }
        st_depth_mask(v->depth_mask ? 1 : 0);
    }
    st_enable(GL_STENCIL_TEST, has_dt && stencil, &s_st.stencil_test);
    if (has_dt && stencil) {
        GLenum f = GL_NEVER + (v->stencil_func & 7u);
        GLint ref = (GLint)(v->stencil_ref & 0xFFu);
        GLuint rm = v->stencil_rmask & 0xFFu;
        GLenum op[3] = { stencil_op(v->stencil_op[0]), stencil_op(v->stencil_op[1]),
                         stencil_op(v->stencil_op[2]) };
        if (f != s_st.sfunc || ref != s_st.sref || rm != s_st.srmask) {
            glStencilFunc(f, ref, rm);
            s_st.sfunc = f;
            s_st.sref = ref;
            s_st.srmask = rm;
            GLCK(GK_DS, 1);
        }
        if (memcmp(op, s_st.sop, sizeof op)) {
            glStencilOp(op[0], op[1], op[2]);
            memcpy(s_st.sop, op, sizeof op);
            GLCK(GK_DS, 1);
        }
        st_stencil_wmask(v->stencil_wmask & 0xFFu);
    }
}

/* ---- render-to-texture -----------------------------------------------------------
 *
 * As Metal's: a stage whose texture is a surface drawn here samples the
 * target itself; the target being drawn into through a copy (s_self), and
 * a texture inside a target, whole rows down, through a copy of that
 * window (s_win). */
static RenderTarget s_self;
static RenderTarget s_win;

/* c made w x h guest, hw x hh host, unless it already is. */
static int copy_target(RenderTarget *c, uint32_t w, uint32_t h, uint32_t hw, uint32_t hh)
{
    if (c->tex && c->w == w && c->h == h && c->hw == hw && c->hh == hh)
        return 1;
    fbo_delete(c->fbo);
    tex_delete(c->tex);
    memset(c, 0, sizeof *c);
    if (!rt_texture_new(c, hw, hh))
        return 0;
    c->w = w;
    c->h = h;
    c->hw = hw;
    c->hh = hh;
    return 1;
}

static int aspect_trace(void);

/* twin of nv2a_pb_metal.m rt_window_copy: at host scale, with the target's
 * hor+ pads when the window spans its width (nv2a_rt_window_pad). */
static RenderTarget *rt_window_copy(RenderTarget *rt, const Stage *t, uint32_t x, uint32_t y)
{
    uint32_t n = rt->n ? rt->n : 1u;
    uint32_t pad = nv2a_rt_window_pad(x, t->width, rt->w, rt->pad);
    uint32_t hw = (t->width + 2u * pad) * n, hh = t->height * n;

    if (!copy_target(&s_win, t->width, t->height, hw, hh))
        return NULL;
    rt_copy(rt, (rt->pad + x - pad) * n, y * n, &s_win, 0, 0, hw, hh);
    s_win.offset = t->offset;
    s_win.addr = rt->addr + y * rt->pitch;
    s_win.pad = pad;
    s_win.squeeze = nv2a_rt_window_squeeze(x, t->width, rt->w, rt->squeeze);
    s_win.n = n;
    s_win.pitch = rt->pitch;
    s_win.fmt = rt->fmt;
    /* A padded copy is a frame copy made this flip, as a blit's is
     * (nv2a_aspect_place_copy). */
    s_win.copy = pad != 0;
    s_win.copy_flip = (uint32_t)s_presents;
    s_win_copies++;
    nv2a_census_event(NV2A_EV_WIN_COPY);
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "surface 0x%08X sampled %ux%u at +%u,%u (texture 0x%08X):"
                    " bound as a copy of that window%s\n", rt->offset, t->width, t->height,
                    x, y, t->offset, pad ? " with its hor+ pads" : "");
    }
    return &s_win;
}

/* twin of nv2a_pb_metal.m rt_texture */
static RenderTarget *rt_texture(const Stage *t, RenderTarget *cur)
{
    RenderTarget *self = NULL;
    int i;

    if (!t->offset)
        return NULL;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->tex || ((rt->addr ^ t->offset) & 0x07FFFFFFu))
            continue;
        if (!nv2a_rt_tex_reads(t->color, t->pitch, rt->fmt, rt->pitch)) {
            if (aspect_trace() && nv2a_rt_reject_new(rt->fmt, rt->pitch, t->color, t->pitch))
                fprintf(stderr, "[aspect.rt-reject] flip %llu: target 0x%08X surface fmt %X"
                        " pitch %u, texture fmt %X pitch %u\n",
                        (unsigned long long)s_presents, rt->addr, rt->fmt, rt->pitch, t->color,
                        t->pitch);
            continue;
        }
        if (rt_drop_if_stale(rt, "bind"))
            continue;
        if (rt == cur) {
            self = rt;
            continue;
        }
        return rt;
    }
    if (!self) {
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            uint32_t x, y;
            if (!rt->tex || !nv2a_rt_tex_window(t->offset, t->color, t->pitch, t->width,
                                                t->height, rt->addr, rt->fmt, rt->pitch, rt->w,
                                                rt->h, &x, &y))
                continue;
            if (rt_drop_if_stale(rt, "bind"))
                continue;
            return rt_window_copy(rt, t, x, y);
        }
        return NULL;
    }
    if (!copy_target(&s_self, self->w, self->h, self->hw, self->hh))
        return NULL;
    rt_copy(self, 0, 0, &s_self, 0, 0, self->hw, self->hh);
    s_self.offset = self->offset;
    s_self.pad = self->pad;
    s_self.squeeze = self->squeeze;   /* a feedback pass reads it as it reads the target */
    s_self.n = self->n;
    s_self_copies++;
    nv2a_census_event(NV2A_EV_SELF_COPY);
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "surface 0x%08X sampled while drawn into: bound as a copy\n",
                    self->offset);
    }
    return &s_self;
}

/* ---- draws -------------------------------------------------------------------------- */

static void skip_note(const char *why, const struct nv2a_pb_draw *d)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_SKIP_TRACE) != NULL;
    if (on)
        fprintf(stderr, LOGP "flip %llu: draw skipped (%s): prim %u idx %u prog %08X"
                " batches %u\n", (unsigned long long)s_presents + 1, why, d->prim,
                d->idx_count, d->program ? nv2a_vsh_program_hash(nv2a_pb_vsh_state(), NULL)
                                         : 0u, d->batches);
}

/* ---- hor+ and render.snap_2d (display.aspect) -------------------------------------
 *
 * As Metal's: the shared rules (nv2a_aspect_*) decide from a batch's
 * vertices as float4 inputs. This backend's stream planner writes the
 * guest's formats straight into the ring, so the inputs are decoded here
 * only when a rule asks for them (vf_decode), once per draw; at stock
 * (scale 1, 4:3) no rule runs and nothing is decoded. */

/* count vertices from lo, nf4 float4 inputs each (input k from slot[k]),
 * as metal_on_draw fills its vertex ring. NULL on no memory. */
static const float *vf_decode(const struct nv2a_pb_draw *d, const int *slot, uint32_t nf4,
                              uint32_t lo, uint32_t count)
{
    static float *buf;
    static size_t cap;
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    size_t need = (size_t)count * nf4 * 4u;
    uint32_t i, k;

    if (need < 4)
        need = 4;
    if (cap < need) {
        float *n = (float *)realloc(buf, need * sizeof *buf);
        if (!n)
            return NULL;
        buf = n;
        cap = need;
    }
    for (k = 0; k < nf4; k++) {
        const VertexAttr *a = &d->attr[slot[k]];
        int on = a->size != 0;
        for (i = 0; i < count; i++) {
            float *o = buf + ((size_t)i * nf4 + k) * 4;
            if (!on || !fetch(d, a, lo + i, o))
                memcpy(o, v->inl[slot[k]], 16);
        }
    }
    return buf;
}

/* RECOMP_TRACE=aspect: one line per vertex program (0: pass-through) and
 * placement the first time a 2D batch of it is placed, with what it
 * samples: the inventory display.aspect's rules and any per-program
 * override are judged by. */
/* twin of nv2a_pb_metal.m aspect_trace */
static int aspect_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_ASPECT_TRACE) != NULL;
    return on;
}

/* Hor+: whether stage k of a 2D batch reads src as a frame copy where the
 * batch lies (nv2a_aspect_place_copy): src is padded, a blit filled it in
 * this flip and nothing has drawn into it since, and the batch's texcoords
 * track its screen position (nv2a_aspect_uv_tracks). A copy from an
 * earlier flip is a still frame: BLiNX 2 copies its back buffer to the
 * display buffer at a few flips (764, 890, 892, 3959 and 3971 of its
 * golden), and that copy must not make a later HUD batch over it a lens. */
/* twin of nv2a_pb_metal.m aspect_copy_tracks */
static int aspect_copy_tracks(const RenderTarget *src, const Stage *t, unsigned k,
                              const uint32_t (*prog)[4], uint32_t start, float (*c)[4],
                              const float *vf, unsigned nf4, const int *slot, uint32_t count,
                              uint32_t hash)
{
    float xy[NV2A_ASPECT_UV_MAX][2], uv[NV2A_ASPECT_UV_MAX][2];
    uint32_t n;
    int norm, ok;

    if (!src->copy || !src->pad || src->copy_flip != (uint32_t)s_presents)
        return 0;
    n = nv2a_aspect_uv_sample(prog, start, c, vf, nf4, slot, count, k, xy, uv,
                              NV2A_ASPECT_UV_MAX);
    /* A swizzled texture's coordinates are normalised, a linear one's are
     * texels (the NV2A's rect textures). */
    norm = nv2a_tex_size_from_format(t->color);
    ok = nv2a_aspect_uv_tracks((const float (*)[2])xy, (const float (*)[2])uv, n,
                               norm ? (float)t->width : 1.0f, norm ? (float)t->height : 1.0f,
                               src->w, src->h);
    if (aspect_trace() && n) {
        static int said;
        if (said++ < 64)
            fprintf(stderr, LOGP "aspect: vs %08X stage %u reads copy 0x%08X: %u verts,"
                    " xy (%.1f,%.1f) uv (%.3f,%.3f), xy (%.1f,%.1f) uv (%.3f,%.3f): %s\n",
                    hash, k, src->offset, count, xy[0][0], xy[0][1], uv[0][0], uv[0][1],
                    xy[n - 1][0], xy[n - 1][1], uv[n - 1][0], uv[n - 1][1],
                    ok ? "tracks, stretched" : "does not track");
    }
    return ok;
}

/* RECOMP_ASPECT_TRACE: a squeeze pass (nv2a_rt_squeeze_pass), said once per
 * target and share. */
static void aspect_log_squeeze(uint32_t hash, const RenderTarget *rt, float f)
{
    static uint32_t said[16][2];
    static unsigned n;
    uint32_t key = (uint32_t)(f * 65536.0f);
    unsigned i;
    for (i = 0; i < n; i++)
        if (said[i][0] == rt->offset && said[i][1] == key)
            return;
    if (n >= 16)
        return;
    said[n][0] = rt->offset;
    said[n++][1] = key;
    fprintf(stderr, LOGP "aspect: squeeze, vs %08X flip %u: target 0x%08X %ux%u holds"
            " the wide frame, %.4f a side\n", hash, nv2a_pb_gpu_state()->flips, rt->offset,
            rt->w, rt->h, f);
}

static void aspect_log(uint32_t hash, uint32_t count, uint32_t ntri, float lo_x,
                       float hi_x, const RenderTarget *rt, int place, int lift, int wide)
{
    static const char *const names[] = { "centre", "stretch", "cover" };
    /* Said once per program, stage-0 texture and placement: the XDK's
     * fixed function is one program for most of the 2D, so the texture
     * tells the pieces apart. An open-addressed set; full, it stops. */
    enum { SET = 4096 };
    static uint64_t set[SET];
    static unsigned used;
    const Stage *t0 = &s_stage[0];
    RenderTarget *src;
    uint64_t key = ((uint64_t)hash << 32 | (t0->mode ? t0->offset : 0)) * 0x9E3779B97F4A7C15ull
                   + (uint64_t)(place | lift << 4 | wide << 5) + 1u;
    unsigned h = (unsigned)(key >> 52) & (SET - 1u);
    while (set[h] && set[h] != key)
        h = (h + 1u) & (SET - 1u);
    if (set[h] || used >= SET / 2u)
        return;
    set[h] = key;
    used++;
    src = !t0->mode || t0->mode == 4 ? NULL : rt_texture(t0, (RenderTarget *)rt);
    fprintf(stderr, "[aspect.program] %08X flip %llu: %u vertices %u tris x %g..%g on %ux%u"
            " pad %u at 0x%08X pitch %u, stage 0 %s 0x%08X fmt %X %ux%u pitch %u -> %s%s%s\n", hash,
            (unsigned long long)s_presents, count, ntri, lo_x, hi_x, rt->w, rt->h, rt->pad,
            rt->addr, rt->pitch,
            !t0->mode || t0->mode == 4 ? "none" : src ? "rt" : "tex", t0->offset,
            t0->color, t0->width, t0->height, t0->pitch, names[place], lift ? " lift" : "",
            wide ? " wide" : "");
}

/* RECOMP_TRACE=aspect: one line per program and w the first time a flat
 * near layer of it is clipped to the guest columns (nv2a_aspect_flat). */
static void aspect_log_flat(uint32_t hash, uint32_t count, float w, const RenderTarget *rt)
{
    enum { SET = 256 };
    static uint64_t set[SET];
    static unsigned used;
    union { float f; uint32_t u; } wb = { w };
    uint64_t key = ((uint64_t)hash << 32 | wb.u) * 0x9E3779B97F4A7C15ull + 1u;
    unsigned h = (unsigned)(key >> 56) & (SET - 1u);
    while (set[h] && set[h] != key)
        h = (h + 1u) & (SET - 1u);
    if (set[h] || used >= SET / 2u)
        return;
    set[h] = key;
    used++;
    fprintf(stderr, "[aspect.flat] %08X flip %llu: %u vertices at w %g on %ux%u pad %u at"
            " 0x%08X\n", hash, (unsigned long long)s_presents, count, w, rt->w, rt->h, rt->pad,
            rt->addr);
}

/* RECOMP_ASPECT_TRACE: each program, the first 4 times a clear quad of it
 * matches for nv2a_aspect_fill_map (nv2a_aspect_quad_fills on a padded
 * target, nv2a_aspect_fill_quad on an unpadded scaled one): its snapped
 * box, the target and whether the placement took the map (D3D11's
 * aspect_log_fill, same line). Up to 64 programs. */
static void aspect_log_fill(uint32_t hash, uint32_t count, const float box[4],
                            const RenderTarget *rt, int place)
{
    enum { SET = 64, PER = 4 };
    static uint32_t key[SET];
    static uint8_t seen[SET];
    static unsigned used;
    unsigned i;

    for (i = 0; i < used && key[i] != hash; i++)
        ;
    if (i == used) {
        if (used >= SET)
            return;
        key[used++] = hash;
    }
    if (seen[i] >= PER)
        return;
    seen[i]++;
    fprintf(stderr, "[aspect.fill] %08X flip %llu: %u vertices box %g,%g..%g,%g on %ux%u"
            " host %ux%u pad %u at 0x%08X: %s\n", hash, (unsigned long long)s_presents, count,
            box[0], box[1], box[2], box[3], rt->w, rt->h, rt->hw, rt->hh, rt->pad, rt->addr,
            nv2a_aspect_fill_applies(rt->pad, place) ? "mapped" : "kept");
}

/* RECOMP_ASPECT_TRACE: each program and target size the first time
 * nv2a_aspect_place_tex drops a guest picture: a full-width 2D pass that
 * samples a padded target and a picture, placed as a post pass, not a
 * movie (D3D11's aspect_log_post, same line). */
static void aspect_log_post(uint32_t hash, const RenderTarget *rt, int place)
{
    static const char *const names[] = { "centre", "stretch", "cover" };
    enum { SET = 256 };
    static uint64_t set[SET];
    static unsigned used;
    uint64_t key = ((uint64_t)hash << 32 | rt->w << 16 | rt->h) * 0x9E3779B97F4A7C15ull + 1u;
    unsigned h = (unsigned)(key >> 56) & (SET - 1u);
    while (set[h] && set[h] != key)
        h = (h + 1u) & (SET - 1u);
    if (set[h] || used >= SET / 2u)
        return;
    set[h] = key;
    used++;
    fprintf(stderr, "[aspect.post] %08X flip %llu: picture beside a padded target on %ux%u"
            " pad %u at 0x%08X -> %s\n", hash, (unsigned long long)s_presents, rt->w, rt->h,
            rt->pad, rt->addr, names[place]);
}

/* The uniform ranges this context holds valid: c[] by its write generation
 * and the ring's lap (a lap later its bytes may be overwritten). */
static struct { int ok; uint32_t gen; uint64_t lap; uint32_t off; } s_vc1;
static struct { int ok; uint64_t lap; uint32_t off; GlPsConsts pc; } s_pc_memo;
/* The transform and W-depth blocks likewise by value: they change with the
 * target and the primitive, not per draw, and a block that equals the bound
 * one is neither written nor bound again (Mali revalidates a draw's
 * descriptors after any uniform-buffer bind). */
/* VpConsts as a program's text declares it (D3D8_GLSL_VIN_SWZ): the shared
 * block, then the inputs it reads .zyxw. vs_pass declares the first 80
 * bytes only. */
typedef struct {
    struct nv2a_vp_consts b;
    uint32_t swz[4];
} GlVpConsts;
static struct { int ok; uint64_t lap; uint32_t off; GlVpConsts vc; } s_vp_memo;
static struct { int ok; uint64_t lap; uint32_t off; struct nv2a_wdepth_consts wc; } s_wd_memo;

static struct nv2a_occ s_occ;
static void *s_occ_q;     /* the query counting now, or NULL */
static int   s_occ_count; /* exact counts through fragment SSBOs (4.2a) */
static void  occ_inexact(const char *why);

static void ub_bind(int b, uint32_t off, uint32_t size)
{
    if (s_st.ub_off[b] != (GLintptr)off || s_st.ub_size[b] != (GLsizeiptr)size) {
        glBindBufferRange(GL_UNIFORM_BUFFER, (GLuint)b, s_ring, off, size);
        s_st.ub_off[b] = (GLintptr)off;
        s_st.ub_size[b] = (GLsizeiptr)size;
        GLCK(GK_UB, 1);
    }
}

static int draw_range(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_GLES_DRAW);
        on = !(e && !strcasecmp(e, "elements"));
        if (!on)
            fprintf(stderr, LOGP "gles_draw=elements: draws without their index range\n");
    }
    return on;
}

/* twin of nv2a_pb_metal.m metal_on_draw, without its render.ao,
 * texture-pack, tex_mag and tex_dump steps (P6) */
static void gles_on_draw(const struct nv2a_pb_draw *d)
{
    static uint32_t *idx;
    static uint32_t idx_cap;
    static float (*hxy)[2];        /* hor+: a 2D batch's vertex x, y (full width) */
    static uint32_t hxy_cap;
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    enum nv2a_topology topo;
    GLenum mode;
    RenderTarget *rt;
    GLuint vsh, fsh, prog;
    int fs_wd;
    unsigned gn = 0, grid = 0;   /* occ_grid: the target's n, and n for a test draw */
    struct nv2a_occ_grid gr = {0, 0, 0};
    GlVpConsts vc;
    GlPsConsts mpc;
    uint32_t lo = 0xFFFF, hi = 0, count, nidx, i, k, nf4 = 0, stride;
    int slot[NV2A_VS_MAX_INPUTS], loc[NV2A_VS_MAX_INPUTS];
    int cull = 0, cull_all = 0;
    unsigned comb_only = 0;
    VsEntry *ve = NULL;
    int use_s = v->stencil_enable && ((g->format >> 4) & 0xF) == 2;
    int use_z = v->depth_enable || use_s;
    GLuint stex[4];
    GLenum stgt[4];
    const struct gles_caps *caps;
    uint64_t ct = nv2a_pb_cost_start();   /* RECOMP_TRACE=pb_cost, as metal_on_draw */
    static struct nv2a_vstream_plan vp;
    int plan;
    unsigned bump_src;
    int full_w = 0, guest_tex = 0, flat_rt = 0, two_d = 0, have_x = 0, tris = 0, flat = 0;
    int fill = 0;          /* an untextured clear quad, its box fbox (nv2a_aspect_fill_map) */
    float fbox[4];
    int padded_rt = 0;
    float squeeze = 0.0f;
    int lift = 0, wide = 0;
    int vary_z = 0;     /* a program's 2D batch off one oPos.z (nv2a_aspect_gate) */
    int scan;
    int place = NV2A_PLACE_CENTRE;
    float lo_x = 0, hi_x = 0;   /* hor+: a 2D batch's x range, surface pixels */
    const RenderTarget *srcs[4] = { NULL, NULL, NULL, NULL };
    const float *vf = NULL;     /* the inputs as float4, when a rule asks (vf_decode) */
#define VF() (vf ? vf : (vf = vf_decode(d, slot, nf4, lo, count)))

    if (!ready())
        return;
    caps = gles_host_caps();
    if (nv2a_batch_skip(d, g, v))
        return;
    if (g->color_keep == 0xFFFFFFFFu && !(v->depth_enable && v->depth_mask) && !use_s
            && !s_occ_q)
        return;
    if (!d->idx_count) {
        s_draws_skipped++;
        skip_note("no indices", d);
        return;
    }
    if (d->program) {
        ve = vs_cache();
        s_draws_prog += d->batches;
        if (!ve) {
            s_draws_skipped++;
            skip_note("no vertex shader", d);
            return;
        }
        vsh = ve->sh;
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (ve->inputs & (1u << i)) {
                loc[nf4] = (int)i;
                slot[nf4++] = (int)i;
            }
    } else {
        vsh = s_vs_pass;
        for (k = 0; k < VTX_F4; k++) {
            loc[nf4] = (int)k;
            slot[nf4++] = s_vtx_attr[k];
        }
    }
    rt = surface();
    if (!rt) {
        s_draws_skipped++;
        skip_note("no render target", d);
        return;
    }
    gn = occ_grid_on() ? nv2a_occ_grid_scale(rt->w, rt->h, rt->pad, rt->hw, rt->hh,
                                             nv2a_host_draw_scale(rt->n))
                       : 0;
    /* A stencil writer is counted whole here: Metal and D3D11 draw it twice
     * (nv2a_occ_grid_batch), GLES not yet, so a GLES session says
     * ~det.occ_grid=0 (nv2a_occ_grid_advertise). */
    grid = gn && nv2a_occ_grid_batch(s_occ_q != NULL, g->color_keep, v)
                   && !nv2a_stencil_writes(v, g->format)
               ? gn : 0;
    s_fs_alo_n = nv2a_occ_grid_alpha_lo(gn, v);
    /* A grid count is in guest pixels already: no division. */
    if (s_occ.ops)
        nv2a_occ_target_scale(&s_occ, grid ? 1u : rt->n);
    build_stages();
    stages_cube_rt();
    bump_src = nv2a_bump_sources(s_stage, v->rc_set && (v->rc_ctl & 0xFF),
                                 v->other_stage_input);
    nv2a_ps_consts_fill(v, s_stage, &mpc.b, nv2a_host_draw_scale(rt->n));
    for (k = 0; k < 4; k++) {
        const Stage *t = &s_stage[k];
        float b = t->levels > 1 && nv2a_tex_filter_mip(t->filter)
                  ? nv2a_tex_lod_bias(t->filter) : 0.0f;
        mpc.tex_bias[k] = b > 15.99f ? 15.99f : b < -16.0f ? -16.0f : b;
    }
    s_fs_sraw = 0;
    s_fs_ycvt = 0;
    fs_wd = nv2a_w_depth_on(v, d->program != 0, v->rc_set && (v->rc_ctl & 0xFF));
    fsh = fs_select(v, fs_wd, &mpc);
    nv2a_pb_cost_mark(&ct, NV2A_COST_PX_SHADER);
    if (s_fs_comb && nv2a_ps_depth_key(s_stage)) {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "a shadow-map stage (a depth texture read with a compare):"
                    " not on gles yet, its batches are skipped\n");
        s_draws_skipped++;
        skip_note("shadow map", d);
        return;
    }
    for (i = 0; i < d->idx_count; i++) {
        if (d->idx[i] < lo) lo = d->idx[i];
        if (d->idx[i] > hi) hi = d->idx[i];
    }
    count = hi - lo + 1;
    if (d->idx_count * 3u > idx_cap) {
        uint32_t *grown = (uint32_t *)realloc(idx, (size_t)d->idx_count * 12u);
        if (!grown) {
            s_draws_skipped++;
            skip_note("index buffer", d);
            return;
        }
        idx = grown;
        idx_cap = d->idx_count * 3u;
    }
    nidx = nv2a_prim_to_list(d->prim, d->idx, d->idx_count, lo, idx, &topo);
    if (!nidx) {
        s_draws_skipped++;
        skip_note("no indices after conversion", d);
        return;
    }
    mode = topo == NV2A_TOPO_POINTS ? GL_POINTS : topo == NV2A_TOPO_LINES ? GL_LINES
                                                                          : GL_TRIANGLES;
    if (v->cull_enable) {
        if (v->cull_face == 0x405)      cull = 1;
        else if (v->cull_face == 0x404) cull = 2;
        else if (v->cull_face == 0x408) cull_all = 1;
    }
    if (cull_all && mode == GL_TRIANGLES) {
        s_draws_culled++;
        return;
    }
    if (use_z) {
        DepthTarget *dt = depth_target(rt->w, rt->h);
        if (dt)
            rt->dt = dt;
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_SETUP);

    /* Hor+: which batches are 2D, and their x range (nv2a_aspect_place
     * decides from it), as metal_on_draw. A pass-through batch is 2D, its
     * positions in surface pixels; a program batch is 2D when its own
     * output is orthographic (nv2a_aspect_scan), its inputs decoded only
     * when the gate is due to run it (as D3D11's). With render.snap_2d
     * above render scale 1 the 2D test runs without hor+ too. */
    scan = rt->pad || nv2a_snap_2d_on(rt->n);
    tris = rt->pad && topo == NV2A_TOPO_TRIANGLES;
    if (tris && count > hxy_cap) {
        float (*grown)[2] = (float (*)[2])realloc(hxy, (size_t)count * sizeof *hxy);
        if (grown) {
            hxy = grown;
            hxy_cap = count;
        } else {
            tris = 0;
        }
    }
    if (rt->pad && !d->program && nf4 > 0 && s_vtx_attr[0] == 0 && count && VF()) {
        lo_x = hi_x = vf[0];
        for (i = 0; i < count; i++) {
            float x = vf[(size_t)i * nf4 * 4u];
            if (x < lo_x) lo_x = x;
            if (x > hi_x) hi_x = x;
            if (tris) {
                hxy[i][0] = x;
                hxy[i][1] = vf[(size_t)i * nf4 * 4u + 1];
            }
        }
        two_d = have_x = 1;
    } else if (!rt->pad && scan && !d->program) {
        two_d = 1;
    } else if (scan && d->program && ve && count && nv2a_aspect_due(&ve->hp)
               && !nv2a_aspect_volume(v->depth_enable, v->depth_mask, v->depth_func,
                                      (int)g->blend_enable, g->blend_dfactor,
                                      g->color_keep)
               && VF()) {
        two_d = have_x = nv2a_aspect_scan(&ve->hp, (const uint32_t (*)[4])v->prog, v->start,
                                          (float (*)[4])(uintptr_t)v->c, vf, nf4, slot,
                                          count, NULL, &lo_x, &hi_x);
        vary_z = have_x && ve->hp.vary_z;
        /* Full-width bounds: every vertex, for the per-triangle test
         * (a 2D program is scanned every batch, so the gate passes). */
        if (have_x && tris && nv2a_aspect_full_width(lo_x, hi_x, rt->w))
            nv2a_aspect_scan(&ve->hp, (const uint32_t (*)[4])v->prog, v->start,
                             (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count, hxy,
                             &lo_x, &hi_x);
    } else if (scan && d->program && ve && count) {
        /* not due, or a shadow volume (nv2a_aspect_volume): counted, not
         * scanned, so the gate's cadence matches Metal's and D3D11's */
        nv2a_aspect_scan(&ve->hp, NULL, 0, NULL, NULL, 0, NULL, 0, NULL, &lo_x, &hi_x);
    }
    if (have_x)
        full_w = nv2a_aspect_full(lo_x, hi_x, tris ? (const float (*)[2])hxy : NULL,
                                  tris ? idx : NULL, nidx / 3u, rt->w, rt->h, &wide);
    nv2a_pb_cost_mark(&ct, NV2A_COST_ASPECT);
    /* The stages, before the ring: a self copy or a write-back runs GL
     * commands of its own. */
    {
        int textured = 0;
        uint32_t sgk = s_fs_comb ? nv2a_ps_signed_key(s_stage) : 0;
        uint32_t yuk = s_fs_comb ? nv2a_ps_yuv_key(s_stage, v->control0) : 0;
        for (k = 0; k < 4; k++) {
            const Stage *t = &s_stage[k];
            RenderTarget *src;
            int sg = (int)(sgk >> (4 * k) & 0xFu);
            stex[k] = s_black;
            stgt[k] = GL_TEXTURE_2D;
            if (!t->mode || t->mode == 4)
                continue;
            textured = 1;
            if (s_fs_comb && !nv2a_texmode_samples((int)nv2a_stage_ps_mode(t, k))) {
                comb_only |= 1u << k;
                continue;
            } else if (s_fs_comb && nv2a_stage_cube_bind(t, nv2a_stage_ps_mode(t, k))) {
                s_tex_sgn = sg;
                stex[k] = tex_bind(t, 1);
                stgt[k] = GL_TEXTURE_CUBE_MAP;
                comb_only |= 1u << k;
                if (yuk >> k & 1u)
                    s_fs_ycvt |= 1u << k;
                if (sg && !(s_tex_last && s_tex_last->biased))
                    s_fs_sraw |= 1u << k;
            } else if ((src = rt_texture(t, rt)) != NULL) {
                if (sg)
                    s_fs_sraw |= 1u << k;
                if (yuk >> k & 1u)
                    s_fs_ycvt |= 1u << k;
                stex[k] = src->tex;
                nv2a_ps_consts_rt(&mpc.b, (int)k, t, src->w, src->h);
                if (nv2a_rt_no_alpha(nv2a_tex_linear_twin(t->color)))
                    mpc.b.alpha_only[k] = 2;
                srcs[k] = src;
                if (!src->pad && !src->squeeze)
                    flat_rt = 1;
                else
                    padded_rt = 1;
                s_rtt_binds++;
                nv2a_census_event(NV2A_EV_RTT);
            } else {
                s_tex_sgn = sg | (yuk >> k & 1u ? NV2A_TEX_YUV_RAW : 0);
                stex[k] = tex_bind(t, 0);
                if (sg && !(s_tex_last && s_tex_last->biased))
                    s_fs_sraw |= 1u << k;
                else if (sg)
                    comb_only |= 1u << k;
                if (yuk >> k & 1u)
                    comb_only |= 1u << k;
                if (yuk >> k & 1u && !(s_tex_last && s_tex_last->sgn & NV2A_TEX_YUV_RAW))
                    s_fs_ycvt |= 1u << k;
                if (nv2a_aspect_picture(t->width, rt->w, bump_src >> k & 1))
                    guest_tex = 1;
            }
        }
        s_tex_sgn = 0;
        if (textured)
            s_draws_tex++;
    }
    /* Hor+: a squeeze pass (nv2a_rt_squeeze_pass), as metal_on_draw. The 2D
     * test above runs on padded targets (and for render.snap_2d), so a
     * batch into an unpadded one is tested here, once its stages are
     * known, when it samples a padded or squeezed target or the target
     * holds a squeezed frame whose mark a covering batch replaces. Without
     * hor+ nothing is padded or marked. */
    if (!rt->pad && (padded_rt || rt->squeeze > 0.0f) && count
            && count <= NV2A_ASPECT_UV_MAX && VF()) {
        struct nv2a_squeeze_stage st[4];
        float bxy[NV2A_ASPECT_UV_MAX][2];
        int covers = 0;
        if (!d->program && nf4 > 0) {
            for (i = 0; i < count; i++) {
                bxy[i][0] = vf[(size_t)i * nf4 * 4u];
                bxy[i][1] = vf[(size_t)i * nf4 * 4u + 1];
            }
            covers = nv2a_rt_squeeze_covers((const float (*)[2])bxy, count, rt->w, rt->h);
        } else if (d->program) {
            /* A gate of its own: the program's cadence is the 2D test's. */
            struct nv2a_aspect_gate gq = { .two_d = 1 };
            float lq, hq;
            covers = nv2a_aspect_scan(&gq, (const uint32_t (*)[4])v->prog, v->start,
                                      (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count,
                                      bxy, &lq, &hq)
                     && nv2a_rt_squeeze_covers((const float (*)[2])bxy, count, rt->w, rt->h);
        }
        for (k = 0; k < 4; k++) {
            const Stage *t = &s_stage[k];
            memset(&st[k], 0, sizeof st[k]);
            if (srcs[k]) {
                float uxy[NV2A_ASPECT_UV_MAX][2], uv[NV2A_ASPECT_UV_MAX][2];
                uint32_t m = covers ? nv2a_aspect_uv_sample(
                                          d->program ? (const uint32_t (*)[4])v->prog : NULL,
                                          v->start, (float (*)[4])(uintptr_t)v->c, vf, nf4,
                                          slot, count, k, uxy, uv, NV2A_ASPECT_UV_MAX)
                                    : 0u;
                /* As aspect_copy_tracks: a swizzled texture's coordinates
                 * are normalised, a linear one's texels. */
                int norm = nv2a_tex_size_from_format(t->color);
                st[k].kind = NV2A_SQUEEZE_RT;
                st[k].w = srcs[k]->w;
                st[k].h = srcs[k]->h;
                st[k].pad = srcs[k]->pad;
                st[k].squeeze = srcs[k]->squeeze;
                st[k].spans = nv2a_rt_squeeze_spans((const float (*)[2])uv, m,
                                                    norm ? (float)t->width : 1.0f,
                                                    norm ? (float)t->height : 1.0f,
                                                    t->width, t->height);
            } else if (t->mode && t->mode != 4
                       && nv2a_aspect_picture(t->width, rt->w, bump_src >> k & 1)) {
                st[k].kind = NV2A_SQUEEZE_PICTURE;
            }
        }
        squeeze = nv2a_rt_squeeze_pass(st, rt->w, rt->pad, count, covers);
        if (squeeze > 0.0f && aspect_trace())
            aspect_log_squeeze(ve ? ve->hash : 0, rt, squeeze);
        rt->squeeze = nv2a_rt_squeeze_mark(
            rt->squeeze, squeeze,
            covers && nv2a_blend_replaces((int)g->blend_enable, g->blend_sfactor,
                                          g->blend_dfactor, g->blend_equation));
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_PX_STAGES);
    /* Hor+: a perspective screen quad over padded targets, or over nothing
     * and the whole frame (a clear by drawing), is a full-width pass too
     * (nv2a_aspect_screen_quad, nv2a_aspect_quad_ok) and marks the third it
     * lies in as holding a bar; one drawn without depth in such a third is
     * stretched as a piece of a letterbox band (nv2a_aspect_band). */
    if (rt->pad && d->program && ve && topo == NV2A_TOPO_TRIANGLES && !two_d) {
        uint32_t flips = nv2a_pb_gpu_state()->flips;
        unsigned bars = nv2a_aspect_bars(rt->bar_flip, flips);
        int any_rt = srcs[0] || srcs[1] || srcs[2] || srcs[3], untex = 1;
        int quad, band = bars && !v->depth_enable && !flat_rt && !guest_tex;
        float qxy[NV2A_ASPECT_QUAD_MAX][2];
        for (k = 0; k < 4; k++)
            if (s_stage[k].mode && s_stage[k].mode != 4)
                untex = 0;
        quad = nv2a_aspect_quad_ok(any_rt, flat_rt, guest_tex, untex);
        if ((quad || band) && VF()
            && nv2a_aspect_screen_quad((const uint32_t (*)[4])v->prog, v->start,
                                       (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count,
                                       qxy, &lo_x, &hi_x)) {
            if (quad && nv2a_aspect_quad_span(lo_x, hi_x, rt->w)
                && nv2a_aspect_full_tris((const float (*)[2])qxy, idx, nidx / 3u, rt->w)
                && (any_rt
                    || (fill = nv2a_aspect_quad_fills((const float (*)[2])qxy, count, rt->w,
                                                      rt->h, fbox)))) {
                two_d = full_w = 1;
                nv2a_aspect_bar_mark(rt->bar_flip,
                                     nv2a_aspect_third((const float (*)[2])qxy, count, rt->h),
                                     flips);
            } else if (band && nv2a_aspect_band((const float (*)[2])qxy, count, rt->w, rt->h,
                                                bars)) {
                two_d = full_w = 1;
            }
        }
    }
    /* render.scale: a perspective clear quad over an unpadded target drawn
     * at another size is mapped edge to edge as well (nv2a_aspect_fill_quad,
     * nv2a_aspect_fill_map). Only a screen quad's few vertices are decoded
     * for it (nv2a_aspect_fill_quad takes at most NV2A_ASPECT_QUAD_MAX). */
    if (nv2a_aspect_fill_scaled(rt->pad, rt->w, rt->h, rt->hw, rt->hh) && d->program && ve
        && topo == NV2A_TOPO_TRIANGLES && !two_d && !srcs[0] && !srcs[1] && !srcs[2]
        && !srcs[3] && count <= NV2A_ASPECT_QUAD_MAX) {
        int untex = 1;
        for (k = 0; k < 4; k++)
            if (s_stage[k].mode && s_stage[k].mode != 4)
                untex = 0;
        fill = untex && VF()
               && nv2a_aspect_fill_quad((const uint32_t (*)[4])v->prog, v->start,
                                        (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count,
                                        idx, nidx / 3u, rt->w, rt->h, fbox);
    }
    /* Hor+: a flat near layer drawn without depth keeps its place but is
     * clipped to the guest columns like the 2D (nv2a_aspect_flat). */
    flat = 0;
    if (rt->pad && d->program && ve && !two_d && !v->depth_enable && count && VF()) {
        float fw;
        flat = nv2a_aspect_flat((const uint32_t (*)[4])v->prog, v->start,
                                (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count, &fw);
        if (flat && aspect_trace())
            aspect_log_flat(ve->hash, count, fw, rt);
    }
    /* A square target is a reflection, glow or shadow map, never a movie:
     * display.movie applies to the frame only. */
    place = rt->pad ? nv2a_aspect_place(two_d, full_w,
                                        nv2a_aspect_place_tex(guest_tex, padded_rt), flat_rt,
                                        rt->w == rt->h ? NV2A_MOVIE_BLACK
                                                       : nv2a_host_opts()->movie_mode)
                    : NV2A_PLACE_CENTRE;
    if (rt->pad && two_d && place == NV2A_PLACE_CENTRE && VF()) {
        int copy_rt = 0;
        for (k = 0; k < 4 && !copy_rt; k++)
            copy_rt = srcs[k]
                      && aspect_copy_tracks(srcs[k], &s_stage[k], k,
                                            d->program ? (const uint32_t (*)[4])v->prog : NULL,
                                            v->start, (float (*)[4])(uintptr_t)v->c, vf, nf4,
                                            slot, count, ve ? ve->hash : 0);
        place = nv2a_aspect_place_copy(place, two_d, copy_rt);
    }
    if (nv2a_snap_2d_on(rt->n)) {
        /* render.snap_2d: a centred 2D batch samples guest textures at its
         * guest pixels' 1x points (nv2a_uv_snap); not a render target's
         * (no texture pack here). */
        unsigned keep = 0;
        for (k = 0; k < 4; k++)
            if (srcs[k])
                keep |= 1u << k;
        nv2a_ps_consts_snap(&mpc.b, s_stage, keep, rt->n,
                            nv2a_snap_flat2d(two_d && !vary_z, place));
    }
    if (place != NV2A_PLACE_CENTRE)
        s_draws_stretch++;
    /* A HUD mod clipped its elements in guest memory: lift the 4:3 clip of
     * the 2D it moved (nv2a_aspect_hud_lift). */
    lift = rt->pad && nv2a_aspect_hud_lift(rt->w, rt->h, two_d, flat, full_w,
                                           have_x ? lo_x : 0.0f,
                                           have_x ? hi_x : (float)rt->w);
    if (two_d && rt->pad && aspect_trace())
        aspect_log(ve ? ve->hash : 0, count, nidx / 3u, lo_x, hi_x, rt, place, lift, wide);
    if (rt->pad && two_d && full_w && guest_tex && padded_rt && aspect_trace())
        aspect_log_post(ve ? ve->hash : 0, rt, place);
    /* A batch sampling a padded target the stock way reads it whole, pads
     * and all, which is what a stretched pass wants, short of a square's
     * overscan (nv2a_rt_stretch_read). Any other reads its guest columns
     * (nv2a_rt_guest_read; tex_scale.w, rt_offset), on an unpadded target
     * too. A squeeze pass reads its sources whole; a squeezed target is read
     * whole by a stretch or by a batch into a squeezed target
     * (nv2a_rt_squeeze_remap), its middle by anything else. */
    for (k = 0; k < 4; k++) {
        const RenderTarget *src = srcs[k];
        float sc, off;
        if (!src || squeeze > 0.0f)
            continue;
        if (!src->pad) {
            if (!nv2a_rt_squeeze_remap(src->squeeze, rt->squeeze,
                                       place == NV2A_PLACE_STRETCH || place == NV2A_PLACE_COVER))
                continue;
            nv2a_rt_squeeze_read(src->squeeze, &sc, &off);
        } else if (place != NV2A_PLACE_STRETCH && place != NV2A_PLACE_COVER)
            nv2a_rt_guest_read(src->w, src->pad, &sc, &off);
        else if (!nv2a_rt_stretch_read(src->w, src->h, src->pad, &sc, &off))
            continue;
        mpc.b.tex_scale[k][0] *= sc;
        mpc.b.tex_scale[k][3] = off;
    }
    /* A source occ_grid moved (nv2a_occ_grid_read_shift): the coordinate
     * moves with its texels, in the texture's normalised units. */
    for (k = 0; k < 4; k++) {
        const RenderTarget *src = srcs[k];
        float sh = src ? nv2a_occ_grid_read_shift(occ_grid_on(), src->w, src->h, src->pad,
                                                  src->hw, src->hh)
                       : 0.0f;
        if (sh != 0.0f) {
            mpc.b.tex_scale[k][3] += sh / (float)src->hw;
            mpc.b.tex_oy[k] += sh / (float)src->hh;
        }
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_PX_ASPECT);
    /* As Metal's re-pick: the variant follows the bound entries. */
    if (s_fs_sraw || s_fs_ycvt) {
        GLuint h = fs_select(v, fs_wd, &mpc);
        if (s_fs_comb) {
            fsh = h;
        } else {
            fsh = h;
            s_fs_sraw = 0;
            s_fs_ycvt = 0;
            for (k = 0; k < 4; k++)
                if (comb_only >> k & 1) {
                    stex[k] = tex_bind(&s_stage[k], 0);
                    stgt[k] = GL_TEXTURE_2D;
                }
        }
    }
    /* A texel tie: a pixel centre that maps exactly onto a texel edge (a
     * quad at 2:1, a 45-pixel cell of a 16-texel checker) picks the upper
     * texel on the CPU path and on Metal; Mesa's attribute interpolation
     * lands an ulp or two below it in one of a quad's two triangles and
     * picks the lower one, a whole column of wrong texels. 2^-20 more
     * scale moves such a tie up, and anything else by at most 1/64 texel
     * at 16384 texels of coordinate. */
    for (k = 0; k < 4; k++) {
        mpc.b.tex_scale[k][0] *= 1.0f + 0x1p-20f;
        mpc.b.tex_scale[k][1] *= 1.0f + 0x1p-20f;
    }
    nv2a_vp_consts_fill(v, g->format, rt->w, rt->h, rt->pad, &vc.b);
    nv2a_aspect_map(&vc.b, rt->w, rt->h, rt->pad, place);
    nv2a_vp_tie_fill(&vc.b, rt->hw, rt->hh);
    if (fill && aspect_trace())
        aspect_log_fill(ve ? ve->hash : 0, count, fbox, rt, place);
    if (fill && nv2a_aspect_fill_applies(rt->pad, place))
        nv2a_aspect_fill_map(&vc.b, fbox, rt->w, rt->h);
    vc.b.u[7] = s_fs_w ? 1u : 0u;
    if (gn && !nv2a_occ_grid_fit(&vc.b, rt->hw, rt->hh, &gr)) {
        /* placed off the grid (a stretch): its alpha test at the host
         * pixel, as it is unmoved */
        gr.n = 0;
        if (s_fs_alo_n) {
            s_fs_alo_n = 0;
            fsh = fs_select(v, fs_wd, &mpc);
        }
    } else if (gn) {
        /* the snap's guest blocks moved with the batch */
        mpc.b.occ_sh[0] = gr.dx;
        mpc.b.occ_sh[1] = gr.dy;
    }
    if (grid) {
        /* the test's draw on guest centres, unless placed off the grid (a
         * stretch) or the text did not build: then counted whole */
        GLuint gfs = gr.n ? grid_fs(&gr) : 0;
        if (gfs) {
            fsh = gfs;
        } else {
            grid = 0;
            if (s_occ.ops)
                nv2a_occ_target_scale(&s_occ, rt->n);
        }
    }
    if (s_occ_q) {
        if (grid)
            s_grid_draws++;
        else
            s_grid_whole++;
    }
    memset(vc.swz, 0, sizeof vc.swz);
    nv2a_pb_cost_mark(&ct, NV2A_COST_CONSTS);
    prog = 0;
    if (s_occ_q && s_occ_count) {
        const char *why = NULL;
        int zs = rt->dt && ((v->depth_enable && v->depth_mask)
                            || (use_s && (v->stencil_wmask & 0xFFu)));
        if (!(prog = occ_program(vsh, fsh, zs, &why)))
            occ_inexact(why);
    }
    if (!prog)
        prog = program(vsh, fsh);
    if (!prog) {
        s_draws_skipped++;
        skip_note("no program", d);
        return;
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_PX_SHADER);

    /* The stream planner (5.4): the guest's own vertex formats, one copy
     * when its vertex already is the host's; RECOMP_DEBUG=gles_streams=f4
     * keeps every input a float4 decoded here. */
    {
        static int f4 = -1;
        if (f4 < 0) {
            const char *e = recomp_env(RENV_GLES_STREAMS);
            f4 = e && !strcmp(e, "f4");
            if (f4)
                fprintf(stderr, LOGP "gles_streams=f4: every vertex input a float4\n");
        }
        /* A program's D3DCOLORs go as their bytes, swizzled in its text
         * (vin_swz), not by the CPU: the swizzle pass was most of
         * nv2a_vstream_fill's own time on rd12 (p4d). vs_pass, whose text
         * d3d8_glsl_split locks, keeps the CPU's. */
        plan = !f4 && nv2a_vstream_plan(d, slot, nf4, (const float (*)[4])v->inl,
                                        (const uint8_t *)xbox_GetMemoryOffset(), hi,
                                        d->program ? NV2A_VSTREAM_BGRA : 0u, &vp);
    }
    if (plan) {
        for (k = 0; k < vp.n; k++)
            if (vp.in[k].fmt == NV2A_VFMT_BGRA8N)
                vc.swz[0] |= 1u << loc[k];
        stride = vp.stride ? vp.stride : 4u;
        s_vs_plans[vp.block ? 0 : vp.stride ? 1 : 2]++;
        if (vp.block && vp.stride != vp.gstride)
            s_vs_plans[3]++;
    } else {
        stride = nf4 * 16u;
    }
    /* One map: vertices at a multiple of their stride, then the indices
     * biased to them, then the uniform blocks. */
    {
        uint32_t ua = (uint32_t)caps->ubo_align, at = 0;
        uint32_t vbytes = plan && !vp.stride ? 0u : count * stride;
        uint32_t need = stride + vbytes + 4u + nidx * 4u + 4u * ua + 96u + 576u
                      + (uint32_t)sizeof v->c + 32u;
        uint32_t voff, ioff, vpoff, pcoff, coff, wdoff, end, base;
        uint8_t *p = ring_map(need, &at), *m;
        int c_new, pc_new, vp_new, wd_new = 0;
        struct nv2a_wdepth_consts wc;
        if (!p) {
            s_draws_skipped++;
            skip_note("vertex ring", d);
            return;
        }
        voff = align_up(at, stride);
        ioff = align_up(voff + vbytes, 4u);
        end = ioff + nidx * 4u;
        vp_new = !s_vp_memo.ok || s_vp_memo.lap != s_ring_lap
                 || memcmp(&s_vp_memo.vc, &vc, sizeof vc);
        vpoff = vp_new ? align_up(end, ua) : s_vp_memo.off;
        if (vp_new)
            end = vpoff + 96u;
        pc_new = !s_pc_memo.ok || s_pc_memo.lap != s_ring_lap
                 || memcmp(&s_pc_memo.pc, &mpc, sizeof mpc);
        pcoff = pc_new ? align_up(end, ua) : s_pc_memo.off;
        if (pc_new)
            end = pcoff + 576u;
        c_new = d->program && (!s_vc1.ok || s_vc1.lap != s_ring_lap
                               || s_vc1.gen != nv2a_pb_vsh_consts_gen());
        coff = c_new ? align_up(end, ua) : s_vc1.off;
        if (c_new)
            end = coff + (uint32_t)sizeof v->c;
        if (s_fs_w) {
            nv2a_wdepth_consts_fill(v, d->prim, g->format, nv2a_host_draw_scale(rt->n), &wc);
            wd_new = !s_wd_memo.ok || s_wd_memo.lap != s_ring_lap
                     || memcmp(&s_wd_memo.wc, &wc, sizeof wc);
        }
        wdoff = wd_new ? align_up(end, ua) : s_wd_memo.off;
        m = p - at;    /* ring offsets from here */
        base = voff / stride;
        s_vs_verts += count;
        s_vs_bytes += vbytes;
        s_vs_idx += d->idx_count;
        if (plan) {
            nv2a_vstream_fill(&vp, lo, count, m + voff);
        } else {
            /* Vertex by vertex, each float4 decoded on the stack and stored
             * whole: the ring may be write-combined memory (5.2), where
             * fetch's two passes over its output and a stride between stores
             * cost. */
            for (i = 0; i < count; i++) {
                float *o = (float *)(m + voff) + (size_t)i * nf4 * 4;
                for (k = 0; k < nf4; k++) {
                    const VertexAttr *a = &d->attr[slot[k]];
                    float f[4];
                    if (!a->size || !fetch(d, a, lo + i, f))
                        memcpy(f, v->inl[slot[k]], 16);
                    memcpy(o + k * 4, f, 16);
                }
            }
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_STREAMS);
        {
            uint32_t *ip = (uint32_t *)(m + ioff);
            for (i = 0; i < nidx; i++)
                ip[i] = idx[i] + base;
        }
        if (vp_new) {
            memcpy(m + vpoff, &vc, sizeof vc);
            s_vp_memo.vc = vc;
            s_vp_memo.off = vpoff;
            s_vp_memo.lap = s_ring_lap;
            s_vp_memo.ok = 1;
        }
        if (pc_new) {
            memcpy(m + pcoff, &mpc, sizeof mpc);
            s_pc_memo.pc = mpc;
            s_pc_memo.off = pcoff;
            s_pc_memo.lap = s_ring_lap;
            s_pc_memo.ok = 1;
        }
        if (c_new) {
            memcpy(m + coff, v->c, sizeof v->c);
            s_vc1.off = coff;
            s_vc1.gen = nv2a_pb_vsh_consts_gen();
            s_vc1.lap = s_ring_lap;
            s_vc1.ok = 1;
        }
        if (wd_new) {
            memcpy(m + wdoff, &wc, sizeof wc);
            s_wd_memo.wc = wc;
            s_wd_memo.off = wdoff;
            s_wd_memo.lap = s_ring_lap;
            s_wd_memo.ok = 1;
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_IB);
        if (!ring_unmap()) {
            s_draws_skipped++;
            skip_note("ring unmap", d);
            s_pc_memo.ok = 0;
            s_vc1.ok = 0;
            s_vp_memo.ok = 0;
            s_wd_memo.ok = 0;
            return;
        }
        /* gles: the ring's unmap, charged as place */
        nv2a_pb_cost_mark(&ct, NV2A_COST_PLACE);
        if (plan)
            vao_layout_plan(&vp, loc);
        else
            vao_layout(nf4, loc);
        fbo_use(rt);
        st_prog(prog);
        ub_bind(UB_VP, vpoff, 96u);
        ub_bind(UB_PS, pcoff, 576u);
        if (d->program)
            ub_bind(UB_VSHC, coff, (uint32_t)sizeof v->c);
        if (s_fs_w)
            ub_bind(UB_WD, wdoff, 32u);
        blend_state(is_zonly(rt));
        depth_state(rt->dt != NULL, v->depth_enable, use_s);
        if (rt->dt && use_z)
            s_draws_z++;
        st_viewport((GLint)rt->hw, (GLint)rt->hh);
        {
            /* The surface clip, as the hardware scissors (nv2a_draw_box),
             * in host pixels and placed (nv2a_aspect_box). */
            uint32_t b[4], hb[4];
            if (!nv2a_draw_box(g, rt->w, rt->h, b)) {
                s_draws_skipped++;
                skip_note("empty clip box", d);
                return;
            }
            nv2a_aspect_box(b, rt->w, rt->h, rt->pad, rt->n, place, two_d || flat, lift, hb);
            st_scissor(hb);
        }
        /* D5: the guest's screen y runs down framebuffer rows, so its
         * winding is GL's mirrored. */
        {
            GLenum front = v->front_face != 0x900 ? GL_CW : GL_CCW;
            if (front != s_st.front) {
                glFrontFace(front);
                s_st.front = front;
                GLCK(GK_RASTER, 1);
            }
            st_enable(GL_CULL_FACE, cull != 0, &s_st.cull);
            if (cull) {
                GLenum cf = cull == 1 ? GL_BACK : GL_FRONT;
                if (cf != s_st.cull_face) {
                    glCullFace(cf);
                    s_st.cull_face = cf;
                    GLCK(GK_RASTER, 1);
                }
            }
        }
        {
            float zb = 0.0f, zs = 0.0f;
            if (!s_fs_w)
                nv2a_depth_bias(v, d->prim, g->format, nv2a_host_draw_scale(rt->n), &zb, &zs);
            st_enable(GL_POLYGON_OFFSET_FILL, zb != 0.0f || zs != 0.0f, &s_st.pofs);
            if ((zb != 0.0f || zs != 0.0f) && (zb != s_st.pofs_v[0] || zs != s_st.pofs_v[1])) {
                glPolygonOffset(zs, zb);
                s_st.pofs_v[0] = zb;
                s_st.pofs_v[1] = zs;
                GLCK(GK_RASTER, 1);
            }
        }
        for (k = 0; k < 4; k++) {
            st_tex((int)k, stgt[k], stex[k]);
            st_smp((int)k, sampler(&s_stage[k], (int)(bump_src >> k & 1)));
        }
        nv2a_census_draw(d, s_census_rc ? s_census_key : NULL, ve ? ve->hash : 0,
                         s_occ_q != NULL);
        nv2a_pb_cost_mark(&ct, NV2A_COST_BIND);
        /* The indices' range, which the ring holds exactly (base .. base +
         * count - 1): without it a driver finds it by reading the indices,
         * and on Mali they sit in a persistent mapping it cannot cache a
         * range for. RECOMP_DEBUG=gles_draw=elements for A/B. */
        if (draw_range())
            glDrawRangeElements(mode, base, base + count - 1u, (GLsizei)nidx, GL_UNSIGNED_INT,
                                (const void *)(uintptr_t)ioff);
        else
            glDrawElements(mode, (GLsizei)nidx, GL_UNSIGNED_INT, (const void *)(uintptr_t)ioff);
        GLCK(GK_DRAW, 1);
        nv2a_pb_cost_mark(&ct, NV2A_COST_DRAW);
    }
    s_draws += d->batches;
#undef VF
}

/* ---- flip ----------------------------------------------------------------------------- */

/* twin of nv2a_pb_metal.m present_target */
static RenderTarget *present_target(uint32_t surface_offset)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && surface_offset && rt->offset == surface_offset
                && (!p->offset || rt->pitch == p->pitch)) {
            rt->presented = 1;
            return rt;
        }
    }
    return NULL;
}

/* twin of nv2a_pb_metal.m present_extent */
static void present_extent(RenderTarget *rt, uint32_t *w, uint32_t *h)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    if (p->offset && p->offset == rt->offset && p->pitch == rt->pitch && p->w && p->h
            && (p->w > rt->w || p->h > rt->h))
        rt_grow(rt, rt->w > p->w ? rt->w : p->w, rt->h > p->h ? rt->h : p->h);
    *w = rt->w;
    *h = rt->h;
    if (p->offset && p->offset == rt->offset && p->pitch == rt->pitch && p->w && p->h) {
        if (p->w < *w) *w = p->w;
        if (p->h < *h) *h = p->h;
    }
}

static uint32_t s_shown_w, s_shown_h;

/* twin of nv2a_pb_metal.m pack16 */
static void pack16(const RenderTarget *rt, const uint32_t *row, uint16_t *o, uint32_t w)
{
    uint32_t f = rt->fmt & 0xFu, x;
    if (f == 0x1 || f == 0x2 || f == 0x3) {
        nv2a_surf_pack_row(f, (const uint8_t *)row, w, (uint8_t *)o);
        return;
    }
    for (x = 0; x < w; x++) {
        uint32_t c = row[x];
        o[x] = (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
    }
}

/* twin of nv2a_pb_metal.m fix32 */
static void fix32(const RenderTarget *rt, uint8_t *dst, uint32_t pitch, uint32_t h)
{
    uint32_t f = rt->fmt & 0xFu, y;
    if (f < 0x4 || f > 0x7)
        return;
    for (y = 0; y < h; y++)
        nv2a_surf_pack_row(f, dst + (size_t)y * pitch, rt->w, dst + (size_t)y * pitch);
}

/* rt's pixels read back: RGBA bytes of BGRA storage, the guest's X8R8G8B8
 * (D4), row 0 first (D5). */
static void read_px(RenderTarget *rt, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    uint32_t row_px, void *dst)
{
    st_read_fbo(rt->fbo);
    st_pack_buf(0);
    st_pack_row((GLint)row_px);
    glReadPixels((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    GLCK(GK_PRESENT, 1);
}

/* twin of nv2a_pb_metal.m write_back: 32-bit straight into guest memory at
 * its pitch, 16-bit a row at a time through pack16. */
static void write_back(RenderTarget *rt, uint32_t addr, uint32_t pitch)
{
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + addr;
    uint32_t bpp = pitch / rt->w, w = rt->w, y;

    if (bpp >= 4 && !(pitch & 3u)) {
        read_px(rt, 0, 0, w, rt->h, pitch / 4u, dst);
        st_pack_row(0);
        fix32(rt, dst, pitch, rt->h);
    } else if (bpp == 2) {
        static uint32_t *px;
        static size_t cap;
        size_t need = (size_t)w * rt->h;
        if (cap < need) {
            uint32_t *n = (uint32_t *)realloc(px, need * 4u);
            if (!n)
                return;
            px = n;
            cap = need;
        }
        read_px(rt, 0, 0, w, rt->h, 0, px);
        for (y = 0; y < rt->h; y++)
            pack16(rt, px + (size_t)y * w, (uint16_t *)(dst + (size_t)y * pitch), w);
    } else {
        return;
    }
    tex_cache_stale(addr, pitch * rt->h);
    s_writebacks++;
}

/* twin of nv2a_pb_metal.m host_readback: a scaled or padded rt read back
 * whole, hw x hh tightly packed. NULL on no memory. */
static const uint8_t *host_readback(RenderTarget *rt)
{
    static uint8_t *px;
    static size_t cap;
    size_t need = (size_t)rt->hw * rt->hh * 4u;
    if (cap < need) {
        uint8_t *n = (uint8_t *)realloc(px, need);
        if (!n)
            return NULL;
        px = n;
        cap = need;
    }
    read_px(rt, 0, 0, rt->hw, rt->hh, 0, px);
    return px;
}

/* twin of nv2a_pb_metal.m write_back_scaled: the host pixels averaged over
 * each n x n block of the guest columns (between the hor+ pads), so the
 * guest -- RECOMP_FB_DUMP, the title -- sees a w x h frame at its pitch. */
static void write_back_scaled(RenderTarget *rt, const uint8_t *px, uint32_t addr,
                              uint32_t pitch)
{
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + addr;
    uint32_t bpp = pitch / rt->w, w = rt->w, n = rt->n, y;
    uint32_t aw = rt->hw - rt->pad * n;   /* host columns from the guest's first */
    float sh = nv2a_occ_grid_read_shift(occ_grid_on(), rt->w, rt->h, rt->pad, rt->hw, rt->hh);

    px += (size_t)rt->pad * n * 4u;
    if (bpp >= 4) {
        nv2a_downscale_box32_grid(px, rt->hw * 4u, w, rt->h, n, sh, aw, rt->hh, dst, pitch);
        fix32(rt, dst, pitch, rt->h);
    } else if (bpp == 2) {
        static uint32_t *row;
        static uint32_t row_cap;
        if (row_cap < w) {
            uint32_t *nr = (uint32_t *)realloc(row, (size_t)w * 4);
            if (!nr)
                return;
            row = nr;
            row_cap = w;
        }
        for (y = 0; y < rt->h; y++) {
            uint16_t *o = (uint16_t *)(dst + (size_t)y * pitch);
            nv2a_downscale_box32_grid(px + (size_t)y * n * rt->hw * 4u, rt->hw * 4u, w, 1, n, sh,
                                      aw, rt->hh - y * n, (uint8_t *)row, w * 4u);
            pack16(rt, row, o, w);
        }
    } else {
        return;
    }
    tex_cache_stale(addr, pitch * rt->h);
    s_writebacks++;
}

/* twin of nv2a_pb_metal.m rt_sync: glReadPixels waits for the GPU itself. */
static void rt_sync(RenderTarget *rt, uint32_t pitch, enum nv2a_census_wb why)
{
    const uint8_t *px;
    if (!rt->tex || !rt->dirty || !pitch || pitch < rt->w * 2u)
        return;
    if (rt->hw == rt->w)
        write_back(rt, rt->addr, pitch);
    else if ((px = host_readback(rt)) != NULL)
        write_back_scaled(rt, px, rt->addr, pitch);
    rt->dirty = 0;
    rt_own_reset(rt);
    nv2a_census_wb(why, (uint64_t)pitch * rt->h);
}

/* twin of nv2a_pb_metal.m metal_sync_guest */
static void gles_sync_guest(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    RenderTarget *rt = NULL;
    uint32_t addr = nv2a_pb_dma_resolve(offset) & 0x07FFFFFFu;
    int i;

    if (s_failed || !s_up || !ready())
        return;
    for (i = 0; i < RT_MAX && !rt; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset && s_rt[i].w >= w && s_rt[i].h >= h)
            rt = &s_rt[i];
    if (!rt) {
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *c = &s_rt[i];
            if (c->tex && (c->addr & 0x07FFFFFFu) == addr && (!rt || c->last_use > rt->last_use))
                rt = c;
        }
    }
    if (rt && !rt_drop_if_stale(rt, "sync"))
        rt_sync(rt, pitch, NV2A_WB_SYNC);
}

/* ---- the smoke test's probe (tests/nv2a_backend_smoke) -------------------------- */

uint64_t nv2a_pb_gles_writebacks(void) { return s_writebacks; }

void nv2a_pb_gles_blit_stats(uint64_t *gpu, uint64_t *guest, unsigned *targets)
{
    int i;
    *gpu = s_blits_gpu;
    *guest = s_blits_guest;
    *targets = 0;
    for (i = 0; i < RT_MAX; i++)
        *targets += s_rt[i].tex != 0;
}

int nv2a_pb_gles_copy_state(uint32_t offset)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset)
            return !s_rt[i].copy ? 0 : s_rt[i].copy_flip == (uint32_t)s_presents ? 1 : 2;
    return -1;
}

int nv2a_pb_gles_shown(uint32_t offset, uint32_t *tw, uint32_t *th, uint32_t *sw, uint32_t *sh)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset) {
            *tw = s_rt[i].w;
            *th = s_rt[i].h;
            *sw = s_shown_w;
            *sh = s_shown_h;
            return 1;
        }
    return 0;
}

const uint8_t *nv2a_pb_gles_host_pixels(uint32_t offset, uint32_t *hw, uint32_t *hh)
{
    static uint8_t *px;
    static size_t cap;
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        size_t need = (size_t)rt->hw * rt->hh * 4u;
        if (!rt->tex || rt->offset != offset)
            continue;
        if (cap < need) {
            uint8_t *n = (uint8_t *)realloc(px, need);
            if (!n)
                return NULL;
            px = n;
            cap = need;
        }
        read_px(rt, 0, 0, rt->hw, rt->hh, 0, px);
        *hw = rt->hw;
        *hh = rt->hh;
        return px;
    }
    return NULL;
}

/* 1 when visibility tests count samples (fragment SSBOs, 4.2a), 0 when
 * they say visible or not (the smoke's occ case). */
int nv2a_pb_gles_occ_counts(void);

/* Losses so far (the smoke test's gles_lose case). */
uint64_t nv2a_pb_gles_losses(void) { return s_losses; }

/* ---- visibility tests (GET_REPORT) -------------------------------------------------
 *
 * Through the shared tracker (nv2a_occ_*), as Metal's, on GL occlusion
 * queries: GL_ANY_SAMPLES_PASSED_CONSERVATIVE, the only kind GLES 3.0 has,
 * so a query says visible or not, never how many samples. A query spans
 * framebuffer changes, and a clear is no sample, so a query is one GL query,
 * with a fence after it for the settle's wait.
 *
 * With fragment SSBOs (s_occ_count, 4.2a) each query also owns a counter
 * slot in s_occ_buf, zeroed at its begin; its draws run the counting
 * variants (occ_program), and a buffer-update barrier before the fence makes
 * the atomics visible to the map that reads the count. Without them, or
 * under gles_caps=floor, the tracker's boolean mode answers: a visible test
 * reads NV2A_OCC_VISIBLE.
 *
 * With EXT_buffer_storage (P4) the counters are mapped once, persistent and
 * coherent, and never zeroed: a slot only counts up, and a test's count is
 * its slot's value after it less the value before (q->base, the last value
 * read). On Mali the zeroing glBufferSubData and the read map each waited
 * on the draws still using the buffer, about 10 ms a demo flip apiece
 * (p4-prof1). The client only reads, after the test's fence and a
 * client-mapped barrier; a test dropped unread leaves its slot's base
 * unknown, and the next begin there reads it after the old fence.
 *
 * The fence. Put down at each test's end, the barrier and fence
 * cut Mali's render pass at every report: rd12 reports 42 times a flip, and
 * the test ends cost 5.8 ms of walker time a flip at 1x and 9.8 at 2x
 * (the phone's profile), each also a tile store and reload on the GPU. So a
 * test's end may only close its GL query (occ_close), and one barrier and
 * one fence (OccFence, shared and counted) then cover every test ended
 * since the last: put down where the pass ends anyway (a framebuffer
 * change, the flip) or where a result is waited for (the settle's wait,
 * occ_wait). The count read is the same, after the same barrier; only how
 * soon it can be read moves. That is the default when nothing waits for a
 * result (occ_settle_us 0, Android's default): a report there is settled
 * from its address's last count at the walk end whether or not its result
 * could have landed, and the late result amends it (nv2a_occ_settle).
 * With a settle budget the fence stays at each test's end, as before.
 * RECOMP_DEBUG=gles_occ_fence=test|pass|flip picks either way, or only the
 * flip and the waits. */
#define OCC_POOL (NV2A_OCC_PENDING * 3 + NV2A_OCC_SEG)
typedef struct OccFence {
    GLsync s;
    int    refs;          /* the tests whose fence or old fence it is */
    int    done;          /* seen signalled */
} OccFence;
typedef struct OccQuery {
    GLuint q;
    OccFence *fence;      /* the barrier and fence after its draws; NULL: not down yet */
    int    active, ended, lost;
    int    inexact;       /* a draw of it could not count (occ_program) */
    uint32_t base;        /* persistent counters: the slot's value before this test */
    int    base_ok;
    OccFence *old;        /* persistent counters: a dropped test's fence */
    struct OccQuery *next;
} OccQuery;
static OccQuery  s_qpool[OCC_POOL];
static OccQuery *s_qfree;
static int       s_qmade;
/* A test holds at most two references (fence, old), so 2 * OCC_POOL fences
 * are never all in use at once. */
static OccFence  s_ofence[OCC_POOL * 2 + 1];
static OccQuery *s_unfenced[OCC_POOL];   /* ended, no fence down after them yet */
static int       s_nunfenced;
enum { OCC_FENCE_TEST, OCC_FENCE_PASS, OCC_FENCE_FLIP };
static int       s_occ_fence = -1;
static int       s_occ_budget;   /* a settle budget is set: someone waits */
static GLuint    s_occ_buf;     /* OCC_POOL counters, s_occ_stride apart */
static const volatile GLuint *s_occ_map;   /* the persistent read mapping, or NULL */
static uint32_t  s_occ_stride;
static uint64_t  s_occ_inexact;

static void ot_add(int k, uint64_t t0)
{
    if (t0)
        s_ot[k] += nv2a_pb_cost_tick() - t0;
}

static uint32_t occ_slot(const OccQuery *q)
{
    return (uint32_t)(q - s_qpool) * s_occ_stride;
}

/* Where the fence goes, picked at the first test (occ_ready_on): the
 * tracker's settle budget is set by then. */
/* occ_bool, or the deterministic mode's visible/hidden rule
 * (nv2a_occ_boolean_pick). */
static int gles_occ_bool(void)
{
    return nv2a_occ_boolean_pick(recomp_env(RENV_OCC_BOOL), recomp_env_on(RENV_DETERMINISTIC));
}

static void occ_fence_pick(uint64_t settle_us)
{
    const char *e = recomp_env(RENV_GLES_OCC_FENCE);
    if (e && !strcasecmp(e, "test"))
        s_occ_fence = OCC_FENCE_TEST;
    else if (e && !strcasecmp(e, "pass"))
        s_occ_fence = OCC_FENCE_PASS;
    else if (e && !strcasecmp(e, "flip"))
        s_occ_fence = OCC_FENCE_FLIP;
    else
        s_occ_fence = settle_us ? OCC_FENCE_TEST : OCC_FENCE_PASS;
    s_occ_budget = settle_us != 0;
    fprintf(stderr, LOGP "visibility tests: fenced %s%s\n",
            s_occ_fence == OCC_FENCE_TEST ? "at each test's end"
            : s_occ_fence == OCC_FENCE_PASS ? "at the pass end, the flip or a wait"
                                            : "at the flip or a wait",
            e ? " (gles_occ_fence)" : "");
}

static void of_unref(OccFence *f)
{
    if (f && --f->refs == 0) {
        if (f->s)
            glDeleteSync(f->s);
        f->s = 0;
        f->done = 0;
        GLCK(GK_QUERY, 1);
    }
}

/* 1 when the fence has signalled; waits up to `ns` (flushing with
 * GL_SYNC_FLUSH_COMMANDS_BIT in `flags`). */
static int of_done(OccFence *f, GLbitfield flags, uint64_t ns)
{
    GLenum r;
    if (f->done)
        return 1;
    r = glClientWaitSync(f->s, flags, ns);
    GLCK(GK_QUERY, 1);
    if (r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED)
        f->done = 1;
    return f->done;
}

/* One barrier and fence after every test ended since the last. */
static void occ_fence_now(void)
{
    OccFence *f = NULL;
    uint64_t t0;
    size_t i;
    if (!s_nunfenced)
        return;
    t0 = nv2a_pb_cost_start();
    for (i = 0; i < sizeof s_ofence / sizeof s_ofence[0] && !f; i++)
        if (!s_ofence[i].refs)
            f = &s_ofence[i];
    if (s_occ_count) {
        glMemoryBarrier(s_occ_map ? GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT_EXT
                                  : GL_BUFFER_UPDATE_BARRIER_BIT);
        GLCK(GK_QUERY, 1);
    }
    f->s = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    f->done = 0;
    f->refs = s_nunfenced;
    GLCK(GK_QUERY, 1);
    for (i = 0; i < (size_t)s_nunfenced; i++)
        s_unfenced[i]->fence = f;
    s_nunfenced = 0;
    ot_add(OT_FENCE, t0);
}

/* A pass ends (another draw framebuffer): its tests' fence, under
 * gles_occ_fence=pass. */
static void occ_pass_end(void)
{
    if (s_nunfenced && s_occ_fence == OCC_FENCE_PASS)
        occ_fence_now();
}

/* The counters, made with the context (and again after a loss). */
static int occ_buf(void)
{
    GLint a = 0;
    if (s_occ_buf)
        return 1;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &a);
    s_occ_stride = a > 4 ? (uint32_t)a : 4u;
    glGenBuffers(1, &s_occ_buf);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, s_occ_buf);
    s_occ_map = NULL;
    if (gles_host_caps()->buffer_storage) {
        GLsizeiptr n = (GLsizeiptr)s_occ_stride * OCC_POOL;
        void *zero = calloc(1, (size_t)n);
        int i;
        /* DYNAMIC_STORAGE keeps the zeroing path usable if the map fails */
        glBufferStorageEXT(GL_SHADER_STORAGE_BUFFER, n, zero,
                           GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT_EXT
                           | GL_MAP_COHERENT_BIT_EXT | GL_DYNAMIC_STORAGE_BIT_EXT);
        free(zero);
        s_occ_map = (const volatile GLuint *)glMapBufferRange(
            GL_SHADER_STORAGE_BUFFER, 0, n,
            GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT);
        GLCK(GK_QUERY, 2);
        for (i = 0; i < OCC_POOL; i++) {
            s_qpool[i].base = 0;
            s_qpool[i].base_ok = 1;
            s_qpool[i].old = NULL;
        }
        if (!s_occ_map)
            fprintf(stderr, LOGP "visibility counters: no persistent map, zeroed per test\n");
    } else {
        glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)s_occ_stride * OCC_POOL, NULL,
                     GL_DYNAMIC_READ);
    }
    GLCK(GK_QUERY, 4);
    return s_occ_buf != 0;
}

static void occ_inexact(const char *why)
{
    static int said;
    OccQuery *q = (OccQuery *)s_occ_q;
    if (!q || q->inexact)
        return;
    q->inexact = 1;
    s_occ_inexact++;
    if (!said++)
        fprintf(stderr, LOGP "visibility test: a draw counts as visible or not only: %s"
                " (once)\n", why);
}

/* A query's end; its barrier and fence now under gles_occ_fence=test,
 * else later (occ_fence_now). */
static void occ_close(OccQuery *q)
{
    uint64_t t0 = nv2a_pb_cost_start();
    glEndQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE);
    GLCK(GK_QUERY, 1);
    q->active = 0;
    q->ended = 1;
    q->fence = NULL;
    s_unfenced[s_nunfenced++] = q;
    ot_add(OT_CLOSE, t0);
    if (s_occ_fence == OCC_FENCE_TEST)
        occ_fence_now();
}

static uint64_t occ_now_us(void *ctx)
{
    (void)ctx;
    return gles_host_now_us();
}

static void *occ_get(void *ctx)
{
    OccQuery *q;
    (void)ctx;
    if (s_qfree) {
        q = s_qfree;
        s_qfree = q->next;
    } else if (s_qmade < OCC_POOL) {
        q = &s_qpool[s_qmade++];
    } else {
        return NULL;
    }
    if (!q->q || q->lost) {
        q->q = 0;
        glGenQueries(1, &q->q);
        GLCK(GK_QUERY, 1);
    }
    q->fence = NULL;
    q->active = q->ended = q->lost = q->inexact = 0;
    return q;
}

static void occ_put(void *ctx, void *qv)
{
    OccQuery *q = (OccQuery *)qv;
    (void)ctx;
    if (!q)
        return;
    if (q == s_occ_q) {
        if (q->active && !q->lost) {
            if (s_occ_map) {
                occ_close(q);   /* a fence for the next begin's base read */
            } else {
                glEndQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE);
                GLCK(GK_QUERY, 1);
                q->active = 0;
            }
        }
        s_occ_q = NULL;
    }
    /* Not left in s_unfenced once free: a fence for it now (a dropped or
     * overflowed test only; a read one had its fence). */
    if (!q->lost && q->ended && !q->fence)
        occ_fence_now();
    if (s_occ_map && !q->lost && q->ended && q->base_ok == 2) {
        /* read: the base is the value read */
        q->base_ok = 1;
    } else if (s_occ_map && !q->lost && q->ended) {
        /* dropped unread: its draws may still be counting */
        q->base_ok = 0;
        of_unref(q->old);
        q->old = q->fence;
        q->fence = NULL;
    }
    if (q->fence && !q->lost)
        of_unref(q->fence);
    q->fence = NULL;
    q->active = 0;
    q->next = s_qfree;
    s_qfree = q;
}

static void occ_begin(void *ctx, void *qv)
{
    OccQuery *q = (OccQuery *)qv;
    (void)ctx;
    if (s_occ_q && s_occ_q != qv)
        occ_close((OccQuery *)s_occ_q);
    uint64_t t0;
    if (!ready() || q->lost)
        return;
    t0 = nv2a_pb_cost_start();
    if (s_occ_count) {
        static const GLuint zero;
        if (!occ_buf())
            return;
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, s_occ_buf, occ_slot(q), 4);
        GLCK(GK_QUERY, 1);
        if (!s_occ_map) {
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, occ_slot(q), 4, &zero);
            GLCK(GK_QUERY, 1);
        } else if (!q->base_ok) {
            if (q->old) {
                if (!q->old->done)
                    fence_wait(q->old->s);
                of_unref(q->old);
                q->old = NULL;
                GLCK(GK_QUERY, 1);
            }
            q->base = s_occ_map[occ_slot(q) / 4u];
            q->base_ok = 1;
        }
    }
    glBeginQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE, q->q);
    GLCK(GK_QUERY, 1);
    q->active = 1;
    s_occ_q = q;
    ot_add(OT_BEGIN, t0);
}

static void occ_end(void *ctx, void *qv)
{
    OccQuery *q = (OccQuery *)qv;
    (void)ctx;
    if (s_occ_q != qv)
        return;
    s_occ_q = NULL;
    if (q->lost || !q->active)
        return;
    occ_close(q);
}

/* A result once the query's fence has signalled: its commands are done, so
 * the GL query's own result is in too, and is read only where the count
 * needs it (no counters, or an inexact test). A test whose fence is not
 * down yet is pending, flush or not: what waits for it puts it down
 * (occ_wait). */
static int occ_result(void *ctx, void *qv, int flush_gpu, uint64_t *count)
{
    OccQuery *q = (OccQuery *)qv;
    GLuint r = 0;
    uint64_t t0;
    (void)ctx;
    if (q->lost || !q->ended) {
        /* gone with its context, or never begun: visible, as a fallback */
        *count = q->lost ? NV2A_OCC_VISIBLE : 0;
        return q->lost || !q->active;
    }
    if (!q->fence) {
        /* Ended but not fenced yet (pass or flip placement). With a settle
         * budget the tracker polls with flush and then waits: a fence now,
         * or the test would stay pending until the pass end. Without one
         * nothing waits, and the pass end fences it. */
        if (!flush_gpu || !s_occ_budget)
            return 0;
        occ_fence_now();
        if (!q->fence)
            return 0;
    }
    t0 = nv2a_pb_cost_start();
    if (!of_done(q->fence, 0, 0)) {
        if (flush_gpu) {
            glFlush();
            GLCK(GK_QUERY, 1);
        }
        ot_add(OT_RESULT, t0);
        return 0;
    }
    if (!(s_occ_count && s_occ_buf && s_occ_map) || q->inexact) {
        glGetQueryObjectuiv(q->q, GL_QUERY_RESULT, &r);
        GLCK(GK_QUERY, 1);
    }
    *count = r ? 1u : 0u;
    if (s_occ_count && s_occ_buf && s_occ_map) {
        uint32_t now = s_occ_map[occ_slot(q) / 4u];
        uint64_t c = (uint32_t)(now - q->base);
        if (q->inexact && r && !c)
            c = NV2A_OCC_VISIBLE;   /* as the map path: a floor */
        *count = c;
        q->base = now;
        q->base_ok = 2;   /* read; occ_put keeps it */
    } else if (s_occ_count && s_occ_buf) {
        /* The draws are done (the fence is past them), so the map waits
         * on nothing. An inexact test's count is a floor: when only its
         * uncounted draws passed, it reads visible, the boolean answer. */
        const GLuint *n;
        uint64_t c = 0;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, s_occ_buf);
        n = (const GLuint *)glMapBufferRange(GL_SHADER_STORAGE_BUFFER, occ_slot(q), 4,
                                             GL_MAP_READ_BIT);
        if (n) {
            c = *n;
            glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        }
        GLCK(GK_QUERY, 3);
        if (!n || (q->inexact && r && !c))
            c = r ? NV2A_OCC_VISIBLE : 0;
        *count = c;
    }
    ot_add(OT_RESULT, t0);
    return 1;
}

/* The settle's wait: the query's fence (put down now if it is not yet),
 * with a timeout. */
static int occ_wait(void *ctx, void *qv, uint64_t us)
{
    OccQuery *q = (OccQuery *)qv;
    uint64_t t0;
    int ok;
    (void)ctx;
    if (q->lost)
        return 1;
    if (!q->ended)
        return -1;
    if (!q->fence)
        occ_fence_now();
    t0 = nv2a_pb_cost_start();
    ok = of_done(q->fence, GL_SYNC_FLUSH_COMMANDS_BIT, us * 1000u);
    ot_add(OT_WAIT, t0);
    return ok;
}

static const struct nv2a_occ_ops s_occ_ops = {
    occ_get, occ_put, occ_begin, occ_end, occ_result, occ_now_us, NULL, occ_wait
};

static uint64_t occ_env_us(recomp_env_id id, uint64_t def)
{
    long v = recomp_env_int(id, (long)def);
    return v > 0 ? (uint64_t)v : 0;
}

/* twin of nv2a_pb_metal.m occ_ready_on */
static int occ_ready_on(void)
{
    if (!ready())
        return 0;
    if (!s_occ.ops) {
        nv2a_occ_init(&s_occ, &s_occ_ops, (uint8_t *)xbox_GetMemoryOffset());
        nv2a_occ_set_delay(&s_occ, occ_env_us(RENV_OCC_DELAY_US, 0));
        if (recomp_env(RENV_OCC_SETTLE_US))
            nv2a_occ_set_settle(&s_occ, occ_env_us(RENV_OCC_SETTLE_US, 0));
        else
            nv2a_occ_set_settle_auto(&s_occ, NV2A_OCC_SETTLE_US_HOST);
        occ_fence_pick(s_occ.settle_us);
        nv2a_occ_set_trace(&s_occ, recomp_env(RENV_ZPASS_TRACE) != NULL);
        nv2a_occ_set_spin(&s_occ, recomp_env(RENV_OCC_SETTLE_SPIN) != NULL);
        nv2a_occ_set_exact(&s_occ, recomp_env_on(RENV_DETERMINISTIC));
        nv2a_occ_set_pace(&s_occ, recomp_env(RENV_DET_PACE));
        /* RECOMP_DEBUG=occ_bool: the boolean answers on purpose, as on Metal
         * and D3D11. */
        s_occ_count = gles_host_caps()->frag_ssbo && !gles_occ_bool();
        nv2a_occ_set_boolean(&s_occ, !s_occ_count);
        if (s_occ_count)
            fprintf(stderr, LOGP "visibility tests: exact counts (fragment SSBO atomics under"
                    " early_fragment_tests)\n");
        else
            fprintf(stderr, LOGP "visibility tests: boolean (ANY_SAMPLES_PASSED_CONSERVATIVE),"
                    " a visible test reads as fully visible%s\n",
                    gles_occ_bool() ? " (occ_bool)" : " (no fragment SSBOs)");
    }
    return 1;
}

int nv2a_pb_gles_occ_counts(void)
{
    if (s_occ.ops)
        return s_occ_count;
    return s_up && gles_host_caps()->frag_ssbo && !gles_occ_bool();
}

static void gles_on_zpass(int enable)
{
    if (occ_ready_on())
        nv2a_occ_zpass(&s_occ, enable);
}

static void gles_on_zpass_clear(void)
{
    if (occ_ready_on())
        nv2a_occ_zpass_clear(&s_occ);
}

/* twin of nv2a_pb_metal.m metal_on_report: a flush, so the result can land
 * within the frame, when the test's fence is down already
 * (gles_occ_fence=test); else the flush would only cut the pass. */
static int gles_on_report(uint32_t va)
{
    if (!occ_ready_on())
        return 0;
    uint64_t t0;
    nv2a_occ_report(&s_occ, va, 0);
    if (s_occ_fence != OCC_FENCE_TEST)
        return 1;
    t0 = nv2a_pb_cost_start();
    glFlush();
    ot_add(OT_FLUSH, t0);
    GLCK(GK_QUERY, 1);
    return 1;
}

static void occ_settle(int flip)
{
    if (!s_occ.ops)
        return;
    if (flip)
        nv2a_occ_flip(&s_occ);
    else
        nv2a_occ_settle(&s_occ);
}

static void gles_on_poll(void)
{
    if (!s_up)
        return;
    life_service();
    if (s_released)
        return;
    if (s_occ.npend || s_occ.nret)
        occ_settle(0);
}

static int gles_on_report_pending(void)
{
    if (!s_occ.npend || !ready())
        return 0;
    nv2a_occ_poll(&s_occ, 0);
    return s_occ.npend;
}

/* ---- flip ----------------------------------------------------------------------- */

/* The window's frame: read into one of two pixel buffers at this flip and
 * shown from the other at the next (D9), so the flip never waits for the
 * GPU; RECOMP_DEBUG=gles_present=sync reads and shows it now. */
static GLuint   s_pbo[2];
static size_t   s_pbo_cap[2];
static uint32_t s_pbo_w[2], s_pbo_h[2];
static int      s_pbo_full[2];
static unsigned s_pbo_i;

static int present_sync(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_GLES_PRESENT);
        on = e && !strcasecmp(e, "sync");
        if (on)
            fprintf(stderr, LOGP "gles_present=sync: the window's frame is read at its flip\n");
    }
    return on;
}

/* The window's frame through a CPU-readable image (gles_host_cpu_image,
 * Android; P4): blitted into one of two at this flip, read through the
 * CPU's cache at the next. The pack buffers' map is uncached on Mali, and
 * the hand-off's copy out of it was ~6 ms a frame (p4-rdsplit).
 * RECOMP_DEBUG=gles_present=pbo keeps the pack buffers. */
typedef struct {
    GLuint   tex, fbo;
    void    *img;
    uint32_t w, h;
    GLsync   fence;
    int      full;
} CpuSlot;
static CpuSlot s_cpu[2];
static int     s_cpu_on = -1;

static void cpu_slot_free(CpuSlot *c, int gl)
{
    if (gl) {
        if (c->fence)
            glDeleteSync(c->fence);
        fbo_delete(c->fbo);
        tex_delete(c->tex);
    }
    gles_host_cpu_image_free(c->img);
    memset(c, 0, sizeof *c);
}

static int cpu_slot_make(CpuSlot *c, uint32_t w, uint32_t h)
{
    cpu_slot_free(c, 1);
    glGenTextures(1, &c->tex);
    st_unit(UNIT_UPLOAD);
    glBindTexture(GL_TEXTURE_2D, c->tex);
    GLCK(GK_PRESENT, 2);
    if (!(c->img = gles_host_cpu_image_new(w, h))) {
        cpu_slot_free(c, 1);
        return 0;
    }
    glGenFramebuffers(1, &c->fbo);
    st_draw_fbo(c->fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex, 0);
    GLCK(GK_PRESENT, 2);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        cpu_slot_free(c, 1);
        return 0;
    }
    c->w = w;
    c->h = h;
    return 1;
}

/* 1 when the frame went this way (and the previous one to the window). */
static int window_present_cpu(RenderTarget *rt, uint32_t cw, uint32_t ch)
{
    unsigned i = s_pbo_i, j = i ^ 1u;
    CpuSlot *c = &s_cpu[i], *o = &s_cpu[j];
    double t0 = gles_host_now_ms(), t1, t2;

    if (s_cpu_on < 0) {
        const char *e = recomp_env(RENV_GLES_PRESENT);
        s_cpu_on = !(e && !strcasecmp(e, "pbo"));
    }
    if (!s_cpu_on)
        return 0;
    if ((c->w != cw || c->h != ch) && !cpu_slot_make(c, cw, ch)) {
        fprintf(stderr, LOGP "no CPU-readable image: the readback stays on pack buffers\n");
        s_cpu_on = 0;
        cpu_slot_free(o, 1);
        return 0;
    }
    st_read_fbo(rt->fbo);
    st_draw_fbo(c->fbo);
    st_scissor(NULL);
    glBlitFramebuffer(0, 0, (GLint)cw, (GLint)ch, 0, 0, (GLint)cw, (GLint)ch,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (c->fence)
        glDeleteSync(c->fence);
    c->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GLCK(GK_PRESENT, 2);
    c->full = 1;
    t1 = gles_host_now_ms();
    s_rd_ms[0] += t1 - t0;
    if (o->full && o->img) {
        uint32_t pitch = 0;
        const void *px;
        if (o->fence) {
            fence_wait(o->fence);
            glDeleteSync(o->fence);
            o->fence = 0;
            GLCK(GK_PRESENT, 2);
        }
        px = gles_host_cpu_image_lock(o->img, &pitch);
        t2 = gles_host_now_ms();
        s_rd_ms[1] += t2 - t1;
        if (px) {
            xbox_FramebufferWindowPresentPixels(px, o->w, o->h, pitch, 4u);
            gles_host_cpu_image_unlock(o->img);
            s_rd_ms[2] += gles_host_now_ms() - t2;
            s_window_presents++;
        }
        o->full = 0;
    }
    s_pbo_i = j;
    return 1;
}

/* The window's frame without a readback (gles-backend 6.1): one
 * GPU-only image per presenter slot (gles_host_gpu_image_new), the frame
 * blitted into the back slot's at this flip and published there at the
 * next, its fence passed, as window_present_cpu hands its copy over a flip
 * late. The presenter's own GLES context samples the image
 * (fb_present_gles.c) and fences its draws, which ImageSlot waits for
 * before the slot is drawn into again. Android only; a presenter that takes
 * no images, or any RECOMP_DEBUG=gles_present value, keeps a readback. */
typedef struct {
    GLuint   tex, fbo;
    void    *img;
    uint32_t w, h;
    GLsync   fence;
} WinImage;
static WinImage s_wimg[3];
static int      s_wimg_pend = -1;   /* the slot drawn at the last flip, not yet published */
static int      s_wimg_on = -1;

static void wimg_free(WinImage *c, int gl)
{
    if (gl) {
        if (c->fence)
            glDeleteSync(c->fence);
        fbo_delete(c->fbo);
        tex_delete(c->tex);
    }
    gles_host_cpu_image_free(c->img);
    memset(c, 0, sizeof *c);
}

static int wimg_make(WinImage *c, uint32_t w, uint32_t h)
{
    wimg_free(c, 1);
    glGenTextures(1, &c->tex);
    st_unit(UNIT_UPLOAD);
    glBindTexture(GL_TEXTURE_2D, c->tex);
    GLCK(GK_PRESENT, 2);
    if (!(c->img = gles_host_gpu_image_new(w, h))) {
        wimg_free(c, 1);
        return 0;
    }
    glGenFramebuffers(1, &c->fbo);
    st_draw_fbo(c->fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex, 0);
    GLCK(GK_PRESENT, 2);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        wimg_free(c, 1);
        return 0;
    }
    c->w = w;
    c->h = h;
    return 1;
}

static void wimg_off(const char *why)
{
    int i;
    fprintf(stderr, LOGP "window images off (%s): the frame is read back\n", why);
    s_wimg_on = 0;
    for (i = 0; i < 3; i++)
        wimg_free(&s_wimg[i], 1);
    s_wimg_pend = -1;
}

/* 1 when the frame went this way (and the previous one to the window). */
static int window_present_image(RenderTarget *rt, uint32_t cw, uint32_t ch)
{
    double t0 = gles_host_now_ms(), t1;
    WinImage *c;
    int k;

    if (s_wimg_on < 0)
        s_wimg_on = !recomp_env(RENV_GLES_PRESENT);
    if (!s_wimg_on)
        return 0;
    if (s_wimg_pend >= 0) {
        WinImage *p = &s_wimg[s_wimg_pend];
        if (p->fence) {
            fence_wait(p->fence);
            glDeleteSync(p->fence);
            p->fence = 0;
            GLCK(GK_PRESENT, 2);
        }
        t1 = gles_host_now_ms();
        s_rd_ms[1] += t1 - t0;
        xbox_FramebufferWindowImagePublish(s_wimg_pend, gles_host_image_buffer(p->img), p->w,
                                           p->h);
        s_rd_ms[2] += gles_host_now_ms() - t1;
        s_window_presents++;
        s_wimg_pend = -1;
        t0 = gles_host_now_ms();
    }
    k = xbox_FramebufferWindowImageSlot();
    if (k == -2) {
        /* The presenter could not import an image: the readback from here. */
        wimg_off("the presenter could not import one");
        return 0;
    }
    if (k < 0 || k > 2) {
        /* The first answer decides: a presenter that takes none never will;
         * later, the window is closing. */
        if (!s_window_presents) {
            wimg_off("the window takes none");
            return 0;
        }
        return 1;
    }
    c = &s_wimg[k];
    if ((c->w != cw || c->h != ch || !c->img) && !wimg_make(c, cw, ch)) {
        wimg_off("no GPU image");
        return 0;
    }
    st_read_fbo(rt->fbo);
    st_draw_fbo(c->fbo);
    st_scissor(NULL);
    glBlitFramebuffer(0, 0, (GLint)cw, (GLint)ch, 0, 0, (GLint)cw, (GLint)ch,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (c->fence)
        glDeleteSync(c->fence);
    c->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GLCK(GK_PRESENT, 2);
    s_wimg_pend = k;
    s_rd_ms[0] += gles_host_now_ms() - t0;
    return 1;
}

static void window_present(RenderTarget *rt, uint32_t cw, uint32_t ch)
{
    size_t need = (size_t)cw * ch * 4u;
    unsigned i = s_pbo_i, j = i ^ 1u;
    double t0 = gles_host_now_ms(), t1, t2;

    if (present_sync()) {
        static uint8_t *px;
        static size_t cap;
        if (cap < need) {
            uint8_t *n = (uint8_t *)realloc(px, need);
            if (!n)
                return;
            px = n;
            cap = need;
        }
        read_px(rt, 0, 0, cw, ch, 0, px);
        xbox_FramebufferWindowPresentPixels(px, cw, ch, cw * 4u, 4u);
        s_window_presents++;
        return;
    }
    if (window_present_image(rt, cw, ch) || window_present_cpu(rt, cw, ch))
        return;
    if (!s_pbo[0]) {
        glGenBuffers(2, s_pbo);
        GLCK(GK_PRESENT, 1);
    }
    st_read_fbo(rt->fbo);
    st_pack_buf(s_pbo[i]);
    if (s_pbo_cap[i] < need) {
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)need, NULL, GL_STREAM_READ);
        s_pbo_cap[i] = need;
        GLCK(GK_PRESENT, 1);
    }
    st_pack_row(0);
    glReadPixels(0, 0, (GLsizei)cw, (GLsizei)ch, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GLCK(GK_PRESENT, 1);
    t1 = gles_host_now_ms();
    s_rd_ms[0] += t1 - t0;
    s_pbo_full[i] = 1;
    s_pbo_w[i] = cw;
    s_pbo_h[i] = ch;
    if (s_pbo_full[j]) {
        size_t n = (size_t)s_pbo_w[j] * s_pbo_h[j] * 4u;
        void *p;
        st_pack_buf(s_pbo[j]);
        p = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)n, GL_MAP_READ_BIT);
        GLCK(GK_PRESENT, 2);
        t2 = gles_host_now_ms();
        s_rd_ms[1] += t2 - t1;
        if (p) {
            xbox_FramebufferWindowPresentPixels(p, s_pbo_w[j], s_pbo_h[j], s_pbo_w[j] * 4u, 4u);
            s_rd_ms[2] += gles_host_now_ms() - t2;
            s_window_presents++;
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        s_pbo_full[j] = 0;
    }
    st_pack_buf(0);
    s_pbo_i = j;
}

/* RECOMP_TRACE=flip: one line a flip, as Metal's "[METAL] flip N batches B"
 * (the golden tools read the batches). */
static void flip_trace(uint32_t surface_offset)
{
    static int on = -1;
    static uint64_t p_draws, p_prog, p_skip, p_cull, p_clears, p_tex, p_up, p_occ, p_glc;
    if (on < 0)
        on = recomp_env(RENV_FLIP_LOG) != NULL;
    if ((on || recomp_env(RENV_ZPASS_TRACE)) && s_occ.reports && s_presents % 300 == 0) {
        nv2a_occ_summary(&s_occ, "[GLES]");
        fprintf(stderr, "[GLES] occ %s, %llu inexact tests\n",
                s_occ_count ? "counted" : "boolean", (unsigned long long)s_occ_inexact);
        if (s_grid_draws || s_grid_whole)
            fprintf(stderr, LOGP "occ_grid: %llu test draws on guest centres, %llu counted"
                    " whole\n", (unsigned long long)s_grid_draws,
                    (unsigned long long)s_grid_whole);
    }
    if (!on)
        return;
    fprintf(stderr, "[GLES] flip %llu batches %llu prog %llu skipped %llu culled %llu"
            " clears %llu tex %llu uploads %llu occ %llu gl %llu present 0x%08X\n",
            (unsigned long long)s_presents, (unsigned long long)(s_draws - p_draws),
            (unsigned long long)(s_draws_prog - p_prog),
            (unsigned long long)(s_draws_skipped - p_skip),
            (unsigned long long)(s_draws_culled - p_cull),
            (unsigned long long)(s_clears - p_clears), (unsigned long long)(s_draws_tex - p_tex),
            (unsigned long long)(s_tex_uploads - p_up),
            (unsigned long long)(s_occ.reports - p_occ), (unsigned long long)(s_glc - p_glc),
            surface_offset);
    p_draws = s_draws;
    p_prog = s_draws_prog;
    p_skip = s_draws_skipped;
    p_cull = s_draws_culled;
    p_clears = s_clears;
    p_tex = s_draws_tex;
    p_up = s_tex_uploads;
    p_occ = s_occ.reports;
    p_glc = s_glc;
}

/* The flip intervals and the window readback (D9: its CPU side, the
 * read's issue, the map of the previous frame and the hand-off) over the
 * 300-flip window flip_log reports, for P3's and P4's figures. */
#define FT_N 300
static struct {
    double last, ms[FT_N];
    int n;
    double read_ms, read_max;
    unsigned reads;
    double comp_ms, comp_max;              /* shader compiles and links */
    double gpu_ms, gpu_max;                /* the GPU timer (pb_cost) */
    unsigned gpu_n, gpu_disjoint;
} s_ft;
static void flip_times(void)
{
    double now = gles_host_now_ms();
    if (s_ft.last > 0.0 && s_ft.n < FT_N)
        s_ft.ms[s_ft.n++] = now - s_ft.last;
    s_ft.last = now;
    s_ft.comp_ms += s_comp_flip;
    if (s_comp_flip > s_ft.comp_max)
        s_ft.comp_max = s_comp_flip;
    s_comp_flip = 0.0;
}

/* RECOMP_TRACE=pb_cost: the GPU's time a flip (P4 5.1), one TIME_ELAPSED
 * query from flip to flip, read a few flips later without waiting. A
 * disjoint event (a frequency change, a preemption) drops the reading. */
#define GT_N 4
static GLuint   s_gt_q[GT_N];
static int      s_gt_open[GT_N];
static unsigned s_gt_i;
static int      s_gt_on = -1, s_gt_active;

static void gpu_timer_flip(void)
{
    unsigned k;
    if (s_gt_on < 0)
        s_gt_on = nv2a_pb_cost_on && gles_host_caps()->timer_query;
    if (!s_gt_on)
        return;
    if (!s_gt_q[0]) {
        glGenQueries(GT_N, s_gt_q);
        GLCK(GK_QUERY, 1);
    }
    if (s_gt_active) {
        glEndQuery(GL_TIME_ELAPSED_EXT);
        GLCK(GK_QUERY, 1);
        s_gt_open[s_gt_i] = 1;
        s_gt_i = (s_gt_i + 1u) % GT_N;
        s_gt_active = 0;
    }
    for (k = 0; k < GT_N; k++) {
        GLuint av = 0;
        GLuint64 ns = 0;
        GLint dj = 0;
        if (!s_gt_open[k])
            continue;
        glGetQueryObjectuiv(s_gt_q[k], GL_QUERY_RESULT_AVAILABLE, &av);
        GLCK(GK_QUERY, 1);
        if (!av)
            continue;
        glGetQueryObjectui64vEXT(s_gt_q[k], GL_QUERY_RESULT, &ns);
        glGetIntegerv(GL_GPU_DISJOINT_EXT, &dj);
        GLCK(GK_QUERY, 2);
        s_gt_open[k] = 0;
        if (dj) {
            s_ft.gpu_disjoint++;
            continue;
        }
        s_ft.gpu_ms += (double)ns / 1e6;
        if ((double)ns / 1e6 > s_ft.gpu_max)
            s_ft.gpu_max = (double)ns / 1e6;
        s_ft.gpu_n++;
    }
    if (!s_gt_open[s_gt_i]) {
        glBeginQuery(GL_TIME_ELAPSED_EXT, s_gt_q[s_gt_i]);
        GLCK(GK_QUERY, 1);
        s_gt_active = 1;
    }
}

static int ms_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void flip_times_log(void)
{
    double sum = 0.0, p95;
    int i;
    if (s_ft.n < 2)
        return;
    for (i = 0; i < s_ft.n; i++)
        sum += s_ft.ms[i];
    qsort(s_ft.ms, (size_t)s_ft.n, sizeof s_ft.ms[0], ms_cmp);
    p95 = s_ft.ms[(s_ft.n * 95) / 100 < s_ft.n ? (s_ft.n * 95) / 100 : s_ft.n - 1];
    fprintf(stderr, LOGP "present #%llu: %.1f flips/s, %.1f ms a flip (p95 %.1f, max %.1f);"
            " window readback %.2f ms a frame (max %.2f, %u frames); compiles %.1f ms"
            " (worst flip %.1f; program cache %u hits, %u misses, %u refused)\n",
            (unsigned long long)s_presents, 1000.0 * s_ft.n / sum, sum / s_ft.n, p95,
            s_ft.ms[s_ft.n - 1], s_ft.reads ? s_ft.read_ms / s_ft.reads : 0.0, s_ft.read_max,
            s_ft.reads, s_ft.comp_ms, s_ft.comp_max, s_pbc_hits, s_pbc_misses, s_pbc_refused);
    {
        /* The late flips, apart: a window of 59 flips/s can hide one 33 ms
         * flip a second, a missed vblank each, which a player sees and the
         * mean does not: over 25 ms is one missed vblank or
         * more, over 34 two or more. On its own line, so the one above keeps
         * the fields the bench tools read. */
        int over[3] = { 0, 0, 0 };
        for (i = 0; i < s_ft.n; i++) {
            over[0] += s_ft.ms[i] > 20.0;
            over[1] += s_ft.ms[i] > 25.0;
            over[2] += s_ft.ms[i] > 34.0;
        }
        fprintf(stderr, LOGP "present #%llu: late flips: %d over 20 ms, %d over 25, %d over 34;"
                " p99 %.1f ms\n", (unsigned long long)s_presents, over[0], over[1], over[2],
                s_ft.ms[(s_ft.n * 99) / 100 < s_ft.n ? (s_ft.n * 99) / 100 : s_ft.n - 1]);
    }
    warm_log();
    if (nv2a_pb_cost_on) {
        fprintf(stderr, LOGP "present #%llu: vertex streams a flip: %.1f one copy (%.1f with"
                " inputs decoded after it), %.1f packed, %.1f constant only; %.0f vertices (%.0f KB) for %.0f indices\n",
                (unsigned long long)s_presents,
                (double)s_vs_plans[0] / s_ft.n, (double)s_vs_plans[3] / s_ft.n,
                (double)s_vs_plans[1] / s_ft.n, (double)s_vs_plans[2] / s_ft.n, (double)s_vs_verts / s_ft.n,
                (double)s_vs_bytes / 1024.0 / s_ft.n, (double)s_vs_idx / s_ft.n);
        memset(s_vs_plans, 0, sizeof s_vs_plans);
        s_vs_verts = s_vs_bytes = s_vs_idx = 0;
    }
    if (nv2a_pb_cost_on) {
        /* the tick's rate against the host clock since the last line */
        static uint64_t tk0;
        static double ms0;
        uint64_t tk = nv2a_pb_cost_tick();
        double ms = gles_host_now_ms(), per = tk0 && tk > tk0 ? (ms - ms0) / (double)(tk - tk0)
                                                             : 0.0;
        int k;
        fprintf(stderr, LOGP "present #%llu: GPU %.2f ms a flip (max %.2f, %u flips,"
                " %u disjoint); visibility tests ms a flip: begin %.2f close %.2f fence %.2f result %.2f"
                " report flush %.2f settle wait %.2f; readback read %.2f map %.2f hand-off %.2f\n", (unsigned long long)s_presents,
                s_ft.gpu_n ? s_ft.gpu_ms / s_ft.gpu_n : 0.0, s_ft.gpu_max, s_ft.gpu_n,
                s_ft.gpu_disjoint, s_ot[OT_BEGIN] * per / s_ft.n, s_ot[OT_CLOSE] * per / s_ft.n,
                s_ot[OT_FENCE] * per / s_ft.n,
                s_ot[OT_RESULT] * per / s_ft.n, s_ot[OT_FLUSH] * per / s_ft.n,
                s_ot[OT_WAIT] * per / s_ft.n, s_rd_ms[0] / s_ft.n, s_rd_ms[1] / s_ft.n,
                s_rd_ms[2] / s_ft.n);
        s_rd_ms[0] = s_rd_ms[1] = s_rd_ms[2] = 0.0;
        for (k = 0; k < OT_N; k++)
            s_ot[k] = 0;
        tk0 = tk;
        ms0 = ms;
    }
    s_ft.n = 0;
    s_ft.read_ms = s_ft.read_max = 0.0;
    s_ft.reads = 0;
    s_ft.comp_ms = s_ft.comp_max = 0.0;
    s_ft.gpu_ms = s_ft.gpu_max = 0.0;
    s_ft.gpu_n = s_ft.gpu_disjoint = 0;
}

/* The state-call audit: GL calls a flip by kind over the window. */
static void glk_log(double flips)
{
    static uint64_t k0[GK_N];
    char line[512];
    int n, k;
    n = snprintf(line, sizeof line, LOGP "present #%llu: GL calls a flip by kind:",
                 (unsigned long long)s_presents);
    for (k = 0; k < GK_N && n > 0 && (size_t)n < sizeof line; k++) {
        if (s_glk[k] != k0[k])
            n += snprintf(line + n, sizeof line - (size_t)n, " %s %.0f", k_gk_name[k],
                          (double)(s_glk[k] - k0[k]) / flips);
        k0[k] = s_glk[k];
    }
    fprintf(stderr, "%s\n", line);
}

static void flip_log(uint32_t surface_offset, RenderTarget *rt)
{
    static uint64_t glc0;
    if (s_presents != 1 && (s_presents % 300) != 0)
        return;
    flip_times_log();
    fprintf(stderr, LOGP "present #%llu: surface 0x%08X (%s), %llu clears (%llu partial),"
            " %llu draws (%llu vertex-program, %llu textured), %llu skipped, %llu culled,"
            " %llu texture uploads, %llu rehashes, %llu changed, %llu write-backs,"
            " %llu decode syncs, %llu pitch-alias binds, %llu stale drops, %llu evictions"
            " lost, %llu grows; shaders %llu vs + %llu fs, %llu programs, %llu compile"
            " errors; %llu z-clears, %llu depth draws, %llu rt binds (%llu self copies,"
            " %llu window copies); %llu window presents; %llu ring waits; %.0f GL calls a"
            " flip; %llu context losses\n",
            (unsigned long long)s_presents, surface_offset, rt ? "drawn here" : "guest bytes",
            (unsigned long long)s_clears, (unsigned long long)s_partial_clears,
            (unsigned long long)s_draws, (unsigned long long)s_draws_prog,
            (unsigned long long)s_draws_tex, (unsigned long long)s_draws_skipped,
            (unsigned long long)s_draws_culled, (unsigned long long)s_tex_uploads,
            (unsigned long long)s_tex_rehash, (unsigned long long)s_tex_changed,
            (unsigned long long)s_writebacks, (unsigned long long)s_decode_syncs,
            (unsigned long long)s_pitch_alias_binds, (unsigned long long)s_stale_drops,
            (unsigned long long)s_evict_lost, (unsigned long long)s_grows,
            (unsigned long long)s_vs_compiled, (unsigned long long)s_fs_compiled,
            (unsigned long long)s_progs_linked, (unsigned long long)s_compile_errors,
            (unsigned long long)s_zclears, (unsigned long long)s_draws_z,
            (unsigned long long)s_rtt_binds, (unsigned long long)s_self_copies,
            (unsigned long long)s_win_copies, (unsigned long long)s_window_presents,
            (unsigned long long)s_ring_waits,
            (double)(s_glc - glc0) / (s_presents == 1 ? 1.0 : 300.0),
            (unsigned long long)s_losses);
    glc0 = s_glc;
    glk_log(s_presents == 1 ? 1.0 : 300.0);
    if (nv2a_tex_pack_stock_count())
        fprintf(stderr, LOGP "present #%llu: textures.stock %llu hits (%llu by level 0),"
                " %llu ASTC uploads (%.1f MB), %llu refused, %llu short chains decoded\n",
                (unsigned long long)s_presents,
                (unsigned long long)nv2a_tex_pack_stock_hits(),
                (unsigned long long)nv2a_tex_pack_stock_top_hits(),
                (unsigned long long)s_stock_uploads, (double)s_stock_bytes / 1048576.0,
                (unsigned long long)s_stock_refused,
                (unsigned long long)nv2a_tex_pack_stock_short());
    if (s_blits_gpu || s_blits_guest)
        fprintf(stderr, LOGP "present #%llu: 2D blits %llu target copies, %llu in guest"
                " memory\n", (unsigned long long)s_presents, (unsigned long long)s_blits_gpu,
                (unsigned long long)s_blits_guest);
    if (rt && rt->pad && aspect_trace()) {
        static uint64_t p_stretch;
        fprintf(stderr, LOGP "flip %llu hor+: target %ux%u pad %u (%ux%u host),"
                " %llu batches off-centre\n", (unsigned long long)s_presents,
                rt->w, rt->h, rt->pad, rt->hw, rt->hh,
                (unsigned long long)(s_draws_stretch - p_stretch));
        p_stretch = s_draws_stretch;
    }
}

/* RECOMP_DEBUG=gles_lose=<flip>: the context destroyed at that flip. */
static long lose_at(void)
{
    static long at = -2;
    if (at == -2)
        at = recomp_env_int(RENV_GLES_LOSE, -1);
    return at;
}

/* Every GL name of the lost context forgotten (none can be deleted), a
 * new context made, and the base objects again. The targets go with their
 * pixels; the next frame seeds new ones from guest memory. */
static void loss_rebuild(const char *why)
{
    unsigned lost_dirty = 0;
    int i;

    for (i = 0; i < RT_MAX; i++)
        lost_dirty += s_rt[i].tex && s_rt[i].dirty;
    s_losses++;
    s_gpu_stuck = 0;
    fprintf(stderr, LOGP "context lost (%s) at flip %llu: %u drawn targets lost, making a new"
            " one\n", why, (unsigned long long)s_presents, lost_dirty);
    warm_down();   /* its context shares with the old one: a new one at the next flip */
    gles_backend_objects_forget();
    if (!gles_host_recreate() || !base_objects()) {
        fprintf(stderr, LOGP "no new context: back to the CPU rasteriser\n");
        s_failed = 1;
        s_up = 0;
        pb_backend_demote("no OpenGL ES context after a loss");
        nv2a_pb_set_backend(nv2a_pb_cpu_backend());
        return;
    }
    s_black = solid_texture(0xFF000000u);
    s_magenta = solid_texture(NV2A_TEX_MAGENTA);
    s_black_cube = solid_cube(0xFF000000u);
    fprintf(stderr, LOGP "new context up: targets reseed from guest memory\n");
}

/* RECOMP_DEBUG=gles_host_dump=<prefix>: the frame as drawn, host size
 * (render.scale, the hor+ pads), every fb_dump_flips flip (20), as
 * metal_host_dump: <prefix>host_NNNNN.png by present count. A guest-size
 * dump (fb_dump) shows only the centre of a padded target. */
static int host_dump_due(void)
{
    static const char *prefix;
    static int every = -1;
    if (every < 0) {
        const char *e = recomp_env(RENV_FB_DUMP_FLIPS);
        prefix = recomp_env(RENV_GLES_HOST_DUMP);
        every = e ? atoi(e) : 0;
        if (every <= 0)
            every = 20;
    }
    return prefix && ((s_presents + 1) % (uint64_t)every) == 0;
}

static void host_dump(RenderTarget *rt, uint32_t hcw, uint32_t hch)
{
    const uint8_t *px = host_readback(rt);
    char path[1024];

    if (!px || !hcw || !hch)
        return;
    snprintf(path, sizeof path, "%shost_%05llu%s", recomp_env(RENV_GLES_HOST_DUMP),
             (unsigned long long)(s_presents + 1), img_dump_ext());
    /* RGBA bytes of BGRA storage: the guest's B, G, R, A, as Metal's read
     * of its BGRA texture; rows rt->hw wide, the alpha dropped. */
    img_dump_write(path, px, (size_t)rt->hw * 4u, hcw, hch, 4, 0);
}

/* twin of nv2a_pb_metal.m metal_flip. A scaled or padded frame goes to
 * the window at host size, (cw + 2 pad) n x ch n, as Metal's readback
 * mode hands it over. */
static void gles_flip(uint32_t surface_offset, uint32_t pitch)
{
    RenderTarget *rt = NULL;
    uint32_t addr = surface_offset ? nv2a_pb_dma_resolve(surface_offset) : 0;
    uint32_t cw = 0, ch = 0, hcw = 0, hch = 0;   /* the frame, guest and host */
    int win = 0;

    if (s_up && !s_released && gles_host_lost())
        loss_rebuild("a driver reset");
    else if (s_up && !s_released && s_gpu_stuck) {
        gles_host_force_loss();
        loss_rebuild("a fence that never signalled");
    }
    if (ready()) {
        rt = present_target(surface_offset);
        if (rt) {
            /* The frame's target size, for a HUD canvas on "frame". */
            nv2a_aspect_frame_publish(rt->w, rt->h);
            present_extent(rt, &cw, &ch);
            hcw = (cw + 2u * rt->pad) * rt->n;
            hch = ch * rt->n;
            s_shown_w = cw;
            s_shown_h = ch;
        }
        win = rt && xbox_FramebufferWindowRunning();
        gpu_timer_flip();
        occ_fence_now();   /* the frame's last tests (gles_occ_fence=pass, flip) */
        glFlush();
        GLCK(GK_OTHER, 1);
        occ_settle(1);
        if (rt && host_dump_due())
            host_dump(rt, hcw, hch);
        if (win && addr && pitch) {
            double t0 = gles_host_now_ms(), dt;
            window_present(rt, hcw, hch);
            dt = gles_host_now_ms() - t0;
            s_ft.read_ms += dt;
            if (dt > s_ft.read_max)
                s_ft.read_max = dt;
            s_ft.reads++;
        }
    }
    flip_times();
    s_presents++;
    flip_log(surface_offset, rt);
    flip_trace(surface_offset);
    /* gles_lose: after this flip's present, as a reset between two frames;
     * what this frame drew and nothing read back yet goes with it. */
    if (s_up && !s_released && (long)s_presents == lose_at()) {
        fprintf(stderr, LOGP "gles_lose=%ld: destroying the context\n", lose_at());
        gles_host_force_loss();
        loss_rebuild("gles_lose");
    }
    if (!pitch || !addr)
        return;
    xbox_FramebufferWindowSet(addr, pitch);
    if (win)
        return;
    xbox_FramebufferWindowPresent(addr, pitch);
}

/* twin of nv2a_pb_metal.m scale_drop: render.scale changed at this flip,
 * and every target and depth buffer was made at the old factor. Targets go
 * with the eviction's write-back, so the next one at that surface seeds
 * from what was drawn; after the present, so the frame being shown keeps
 * the targets it was drawn in. The texture cache stays (guest texels at
 * guest size). The copies (s_self, s_win) resize at their next use. */
static void scale_drop(void)
{
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->tex)
            continue;
        if (!rt_drop_if_stale(rt, "scale")) {
            rt_sync(rt, rt->pitch, NV2A_WB_SCALE);
            rt_free(rt);
        }
    }
    for (i = 0; i < ZONLY_MAX; i++)
        if (s_zonly[i].tex)
            zonly_free(&s_zonly[i]);
    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (!d->rb)
            continue;
        glDeleteRenderbuffers(1, &d->rb);
        memset(d, 0, sizeof *d);
    }
    /* Queries issued at the old scale are read at it: a count taken at 2x
     * divided by 1 would report four times the samples. Retired results go
     * unread (nv2a_occ_set_scale). */
    if (s_occ.ops) {
        occ_settle(0);
        nv2a_occ_set_scale(&s_occ, nv2a_host_render_scale());
    }
    fprintf(stderr, LOGP "render.scale=%u from this flip: targets dropped\n",
            nv2a_host_render_scale());
}

/* Live options are applied after the present, as Metal's (a frame drawn
 * at the old render.scale is shown at it); the ones this backend does not
 * draw are turned off again (opts_drop). */
static void gles_on_flip(uint32_t surface_offset, uint32_t pitch)
{
    unsigned changed;
    gles_flip(surface_offset, pitch);
    changed = nv2a_host_opts_apply();
    opts_drop(1);
    if ((changed & NV2A_OPT_SCALE) && s_up && !s_failed && ready())
        scale_drop();
    /* After the options: the list is queued at the settings drawn next. */
    warm_flip();
}

/* ---- the 2D engine ------------------------------------------------------------------ */

/* twin of nv2a_pb_metal.m blit_source */
static RenderTarget *blit_source(const struct nv2a_pb_blit *b)
{
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && !((rt->addr ^ b->src) & 0x07FFFFFFu) && !rt_drop_if_stale(rt, "blit"))
            return rt;
    }
    return NULL;
}

/* twin of nv2a_pb_metal.m blit_gpu */
static int blit_gpu(const struct nv2a_pb_blit *b, RenderTarget *src)
{
    RenderTarget *dst = NULL, *free_rt = NULL, *lru = NULL;
    uint32_t box[6];
    int i, whole;

    if (b->operation != NV09F_OP_SRCCOPY || b->src_pitch != src->pitch
            || b->dst_pitch < src->w * b->bpp || b->bpp != nv2a_surf_color_bytes(src->fmt)
            || nv2a_rt_overlap(b->src, src->pitch * src->h, b->dst, b->dst_pitch * src->h)
            || !nv2a_2d_host_box(b, src->w, src->h, src->pad, src->n, src->hw, src->hh, box))
        return 0;
    whole = !b->in_x && !b->in_y && !b->out_x && !b->out_y && b->w == src->w && b->h == src->h;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && !((rt->addr ^ b->dst) & 0x07FFFFFFu) && rt->w == src->w
                && rt->h == src->h && rt->hw == src->hw && rt->hh == src->hh
                && rt->pad == src->pad && rt->n == src->n && rt->pitch == b->dst_pitch
                && rt->fmt == src->fmt && !rt_drop_if_stale(rt, "blit")) {
            dst = rt;
            break;
        }
    }
    if (!dst && !whole)
        return 0;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt == dst || rt == src || !rt->tex
                || !nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, b->dst, b->dst_pitch * src->h))
            continue;
        if (!rt_drop_if_stale(rt, "overlap")) {
            rt_sync(rt, rt->pitch, NV2A_WB_BLIT);
            rt_free(rt);
        }
    }
    if (!dst) {
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            if (!rt->tex && !free_rt)
                free_rt = rt;
            if (rt != src && (!lru || rt->last_use < lru->last_use))
                lru = rt;
        }
        if (!free_rt) {
            free_rt = lru;
            if (!rt_drop_if_stale(free_rt, "evict")) {
                rt_sync(free_rt, free_rt->pitch, NV2A_WB_BLIT);
                rt_free(free_rt);
            }
        }
        if (!rt_texture_new(free_rt, src->hw, src->hh))
            return 0;
        dst = free_rt;
        dst->offset = b->dst_offset;
        dst->addr = b->dst;
        dst->w = src->w;
        dst->h = src->h;
        dst->hw = src->hw;
        dst->hh = src->hh;
        dst->pad = src->pad;
        dst->n = src->n;
        dst->pitch = b->dst_pitch;
        dst->fmt = src->fmt;
        if (dst->hw != dst->w)
            fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host), the 2D"
                    " blit copy of 0x%08X\n", dst->offset, dst->w, dst->h, dst->hw, dst->hh,
                    src->offset);
        else
            fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target, the 2D blit copy of"
                    " 0x%08X\n", dst->offset, dst->w, dst->h, src->offset);
    }
    rt_copy(src, box[0], box[1], dst, box[2], box[3], box[4], box[5]);
    s_tick++;
    dst->last_use = s_tick;
    dst->dirty = 1;
    dst->copy = 1;
    dst->copy_flip = (uint32_t)s_presents;
    /* Hor+: a whole copy holds the source's squeezed frame, as it holds its
     * pads; a partial one lands in what the twin held. */
    if (whole)
        dst->squeeze = src->squeeze;
    rt_own_reset(dst);
    return 1;
}

/* twin of nv2a_pb_metal.m metal_on_blit */
static void gles_on_blit(const struct nv2a_pb_blit *b)
{
    RenderTarget *src;
    uint64_t span = (uint64_t)(b->out_y + b->h) * b->dst_pitch;
    int i;

    if (!ready()) {
        nv2a_pb_blit_guest(b);
        return;
    }
    src = blit_source(b);
    if (src && blit_gpu(b, src)) {
        s_blits_gpu++;
        nv2a_census_event(NV2A_EV_BLIT_GPU);
        return;
    }
    if (src)
        rt_sync(src, src->pitch, NV2A_WB_BLIT);
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt == src || !rt->tex
                || !nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, b->dst, (uint32_t)span))
            continue;
        if (!rt_drop_if_stale(rt, "overlap")) {
            rt_sync(rt, rt->pitch, NV2A_WB_BLIT);
            rt_free(rt);
        }
    }
    nv2a_pb_blit_guest(b);
    tex_cache_stale(b->dst, (uint32_t)span);
    s_blits_guest++;
    nv2a_census_event(NV2A_EV_BLIT_GUEST);
}

/* ---- registration ---------------------------------------------------------------------- */

/* Every GL name this file holds, forgotten: after a loss they name nothing. */
static void gles_backend_objects_forget(void)
{
    int i;
    memset(s_rt, 0, sizeof s_rt);
    memset(s_dt, 0, sizeof s_dt);
    memset(s_zonly, 0, sizeof s_zonly);
    memset(&s_self, 0, sizeof s_self);
    memset(&s_win, 0, sizeof s_win);
    memset(s_tc, 0, sizeof s_tc);
    memset(s_tc_hint, 0, sizeof s_tc_hint);
    s_smp_n = 0;
    memset(s_vs, 0, sizeof s_vs);
    s_fs_n = 0;
    s_prog_n = s_prog_last = 0;
    sh_forget_all();
    s_black = s_magenta = s_black_cube = 0;
    s_vs_pass = s_fs_basic = s_fs_kill = 0;
    s_fs_snap[0] = s_fs_snap[1] = 0;
    memset(s_fs_alo, 0, sizeof s_fs_alo);
    s_grid_sh_n = 0;
    s_vao = s_ring = 0;
    s_ring_ptr = NULL;
    memset(s_pbo, 0, sizeof s_pbo);
    memset(s_pbo_cap, 0, sizeof s_pbo_cap);
    memset(s_pbo_full, 0, sizeof s_pbo_full);
    cpu_slot_free(&s_cpu[0], 0);   /* the images outlive the context; their names do not */
    cpu_slot_free(&s_cpu[1], 0);
    for (i = 0; i < 3; i++)
        wimg_free(&s_wimg[i], 0);
    s_wimg_pend = -1;
    s_vc1.ok = 0;
    s_pc_memo.ok = 0;
    s_vp_memo.ok = 0;
    s_wd_memo.ok = 0;
    s_ctx_gen++;   /* vs_cache's and fs_select's memos name the old shaders */
    for (i = 0; i < s_qmade; i++) {
        s_qpool[i].lost = 1;
        s_qpool[i].fence = NULL;
        s_qpool[i].active = 0;
    }
    s_occ_q = NULL;
    s_occ_buf = 0;
    s_occ_map = NULL;
    for (i = 0; i < OCC_POOL; i++)
        s_qpool[i].old = NULL;
    memset(s_ofence, 0, sizeof s_ofence);   /* the syncs went with the context */
    s_nunfenced = 0;
    s_ovar_n = 0;
    memset(s_gt_q, 0, sizeof s_gt_q);
    memset(s_gt_open, 0, sizeof s_gt_open);
    s_gt_active = 0;
    st_reset();
}

/* twin of nv2a_pb_metal.m metal_merge_placed: under Hor+ or
 * render.snap_2d, at a batch's END, whether the walker may hold it for a
 * merged list (nv2a_merge_placed). */
static int gles_merge_placed(int program)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    const VsEntry *ve;
    int n, i, rt = 0;

    if (!program || !v->depth_enable || !ready())
        return 0;
    ve = vs_cache();
    if (!ve)
        return 0;
    build_stages();
    for (n = 0; n < 4 && !rt; n++) {
        const Stage *t = &s_stage[n];
        if (!t->mode || t->mode == 4 || !t->offset)
            continue;
        for (i = 0; i < RT_MAX && !rt; i++)
            rt = s_rt[i].tex && !((s_rt[i].addr ^ t->offset) & 0x07FFFFFFu);
    }
    return nv2a_merge_placed(program, v->depth_enable, &ve->hp, rt);
}

/* The deterministic ring's idle call (a netplay wait): D3D11 redraws the
 * last frame and the overlay there; GLES does not yet (a gap, listed in
 * TASKS), so the window holds still until the partner's input comes. */
static void gles_on_idle(void)
{
    static int said;
    if (!said++)
        fprintf(stderr, LOGP "gap: the overlay (netplay's waiting note) is not redrawn while"
                " the guest waits\n");
}

static const struct nv2a_pb_backend s_gles_backend = {
    gles_on_clear,
    gles_on_zclear,
    gles_on_draw,
    gles_on_flip,
    gles_on_zpass,
    gles_on_zpass_clear,
    gles_on_report,
    gles_on_poll,
    1,                  /* writes_back: dumps read guest memory, after sync_guest */
    gles_sync_guest,
    1,                  /* merge_draws */
    gles_merge_placed,
    gles_on_blit,
    gles_on_report_pending,
    gles_on_idle,
};

/* The backend, or NULL when no context can be made (nv2a_pb_gles_why says
 * why): the smoke test and the registration below. */
const struct nv2a_pb_backend *nv2a_pb_gles_backend(void)
{
    if (!s_black && init()) {
        s_black = solid_texture(0xFF000000u);
        s_magenta = solid_texture(NV2A_TEX_MAGENTA);
        s_black_cube = solid_cube(0xFF000000u);
        opts_drop(1);
    }
    return s_failed ? NULL : &s_gles_backend;
}

const char *nv2a_pb_gles_why(void)
{
    return s_why;
}

/* RECOMP_PB_BACKEND=gles routes the executor here. Called once from the
 * executor's first method, on the ack thread, which the context is then
 * current on. */
void nv2a_pb_gles_register_from_env(void)
{
    if (pb_backend_is("gles")) {
        const struct nv2a_pb_backend *b = nv2a_pb_gles_backend();
        if (!b) {
            fprintf(stderr, "  [GPU] RECOMP_PB_BACKEND=gles: %s, staying on the CPU"
                    " rasteriser\n", s_why[0] ? s_why : "no context");
            /* The run is a cpu run now: the menu's labels and every
             * pb_backend_is("gles") follow the CPU that draws. */
            pb_backend_demote(s_why[0] ? s_why : "no context");
            return;
        }
        nv2a_pb_set_backend(b);
        fprintf(stderr, "  [GPU] RECOMP_PB_BACKEND=gles: executor draws through OpenGL ES\n");
    }
}

#endif /* XBOXRECOMP_PB_GLES */
