/**
 * A Metal backend for the pushbuffer executor (struct nv2a_pb_backend), the
 * macOS sibling of nv2a_pb_d3d11.c.
 *
 * The executor (src/kernel/nv2a_pb_exec.c) decodes the title's pushbuffer into
 * the state in nv2a_pb_state.h and calls the hooks of struct nv2a_pb_backend;
 * this file answers them with Metal instead of the CPU rasteriser:
 *
 *   on_clear  -> a render pass with loadAction Clear on the surface at
 *                color_offset (one MTLTexture per guest surface, grown to
 *                its largest clip); a clear of part of it (clip, clear
 *                rect) is a scissored draw of the clear colour
 *   on_draw   -> vertex-program batches through the program as MSL
 *                (d3d8_vsh_msl.c), pre-transformed (screen-space) ones through
 *                a pass-through vertex function; pixels through the register
 *                combiners as MSL (d3d8_combiners_msl.c) when they are
 *                programmed, else MODULATE. Four stages, textured from the
 *                shared decode (nv2a_backend_common.h).
 *   on_flip   -> commit and wait; with the CAMetalLayer window up
 *                (fb_present_metal.m, whose device and queue this backend
 *                adopts), blit the surface the walker picked for this flip
 *                (nv2a_pb_present_state) into the window's back slot and
 *                publish it: no CPU copy. Under metal_present=readback the
 *                texture is read back for the SDL renderer window
 *                (xbox_FramebufferWindowPresentPixels) as before.
 *   sync_guest -> write a surface back to guest memory when the executor
 *                dumps it (RECOMP_FB_DUMP and the report): the write-back is
 *                on demand (metal_writeback=lazy, default), since the title
 *                never reads its present surface; metal_writeback=always,
 *                metal_no_rtt or a read caught by metal_fb_guard write it at
 *                every flip.
 *
 * Opt-in: RECOMP_PB_BACKEND=metal (nv2a_pb_metal_register_from_env). The CPU
 * rasteriser stays the default and the oracle.
 *
 * Rules this file keeps (from the M1 plan):
 *  - Shaders are compiled at runtime (newLibraryWithSource) with fast math off,
 *    so float results match the CPU path's IEEE arithmetic.
 *  - Constant structs are float4/uint4 only on the MSL side; the C structs they
 *    mirror are checked with _Static_assert, as the HLSL ABI is in the D3D11
 *    backend.
 *  - Encoders begin lazily (first clear or draw on a surface) and end
 *    explicitly on a render-target change, before a readback and at the flip;
 *    every pass loads (loadAction Load) unless it starts with a clear.
 *  - Only the present surface is written back to guest memory, on demand
 *    (sync_guest, a texture decode that overlaps it, its eviction), or at
 *    every flip under metal_writeback=always.
 *  - Guest memory is touched on the executor's thread only: no completion
 *    handlers; a write-back waits for the command buffer and then copies.
 *
 * Depth/stencil and render-to-texture as the D3D11 backend (M2); visibility
 * tests (GET_REPORT) from Metal visibility results through the shared
 * tracker (M3, "Visibility tests" below). Near clipping needs nothing extra:
 * the vertex programs hand Metal clip-space positions (w kept, as for D3D11)
 * and the default MTLDepthClipModeClip clips at the near and far planes, as
 * D3D11's DepthClipEnable does. Not yet: swizzled render targets. The mip
 * LOD bias is a sample() argument (MsPsConsts.tex_bias), not a sampler
 * field, so every macOS takes the same path.
 *
 * Everything runs on the NV2A ack thread (or the smoke test's main thread).
 *
 * Off macOS this file compiles to nothing.
 */
#if defined(__APPLE__)

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stddef.h>
#include "recomp_env.h"
#include "pb_backend.h"
#include "img_dump.h"
#include "mem_stats.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include "nv2a_pb_state.h"
#include "nv2a_2d.h"
#include "nv2a_backend_common.h"
#include "nv2a_view.h"
#include "nv2a_bind_shadow.h"
#include "nv2a_pb_cost.h"
#include "nv2a_census.h"
#include "nv2a_stats.h"
#include "nv2a_tex_pack.h"
#include "nv2a_host_image.h"
#include "nv2a_tex_dump.h"
#include "d3d8_msl.h"
#include "nv2a_basic_msl.h"
#include "nv2a_scene_ao.h"
#include "nv2a_scene_ao_shaders.h"
#include "nv2a_hex_tile.h"   /* nv2a_hex_wrap_ok */
#include "metal_compile.h"
#ifdef XBOXRECOMP_ENHANCE
#include "nv2a_dbg_draw.h"
#endif
#if TARGET_OS_IPHONE
#include "host_lifecycle.h"
#include "host_time.h"
#endif
/* xbox_memory_layout.h pulls in the Win32 shim (BOOL, GetCurrentThread),
 * which collides with Objective-C and CoreServices: declare what is used. */
ptrdiff_t xbox_GetMemoryOffset(void);

#if __has_feature(objc_arc)
#error "nv2a_pb_metal.m is manual retain/release: build it without -fobjc-arc"
#endif

#define LOGP "[metal] "
/* Render targets at render.scale stay within Metal's 2D texture limit on
 * Apple GPUs (nv2a_host_size lowers the factor for a larger surface). */
#define METAL_MAX_DIM 16384u

extern void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch);
extern int  xbox_FramebufferWindowRunning(void);
extern void xbox_FramebufferWindowPresentPixels(const void *px, uint32_t w, uint32_t h,
                                                uint32_t pitch, uint32_t bpp);
/* The CAMetalLayer window (fb_present_metal.m): its device and queue, which
 * this backend adopts so the slot textures and the present pass share them,
 * and the back slot a frame is blitted into. */
extern int   xbox_FramebufferWindowMetal(void **device, void **queue);
extern void *xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h, unsigned n,
                                               uint32_t pad);
extern void  xbox_FramebufferWindowPublishTexture(void);
static int s_layer;                  /* the window takes GPU slot textures */
static void guard_open(void);        /* metal_fb_guard: open the pages before we touch them */
static int wb_always(void);
static uint64_t s_window_presents;   /* frames sent to the window (slot or readback) */

/* ---- shader ABI ------------------------------------------------------------
 *
 * The MSL side declares only float4/uint4 members, so its layout is the C
 * struct's by construction: every member 16-aligned, no implicit padding.
 * The asserts pin the C structs (nv2a_backend_common.h) to that layout. */

/* VpConsts (MSL): float4 c[3]; uint4 u[2]; */
_Static_assert(sizeof(struct nv2a_vp_consts) == 80, "nv2a_vp_consts is not 5 x 16 bytes");
/* A program's c[] (MSL constant float4 *c, buffer 1) is v->c as it is. */
_Static_assert(sizeof(((struct nv2a_pb_vsh *)0)->c) == NV2A_VS_MAX_CONSTANTS * 16,
               "vertex constants are not 192 float4");
_Static_assert(offsetof(struct nv2a_vp_consts, u) == 48, "nv2a_vp_consts.u moved");

/* PsConsts (MSL): float4 c0[8], c1[8], fc0, fc1, fog_color; uint4 atest
 * (x alpha_ref as float bits, y alpha_func, z alpha_test_enable, w fog_enable);
 * uint4 alpha_only; float4 tex_scale[4]; uint4 tex_mode; float4 bump[4];
 * float4 bumpls[4] (BUMPENVMAP); uint4 clip_mode (CLIPPLANE); float4 tex_oy,
 * occ_sh (occ_grid's moves). */
#define PS_AT(m, off) \
    _Static_assert(offsetof(struct nv2a_ps_consts, m) == (off), "nv2a_ps_consts." #m " moved")
PS_AT(c0, 0);
PS_AT(c1, 128);
PS_AT(fc0, 256);
PS_AT(fc1, 272);
PS_AT(fog_color, 288);
PS_AT(alpha_ref, 304);
PS_AT(alpha_func, 308);
PS_AT(alpha_test_enable, 312);
PS_AT(fog_enable, 316);
PS_AT(alpha_only, 320);
PS_AT(tex_scale, 336);
PS_AT(tex_mode, 400);
PS_AT(bump, 416);
PS_AT(bumpls, 480);
PS_AT(clip_mode, 544);
PS_AT(tex_oy, 560);
PS_AT(occ_sh, 576);
#undef PS_AT
_Static_assert(sizeof(struct nv2a_ps_consts) == 592, "nv2a_ps_consts size changed");

/* The MSL PsConsts: the shared constants plus Metal's own trailing float4
 * tex_bias (per stage mip LOD bias, passed to sample() as bias()). Kept out
 * of nv2a_ps_consts, whose size the D3D11 backend pins to NV2APSConstants. */
typedef struct {
    struct nv2a_ps_consts b;
    float tex_bias[4];
} MsPsConsts;
_Static_assert(offsetof(MsPsConsts, tex_bias) == 592 && sizeof(MsPsConsts) == 608,
               "MsPsConsts.tex_bias moved");
_Static_assert(sizeof(float) == 4 && sizeof(uint32_t) == 4, "alpha_ref is read as uint bits");

/* One expanded vertex of a pass-through batch: attributes 0, 3, 4, 9..12 as
 * float4, in this order (the MSL reads vb[vid * VTX_F4 + k]). */
#define VTX_F4 7
static const int s_vtx_attr[VTX_F4] = {0, 3, 4, 9, 10, 11, 12};

/* The basic library (fs_basic, vs_pass, the clears) and render.snap_2d's
 * fs_basic_snap, built when it first draws (fs_basic): nv2a_basic_msl.h. */
static const char s_msl[] = NV2A_MSL_BASIC;
static const char s_msl_snap[] = NV2A_MSL_BASIC_SNAP;
/* occ_grid's test function (nv2a_backend_common.h), built when a test
 * first draws above 1x. */
static const char s_msl_occ_grid[] = NV2A_MSL_OCC_GRID;

/* ---- device ---------------------------------------------------------------- */

static id<MTLDevice>               s_dev;
static id<MTLCommandQueue>         s_queue;
static id<MTLFunction>             s_vs_pass, s_fs_basic;
static id<MTLFunction>             s_vs_clear, s_fs_clear;
static id<MTLRenderPipelineState>  s_clear_pso[2];   /* partial clears: without, with depth */
static id<MTLCommandBuffer>        s_cmd;      /* the frame's, begun lazily */
static id<MTLRenderCommandEncoder> s_enc;      /* open pass, or nil */
static int                         s_failed;
static int                         s_unified;  /* shared textures readable */
static int                         s_bc;       /* BC1 and BC3 textures sample (pack entries) */
static int                         s_border;   /* samplers take a border colour */

/* Vertex and index rings, reset after every wait (flip or overflow). */
static id<MTLBuffer> s_vb, s_ib;
static NSUInteger    s_vb_size, s_vb_pos, s_ib_size, s_ib_pos;
static int           s_ring_stress = -1;   /* RECOMP_PB_RING_STRESS: every Nth batch overflows */
static uint32_t      s_ring_stress_n;

#define VIS_SLOTS 8192

static uint64_t s_presents, s_clears, s_draws, s_draws_skipped, s_draws_prog,
                s_draws_culled, s_draws_tex, s_tex_uploads, s_tex_rehash,
                s_tex_changed, s_flushes, s_writebacks, s_cmd_errors,
                s_draws_stretch,   /* hor+: batches placed off-centre (nv2a_aspect_place) */
                s_view_dups;       /* own view: batches drawn again into the band */

/* ---- render targets: one per guest surface --------------------------------- */

/* Depth/stencil buffers, one per zeta surface and size, as the D3D11
 * backend's: Depth32Float_Stencil8, so the test compares the same normalised
 * float z (depth units / zmax) the CPU path keeps, and the 8 stencil bits
 * are Z24S8's. Never read back to guest memory. */
#define DT_MAX 4
typedef struct {
    uint32_t       zeta, w, h;
    uint32_t       hw, hh;     /* host size: (w + 2 pad) x h at render.scale */
    uint32_t       pad;        /* hor+ padding, guest pixels a side (nv2a_host_pad) */
    unsigned       n;          /* the render.scale factor used */
    id<MTLTexture> tex;
    uint64_t       last_use;
    int            fresh;      /* contents undefined: the next pass clears */
    int            readable;   /* made with ShaderRead, for render.ao only */
} DepthTarget;

/* A post-process chain can draw more than 8 targets a frame (a glow chain
 * of small off-screen targets, the scene and the back buffers). With 8 the
 * LRU cycled them, every target was made again each frame, and an
 * off-screen one evicted between its draw and the pass that samples it
 * lost its pixels. 16 holds such a chain; it does not remove the limit. */
#define RT_MAX 16
typedef struct {
    uint32_t       offset;     /* color_offset, as the title set it */
    uint32_t       addr;       /* its guest address (nv2a_pb_dma_resolve) */
    uint32_t       w, h;       /* guest size: the cache key, the mapping */
    uint32_t       hw, hh;     /* host size: the texture, (w + 2 pad) * n x h * n */
    uint32_t       pad;        /* hor+ padding, guest pixels a side (nv2a_host_pad) */
    unsigned       n;          /* the render.scale factor used */
    id<MTLTexture> tex;
    uint64_t       last_use;
    DepthTarget   *dt;         /* the depth buffer its passes attach, or NULL */
    uint32_t       pitch;      /* the guest pitch it was made with */
    uint32_t       fmt;        /* the SET_SURFACE_FORMAT word it was drawn with */
    int            dirty;      /* drawn since its last write-back */
    int            presented;  /* ever picked by present_target */
    struct nv2a_rt_own own;    /* is the guest memory under it still its own */
    uint32_t       bar_flip[2]; /* hor+ band bars per third (nv2a_aspect_bar_mark) */
    int            copy;       /* made by a 2D blit (metal_on_blit), not drawn since */
    uint32_t       copy_flip;  /* the flip of the blit that last filled it */
    float          squeeze;    /* hor+: holds the wide frame squeezed, a pad's share (nv2a_rt_squeeze_src) */
    int            view_drawn; /* own view: the band below the frame drawn since the last flip */
} RenderTarget;

static RenderTarget  s_rt[RT_MAX];
static RenderTarget *s_enc_rt;   /* the target s_enc draws into */
static DepthTarget  *s_enc_dt;   /* and its depth attachment, or NULL */
static DepthTarget   s_dt[DT_MAX];
static uint64_t      s_tick;
static uint64_t      s_zclears, s_draws_z, s_rtt_binds, s_self_copies;
static uint64_t      s_stale_drops, s_retired, s_evict_lost;
static uint64_t      s_blits_gpu, s_blits_guest;   /* metal_on_blit */
static uint64_t      s_grows, s_partial_clears;   /* rt_grow, metal_on_clear */

/* Visibility tests (see "Visibility tests" below): the slot counting on the
 * open pass, opened by begin_pass and closed here. */
static void occ_pass_begin(void);
static void occ_pass_end(void);
static void occ_target(unsigned n);
static void occ_after_wait(void);
static id<MTLBuffer> s_vis;      /* visibility result slots, 8 bytes each */
static struct OccQuery *s_occ_q;     /* the query counting now, or NULL */
static struct nv2a_occ s_occ;        /* the tracker (defined below) */
static int s_occ_slot = -1;          /* its slot on s_enc */

/* RECOMP_TRACE=metal_prof: where on_flip's time goes, averaged over 300
 * flips: the wait for the frame's last command buffer, the GPU time of every
 * command buffer committed since the last flip, the host readback (scale > 1),
 * the guest write-back, the readback-mode window copy and hand-off, and the
 * layer-mode slot blit. Prints only. */
static int s_prof = -1;
#define PROF_CMDS 128
static id<MTLCommandBuffer> s_prof_cmd[PROF_CMDS];
static int s_prof_ncmd;
static struct {
    uint64_t n, flip, wait, gpu, hostrb, wb, winrb, winpush, blit, ncmd, hash;
} s_pa;

/* The last committed command buffer: a sync between flips waits for it when
 * nothing is open (a GET_REPORT commit may still be running). */
static id<MTLCommandBuffer> s_last_cmd;
static uint64_t s_decode_syncs;
static uint64_t s_pitch_alias_binds;   /* binds over a dirty target nv2a_rt_pitch_alias
                                          * decoded without a write-back */
static struct nv2a_pair_set s_pitch_alias_seen;   /* its RENV_METAL_TRACE pairs */

static uint64_t prof_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int prof_on(void)
{
    if (s_prof < 0)
        s_prof = recomp_env(RENV_METAL_PROF) != NULL;
    return s_prof;
}

/* A flip-phase timer: no clock reads unless metal_prof is on. */
static uint64_t prof_t(void)
{
    return prof_on() ? prof_now() : 0;
}

static void prof_add(uint64_t *acc, uint64_t t0)
{
    if (prof_on())
        *acc += prof_now() - t0;
}

/* metal_shaders: what the first use of a shader, pipeline or texture costs
 * the ack thread, per flip. The clocks are read always: a build is
 * rare and costs milliseconds, so two clock reads around it are noise. */
static int s_sh_trace = -1;
static struct { uint64_t lib_ns, pso_ns, tex_ns; unsigned lib, pso, tex; } s_sh_flip;

static int sh_trace(void)
{
    if (s_sh_trace < 0)
        s_sh_trace = recomp_env(RENV_METAL_SHADERS) != NULL;
    return s_sh_trace;
}

/* Each render encoder made, so a binding remembered against one is never
 * taken for another's (an address can come back after a release). */
static uint64_t s_enc_serial;
/* What vertex buffer 1 of the encoder s_vc1.enc holds: c[] at generation
 * s_vc1.gen while ok. */
static struct { uint64_t enc; uint32_t gen; int ok; } s_vc1;
static uint64_t s_c_uploads;   /* c[] writes to buffer 1; "consts" in the flip trace */
/* What the encoder s_bind.enc holds at vertex buffer 0 and fragment
 * textures and samplers 0-3, as the draw path last set them
 * (nv2a_bind_shadow.h). The command buffer retains what the encoder was
 * given, so no compared pointer is freed and reused while it lives. */
static struct nv2a_bind_shadow s_bind;

static void end_encoder(void)
{
    if (s_enc) {
        occ_pass_end();
        [s_enc endEncoding];
        [s_enc release];
        s_enc = nil;
    }
    s_enc_rt = NULL;
    s_enc_dt = NULL;
}

#if TARGET_OS_IPHONE
/* Command buffers committed and not yet completed, for the wait on the way
 * to the background (host_lifecycle.h): a buffer still running there
 * fails. The completed handler runs on a Metal thread. */
static int s_in_flight;

static void gpu_lifecycle(int suspend, uint64_t deadline_ns)
{
    if (!suspend)
        return;
    /* The gate is closed and flush counts before it checks the gate
     * (xbox_HostGateCount), so no new commit joins these. */
    while (__atomic_load_n(&s_in_flight, __ATOMIC_SEQ_CST) > 0
           && xbox_HostNowNs() < deadline_ns)
        xbox_HostSleepNs(1000000);
    if (__atomic_load_n(&s_in_flight, __ATOMIC_ACQUIRE) > 0)
        fprintf(stderr, LOGP "%d command buffer(s) still running at the background"
                " deadline\n", __atomic_load_n(&s_in_flight, __ATOMIC_ACQUIRE));
}
#endif

/* End the open pass, commit the frame's command buffer and (wait) block
 * until the GPU is done with it. After a wait the rings are free again. */
static void flush(int wait)
{
    end_encoder();
    if (!s_cmd) {
        if (wait) {
            /* Nothing open, but a flush(0) (an occlusion report's commit,
             * the AO timing split) may have left the last buffer running,
             * and it reads the rings: the next batch must not write over
             * them from 0 until it is done (the D3D11 ring wrap's sibling). Buffers on
             * one queue complete in order, so the last is enough. */
            if (s_last_cmd && [s_last_cmd status] < MTLCommandBufferStatusCompleted)
                [s_last_cmd waitUntilCompleted];
            s_vb_pos = 0;
            s_ib_pos = 0;
            s_flushes++;
        }
        return;
    }
#if TARGET_OS_IPHONE
    /* In the background a commit fails and may get the app ended: hold
     * here, with the buffer encoded, until the app is back. */
    xbox_HostGateCount(&s_in_flight);
    [s_cmd addCompletedHandler:^(id<MTLCommandBuffer> c) {
        (void)c;
        __atomic_sub_fetch(&s_in_flight, 1, __ATOMIC_ACQ_REL);
    }];
#endif
    [s_cmd commit];
    [s_last_cmd release];
    s_last_cmd = [s_cmd retain];
    if (wait) {
        [s_cmd waitUntilCompleted];
        if ([s_cmd status] == MTLCommandBufferStatusError) {
            s_cmd_errors++;
            if (s_cmd_errors <= 4)
                fprintf(stderr, LOGP "command buffer error: %s\n",
                        [[[s_cmd error] localizedDescription] UTF8String]);
        }
        s_vb_pos = 0;
        s_ib_pos = 0;
    }
    if (prof_on() && s_prof_ncmd < PROF_CMDS)
        s_prof_cmd[s_prof_ncmd++] = [s_cmd retain];
    [s_cmd release];
    s_cmd = nil;
    s_flushes++;
    if (wait)
        occ_after_wait();
}

/* s_cmd has the completed handler that wakes the occlusion settle's wait
 * (occ_pass_begin adds it to a buffer that takes a visibility slot). */
static int s_cmd_occ_wake;

static void ensure_cmd(void)
{
    if (!s_cmd) {
        s_cmd = [[s_queue commandBuffer] retain];
        s_cmd_occ_wake = 0;
    }
}

/* Open a pass on rt: with `clear`, loadAction Clear to c; else Load. The
 * pass attaches rt->dt when it has one; zmask (CLEAR_SURFACE's bit 0 depth,
 * bit 1 stencil) clears it to z / st, and a fresh buffer clears to the far
 * plane and stencil 0, where the CPU path starts its own. */
static void begin_pass(RenderTarget *rt, int clear, const double c[4],
                       unsigned zmask, float z, uint32_t st)
{
    MTLRenderPassDescriptor *rp;
    DepthTarget *dt = rt->dt;
    end_encoder();
    ensure_cmd();
    rt->dirty = 1;
    nv2a_rt_own_drawn(&rt->own, (uint32_t)s_presents);
    rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt->tex;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (clear) {
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
    } else {
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    }
    if (dt) {
        int zc = (zmask & 1u) || dt->fresh, sc = (zmask & 2u) || dt->fresh;
        rp.depthAttachment.texture = dt->tex;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.loadAction = zc ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.depthAttachment.clearDepth = (zmask & 1u) ? z : 1.0;
        rp.stencilAttachment.texture = dt->tex;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.loadAction = sc ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.stencilAttachment.clearStencil = (zmask & 2u) ? (st & 0xFFu) : 0u;
        dt->fresh = 0;
    }
    rp.visibilityResultBuffer = s_vis;
    s_enc = [[s_cmd renderCommandEncoderWithDescriptor:rp] retain];
    s_enc_serial++;
    s_enc_rt = rt;
    s_enc_dt = dt;
    occ_pass_begin();
}

static void begin_encoder(RenderTarget *rt, int clear, const double c[4])
{
    begin_pass(rt, clear, c, 0, 1.0f, 0);
}

static int init(void)
{
    static int tried;
    NSError *err = nil;
    id<MTLLibrary> lib;

    if (tried)
        return !s_failed;
    tried = 1;
    s_failed = 1;

    @autoreleasepool {
        void *wdev = NULL, *wq = NULL;
        /* The layer window was made before the guest started, with its own
         * device and queue: one device so its slots take this backend's
         * blits, one queue so a present pass runs after the blit it shows. */
        if (xbox_FramebufferWindowMetal(&wdev, &wq) && wdev && wq) {
            s_dev = [(id<MTLDevice>)wdev retain];
            s_queue = [(id<MTLCommandQueue>)wq retain];
            s_layer = 1;
        } else {
            s_dev = MTLCreateSystemDefaultDevice();
            if (s_dev)
                s_queue = [s_dev newCommandQueue];
        }
        if (!s_dev || !s_queue) {
            fprintf(stderr, LOGP "no Metal device\n");
            return 0;
        }
#if TARGET_OS_OSX
        s_unified = [s_dev hasUnifiedMemory] ? 1 : 0;
        s_border = 1;
#else
        /* iOS has no Managed storage. Every iPad GPU is unified, and the
         * Simulator, which reports hasUnifiedMemory = NO, works with Shared. */
        s_unified = 1;
        /* Border colours are an Apple7 (A14, M1) feature on iOS; an older
         * GPU clamps to the edge, as an unsupported colour does on a Mac. */
        s_border = [s_dev supportsFamily:MTLGPUFamilyApple7] ? 1 : 0;
        if (!s_border)
            fprintf(stderr, LOGP "no sampler border colours on this GPU:"
                    " border address modes clamp to the edge\n");
#endif
        /* Every Mac GPU samples BC; an iPad before the A-series GPUs that
         * report it does not, and its pack BC3 entries go up from the guest. */
#if TARGET_OS_OSX
        s_bc = 1;
#endif
        if (@available(macOS 11.0, iOS 16.4, *))
            s_bc = [s_dev supportsBCTextureCompression] ? 1 : 0;

        /* 16384 on every Mac and on the Apple3 (A9) iOS GPUs and later, the
         * lowest any build of this backend runs on: the frame's fit at
         * that, the D3D11 backend's at 11_0. */
        nv2a_host_set_max_dim(METAL_MAX_DIM);

        /* The shared options (metal_compile.h): fast math off, safe math,
         * the MSL 3.0 pin. */
        lib = metal_compile_library(s_dev, [NSString stringWithUTF8String:s_msl],
                                    "the base library", &err);
        if (!lib) {
            fprintf(stderr, LOGP "MSL compile failed: %s\n",
                    err ? [[err localizedDescription] UTF8String] : "?");
            return 0;
        }
        s_vs_pass = [lib newFunctionWithName:@"vs_pass"];
        s_fs_basic = [lib newFunctionWithName:@"fs_basic"];
        s_vs_clear = [lib newFunctionWithName:@"vs_clear"];
        s_fs_clear = [lib newFunctionWithName:@"fs_clear"];
        [lib release];
        if (!s_vs_pass || !s_fs_basic || !s_vs_clear || !s_fs_clear) {
            fprintf(stderr, LOGP "MSL functions missing\n");
            return 0;
        }

        /* The vertex ring is bounded by the 16-bit vertex range (65536
         * vertices are 1 MB per float4 stream); the index ring by the cap,
         * so any batch the walker accepts fits: three 32-bit list entries
         * per index at most. */
        s_vb_size = 16u << 20;
        s_ib_size = NV_MAX_INDICES * 3u * 4u;
        s_vb = [s_dev newBufferWithLength:s_vb_size options:MTLResourceStorageModeShared];
        s_ib = [s_dev newBufferWithLength:s_ib_size options:MTLResourceStorageModeShared];
        s_vis = [s_dev newBufferWithLength:VIS_SLOTS * 8u
                                   options:MTLResourceStorageModeShared];
        if (!s_vb || !s_ib || !s_vis) {
            fprintf(stderr, LOGP "buffer creation failed\n");
            return 0;
        }
#if TARGET_OS_IPHONE
        xbox_HostLifecycleHook(gpu_lifecycle);
#endif
        fprintf(stderr, LOGP "device up: %s (unified memory %d), fast math off; present %s,"
                " write-back %s\n", [[s_dev name] UTF8String], s_unified,
                s_layer ? "CAMetalLayer slots" : "texture readback",
                wb_always() ? "every flip" : "on demand");
    }
    s_failed = 0;
    return 1;
}

/* ---- surfaces --------------------------------------------------------------- */

static void rt_sync(RenderTarget *rt, uint32_t pitch, enum nv2a_census_wb why);
static void rt_free(RenderTarget *rt);

/* ---- render-target ownership (nv2a_backend_common.h) -------------------------
 *
 * A target is the title's surface only while the guest memory under it holds
 * what the backend last knew there. A title that frees a target's memory and
 * loads something else into it (a menu leaves 512x512 targets behind
 * whose megabytes the next level refills with textures and tables) would otherwise
 * get the old image sampled in place of its texels, or written back over
 * them. A stale target is dropped without a write-back. A/B:
 * RECOMP_DEBUG=rt_alias_check=0. */
static int alias_check_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_RT_ALIAS_CHECK);
        on = !(e && e[0] == '0');
    }
    return on;
}

/* The base for hashing a surface's guest bytes (the alias check) or
 * seeding a target from them. On det.pipe's render half the guest runs
 * meanwhile, and whether a target is dropped or written back must not
 * depend on when this thread gets here: nv2a_pb_pipe_read_base answers the
 * hand-off's copy, or guest memory at the next grant. Elsewhere guest
 * memory. */
static const uint8_t *rt_guest_bytes(uint32_t addr, uint32_t pitch, uint32_t h)
{
    uint64_t len = (uint64_t)pitch * h;
    return nv2a_pb_pipe_read_base(addr, len > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)len);
}

/* The alias check's bytes: on det.pipe's render half only what the
 * hand-off's copy holds (NULL otherwise, and the check is skipped: the
 * target counts as not rewritten). Waiting for the next grant instead would
 * stall the pipe at every flip on the frame buffers. Either way the answer
 * is fixed by the stream, not by when this thread gets here. */
static const uint8_t *rt_check_bytes(uint32_t addr, uint32_t pitch, uint32_t h)
{
    uint64_t len = (uint64_t)pitch * h;
    return nv2a_pb_pipe_held_base(addr, len > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)len);
}

static void rt_own_reset(RenderTarget *rt)
{
    const uint8_t *mem;
    uint64_t t;
    if (!alias_check_on() || !rt->pitch)
        return;
    mem = rt_check_bytes(rt->addr, rt->pitch, rt->h);
    if (!mem)
        return;
    guard_open();   /* our own read, not a title read */
    t = prof_t();
    nv2a_rt_own_reset(&rt->own, mem, rt->addr, rt->pitch, rt->h, (uint32_t)s_presents);
    prof_add(&s_pa.hash, t);
}

/* Drop rt when the title has rewritten its memory; 1 if it was dropped.
 * `why` names the caller for the log: bind, sync, evict, overlap, reuse. */
static int rt_drop_if_stale(RenderTarget *rt, const char *why)
{
    static int said;
    const uint8_t *mem;
    uint64_t t;
    int stale;

    if (!alias_check_on() || !rt->tex || !rt->pitch)
        return 0;
    mem = rt_check_bytes(rt->addr, rt->pitch, rt->h);
    if (!mem)
        return 0;
    guard_open();
    t = prof_t();
    stale = nv2a_rt_own_stale(&rt->own, mem, rt->addr, rt->pitch, rt->h, (uint32_t)s_presents);
    prof_add(&s_pa.hash, t);
    if (!stale)
        return 0;
    s_stale_drops++;
    if (said < 20 || recomp_env(RENV_METAL_TRACE)) {
        said++;
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target dropped (%s): the title"
                " rewrote its %u bytes; last drawn at flip %u, now %llu%s\n",
                rt->offset, rt->w, rt->h, why, rt->pitch * rt->h, rt->own.draw_flip,
                (unsigned long long)s_presents, said == 20 ? " (further drops: the"
                " present summary)" : "");
    }
    rt->dirty = 0;   /* the title's bytes win: no write-back */
    rt_free(rt);
    return 1;
}

/* render.ao's trigger (the passes are further down): here so a freed
 * target can leave it. The configuration is latched at each flip
 * (ao_flip): the menu thread may change it at any time, and a frame keeps
 * one value for its depth buffers and passes. */
static struct nv2a_ao_trig s_ao;
static struct nv2a_ao_cfg s_ao_cfg;   /* render.ao_*, as of the last flip */
static int s_ao_on;                   /* s_ao_cfg.on and the passes built */

static void rt_free(RenderTarget *rt)
{
    nv2a_ao_forget(&s_ao, rt);
    /* A presented target's bytes are what a new target at that surface seeds
     * from, as when every flip wrote it back. The eviction in surface() has
     * already written back any target it frees. */
    if (rt->dirty && rt->presented && rt_drop_if_stale(rt, "evict"))
        return;
    if (rt->dirty && rt->presented)
        rt_sync(rt, rt->pitch, NV2A_WB_FREE);
    if (s_enc_rt == rt)
        end_encoder();
    [rt->tex release];
    memset(rt, 0, sizeof *rt);
}

/* ---- depth textures -----------------------------------------------------
 *
 * A stage over a depth texture (nv2a_tex_depth_bits: D16, D24S8 and their
 * linear forms) is the NV2A's shadow-map read: the texel compared with the
 * stage's projected z under SET_SHADOW_DEPTH_FUNC, 1 or 0 out (the
 * combiner generators emit it, sample_compare). The guest bytes under such
 * a texture are a zeta surface never written back, so the zeta's own
 * buffer is bound, made readable, with a comparison sampler. Breakdown
 * draws three swizzled Z16 shadow maps a frame (two 512x512, one 256x256),
 * colour writes off, and reads them as D16 over the character and the
 * room. A depth texture with no buffer behind it (never drawn, or the
 * buffer of the pass being drawn) reads the far plane; with no far plane to
 * read either (its 1x1 could not be made) the draw is skipped, never given
 * a colour texture in a depth2d slot. As the D3D11 backend's
 * depth_texture. */
static int s_depth_tex_seen;     /* a depth texture was bound: buffers are made readable */
static id<MTLTexture> s_depth_far;   /* 1x1 depth 1.0 */
/* Per stage: 1 + the host compare function (nv2a_shadow_func_host) of a
 * shadow-map stage bound this draw, 0 for a plain stage: the sampler's
 * compareFunction and its key. */
static int s_stage_cmp[4];

/* d made again with ShaderRead, its depth kept (a blit between the two),
 * so a shadow map read in the frame that drew it keeps its picture. */
static int depth_readable(DepthTarget *d)
{
    MTLTextureDescriptor *td;
    id<MTLTexture> nt;
    id<MTLBlitCommandEncoder> b;

    if (d->readable)
        return 1;
    td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                            width:d->hw
                                                           height:[d->tex height]
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    nt = [s_dev newTextureWithDescriptor:td];
    if (!nt)
        return 0;
    end_encoder();
    ensure_cmd();
    b = [s_cmd blitCommandEncoder];
    [b copyFromTexture:d->tex toTexture:nt];
    [b endEncoding];
    [d->tex release];
    d->tex = nt;
    d->readable = 1;
    d->fresh = 0;
    return 1;
}

/* The depth buffer for the zeta surface now set, at w x h; made on first
 * use (fresh), the least recently used one giving way when all are taken. */
static DepthTarget *depth_target(uint32_t w, uint32_t h)
{
    uint32_t zeta = nv2a_pb_vsh_state()->zeta_offset;
    DepthTarget *e = NULL, *lru = &s_dt[0];
    MTLTextureDescriptor *td;
    int i;

    /* render.ao and a depth texture sample the buffer: ShaderRead only
     * then, since it can cost the buffer's lossless compression, so stock
     * keeps the usage it always had. One made before the option was turned
     * on (at the last flip) or the first depth texture was seen is made
     * again readable, its depth kept (depth_readable). */
    int readable = s_ao_on || s_depth_tex_seen;
    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (d->tex && d->zeta == zeta && d->w == w && d->h == h && readable && !d->readable)
            depth_readable(d);
        if (d->tex && d->zeta == zeta && d->w == w && d->h == h) {
            d->last_use = s_tick;
            return d;
        }
        if (!d->tex && !e)
            e = d;
        if (d->last_use < lru->last_use)
            lru = d;
    }
    if (!e) {
        e = lru;
        if (s_enc_dt == e)
            end_encoder();
        for (i = 0; i < RT_MAX; i++)
            if (s_rt[i].dt == e)
                s_rt[i].dt = NULL;
        [e->tex release];
        memset(e, 0, sizeof *e);
    }
    e->pad = nv2a_host_pad(w, h);
    e->n = nv2a_host_size(w + 2u * e->pad, h, nv2a_host_render_scale(), METAL_MAX_DIM,
                          &e->hw, &e->hh);
    /* Armed for the own view, the band below the frame needs its own depth
     * (nv2a_host_view_band): every buffer is made twice as tall, the frame's
     * depth in its top half as before. */
    td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                            width:e->hw
                                                           height:e->hh * nv2a_host_view_band_for(w, h)
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | (readable ? MTLTextureUsageShaderRead : 0);
    td.storageMode = MTLStorageModePrivate;
    e->tex = [s_dev newTextureWithDescriptor:td];
    if (!e->tex) {
        nv2a_host_target_fail("depth buffer", e->hw, e->hh, e->n);
        return NULL;
    }
    e->readable = readable;
    e->zeta = zeta;
    e->w = w;
    e->h = h;
    e->last_use = s_tick;
    e->fresh = 1;
    if (e->hw != w)
        fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer (%ux%u host)\n",
                zeta, w, h, e->hw, e->hh);
    else
        fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer\n", zeta, w, h);
    return e;
}

/* A BGRA8 colour texture of hw x hh host pixels, as every target is made;
 * band 2 (nv2a_host_view_band_for) makes it twice as tall, the own view's
 * band below the frame. Every other path addresses the top hw x hh only. */
static id<MTLTexture> rt_texture_new(uint32_t hw, uint32_t hh, uint32_t band)
{
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:hw
                                                          height:hh * band
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    /* Managed only for a discrete GPU (Intel Macs); deprecated on 27. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#if TARGET_OS_OSX
    td.storageMode = s_unified ? MTLStorageModeShared : MTLStorageModeManaged;
#else
    td.storageMode = MTLStorageModeShared;
#endif
#pragma clang diagnostic pop
    return [s_dev newTextureWithDescriptor:td];
}

/* tex (w x h guest, hw x hh host) from the guest's bytes at addr when the
 * surface is 32-bit, as the CPU path draws over whatever memory holds; 0 when
 * it is not (the texture is left as made). */
static int rt_seed(id<MTLTexture> tex, uint32_t addr, uint32_t pitch, uint32_t w,
                    uint32_t h, uint32_t pad, uint32_t hw, uint32_t hh)
{
    const uint8_t *src;

    if (pitch < w * 4u)
        return 0;
    src = rt_guest_bytes(addr, pitch, h) + addr;
    guard_open();   /* our own read of the seed is not a title read */
    if (hw == w) {
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0
                 withBytes:src bytesPerRow:pitch];
    } else {
        /* Scaled or padded: the guest bytes, each pixel an n x n block,
         * centred; the hor+ pads start black (calloc). */
        unsigned n = hw / (w + 2u * pad);
        uint8_t *up = (uint8_t *)calloc((size_t)hw * hh, 4u);
        if (up) {
            nv2a_upscale_nearest32(src, pitch, w, h, n, up + (size_t)pad * n * 4u, hw * 4u);
            [tex replaceRegion:MTLRegionMake2D(0, 0, hw, hh) mipmapLevel:0
                     withBytes:up bytesPerRow:hw * 4u];
            free(up);
        }
    }
    return 1;
}

/* rt made w x h (guest pixels), what it holds kept at its top left: the
 * D3D11 backend's rt_grow. The new area is seeded from the guest bytes, as a
 * new target is; replaceRegion runs now and the blit of the old contents
 * later on the GPU, so the blit wins where both write. A blit cannot
 * rescale: when the larger size takes another host factor (past
 * METAL_MAX_DIM), rt is written back first and the whole texture seeded. */
static int rt_grow(RenderTarget *rt, uint32_t w, uint32_t h)
{
    static int said;
    id<MTLTexture> tex;
    uint32_t hw, hh, pad;
    unsigned n;
    int keep;

    pad = nv2a_host_pad(w, h);
    n = nv2a_host_size(w + 2u * pad, h, nv2a_host_render_scale(), METAL_MAX_DIM, &hw, &hh);
    keep = rt->pad == pad && rt->hw == (rt->w + 2u * pad) * n && rt->hh == rt->h * n;
    if (!keep)
        rt_sync(rt, rt->pitch, NV2A_WB_GROW);
    /* An encoder must not outlive its attachment's swap, and the passes
     * below need none open. */
    end_encoder();
    tex = rt_texture_new(hw, hh, nv2a_host_view_band_for(w, h));
    if (!tex) {
        nv2a_host_target_fail("render target", hw, hh, n);
        return 0;
    }
    if (!rt_seed(tex, rt->addr, rt->pitch, w, h, pad, hw, hh)) {
        /* A new texture's contents are undefined: a 16-bit surface's margin
         * starts black, as D3D11's does. */
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLRenderCommandEncoder> e;
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        ensure_cmd();
        e = [s_cmd renderCommandEncoderWithDescriptor:rp];
        [e endEncoding];
    }
    if (keep) {
        id<MTLBlitCommandEncoder> b;
        ensure_cmd();
        b = [s_cmd blitCommandEncoder];
        [b copyFromTexture:rt->tex sourceSlice:0 sourceLevel:0
              sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(rt->hw, rt->hh, 1)
                 toTexture:tex destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    if (said++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target grown to %ux%u\n",
                rt->offset, rt->w, rt->h, w, h);
    [rt->tex release];   /* an encoded command keeps its own reference */
    rt->tex = tex;
    rt->w = w;
    rt->h = h;
    rt->hw = hw;
    rt->hh = hh;
    rt->pad = pad;
    rt->n = n;
    rt->squeeze = 0.0f;   /* grown, it holds a frame of its own (nv2a_rt_squeeze_src) */
    /* The cached depth buffer is the old size; begin_pass would attach it to
     * the larger colour texture. The next depth draw attaches one at the
     * grown size (depth_target), fresh. */
    rt->dt = NULL;
    rt_own_reset(rt);
    s_grows++;
    return 1;
}

/* The render target for the surface at color_offset, at least the size of
 * its clip extent (the D3D11 backend's rule), made on first use. A new one
 * starts from the guest's bytes (rt_seed). */
/* The colour side of a depth-only pass: a draw with no colour surface
 * (SET_SURFACE_COLOR_OFFSET 0; Breakdown's shadow-map passes, into
 * swizzled Z16 zeta surfaces with colour writes masked) still runs under a
 * target, so its depth lands in the zeta's buffer and a depth texture over
 * it can read it (depth_texture). Never in s_rt: not presented, written
 * back, sampled or matched to guest memory; its colour writes are masked
 * whatever the mask says (pipeline). Two, at their clips' sizes:
 * Breakdown's maps are 512x512 and 256x256 in one frame. As the D3D11
 * backend's s_zonly. */
#define ZONLY_MAX 2
static RenderTarget s_zonly[ZONLY_MAX];

static int is_zonly(const RenderTarget *rt)
{
    return rt >= s_zonly && rt < s_zonly + ZONLY_MAX;
}

static void zonly_free(RenderTarget *z)
{
    if (s_enc_rt == z)
        end_encoder();
    [z->tex release];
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
                            METAL_MAX_DIM);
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
        z->pad = nv2a_host_pad(w, h);
        z->n = nv2a_host_size(w + 2u * z->pad, h, n, METAL_MAX_DIM, &z->hw, &z->hh);
        z->tex = rt_texture_new(z->hw, z->hh, nv2a_host_view_band_for(w, h));
        if (!z->tex) {
            nv2a_host_target_fail("depth-only surface", z->hw, z->hh, z->n);
            return NULL;
        }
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
    if (!w || !h || w > 4096 || h > 4096)
        return NULL;
    s_tick++;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && rt->offset == g->color_offset && rt->w == w && rt->h == h) {
            /* First use this flip of a target the title may have rewritten:
             * a stale one is made again from the title's bytes, which the
             * GPU would draw over. */
            if (rt_drop_if_stale(rt, "reuse"))
                break;
            rt->last_use = s_tick;
            rt->fmt = g->format;
            rt->copy = 0;
            return rt;
        }
    }
    /* The same surface under another clip extent: one target per surface,
     * as large as any clip it was drawn with (D3D11's rule, toolkit
     * 4773a01). A title can draw its 640x480 back buffer with clips of
     * 640x464, 623x401, 159x344 and more in one frame; a target per extent
     * made the overlap rule below write back and retire one at every clip
     * change (a GPU wait, and at render.scale > 1 the box filter's loss),
     * and a flip found no target of the frame's size. Draws map guest pixels
     * to NDC through rt->w/h, so a larger target keeps every position; a
     * clear covers only its clear rect or clip (metal_on_clear) and a flip
     * shows only the frame's extent (present_extent). Another pitch at the
     * same offset is a new allocation, not another clip: it gets a target of
     * its own and the overlap rule retires this one. */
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
    /* No two live targets share memory: one the new target overlaps is
     * written back first (the seed below then reads what was drawn) or,
     * if the title rewrote it, dropped. */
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
        /* What was drawn goes to guest memory first, presented or not: a
         * later pass that samples this surface decodes it from there
         * (tex_bind) or seeds a new target from it. A target the title
         * rewrote is dropped instead (its bytes win). */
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
    n = nv2a_host_size(w + 2u * pad, h, nv2a_host_render_scale(), METAL_MAX_DIM, &hw, &hh);
    free_rt->tex = rt_texture_new(hw, hh, nv2a_host_view_band_for(w, h));
    if (!free_rt->tex) {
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
    rt_own_reset(free_rt);   /* the bytes the seed reads, or would */
    rt_seed(free_rt->tex, free_rt->addr, g->pitch, w, h, pad, hw, hh);
    if (hw != w)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host)\n",
                g->color_offset, w, h, hw, hh);
    else
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target\n",
                g->color_offset, w, h);
    return free_rt;
}

static id<MTLDepthStencilState> depth_state(int depth, int stencil);

/* The partial-clear pipeline for a pass with (dt) or without a depth
 * attachment, made on first use; nil if it cannot be made. */
static id<MTLRenderPipelineState> clear_pso(int dt)
{
    static int failed[2];
    MTLRenderPipelineDescriptor *pd;
    NSError *err = nil;

    if (s_clear_pso[dt] || failed[dt])
        return s_clear_pso[dt];
    pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = s_vs_clear;
    pd.fragmentFunction = s_fs_clear;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    if (dt) {
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    }
    s_clear_pso[dt] = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    [pd release];
    if (!s_clear_pso[dt]) {
        failed[dt] = 1;
        fprintf(stderr, LOGP "partial-clear pipeline failed (%s): a partial clear clears"
                " the whole target\n", err ? [[err localizedDescription] UTF8String] : "?");
    }
    return s_clear_pso[dt];
}

/* A colour clear covers its clear rect, else its clip (nv2a_clear_box), as on
 * D3D11 and the CPU path: one target serves every clip of its surface
 * (rt_grow). A load action clears a whole attachment, so a box that is the
 * whole target keeps it, and a smaller one is a full-screen triangle of the
 * clear colour under a scissor, in a loading pass. */
static void metal_on_clear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    RenderTarget *rt;
    double c[4];
    uint32_t argb;
    uint32_t b[4];
    id<MTLRenderPipelineState> pso;

    if (!(param & 0xF0) || !init())
        return;
    @autoreleasepool {
        rt = surface();
        if (!rt || !nv2a_clear_box(g, rt->w, rt->h, b))
            return;
        argb = nv2a_clear_argb(g);   /* in the surface's format */
        c[0] = (double)((argb >> 16) & 0xFF) / 255.0;
        c[1] = (double)((argb >> 8) & 0xFF) / 255.0;
        c[2] = (double)(argb & 0xFF) / 255.0;
        c[3] = (double)(argb >> 24) / 255.0;
        s_clears++;
        nv2a_census_event(NV2A_EV_CLEAR);
        if (b[0] == 0 && b[1] == 0 && b[2] == rt->w && b[3] == rt->h) {
            rt->squeeze = 0.0f;   /* no squeezed frame left (nv2a_rt_squeeze_mark) */
            begin_encoder(rt, 1, c);
            return;
        }
        if (!s_enc || s_enc_rt != rt)
            begin_encoder(rt, 0, NULL);
        pso = clear_pso(s_enc_dt ? 1 : 0);
        if (!pso) {
            rt->squeeze = 0.0f;   /* cleared whole, as above */
            begin_encoder(rt, 1, c);
            return;
        }
        {
            /* byte/255: BGRA8Unorm stores the bytes the CPU path writes. */
            float fc[4] = {(float)c[0], (float)c[1], (float)c[2], (float)c[3]};
            MTLViewport vp = {0.0, 0.0, (double)rt->hw, (double)rt->hh, 0.0, 1.0};
            MTLScissorRect sr;
            uint32_t hb[4];
            /* As a 3D draw's clip: an edge at 0 or w reaches the pads. */
            nv2a_aspect_box(b, rt->w, rt->h, rt->pad, rt->n, NV2A_PLACE_CENTRE, 0, 0, hb);
            sr.x = hb[0];
            sr.y = hb[1];
            sr.width = hb[2] - hb[0];
            sr.height = hb[3] - hb[1];
            [s_enc setRenderPipelineState:pso];
            if (s_enc_dt)
                [s_enc setDepthStencilState:depth_state(0, 0)];
            [s_enc setCullMode:MTLCullModeNone];
            [s_enc setViewport:vp];
            [s_enc setScissorRect:sr];
            [s_enc setFragmentBytes:fc length:sizeof fc atIndex:0];
            /* A clear is not a zpass sample: no counting for this draw. Metal
             * sets a visibility offset once per pass, so counting cannot
             * resume at the same slot: the pass ends, and the next draw's
             * pass takes a new slot in the query (occ_pass_begin), as a
             * query spanning passes does. */
            if (s_occ_slot >= 0)
                [s_enc setVisibilityResultMode:MTLVisibilityResultModeDisabled
                                        offset:(NSUInteger)s_occ_slot * 8u];
            [s_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            {
                /* Own view: a clear of the local view clears the band below
                 * the frame, which the view fills (nv2a_view.h). */
                uint32_t vb[4];
                if (nv2a_host_view_band() > 1u && [rt->tex height] > rt->hh
                        && nv2a_view_match(rt->w, rt->h, b, vb)) {
                    MTLViewport bvp = {0.0, (double)rt->hh, (double)rt->hw, (double)rt->hh,
                                       0.0, 1.0};
                    MTLScissorRect bsr = {0, rt->hh, rt->hw, rt->hh};
                    [s_enc setViewport:bvp];
                    [s_enc setScissorRect:bsr];
                    [s_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0
                              vertexCount:3];
                }
            }
            /* The scissor stays: each draw sets its own (metal_on_draw). */
            if (s_occ_slot >= 0)
                end_encoder();
        }
        s_partial_clears++;
    }
}

/* CLEAR_SURFACE with the Z or stencil bit: the value scaled as the CPU path
 * scales it, by the zeta format's range; the stencil its low byte. A pass
 * that loads colour and clears the depth buffer. */
static void metal_on_zclear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    RenderTarget *rt;
    DepthTarget *dt;

    if (!(param & 3u) || !init())
        return;
    @autoreleasepool {
        rt = surface();
        if (!rt)
            return;
        dt = depth_target(rt->w, rt->h);
        if (!dt)
            return;
        rt->dt = dt;
        begin_pass(rt, 0, NULL, param & 3u, nv2a_zclear_depth(g->format, v->zclear),
                   v->zclear & 0xFFu);
        if (param & 1u)
            s_zclears++;
        nv2a_census_event(NV2A_EV_CLEAR);
    }
}

/* ---- vertices ---------------------------------------------------------------- */

/* One attribute of one vertex as float4, decoded the way the CPU path's
 * fetch_attr does. 0 if the stream has no data for it. */
static int fetch(const struct nv2a_pb_draw *d, const VertexAttr *a,
                 uint32_t index, float out[4])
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
        p = (d->vtx_mem ? d->vtx_mem : (const uint8_t *)xbox_GetMemoryOffset()) + a->offset
          + (size_t)index * a->stride;
    }
    return nv2a_vtx_decode(a->type, a->size, p, out);
}

/* `bytes` from a ring, 16-aligned; on overflow the frame so far is flushed
 * (and waited for) and the ring starts over. NULL if it can never fit. */
static void *ring_alloc(id<MTLBuffer> b, NSUInteger size, NSUInteger *pos,
                        NSUInteger bytes, NSUInteger *off)
{
    NSUInteger at = (*pos + 15u) & ~(NSUInteger)15u;
    if (bytes > size)
        return NULL;
    if (at + bytes > size) {
        flush(1);   /* resets both rings */
        at = 0;
    }
    *pos = at + bytes;
    *off = at;
    return (uint8_t *)[b contents] + at;
}

/* ---- pipelines (blend state is part of them in Metal) ----------------------- */

static MTLBlendOperation blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return MTLBlendOperationSubtract;
    case 0x800B:
    case 0xF005: return MTLBlendOperationReverseSubtract;
    case 0x8007: return MTLBlendOperationMin;
    case 0x8008: return MTLBlendOperationMax;
    default:     return MTLBlendOperationAdd;
    }
}

static MTLBlendFactor blend_factor(uint32_t gl, int alpha)
{
    static const MTLBlendFactor map[NV2A_BF_UNKNOWN + 1] = {
        MTLBlendFactorZero, MTLBlendFactorOne,
        MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor,
        MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
        MTLBlendFactorDestinationAlpha, MTLBlendFactorOneMinusDestinationAlpha,
        MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor,
        MTLBlendFactorSourceAlphaSaturated,
        /* As the D3D11 backend: one RGBA constant, which
         * nv2a_blend_constant() fills for _COLOR or _ALPHA use. */
        MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
        MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
        MTLBlendFactorOne,                      /* unknown */
    };
    uint32_t bf = nv2a_blend_from_gl(gl);
    return map[alpha ? nv2a_blend_for_alpha(bf) : bf];
}

/* A pipeline is its two functions plus the blend state. The functions are
 * cached for the life of the process (vs_cache, fs_cache), so their
 * pointers identify them. */
typedef struct {
    uint64_t vs, fs;
    uint32_t key[6];
} PsoKey;
#define PSO_MAX 512
static struct { PsoKey k; id<MTLRenderPipelineState> pso; } s_pso[PSO_MAX];
static int s_pso_n, s_pso_last;

/* `masked`: every colour write off (the depth-only target, s_zonly). */
static id<MTLRenderPipelineState> pipeline(id<MTLFunction> vs, id<MTLFunction> fs, int masked)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    MTLRenderPipelineDescriptor *pd;
    MTLRenderPipelineColorAttachmentDescriptor *ca;
    id<MTLRenderPipelineState> pso;
    NSError *err = nil;
    PsoKey pk;
    uint32_t *key = pk.key;
    int i;

    memset(&pk, 0, sizeof pk);
    pk.vs = (uint64_t)(uintptr_t)vs;
    pk.fs = (uint64_t)(uintptr_t)fs;
    key[0] = g->blend_enable ? 1 : 0;
    key[1] = key[0] ? g->blend_sfactor : 0;
    key[2] = key[0] ? g->blend_dfactor : 0;
    key[3] = masked ? 0xFFFFFFFFu : g->color_keep;   /* SET_COLOR_MASK, inverted */
    key[4] = key[0] ? (uint32_t)blend_op(g->blend_equation) : 0;
    key[5] = s_enc_dt ? 1 : 0;          /* the open pass has a depth buffer */
    if (s_pso_last < s_pso_n && !memcmp(&s_pso[s_pso_last].k, &pk, sizeof pk))
        return s_pso[s_pso_last].pso;
    for (i = 0; i < s_pso_n; i++)
        if (!memcmp(&s_pso[i].k, &pk, sizeof pk)) {
            s_pso_last = i;
            return s_pso[i].pso;
        }

    pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    ca = pd.colorAttachments[0];
    ca.pixelFormat = MTLPixelFormatBGRA8Unorm;
    ca.blendingEnabled = key[0] ? YES : NO;
    if (key[0]) {
        ca.sourceRGBBlendFactor = blend_factor(key[1], 0);
        ca.destinationRGBBlendFactor = blend_factor(key[2], 0);
        ca.sourceAlphaBlendFactor = blend_factor(key[1], 1);
        ca.destinationAlphaBlendFactor = blend_factor(key[2], 1);
        ca.rgbBlendOperation = (MTLBlendOperation)key[4];
        ca.alphaBlendOperation = (MTLBlendOperation)key[4];
    }
    ca.writeMask = ((key[3] & 0x00FF0000u) ? 0 : MTLColorWriteMaskRed)
                 | ((key[3] & 0x0000FF00u) ? 0 : MTLColorWriteMaskGreen)
                 | ((key[3] & 0x000000FFu) ? 0 : MTLColorWriteMaskBlue)
                 | ((key[3] & 0xFF000000u) ? 0 : MTLColorWriteMaskAlpha);
    if (key[5]) {
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    }
    {
        uint64_t t0 = prof_now(), ns;
        pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        ns = prof_now() - t0;
        s_sh_flip.pso_ns += ns;
        s_sh_flip.pso++;
        if (sh_trace())
            fprintf(stderr, LOGP "shader: pipeline %.2f ms (blend %u, depth %u), flip %llu\n",
                    ns / 1e6, key[0], key[5], (unsigned long long)s_presents);
    }
    [pd release];
    if (!pso) {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "pipeline failed: %s\n",
                    err ? [[err localizedDescription] UTF8String] : "?");
        return nil;
    }
    if (s_pso_n < PSO_MAX) {
        i = s_pso_n++;
    } else {
        static unsigned next;
        i = (int)(next++ % PSO_MAX);
        [s_pso[i].pso release];   /* an encoded draw keeps its own reference */
    }
    s_pso[i].k = pk;
    s_pso[i].pso = pso;
    s_pso_last = i;
    return pso;
}

/* ---- textures ------------------------------------------------
 *
 * Decoded to A8R8G8B8 on the CPU by the shared decode (nv2a_tex_decode), the
 * same texels the CPU sampler and the D3D11 backend see, and uploaded as
 * BGRA8Unorm (the same bytes). Cache key and invalidation as the D3D11
 * backend: offset + format + size + pitch + palette + levels; rehashed once
 * per flip and re-uploaded if it changed. A changed texture gets a new
 * MTLTexture rather than a replaceRegion, so a draw already encoded this frame
 * keeps the texels it was encoded with. */

typedef struct nv2a_stage Stage;
static Stage s_stage[4];

#define TEX_MAX_TEXELS (2048u * 2048u)
#define TEX_CACHE 512   /* array bound; entries in use: tex_cache_n() */
typedef struct {
    uint32_t       offset, color, width, height, pitch, palette, levels;
    int            cube;        /* six faces in a cube texture (nv2a_stage_cube_bind) */
    uint32_t       bytes;       /* nv2a_tex_extent, for tex_cache_stale */
    uint32_t       gen;
    uint64_t       used;        /* s_tc_clock at its last bind (nv2a_tex_cache_older) */
    uint32_t       pack_gen;    /* nv2a_tex_pack_gen() it was uploaded under */
    /* What the sampler follows (nv2a_stage_lod): the entry's scale over the
     * guest texture, and its chain. 1 and the guest's levels for guest texels. */
    uint32_t       pack_scale, pack_levels;
    /* The entry is marked XRTP_FLAG_MIP_BLEND (nv2a_stage_lod's blend). */
    int            pack_blend;
    /* The pack entry it holds is marked XRTP_FLAG_DETILE_HEX: kept whatever
     * textures.detile says, so the menu's toggle needs no re-upload. */
    int            pack_detile;
    /* The signed channels it was bound for (s_tex_sgn), in the key: the
     * same texels bound unsigned are another entry. `biased`: they went up
     * biased (nv2a_tex_signed_bias); a pack entry's never do. */
    int            sgn, biased;
    uint64_t       hash;
    int            live;
    id<MTLTexture> tex;
} TexEntry;
/* A 32-bit used wraps within hours of play (NV2A_TEX_CACHE_MIN), which the
 * ctest cannot see. */
_Static_assert(sizeof(((TexEntry *)0)->used) == 8, "TexEntry.used must be 64-bit");

static TexEntry       s_tc[TEX_CACHE];
/* Key hash -> entry + 1, checked before the scan (nv2a_tex_cache_slot), as
 * D3D11's s_tc_hint. */
static uint16_t       s_tc_hint[NV2A_TEX_CACHE_HINTS];

/* Entries in use: RECOMP_DEBUG=tex_cache=n, NV2A_TEX_CACHE_MIN..TEX_CACHE
 * (nv2a_tex_cache_entries). Default 256, this backend's value since its
 * first frames (D3D11 uses 512); neither has been measured against the
 * other. */
static uint32_t tex_cache_n(void)
{
    static long n = -1;
    if (n < 0)
        n = nv2a_tex_cache_entries(recomp_env_int(RENV_TEX_CACHE, 256), TEX_CACHE);
    return (uint32_t)n;
}
static uint64_t       s_tc_clock;

/* A write-back just rewrote guest [addr, addr + bytes): the cache entries over
 * it rehash at their next bind even inside this flip. tex_bind hashes a
 * texture once a flip, so without this a target drawn, sampled, redrawn and
 * sampled again in one flip (Burnout 3's speed blur redraws the 16-bit bloom
 * target and composites it) kept the first decode, and the blur showed the
 * dark bright-pass instead of the scene. */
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

static uint32_t      *s_texels;
static size_t         s_texels_cap;
static id<MTLTexture> s_black, s_magenta, s_black_cube;

static id<MTLTexture> solid_texture(uint32_t argb)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1
                                 mipmapped:NO];
    id<MTLTexture> t = [s_dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&argb
         bytesPerRow:4];
    return t;
}

/* A 1x1 cube map of argb: the fallback of a stage bound as a cube. */
static id<MTLTexture> solid_cube(uint32_t argb)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:1 mipmapped:NO];
    id<MTLTexture> t = [s_dev newTextureWithDescriptor:td];
    uint32_t f;
    for (f = 0; f < 6; f++)
        [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:f withBytes:&argb
             bytesPerRow:4 bytesPerImage:4];
    return t;
}

static int no_mips(void)
{
    static int off = -1;
    if (off < 0)
        off = recomp_env(RENV_METAL_NO_MIPS) != NULL;
    return off;
}

/* Per-batch CPU memos (RECOMP_DEBUG=metal_memo=0 turns them off for A/B),
 * as D3D11's d3d11_memo: each one gives what the full path would. */
static int memo_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_METAL_MEMO);
        on = !(e && *e == '0');
    }
    return on;
}

static void build_stages(void)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);
    const uint32_t *regs = nv2a_pb_tex_regs();
    const uint8_t  *sets = nv2a_pb_tex_regs_set();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    /* The stages are a function of the texture registers, the shader
     * program and the DMA resolve, whose answer moves only with the
     * contiguous arena's high-water mark: unchanged, the last decode
     * stands (D3D11's build_stages). */
    static struct { uint32_t gen, prog, contig; int set, ok; } memo;
    uint32_t gen = nv2a_pb_tex_regs_gen(), contig = xbox_ContiguousAllocatedBytes();
    int n;

    if (memo_on() && memo.ok && memo.gen == gen && memo.prog == v->shader_prog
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
                          NV2A_STAGE_P8_PALETTE | NV2A_STAGE_PITCH_LINEAR
                          | (no_mips() ? 0u : NV2A_STAGE_MIPS), t);
        if (t->mode == 5)
            t->mode = 0;    /* CLIP_PLANE: no texture; the kill is clip_mode's */
    }
}

/* nv2a_stage.cube_rt for this draw's stages, against the live targets: a
 * cube whose faces lie under one is read as 2D (nv2a_stage_cube_bind), as
 * the D3D11 backend does, so the key, the shader and the bind agree. Set
 * every draw: the targets move without the stage registers. */
static void stages_cube_rt(void)
{
    int n, i;
    for (n = 0; n < 4; n++) {
        Stage *t = &s_stage[n];
        t->cube_rt = 0;
        for (i = 0; t->cube && i < RT_MAX && !t->cube_rt; i++)
            /* Only a live target: one the title has since overwritten
             * (a level's cube loaded over a menu's leftover target) is
             * dropped here, as rt_texture drops one at its own address,
             * or the cube would read 2D until the target was evicted. */
            t->cube_rt = s_rt[i].tex
                         && nv2a_stage_cube_over_rt(t, s_rt[i].addr, s_rt[i].pitch * s_rt[i].h)
                         && !rt_drop_if_stale(&s_rt[i], "cube");
    }
}

static uint64_t tex_hash_pal(const uint8_t *mem, const Stage *t, uint32_t bytes)
{
    return nv2a_stage_hash(mem, t, bytes);
}

/* A texture of `levels` levels from src (level 0 first), or nil. `bc`:
 * XRTP_BC_*, src is a pack entry's blocks (XRTP_FLAG_BC1, XRTP_FLAG_BC3),
 * uploaded as they are with a block-row pitch; otherwise A8R8G8B8 texels
 * into BGRA8. */
static id<MTLTexture> tex_make(uint32_t width, uint32_t height, uint32_t levels,
                               const uint32_t *src, int bc)
{
    MTLTextureDescriptor *td;
    id<MTLTexture> tex;
    const uint8_t *p = (const uint8_t *)src;
    uint32_t l;
    td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:bc == XRTP_BC_3 ? MTLPixelFormatBC3_RGBA
                                                                  : bc == XRTP_BC_1 ? MTLPixelFormatBC1_RGBA
                                                                  : MTLPixelFormatBGRA8Unorm
                                                            width:width
                                                           height:height
                                                        mipmapped:levels > 1];
    if (levels > 1)
        td.mipmapLevelCount = levels;
    td.usage = MTLTextureUsageShaderRead;
    tex = [s_dev newTextureWithDescriptor:td];
    if (!tex)
        return nil;
    for (l = 0; l < levels; l++) {
        uint32_t w = nv2a_tex_level_dim(width, l), h = nv2a_tex_level_dim(height, l);
        uint32_t row = bc ? (w + 3u) / 4u * (bc == XRTP_BC_1 ? 8u : 16u) : w * 4u;
        uint32_t rows = bc ? (h + 3u) / 4u : h;
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l withBytes:p
               bytesPerRow:row];
        p += (size_t)row * rows;
    }
    return tex;
}

/* A cube map of `size` square faces from src: six faces of A8R8G8B8 texels,
 * each with its `levels` levels, in the NV2A's face order (+X -X +Y -Y +Z
 * -Z, Metal's slices 0-5). */
static id<MTLTexture> tex_make_cube(uint32_t size, uint32_t levels, const uint32_t *src)
{
    MTLTextureDescriptor *td;
    id<MTLTexture> tex;
    const uint8_t *p = (const uint8_t *)src;
    uint32_t f, l;
    td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               size:size
                                                          mipmapped:levels > 1];
    if (levels > 1)
        td.mipmapLevelCount = levels;
    td.usage = MTLTextureUsageShaderRead;
    tex = [s_dev newTextureWithDescriptor:td];
    if (!tex)
        return nil;
    for (f = 0; f < 6; f++)
        for (l = 0; l < levels; l++) {
            uint32_t w = nv2a_tex_level_dim(size, l);
            [tex replaceRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:l slice:f withBytes:p
                   bytesPerRow:w * 4u bytesPerImage:w * w * 4u];
            p += (size_t)w * w * 4u;
        }
    return tex;
}

/* `hash` is the entry's texel hash: with a texture pack loaded
 * (enhancements, textures.pack) an entry it holds is uploaded from the
 * pack's texels at the pack's size instead of the guest's. If the device
 * refuses a texture of the entry's size, the guest texels go up instead:
 * the pack only ever adds detail, never a black texture. */
static id<MTLTexture> tex_upload_body(const Stage *t, uint64_t hash, int cube);
/* What the last tex_upload left (TexEntry.pack_scale, .pack_levels,
 * .pack_blend, .pack_detile). */
static uint32_t s_up_scale, s_up_levels;
static int      s_up_blend, s_up_detile, s_up_biased;
/* The signed channels (nv2a_tex_filter_signed) the next tex_bind uploads
 * biased: the stage's, set by the draw's stage loop for a combiner shader,
 * whose key says how to read them back; 0 for fs_basic and everything
 * else. With NV2A_TEX_YUV_RAW the stage's YUV texels go up raw for a
 * CRYCB_TO_RGB combiner shader (nv2a_ps_yuv_key). */
static int      s_tex_sgn;

static id<MTLTexture> tex_upload(const Stage *t, uint64_t hash, int cube)
{
    uint64_t t0 = prof_now();
    id<MTLTexture> tex = tex_upload_body(t, hash, cube);
    s_sh_flip.tex_ns += prof_now() - t0;
    s_sh_flip.tex++;
    return tex;
}

/* The base t's guest bytes and palette are read from: guest memory, or on
 * det.pipe's render half the copy taken at the hand-off when it holds them
 * (nv2a_pb_pipe_read_base2). Resolved after any write-back over them. */
static const uint8_t *tex_read_mem(const Stage *t, int cube)
{
    uint32_t bytes = cube ? nv2a_stage_cube_extent(t)
                          : nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    return nv2a_pb_pipe_read_base2(t->offset, bytes, t->palette,
                                   t->color == NV2A_TEX_P8 ? t->pal_len * 4u : 0);
}

/* The guest texels of t into s_texels, or 0 when it cannot grow: `faces`
 * of them (6 for a cube map), each nv2a_stage_face_stride on from the
 * last, packed one after another. */
static int tex_decode_guest(const Stage *t, uint32_t faces)
{
    const uint8_t *mem = tex_read_mem(t, faces > 1);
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
    if (s_tex_sgn & NV2A_TEX_YUV_RAW) {   /* YUV is linear 2D: one face */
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

static id<MTLTexture> tex_upload_body(const Stage *t, uint64_t hash, int cube)
{
    id<MTLTexture> tex = nil;
    const uint8_t *mem = tex_read_mem(t, cube);

    s_up_scale = 1;
    s_up_levels = t->levels;
    s_up_blend = 0;
    s_up_detile = 0;
    s_up_biased = 0;
    if (cube) {
        /* No pack entry is a cube map: the six faces go up from the guest.
         * tex_dump writes face 0, the first texels decoded. */
        if (!tex_decode_guest(t, 6))
            return nil;
        if (nv2a_tex_dump_on())
            nv2a_tex_dump_upload(t, hash, s_texels);
        nv2a_tex_signed_bias(s_texels, nv2a_tex_texels(t->width, t->height, t->levels) * 6,
                             s_tex_sgn & 0xF);
        if (!(tex = tex_make_cube(t->width, t->levels, s_texels)))
            return nil;
        s_up_biased = (s_tex_sgn & 0xF) != 0;
        s_tex_uploads++;
        nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
        return tex;
    }
    /* A provider's host image (nv2a_host_image.h: a texture the game
     * writes as it runs, drawn at the render scale) comes before the pack,
     * whose entries cannot key such a texture. A size the device refuses
     * falls through to the pack and then the guest, as on D3D11.
     * RECOMP_DEBUG=tex_dump writes the guest's texels, as under a pack
     * hit. */
    if (nv2a_host_image_count() && !(s_tex_sgn & NV2A_TEX_YUV_RAW)) {
        struct nv2a_host_image hi;
        if (nv2a_host_image_get(mem, t, hash, nv2a_host_render_scale(), &hi)
                && (tex = tex_make(hi.width, hi.height, 1, hi.texels, 0))) {
            s_up_scale = nv2a_stage_pack_scale(t->width, hi.width);
            s_up_levels = 1;
            if (nv2a_tex_dump_on())
                nv2a_stage_dump_upload(mem, t, hash, nv2a_tex_dump_wants(t, hash)
                                                     && tex_decode_guest(t, 1) ? s_texels : NULL);
            s_tex_uploads++;
            nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
            return tex;
        }
    }
    /* A pack entry holds RGB: a stage bound raw YUV goes up from the
     * guest. */
    if (nv2a_tex_pack_count() && !(s_tex_sgn & NV2A_TEX_YUV_RAW)) {
        /* The exact entry, else a P8 plane's recolour entry under the
         * palette bound now. */
        struct nv2a_tex_pack_entry *pe = nv2a_stage_pack_find(mem, t, hash);
        const uint32_t *src = NULL;
        /* ASTC entries (pack v7) are for the GLES phones; Apple GPUs have
         * ASTC too, but this backend does not upload it yet. */
        if (pe && pe->bc == XRTP_BC_ASTC) {
            static int said;
            if (!said++)
                fprintf(stderr, LOGP "textures.pack: ASTC entries go up from the guest on"
                                     " Metal\n");
        } else if (pe && pe->bc && !s_bc) {
            static int said;
            if (!said++)
                fprintf(stderr, LOGP "textures.pack: this GPU has no BC textures; BC1 and BC3"
                                     " entries go up from the guest\n");
        } else if (pe) {
            src = nv2a_stage_pack_texels(mem, t, pe);
        }
        if (src)
            tex = tex_make(pe->width, pe->height, pe->levels, src, pe->bc);
        if (tex) {
            s_up_scale = nv2a_stage_pack_scale(t->width, pe->width);
            s_up_levels = pe->levels;
            s_up_blend = (pe->flags & XRTP_FLAG_MIP_BLEND) != 0;
            s_up_detile = (pe->flags & XRTP_FLAG_DETILE_HEX) != 0;
            nv2a_tex_pack_release(pe);
        } else if (src && (pe->flags & XRTP_FLAG_RECOLOUR)) {
            /* Refused: the recolour output buffer is done with all the
             * same, and past its threshold release frees it. */
            nv2a_tex_pack_release(pe);
        }
        /* A refused entry is a miss too, tagged so in the trace. */
        if (!tex)
            nv2a_tex_pack_miss(hash, t->width, t->height, t->color, t->levels);
        /* RECOMP_DEBUG=tex_dump writes the guest's texels, never the
         * pack's: under a hit they are decoded for it alone, once. */
        else if (nv2a_tex_dump_on())
            nv2a_stage_dump_upload(mem, t, hash, nv2a_tex_dump_wants(t, hash)
                                                 && tex_decode_guest(t, 1) ? s_texels : NULL);
    }
    if (!tex) {
        if (!tex_decode_guest(t, 1))
            return nil;
        /* tex_dump writes RGB texels: never a raw YUV upload's. */
        if (nv2a_tex_dump_on() && !(s_tex_sgn & NV2A_TEX_YUV_RAW))
            nv2a_stage_dump_upload(mem, t, hash, s_texels);
        nv2a_tex_signed_bias(s_texels, nv2a_tex_texels(t->width, t->height, t->levels),
                             s_tex_sgn & 0xF);
        tex = tex_make(t->width, t->height, t->levels, s_texels, 0);
        if (!tex)
            return nil;
        s_up_biased = (s_tex_sgn & 0xF) != 0;
    }
    s_tex_uploads++;
    nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
    return tex;
}

/* ---- depth textures, the bind (the buffers: depth_readable above) ---- */

static id<MTLTexture> depth_far(void)
{
    static int said;
    MTLTextureDescriptor *td;
    MTLRenderPassDescriptor *rp;
    id<MTLRenderCommandEncoder> e;

    if (s_depth_far)
        return s_depth_far;
    td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                            width:1 height:1 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    s_depth_far = [s_dev newTextureWithDescriptor:td];
    if (!s_depth_far) {
        if (!said++)
            fprintf(stderr, LOGP "far-plane depth texture could not be made: the draws reading"
                    " it are skipped\n");
        return nil;
    }
    /* Cleared to the far plane by an empty pass. */
    end_encoder();
    ensure_cmd();
    rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.depthAttachment.texture = s_depth_far;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionStore;
    rp.depthAttachment.clearDepth = 1.0;
    rp.stencilAttachment.texture = s_depth_far;
    rp.stencilAttachment.loadAction = MTLLoadActionClear;
    rp.stencilAttachment.storeAction = MTLStoreActionStore;
    rp.stencilAttachment.clearStencil = 0;
    e = [s_cmd renderCommandEncoderWithDescriptor:rp];
    [e endEncoding];
    return s_depth_far;
}

/* The texture a shadow-map stage t samples (nil: nothing to bind, the
 * draw is skipped), the buffer's guest size for nv2a_ps_consts_rt (the
 * texture's own when it reads the far plane) and the buffer's hor+ pad (0
 * for the far plane), so the stage reads its guest columns
 * (nv2a_rt_guest_read). */
static id<MTLTexture> depth_texture(const Stage *t, uint32_t *w, uint32_t *h, uint32_t *pad)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    DepthTarget *d = NULL;
    int i;

    *w = t->width;
    *h = t->height;
    *pad = 0;
    s_depth_tex_seen = 1;
    /* The zeta's latest buffer: an older one at another size may still sit
     * in s_dt. */
    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *c = &s_dt[i];
        if (c->tex && !((c->zeta ^ t->offset) & 0x07FFFFFFu) && (!d || c->last_use > d->last_use))
            d = c;
    }
    if (!d) {
        static int said;
        if (said++ < 4)
            fprintf(stderr, LOGP "depth texture 0x%08X (%ux%u, %u-bit) has no depth buffer:"
                    " read as the far plane\n", t->offset, t->width, t->height,
                    nv2a_tex_depth_bits(t->color));
        return depth_far();
    }
    if (!((d->zeta ^ v->zeta_offset) & 0x07FFFFFFu)
            && (v->depth_enable || (v->stencil_enable && ((g->format >> 4) & 0xF) == 2))) {
        static int said;
        if (said++ < 4)
            fprintf(stderr, LOGP "depth texture 0x%08X is the buffer of the pass drawing it:"
                    " read as the far plane\n", t->offset);
        return depth_far();
    }
    if (!depth_readable(d))
        return depth_far();
    {
        /* Once per texture: the maps a title reads. */
        static uint32_t said[8];
        static int n_said;
        for (i = 0; i < n_said && said[i] != t->offset; i++)
            ;
        if (i == n_said && n_said < 8) {
            said[n_said++] = t->offset;
            fprintf(stderr, LOGP "depth texture 0x%08X (%ux%u, %u-bit): zeta 0x%08X's %ux%u"
                    " depth buffer bound, shadow compare %u\n", t->offset, t->width,
                    t->height, nv2a_tex_depth_bits(t->color), d->zeta, d->w, d->h,
                    v->shadow_func);
        }
    }
    *w = d->w;
    /* Normalised v spans the texture: the own view's band below doubles it
     * (nv2a_host_view_band), so the guest rows are its top half. */
    *h = d->h * (uint32_t)([d->tex height] / d->hh);
    *pad = d->pad;
    return d->tex;
}

/* The entry tex_bind's last texture came from (NULL for magenta or black). */
static TexEntry *s_tex_last;

/* `cube`: t goes up as a cube map (nv2a_stage_cube_bind), its six faces
 * hashed and decoded together; tex_bind's fallbacks are 2D, so such a
 * stage gets s_black_cube for them. */
static id<MTLTexture> tex_bind_body(const Stage *t, int cube);

static id<MTLTexture> tex_bind(const Stage *t, int cube)
{
    id<MTLTexture> tex = tex_bind_body(t, cube);
    return cube && tex.textureType != MTLTextureTypeCube ? s_black_cube : tex;
}

static id<MTLTexture> tex_bind_body(const Stage *t, int cube)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes = 0, i;
    TexEntry *e = NULL, *victim = &s_tc[0];

    s_tex_last = NULL;
    if (t->valid && (uint64_t)t->width * t->height <= TEX_MAX_TEXELS)
        bytes = cube ? nv2a_stage_cube_extent(t)
                     : nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    /* The guest bytes are about to be hashed and decoded: a render target
     * over them that rt_texture did not bind (another format, no_rtt, an
     * evicted name) is written back first, so the decode sees what was
     * drawn there. */
    if (bytes) {
        uint32_t lo = t->offset & 0x07FFFFFFu, hi = lo + bytes;
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            uint32_t rlo = rt->addr & 0x07FFFFFFu;
            if (rt->tex && rt->dirty && rt->pitch
                    && lo < rlo + rt->pitch * rt->h && rlo < hi) {
                if (rt_drop_if_stale(rt, "sync"))
                    continue;
                /* A linear read at a narrower pitch than the target's
                 * restacks the target's rows, no picture of it on the
                 * console either: decode the guest bytes as they stand, as
                 * D3D11 does. KUF's front end reads its XDK supersample
                 * backbuffer through a half-pitch header every flip, and
                 * the write-back was a 4.9 MB readback per flip at scale 1. */
                if (nv2a_rt_pitch_alias(t->color, t->pitch, t->height, rt->fmt, rt->pitch)) {
                    s_pitch_alias_binds++;
                    if (recomp_env(RENV_METAL_TRACE)
                            && nv2a_pair_new(&s_pitch_alias_seen, rt->fmt, rt->pitch, t->color,
                                             t->pitch))
                        fprintf(stderr, LOGP "pitch alias: target 0x%08X fmt 0x%X pitch %u,"
                                " texture 0x%08X fmt 0x%02X %ux%u pitch %u decoded without"
                                " a write-back, flip %llu\n",
                                rt->offset, rt->fmt, rt->pitch, t->offset, t->color, t->width,
                                t->height, t->pitch, (unsigned long long)s_presents);
                    continue;
                }
                s_decode_syncs++;
                if (recomp_env(RENV_METAL_TRACE))
                    fprintf(stderr, LOGP "decode sync: target 0x%08X %ux%u (%u bytes) for"
                            " texture 0x%08X fmt 0x%02X %ux%u (%u bytes), flip %llu\n",
                            rt->offset, rt->w, rt->h, rt->pitch * rt->h, t->offset,
                            t->color, t->width, t->height, bytes,
                            (unsigned long long)s_presents);
                rt_sync(rt, rt->pitch, NV2A_WB_DECODE);
            }
        }
    }
    if (bytes)
        mem = tex_read_mem(t, cube);
    if (!bytes) {
        static uint8_t said[256];
        if ((uint64_t)t->width * t->height > TEX_MAX_TEXELS)
            return s_black;
        if (!said[t->color & 0xFF]) {
            said[t->color & 0xFF] = 1;
            fprintf(stderr, LOGP "\x1b[1;35mtexture format 0x%02X (%ux%u at"
                    " 0x%08X) not decoded: drawn magenta\x1b[0m\n",
                    t->color, t->width, t->height, t->offset);
        }
        return s_magenta;
    }
    uint32_t n = tex_cache_n();
    uint32_t slot = nv2a_tex_cache_slot(t->offset, t->color, t->width, t->height, t->pitch,
                                        t->palette, t->levels, cube);
    if (memo_on() && s_tc_hint[slot]) {
        TexEntry *c = &s_tc[s_tc_hint[slot] - 1];
        if (c->live && c->offset == t->offset && c->color == t->color
                && c->width == t->width && c->height == t->height
                && c->pitch == t->pitch && c->palette == t->palette
                && c->levels == t->levels && c->cube == cube && c->sgn == s_tex_sgn)
            e = c;
    }
    for (i = 0; !e && i < n; i++) {
        TexEntry *c = &s_tc[i];
        if (c->live && c->offset == t->offset && c->color == t->color
                && c->width == t->width && c->height == t->height
                && c->pitch == t->pitch && c->palette == t->palette
                && c->levels == t->levels && c->cube == cube && c->sgn == s_tex_sgn) {
            e = c;
            break;
        }
        if (nv2a_tex_cache_older(c->live, c->used, victim->live, victim->used))
            victim = c;
    }
    if (e) {
        /* A pack toggle (nv2a_tex_pack_gen) changes what the same texels
         * upload as: re-upload as if the hash had moved. */
        uint32_t pg = nv2a_tex_pack_gen();
        if (e->gen != g->flips || e->pack_gen != pg) {
            uint64_t h = tex_hash_pal(mem, t, bytes);
            s_tex_rehash++;
            e->gen = g->flips;
            if (h != e->hash || e->pack_gen != pg) {
                id<MTLTexture> nt = tex_upload(t, h, cube);
                s_tex_changed++;
                /* The hash moves only with the texels: a failed upload keeps
                 * the old texture and is tried again next flip. */
                if (!nt)
                    return s_black;
                e->hash = h;
                e->pack_gen = pg;
                e->pack_scale = s_up_scale;
                e->pack_levels = s_up_levels;
                e->pack_blend = s_up_blend;
                e->pack_detile = s_up_detile;
                e->biased = s_up_biased;
                [e->tex release];
                e->tex = nt;
            }
        }
    } else {
        id<MTLTexture> nt;
        uint64_t h = tex_hash_pal(mem, t, bytes);
        e = victim;
        [e->tex release];
        e->tex = nil;
        e->live = 0;
        nt = tex_upload(t, h, cube);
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
        e->pack_gen = nv2a_tex_pack_gen();
        e->pack_scale = s_up_scale;
        e->pack_levels = s_up_levels;
        e->pack_blend = s_up_blend;
        e->pack_detile = s_up_detile;
        e->tex = nt;
        e->live = 1;
    }
    e->used = ++s_tc_clock;
    s_tc_hint[slot] = (uint16_t)(e - s_tc + 1);
    s_tex_last = e;
    return e->tex;
}

/* NV2A wrap modes: 1 wrap, 2 mirror, 3 clamp to edge, 4 border, 5 clamp.
 * Border takes the stage's SET_TEXTURE_BORDER_COLOR (nv2a_stage_decode),
 * but a Metal sampler offers only three border colours: border_colour picks
 * the one the register names, and any other colour stays a clamp to edge
 * (logged once). Burnout 3's is 0x00000000, transparent black. */
static MTLSamplerAddressMode address_mode(uint32_t m, int border)
{
    switch (m) {
    case 1:  return MTLSamplerAddressModeRepeat;
    case 2:  return MTLSamplerAddressModeMirrorRepeat;
    case NV2A_ADDR_BORDER:
        if (border)
            return MTLSamplerAddressModeClampToBorderColor;
        return MTLSamplerAddressModeClampToEdge;
    default: return MTLSamplerAddressModeClampToEdge;
    }
}

/* MTLSamplerBorderColor + 1 for an A8R8G8B8 border Metal can give, else
 * 0. */
static int border_colour(uint32_t argb)
{
    static int said;
    switch (argb) {
    case 0x00000000u: return 1 + MTLSamplerBorderColorTransparentBlack;
    case 0xFF000000u: return 1 + MTLSamplerBorderColorOpaqueBlack;
    case 0xFFFFFFFFu: return 1 + MTLSamplerBorderColorOpaqueWhite;
    }
    if (!said) {
        said = 1;
        fprintf(stderr, LOGP "texture border colour 0x%08X has no Metal sampler"
                " colour: clamping to the edge instead\n", argb);
    }
    return 0;
}

/* SET_TEXTURE_FILTER as the D3D11 backend reads it (filter_linear,
 * filter_mip there). RECOMP_METAL_POINT=1 forces nearest texels. */
#define filter_linear nv2a_tex_filter_linear   /* nv2a_backend_common.h */
#define filter_mip    nv2a_tex_filter_mip
#define lod_bias      nv2a_tex_lod_bias

/* What each stage's bind took from its cache entry, by value. The
 * NV2A_TEX_CACHE_MIN floor keeps a draw's binds from evicting each other's
 * entries, so the copy is only a safety net against a later change to
 * that. The sampler's scale, chain and blend mark, and the texel hash
 * (0: no cache entry). */
static uint32_t s_stage_pack[4][3];
static uint64_t s_stage_hash[4];
/* The bound entry is marked detile (TexEntry.pack_detile); 0 for anything
 * else. */
static int      s_stage_detile[4];

static void stage_from_cache(int k)
{
    if (s_tex_last) {
        s_stage_pack[k][0] = s_tex_last->pack_scale;
        s_stage_pack[k][1] = s_tex_last->pack_levels;
        s_stage_pack[k][2] = (uint32_t)s_tex_last->pack_blend;
        s_stage_hash[k] = s_tex_last->hash;
        s_stage_detile[k] = s_tex_last->pack_detile;
    }
}

/* ---- The trace's buffer: a frame's slots and what each draw id had bound.
 * Several frames, since each stays with the GPU until its command buffer is
 * done; the walker polls them at the flip and folds the ones that are, and
 * waits only when the next one is still out. */
#define MAG_FRAMES 4u
static struct {
    id<MTLBuffer>            buf;
    id<MTLCommandBuffer>     cmd;    /* of the frame's last commit; nil: free */
    struct nv2a_tex_mag_draw *rec;
    unsigned                 n;
} s_mag[MAG_FRAMES];
static unsigned s_mag_cur;
static int      s_mag_state;   /* 0 not tried, 1 ok, -1 failed */

static int mag_init(void)
{
    unsigned k;
    if (s_mag_state)
        return s_mag_state > 0;
    s_mag_state = 1;
    for (k = 0; k < MAG_FRAMES; k++) {
        s_mag[k].buf = [s_dev newBufferWithLength:NV2A_TEX_MAG_BYTES
                                          options:MTLResourceStorageModeShared];
        s_mag[k].rec = (struct nv2a_tex_mag_draw *)malloc(NV2A_TEX_MAG_DRAWS
                                                          * sizeof *s_mag[k].rec);
        if (!s_mag[k].buf || !s_mag[k].rec)
            s_mag_state = -1;
        else
            memset([s_mag[k].buf contents], 0, NV2A_TEX_MAG_BYTES);
    }
    if (s_mag_state < 0)
        fprintf(stderr, LOGP "tex_mag: no device buffer; the trace reads nothing\n");
    return s_mag_state > 0;
}

/* The next draw's id, and where in the frame's buffer it writes: no id in
 * the shader, the slots start at the buffer offset. */
static void mag_draw(unsigned rs)
{
    uint64_t hash[NV2A_TEX_MAG_STAGES];
    uint32_t scale[NV2A_TEX_MAG_STAGES];
    unsigned k, id;
    for (k = 0; k < NV2A_TEX_MAG_STAGES; k++) {
        hash[k] = s_stage_hash[k];
        scale[k] = s_stage_pack[k][0];
    }
    id = nv2a_tex_mag_draw_id(s_mag[s_mag_cur].rec, &s_mag[s_mag_cur].n, hash, scale, rs);
    [s_enc setFragmentBuffer:s_mag[s_mag_cur].buf
                      offset:(NSUInteger)id * NV2A_TEX_MAG_SLOTS * 4u
                     atIndex:2];
}

/* A pre-transformed batch's figure: positions in surface pixels (slot 0)
 * and each stage's texcoord (slot 9 + stage), as the vertex ring holds them. */
static void mag_pretransformed(const float *vf, unsigned nf4, const int *slot,
                               const uint32_t *idx, uint32_t nidx, unsigned rs)
{
    unsigned k, a;
    struct nv2a_tex_span span;
    for (k = 0; k < NV2A_TEX_MAG_STAGES; k++) {
        const Stage *t = &s_stage[k];
        int norm = nv2a_tex_size_from_format(t->color), kp = -1, kt = -1;
        uint32_t i;
        for (a = 0; a < nf4; a++) {
            if (slot[a] == 0)
                kp = (int)a;
            if (slot[a] == 9 + (int)k)
                kt = (int)a;
        }
        if (kp < 0 || kt < 0)
            continue;
        nv2a_tex_span_begin(&span);
        /* A few triangles of each: a 2D batch's pieces share their scale. */
        for (i = 0; s_stage_hash[k] && i + 3 <= nidx && i < 3u * 64u; i += 3) {
            float xy[3][2], uv[3][2];
            int c;
            for (c = 0; c < 3; c++) {
                const float *o = vf + (size_t)idx[i + (uint32_t)c] * nf4 * 4u;
                xy[c][0] = o[(size_t)kp * 4u];
                xy[c][1] = o[(size_t)kp * 4u + 1];
                uv[c][0] = o[(size_t)kt * 4u];
                uv[c][1] = o[(size_t)kt * 4u + 1];
                if (norm) {
                    uv[c][0] *= (float)t->width;
                    uv[c][1] *= (float)t->height;
                }
                nv2a_tex_span_take(&span, uv[c], t->width, t->height);
            }
            nv2a_tex_mag_note(s_stage_hash[k], nv2a_tex_mag_triangle((const float (*)[2])xy,
                                                                     (const float (*)[2])uv) * rs,
                              rs);
        }
        nv2a_tex_span_end(&span, s_stage_hash[k]);
    }
}

/* The frame goes with the flip's last command buffer; each frame whose
 * command buffer is done is folded, and the next one starts empty. */
static void mag_fold_frame(unsigned k)
{
    nv2a_tex_mag_fold(s_mag[k].rec, s_mag[k].n, (const uint32_t *)[s_mag[k].buf contents],
                      nv2a_host_render_scale());
    memset([s_mag[k].buf contents], 0, NV2A_TEX_MAG_BYTES);
    s_mag[k].n = 0;
    [s_mag[k].cmd release];
    s_mag[k].cmd = nil;
}

static void mag_flip(void)
{
    unsigned k, next = (s_mag_cur + 1u) % MAG_FRAMES;
    if (s_mag_state <= 0)
        return;
    if (s_mag[s_mag_cur].n && s_last_cmd)
        s_mag[s_mag_cur].cmd = [s_last_cmd retain];
    for (k = 0; k < MAG_FRAMES; k++)
        if (s_mag[k].cmd && [s_mag[k].cmd status] >= MTLCommandBufferStatusCompleted)
            mag_fold_frame(k);
    if (s_mag[next].cmd) {
        [s_mag[next].cmd waitUntilCompleted];
        mag_fold_frame(next);
    }
    /* An empty frame stays current; one without a command buffer is too. */
    if (s_mag[s_mag_cur].cmd || !s_mag[s_mag_cur].n)
        s_mag_cur = next;
}

#define SMP_MAX 128
static struct { uint64_t key; id<MTLSamplerState> s; } s_smp[SMP_MAX];
static int s_smp_n;

/* The blend_bias of nv2a_stage_lod, read once. */
static float blend_bias(void)
{
    static float b = 1e9f;
    if (b > 1e8f)
        b = nv2a_stage_blend_bias(recomp_env(RENV_PACK_MIP_BIAS));
    return b;
}

/* scale, entry_levels, blend: the bound cache entry's (TexEntry.pack_scale,
 * .pack_levels, .pack_blend), 1, 1 and 0 for a render target or a black or
 * magenta one: a pack entry moves the clamps (nv2a_stage_lod). The LOD bias
 * is the shader's (MsPsConsts.tex_bias, stage_bias). */
static id<MTLSamplerState> sampler(const Stage *t, int bump_source, uint32_t scale,
                                   uint32_t entry_levels, int blend)
{
    static int point = -1;
    MTLSamplerDescriptor *sd;
    id<MTLSamplerState> st;
    uint32_t u = t->addr_u & 0xF, v = t->addr_v & 0xF;
    int mn, mg, mip, guest_mip, i;
    unsigned an;
    uint64_t key;
    int bc = 0;
    struct nv2a_stage_lod lod;
    /* A shadow-map stage compares (sample_compare) with this function. */
    int cmp = s_stage_cmp[t - s_stage];

    if (point < 0)
        point = recomp_env(RENV_METAL_POINT) != NULL;
    if (s_border && (u == NV2A_ADDR_BORDER || v == NV2A_ADDR_BORDER))
        bc = border_colour(t->border);
    mn = !point && filter_linear(t->filter, 0);
    mg = !point && filter_linear(t->filter, 1);
    guest_mip = t->levels > 1 ? filter_mip(t->filter) : 0;
    lod = nv2a_stage_lod(guest_mip, t->lod_min, t->lod_max, scale, entry_levels, blend,
                         blend_bias());
    mip = lod.mip;
    /* render.aniso, on the D3D11 sampler's rule (nv2a_stage_aniso) and key
     * bit: a bump source in one draw and plain in the next gets its own. */
    an = nv2a_stage_aniso(t, guest_mip, mn, bump_source);
    key = u | v << 4 | (uint64_t)mn << 8 | (uint64_t)mg << 9 | (uint64_t)mip << 10
        | (uint64_t)an << 35 | (uint64_t)bc << 40 | lod.key | (uint64_t)cmp << 52;
    if (guest_mip)
        key |= (uint64_t)t->lod_min << 25 | (uint64_t)t->lod_max << 29;
    for (i = 0; i < s_smp_n; i++)
        if (s_smp[i].key == key)
            return s_smp[i].s;
    sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = mn ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.magFilter = mg ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = mip == 2 ? MTLSamplerMipFilterLinear
                 : mip == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = address_mode(u, bc);
    sd.tAddressMode = address_mode(v, bc);
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    if (bc)
        sd.borderColor = (MTLSamplerBorderColor)(bc - 1);
    sd.lodMinClamp = lod.min;
    sd.lodMaxClamp = lod.max;
    if (an) {
        /* D3D11_FILTER_ANISOTROPIC filters min, mag and mip linearly; set
         * the same here so both backends apply one filter. */
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        sd.maxAnisotropy = an;
    }
    if (cmp) {
        sd.compareFunction = (MTLCompareFunction)(MTLCompareFunctionNever + (cmp - 1));
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.maxAnisotropy = 1;
    }
    st = [s_dev newSamplerStateWithDescriptor:sd];
    [sd release];
    if (!st)
        return s_smp_n ? s_smp[0].s : nil;
    if (s_smp_n < SMP_MAX) {
        i = s_smp_n++;
    } else {
        static unsigned next;
        i = (int)(next++ % SMP_MAX);
        [s_smp[i].s release];
    }
    s_smp[i].key = key;
    s_smp[i].s = st;
    return st;
}

/* ---- shaders (M2): vertex programs and register combiners ------------------
 *
 * As the D3D11 backend's vertex_shader and combiner_ps: the program is
 * parsed from the slots it starts at (d3d8_vsh_parse) and emitted as MSL
 * (d3d8_vsh_generate_msl, screen-space epilogue), keyed by
 * nv2a_vsh_program_hash; the combiner registers become NV2ACombinerState
 * (d3d8_combiners_from_regs) and MSL (d3d8_combiners_generate_msl), keyed by
 * the state's bytes. Each compiles once, with the shared options (metal_compile.h). A
 * source that fails to compile is logged with its text, counted
 * (s_compile_errors, in the present log) and remembered as bad. */

static uint64_t s_compile_errors, s_vs_compiled, s_fs_compiled;

static id<MTLFunction> compile_fn(const char *src, NSString *name, const char *what)
{
    static int nonce_read;
    static const char *nonce, *dump;
    NSError *err = nil;
    NSString *text = [NSString stringWithUTF8String:src];
    id<MTLLibrary> lib;
    id<MTLFunction> fn;
    uint64_t t0, ns;

    if (!nonce_read) {
        nonce_read = 1;
        nonce = recomp_env(RENV_METAL_SHADER_NONCE);
        dump = recomp_env(RENV_METAL_SHADER_DUMP);
    }
    if (dump) {
        static int dump_said;
        char path[1024];
        FILE *f = NULL;
        int n = snprintf(path, sizeof path, "%s%s.metal", dump, what);
        if (n > 0 && (size_t)n < sizeof path) {
            for (char *c = path + strlen(dump); *c; c++)
                if (*c == ' ')
                    *c = '_';
            f = fopen(path, "w");
        }
        if (f) {
            fputs(src, f);
            fclose(f);
        } else if (!dump_said++) {
            fprintf(stderr, LOGP "metal_shader_dump: cannot write %s (missing directory or"
                    " path too long); no more dump warnings\n", n > 0 && (size_t)n < sizeof path
                    ? path : dump);
        }
    }
    /* A new entry name is new AIR: both the source and the function caches
     * of macOS miss, as on a player's first launch. */
    if (nonce && *nonce) {
        NSString *nn = [NSString stringWithFormat:@"%@_%s_%d", name, nonce, (int)getpid()];
        text = [text stringByReplacingOccurrencesOfString:
                     [NSString stringWithFormat:@" %@(", name]
                 withString:[NSString stringWithFormat:@" %@(", nn]];
        name = nn;
    }
    t0 = prof_now();
    lib = metal_compile_library(s_dev, text, what, &err);
    ns = prof_now() - t0;
    s_sh_flip.lib_ns += ns;
    s_sh_flip.lib++;
    if (sh_trace())
        fprintf(stderr, LOGP "shader: %s library %.2f ms (%zu bytes), flip %llu\n",
                what, ns / 1e6, strlen(src), (unsigned long long)s_presents);
    if (!lib) {
        s_compile_errors++;
        if (s_compile_errors <= 4)
            fprintf(stderr, LOGP "\x1b[1;31m%s: MSL compile failed: %s\x1b[0m\n%s\n",
                    what, err ? [[err localizedDescription] UTF8String] : "?", src);
        return nil;
    }
    fn = [lib newFunctionWithName:name];
    [lib release];
    if (!fn) {
        s_compile_errors++;
        fprintf(stderr, LOGP "%s: no function %s\n", what, [name UTF8String]);
    }
    return fn;
}

#define VS_MAX 512
typedef struct {
    uint32_t        hash;
    uint16_t        inputs;
    int             used, bad;
    struct nv2a_aspect_gate hp;   /* hor+: is this program 2D */
    id<MTLFunction> fn;
} VsEntry;
static VsEntry s_vs[VS_MAX];

static VsEntry *vs_cache(void)
{
    static NV2AVshProgram parsed;
    static char msl[65536];
    static struct { int valid; uint32_t dwords, start; VsEntry *e; } memo;
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t hash;
    VsEntry *e = NULL;
    char what[32];
    int i;

    /* Programs only change by upload (prog_dwords) or a new start slot. */
    if (memo.valid && memo.dwords == v->prog_dwords && memo.start == v->start)
        return memo.e;
    hash = nv2a_vsh_program_hash(v, NULL);
    if (!hash)
        hash = 1;
    for (i = 0; i < VS_MAX; i++) {
        if (s_vs[i].used && s_vs[i].hash == hash) {
            e = &s_vs[i];
            break;
        }
    }
    if (!e) {
        for (i = 0; i < VS_MAX && s_vs[i].used; i++)
            ;
        if (i == VS_MAX)
            return NULL;   /* full: a title with this many programs wants LRU */
        e = &s_vs[i];
        e->used = 1;
        e->hash = hash;
        e->hp.two_d = -1;
        e->hp.n = 0;
        e->bad = 1;
        d3d8_vsh_parse(&v->prog[v->start][0], NV2A_VSH_SLOTS - (int)v->start, &parsed);
        snprintf(what, sizeof what, "program %08X", hash);
        if (d3d8_vsh_generate_msl(&parsed, D3D8_MSL_SCREEN_SPACE, msl, (int)sizeof msl) <= 0) {
            s_compile_errors++;
            fprintf(stderr, LOGP "%s: no MSL\n", what);
        } else if ((e->fn = compile_fn(msl, @"vs_main", what)) != nil) {
            e->inputs = parsed.inputs_read;
            e->bad = 0;
            s_vs_compiled++;
        }
    }
    memo.valid = 1;
    memo.dwords = v->prog_dwords;
    memo.start = v->start;
    memo.e = e->bad ? NULL : e;
    return memo.e;
}

#define FS_MAX 512
typedef struct {
    uint32_t          hash;
    int               bad;
    NV2ACombinerState st;
    id<MTLFunction>   fn;
} FsEntry;
static FsEntry *s_fs;   /* FS_MAX, allocated on first use */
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

/* occ_grid's alpha_lo for this batch (nv2a_occ_grid_alpha_lo, 0 none):
 * the combiners' key takes it, and fs_basic its variant. */
static unsigned s_fs_alo;

/* fs_basic's alpha_lo variant at scale n (d3d8_alo_basic_msl) over the
 * stock text src, built the first time it is asked for; nil when it
 * cannot be. */
static id<MTLFunction> fs_basic_alo(const char *src, NSString *name, int snap, unsigned n)
{
    static int tried[2][16];
    static id<MTLFunction> fn[2][16];
    static char text[sizeof s_msl + 4096];
    char what[32];

    if (n >= 16)
        return nil;
    if (!tried[snap][n]) {
        tried[snap][n] = 1;
        snprintf(what, sizeof what, "%s_alo%u", snap ? "fs_basic_snap" : "fs_basic", n);
        if (d3d8_alo_basic_msl(src, n, text, (int)sizeof text) > 0)
            fn[snap][n] = compile_fn(text, name, what);
        else
            fprintf(stderr, LOGP "%s: no MSL\n", what);
    }
    return fn[snap][n];
}

/* The fragment function for a batch without combiners: fs_basic, or
 * while render.snap_2d is on fs_basic_snap (s_msl_snap), built the first
 * time it is asked for. fs_basic when it cannot be built. Each has an
 * alpha_lo variant for occ_grid (s_fs_alo), the stock one when that cannot
 * be built. */
static id<MTLFunction> fs_basic(void)
{
    static int tried;
    static id<MTLFunction> fn;
    id<MTLFunction> lo;

    if (!nv2a_snap_2d_on(nv2a_host_render_scale())) {
        if (s_fs_alo && (lo = fs_basic_alo(s_msl, @"fs_basic", 0, s_fs_alo)) != nil)
            return lo;
        return s_fs_basic;
    }
    if (!tried) {
        tried = 1;
        fn = compile_fn(s_msl_snap, @"fs_basic_snap", "fs_basic_snap");
    }
    if (fn && s_fs_alo && (lo = fs_basic_alo(s_msl_snap, @"fs_basic_snap", 1, s_fs_alo)) != nil)
        return lo;
    return fn ? fn : s_fs_basic;
}

/* ---- occ_grid (nv2a_backend_common.h) ----------------------------
 *
 * Above 1x every batch on a target scaled by a whole factor is placed with
 * guest pixel centres on host pixel centres, and a visibility test's
 * bounding draw counts only those pixels (fs_occ_grid): the count is 1x's,
 * at every scale. */
static id<MTLFunction> fs_occ_grid(void);

/* On (RECOMP_DEBUG=occ_grid) and the grid's function built, which the
 * first batch tries: without it nothing is moved or counted on the grid. */
static int occ_grid_on(void)
{
    static int on = -1;
    if (on < 0)
        on = nv2a_occ_grid_pick(recomp_env(RENV_OCC_GRID));
    return on && fs_occ_grid() != nil;
}

static uint64_t s_grid_draws, s_grid_whole, s_grid_splits;

/* Stage k reads a target occ_grid moved (nv2a_occ_grid_read_shift): its
 * coordinate moves with the texels, in tex's normalised units. w x h guest
 * pixels padded pad columns a side, held hw x hh (tex may be taller: the
 * own view's band). */
static void rt_read_shift_hw(struct nv2a_ps_consts *pc, int k, id<MTLTexture> tex, uint32_t w,
                             uint32_t h, uint32_t pad, uint32_t hw, uint32_t hh)
{
    float sh = nv2a_occ_grid_read_shift(occ_grid_on(), w, h, pad, hw, hh);
    if (sh != 0.0f && tex) {
        pc->tex_scale[k][3] += sh / (float)[tex width];
        pc->tex_oy[k] += sh / (float)[tex height];
    }
}

/* rt_read_shift_hw for a depth buffer, whose texture is its host size. */
static void rt_read_shift(struct nv2a_ps_consts *pc, int k, id<MTLTexture> tex, uint32_t w,
                          uint32_t h, uint32_t pad)
{
    if (tex)
        rt_read_shift_hw(pc, k, tex, w, h, pad, (uint32_t)[tex width], (uint32_t)[tex height]);
}

/* fs_occ_grid, built on first use; nil when it cannot be (the test is then
 * counted whole, as before). */
static id<MTLFunction> fs_occ_grid(void)
{
    static int tried;
    static id<MTLFunction> fn;
    if (!tried) {
        tried = 1;
        fn = compile_fn(s_msl_occ_grid, @"fs_occ_grid", "fs_occ_grid");
        nv2a_occ_grid_built(fn != nil);
    }
    return fn;
}

/* fs_select returned the combiners' function: only that one declares
 * cube maps, so only then does a stage bind one (nv2a_stage_cube_bind). A
 * batch that falls back to fs_basic (no MSL, a compile failure, FS_MAX)
 * samples face 0 as 2D, as before. */
static int s_fs_comb;

/* fs_select returned the combiners' W variant (nv2a_w_depth_on): the
 * vertex side's W mode (vc.u[7]) and the WDepth buffer go with it, and with
 * nothing else, so a fallback to fs_basic keeps the stock z. */
static int s_fs_w;

/* RECOMP_TRACE=tex_mag (nv2a_tex_dump.h): this batch's combiners take the
 * trace's variant: a program batch. A pre-transformed one has its figure from
 * its vertices (mag_pretransformed), exact, with no atomics to pay. As on
 * D3D11, in the same terms. */
static int s_fs_mag;

/* textures.detile: the stages of this batch that sample hex-tiled, as the
 * D3D11 detile_mask; non-zero selects the hex variant, whose flags go in
 * fragment buffer 3 (nv2a_hex_tile.h). */
static unsigned s_fs_hex;

/* The stages with signed channels whose texture is the stock bytes, not
 * biased (a render target, a pack entry, a fallback): their remap is the
 * point-sampled one. 0 at the first pick, which assumes every signed stage
 * biased; the stage loop sets it and the pick is made again. */
static unsigned s_fs_sraw;
/* The CRYCB_TO_RGB stages (nv2a_ps_yuv_key) not bound raw: a render target
 * or a cube map holds RGB, so the draw takes no nv2a_csc for them. 0 at the
 * first pick, as s_fs_sraw; the stage loop sets it and the pick is made
 * again (D3D11 builds its yraw from the bound entries). */
static unsigned s_fs_ycvt;

static unsigned detile_mask(const RenderTarget *const srcs[4], const struct nv2a_ps_consts *pc)
{
    unsigned mask = 0;
    int k;
    if (!nv2a_host_opts()->detile || !nv2a_tex_pack_detile_count() || !s_fs_comb)
        return 0;
    for (k = 0; k < 4; k++)
        if (s_stage_detile[k] && !srcs[k]
            && !nv2a_stage_cube_bind(&s_stage[k], nv2a_stage_ps_mode(&s_stage[k], k))
            && nv2a_hex_wrap_ok(s_stage[k].addr_u, s_stage[k].addr_v)
            && pc->tex_scale[k][2] == 0.0f && pc->tex_scale[k][3] == 0.0f)
            mask |= 1u << k;
    return mask;
}

static id<MTLFunction> fs_select_body(const struct nv2a_pb_vsh *v, int w);
/* RECOMP_TRACE=pb_census: the last combiner key fs_select_body built, and
 * whether the batch takes it (0: the basic shader). */
static uint32_t s_census_key[39];
static int      s_census_rc;

/* The fragment function for the batch: its register combiners when they
 * are programmed (v->rc_set and a stage count), else fs_basic. As the D3D11
 * setup_pixel, the texture shader's modes are nv2a_stage_ps_mode's: cube
 * maps where a stage binds one, the dot-product family, BUMPENVMAP, and 2D
 * for every other sampling mode. */
static id<MTLFunction> fs_select(const struct nv2a_pb_vsh *v, int w)
{
    id<MTLFunction> fn = fs_select_body(v, w);
    s_fs_comb = fn != s_fs_basic && fn != fs_basic();
    s_fs_w = w && s_fs_comb;
    return fn;
}

static id<MTLFunction> fs_select_body(const struct nv2a_pb_vsh *v, int w)
{
    static char msl[65536];
    static struct { int valid; uint32_t r[39]; id<MTLFunction> fn; } memo;
    NV2ACombinerState st;
    uint32_t key[NV2A_PS_KEY_WORDS], hash;
    struct nv2a_ps_key_var var;
    FsEntry *e = NULL;
    char what[32];
    int n;

    s_census_rc = 0;
    if (!(v->rc_set && (v->rc_ctl & 0xFF)))
        return fs_basic();
    var.w = w;
    var.mag = s_fs_mag;
    var.hex = s_fs_hex != 0;
    var.yraw = (nv2a_ps_yuv_key(s_stage, v->control0) & ~s_fs_ycvt) != 0;
    var.sraw = s_fs_sraw;
    var.alo = s_fs_alo;
    nv2a_ps_key_build(key, v, s_stage, &var);
    if (nv2a_census_on) {
        memcpy(s_census_key, key, sizeof key);
        s_census_rc = 1;
    }
    if (memo.valid && !memcmp(memo.r, key, sizeof key))
        return memo.fn;

    nv2a_ps_key_state(key, &st);
    hash = fnv(&st, sizeof st);
    if (!s_fs && !(s_fs = (FsEntry *)calloc(FS_MAX, sizeof *s_fs)))
        return fs_basic();
    for (n = 0; n < s_fs_n; n++)
        if (s_fs[n].hash == hash && !memcmp(&s_fs[n].st, &st, sizeof st)) {
            e = &s_fs[n];
            break;
        }
    if (!e) {
        if (s_fs_n == FS_MAX)
            return fs_basic();
        e = &s_fs[s_fs_n++];
        e->hash = hash;
        e->st = st;
        e->bad = 1;
        if (st.csc)
            nv2a_csc_note("metal", v->control0, nv2a_ps_yuv_key(s_stage, v->control0) & ~s_fs_ycvt,
                          v->rc_fcw0, v->rc_fcw1);
        snprintf(what, sizeof what, "combiners %08X", hash);
        if (d3d8_combiners_generate_msl(&st, msl, (int)sizeof msl) <= 0) {
            s_compile_errors++;
            fprintf(stderr, LOGP "%s: no MSL\n", what);
        } else if ((e->fn = compile_fn(msl, @"fs_main", what)) != nil) {
            e->bad = 0;
            s_fs_compiled++;
        }
    }
    memcpy(memo.r, key, sizeof key);
    memo.valid = 1;
    memo.fn = e->bad ? fs_basic() : e->fn;   /* as D3D11: the basic PS */
    return memo.fn;
}

/* ---- depth / stencil state ---------------------------------------------------
 *
 * As the D3D11 backend's depth_state: SET_DEPTH_FUNC and SET_STENCIL_FUNC
 * are GL compare codes in MTLCompareFunction's order (nv2a_cmp_from_gl), the
 * stencil ops in MTLStencilOperation's (nv2a_stencil_op_from_gl). Depth and
 * stencil each only when enabled; one state per distinct key. */
#define DSS_MAX 64
static struct { uint64_t key; id<MTLDepthStencilState> dss; } s_dss[DSS_MAX];
static int s_dss_n;
/* occ_grid's counted draw of a stencil writer (nv2a_occ_grid_batch): its
 * stencil writes masked off, the test as it is. */
static int s_dss_no_swrite;

static id<MTLDepthStencilState> depth_state(int depth, int stencil)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t f = nv2a_cmp_from_gl(v->depth_func);
    uint64_t key = 0;
    MTLDepthStencilDescriptor *dd;
    id<MTLDepthStencilState> st;
    int i;

    if (depth)
        key |= 1u | f << 1 | (v->depth_mask ? 1u : 0u) << 4;
    if (stencil)
        key |= (uint64_t)(1u | (v->stencil_func & 7u) << 1
                          | nv2a_stencil_op_from_gl(v->stencil_op[0]) << 4
                          | nv2a_stencil_op_from_gl(v->stencil_op[1]) << 8
                          | nv2a_stencil_op_from_gl(v->stencil_op[2]) << 12
                          | (v->stencil_rmask & 0xFFu) << 16
                          | (s_dss_no_swrite ? 0u : v->stencil_wmask & 0xFFu) << 24) << 8;
    for (i = 0; i < s_dss_n; i++)
        if (s_dss[i].key == key)
            return s_dss[i].dss;
    dd = [[MTLDepthStencilDescriptor alloc] init];
    dd.depthCompareFunction = depth ? (MTLCompareFunction)f : MTLCompareFunctionAlways;
    dd.depthWriteEnabled = depth && v->depth_mask ? YES : NO;
    if (stencil) {
        MTLStencilDescriptor *sd = [[MTLStencilDescriptor alloc] init];
        sd.stencilCompareFunction = (MTLCompareFunction)(v->stencil_func & 7u);
        sd.stencilFailureOperation = (MTLStencilOperation)nv2a_stencil_op_from_gl(v->stencil_op[0]);
        sd.depthFailureOperation = (MTLStencilOperation)nv2a_stencil_op_from_gl(v->stencil_op[1]);
        sd.depthStencilPassOperation = (MTLStencilOperation)nv2a_stencil_op_from_gl(v->stencil_op[2]);
        sd.readMask = v->stencil_rmask & 0xFFu;
        sd.writeMask = s_dss_no_swrite ? 0u : v->stencil_wmask & 0xFFu;
        dd.frontFaceStencil = sd;               /* GL one-sided stencil */
        dd.backFaceStencil = sd;
        [sd release];
    }
    st = [s_dev newDepthStencilStateWithDescriptor:dd];
    [dd release];
    if (!st)
        return nil;
    if (s_dss_n >= DSS_MAX)
        return st;   /* uncached: a title with this many wants LRU (leaks) */
    s_dss[s_dss_n].key = key;
    s_dss[s_dss_n].dss = st;
    s_dss_n++;
    return st;
}

/* ---- render-to-texture ---------------------------------------------------------
 *
 * A stage whose texture is a surface this backend draws into samples the
 * render target itself, as the D3D11 backend's rt_texture: guest memory
 * under it only changes at a flip's write-back (and then only for the
 * present surface). nv2a_rt_tex_reads says which reads are the target's,
 * 16-bit ones included: a write-back keeps only the stock columns, so under
 * hor+ a 16-bit frame copy decoded from it was a centred 4:3 picture.
 * The low 27 bits of the address compare, so either memory
 * window matches. The target being
 * drawn into is sampled through a copy (s_self), made by a blit between
 * passes. RECOMP_METAL_NO_RTT=1 decodes guest memory instead (A/B).
 *
 * A texture that starts inside a target, at a whole number of rows down
 * (nv2a_rt_tex_window), as the D3D11 backend's rt_window_copy: the base
 * match finds no target, and the decode over it got the write-back's
 * stock columns, a 4:3 picture of the frame; under hor+ the pass that
 * samples it was centred as a movie would be, the effect over the 4:3
 * columns alone. The batch gets a copy of that rectangle of the
 * target instead (s_win), at host scale, the texture's size, with the
 * target's pads when the window spans its width (nv2a_rt_window_pad), as
 * s_self has them, so the pass is a post pass over the padded frame.
 * Breakdown's post pass reads its 640x480 frame 16 rows down as 640x448. */
static RenderTarget s_self;   /* tex, w, h: the copy; offset: whose */
static RenderTarget s_win;    /* tex, w, h, pad: the window copy; offset: the texture's */
static uint64_t     s_win_copies;

static int aspect_trace(void);

/* Rows of a target's texture per row of its frame: 2 with the own view's
 * band below the frame (nv2a_host_view_band), 1 for a copy of the frame alone
 * (s_win). Normalised v spans the whole texture. */
static uint32_t tex_band(const RenderTarget *rt)
{
    return rt->hh && [rt->tex height] > rt->hh ? (uint32_t)([rt->tex height] / rt->hh) : 1u;
}

static RenderTarget *rt_window_copy(RenderTarget *rt, const Stage *t, uint32_t x, uint32_t y)
{
    uint32_t n = rt->n ? rt->n : 1u;
    uint32_t pad = nv2a_rt_window_pad(x, t->width, rt->w, rt->pad);
    uint32_t hw = (t->width + 2u * pad) * n, hh = t->height * n;

    if (!s_win.tex || s_win.w != t->width || s_win.h != t->height || s_win.hw != hw
            || s_win.hh != hh || [s_win.tex pixelFormat] != [rt->tex pixelFormat]) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:[rt->tex pixelFormat]
                                         width:hw height:hh mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        [s_win.tex release];
        s_win.tex = [s_dev newTextureWithDescriptor:td];
        if (!s_win.tex)
            return NULL;
        s_win.w = t->width;
        s_win.h = t->height;
        s_win.hw = hw;
        s_win.hh = hh;
    }
    /* The window's columns, with the target's hor+ pads when the copy
     * keeps them (a frame-wide window) and past them when not. A copy, not
     * a read, so the target being drawn into serves too, between passes. */
    {
        id<MTLBlitCommandEncoder> b;
        end_encoder();
        ensure_cmd();
        b = [s_cmd blitCommandEncoder];
        [b copyFromTexture:rt->tex
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake((rt->pad + x - pad) * n, y * n, 0)
                      sourceSize:MTLSizeMake(hw, hh, 1)
                       toTexture:s_win.tex
                destinationSlice:0
                destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
    }
    s_win.offset = t->offset;
    s_win.addr = rt->addr + y * rt->pitch;
    s_win.pad = pad;
    s_win.squeeze = nv2a_rt_window_squeeze(x, t->width, rt->w, rt->squeeze);
    s_win.n = n;
    s_win.pitch = rt->pitch;
    s_win.fmt = rt->fmt;
    /* A padded copy is a frame copy made this flip, as a blit's is: a
     * centred 2D batch that reads it where it lies is a lens effect over
     * the frame and is stretched with it (nv2a_aspect_place_copy).
     * Breakdown's post pass also reads the frame's own window through a
     * 16-column strip, which no single triangle of spans. */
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

static RenderTarget *rt_texture(const Stage *t, RenderTarget *cur)
{
    static int off = -1;
    RenderTarget *self = NULL;
    int i;

    if (off < 0)
        off = recomp_env(RENV_METAL_NO_RTT) != NULL;
    if (off || !t->offset)
        return NULL;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->tex || ((rt->addr ^ t->offset) & 0x07FFFFFFu))
            continue;
        if (!nv2a_rt_tex_reads(t->color, t->pitch, rt->fmt, rt->pitch)) {
            /* Decoded from guest memory instead: the write-back's stock
             * columns, or what the title left there. The format
             * word is the last draw's: reuse matches offset and size only. */
            if (aspect_trace() && nv2a_rt_reject_new(rt->fmt, rt->pitch, t->color, t->pitch))
                fprintf(stderr, "[aspect.rt-reject] flip %llu: target 0x%08X surface fmt %X"
                        " pitch %u, texture fmt %X pitch %u\n",
                        (unsigned long long)s_presents, rt->addr, rt->fmt, rt->pitch, t->color,
                        t->pitch);
            continue;
        }
        if (rt_drop_if_stale(rt, "bind"))
            continue;   /* the texture decodes from the title's bytes */
        if (rt == cur) {
            self = rt;
            continue;
        }
        return rt;
    }
    if (!self) {
        /* No target starts at the texture: one may hold it as a window. */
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
    /* copyFromTexture:toTexture: wants equal sizes: the source's host size. */
    if (!s_self.tex || s_self.w != self->w || s_self.h != self->h
            || s_self.hw != self->hw || s_self.hh != self->hh
            || [s_self.tex height] != [self->tex height]) {
        /* The source's whole texture, its own view band included. */
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:self->hw height:[self->tex height]
                                     mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        [s_self.tex release];
        s_self.tex = [s_dev newTextureWithDescriptor:td];
        if (!s_self.tex)
            return NULL;
        s_self.w = self->w;
        s_self.h = self->h;
        s_self.hw = self->hw;
        s_self.hh = self->hh;
    }
    {
        id<MTLBlitCommandEncoder> b;
        end_encoder();
        ensure_cmd();
        b = [s_cmd blitCommandEncoder];
        [b copyFromTexture:self->tex toTexture:s_self.tex];
        [b endEncoding];
    }
    s_self.offset = self->offset;
    s_self.pad = self->pad;
    s_self.squeeze = self->squeeze;   /* a feedback pass reads it as it reads the target */
    s_self.n = self->n;
    s_self_copies++;
    nv2a_census_event(NV2A_EV_SELF_COPY);
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "surface 0x%08X sampled while drawn into:"
                    " bound as a copy\n", self->offset);
    }
    return &s_self;
}

/* ---- draws ------------------------------------------------------------------- */

/* RECOMP_TRACE=aspect: one line per vertex program (0: pass-through) and
 * placement the first time a 2D batch of it is placed, with what it
 * samples: the inventory display.aspect's rules and any per-program
 * override are judged by. */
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

/* ---- render.ao: the scene stage (nv2a_scene_ao.h) ------------------------- */

/* The trigger and fit are shared with D3D11; here are the passes. Off
 * (stock), metal_on_draw and metal_flip test s_ao_on and do nothing else. */
static int s_ao_bad;          /* the passes failed to build: off for the run */
static id<MTLRenderPipelineState> s_ao_pso, s_ao_mul_pso, s_ao_rep_pso;
/* The R8 occlusion map, and the RG32F records (total occlusion, depth) of
 * this frame's last two passes on s_ao_rec_rt, s_ao_i the newest: a top-up
 * reads one and writes the other. */
static id<MTLTexture> s_ao_tex, s_ao_rec[2];
static unsigned s_ao_i;
static const void *s_ao_rec_rt;
/* The fallback's colours: 0 copied at the newest event
 * nv2a_ao_snap picked below the memo, of s_ao_snap_rt; 1 the same
 * target's at the flip. A fallback occludes where the two are close (nv2a_ao_fb_keep). */
static id<MTLTexture> s_ao_snap[2];
static const void *s_ao_snap_rt;
/* The colour the last pass on s_ao_rec_rt left: a top-up gives the full
 * map, not the ratio, where the colour moved since. */
static id<MTLTexture> s_ao_left;
static id<MTLCommandBuffer> s_ao_cmd;   /* ao trace: the last passes' own buffer */
static uint64_t s_ao_runs, s_ao_skips, s_ao_gpu_ns, s_ao_gpu_n;
static int s_ao_trace = -1;
/* ao_dump=DIR[:FROM[:N]]: N frames (default 300) from flip FROM. */
static struct { char dir[480]; unsigned long from, n; int parsed, made; FILE *log; } s_ao_dump;

static int ao_trace(void)
{
    if (s_ao_trace < 0)
        s_ao_trace = recomp_env(RENV_AO_TRACE) != NULL;
    return s_ao_trace;
}

static int s_ao_frames = -1;

static int ao_frames(void)
{
    if (s_ao_frames < 0)
        s_ao_frames = recomp_env(RENV_AO_FRAMES) != NULL;
    return s_ao_frames;
}

static uint32_t ao_rt_id(const void *rt)
{
    return rt ? ((const RenderTarget *)rt)->addr : 0;
}

static int ao_dump_due(void)
{
    if (!s_ao_dump.parsed) {
        const char *v = recomp_env(RENV_AO_DUMP);
        s_ao_dump.parsed = 1;
        nv2a_ao_dump_parse(v, s_ao_dump.dir, sizeof s_ao_dump.dir, &s_ao_dump.from,
                           &s_ao_dump.n);
    }
    if (!(s_ao_dump.dir[0] && s_presents >= s_ao_dump.from
          && s_presents < s_ao_dump.from + s_ao_dump.n))
        return 0;
    /* Made at the first due frame, whose draw-time pass writes first. */
    if (!s_ao_dump.made) {
        s_ao_dump.made = 1;
        mkdir(s_ao_dump.dir, 0755); /* an existing one is fine */
    }
    return 1;
}

static int ao_build(void)
{
    NSError *err = nil;
    id<MTLLibrary> lib;
    id<MTLFunction> vs, fs, cs;
    MTLRenderPipelineDescriptor *pd;
    if (s_ao_pso)
        return 1;
    if (s_ao_bad)
        return 0;
    s_ao_bad = 1;
    lib = metal_compile_library(s_dev, [NSString stringWithUTF8String:NV2A_AO_MSL], "render.ao",
                                &err);
    if (!lib) {
        fprintf(stderr, LOGP "render.ao: MSL compile failed: %s; off\n",
                err ? [[err localizedDescription] UTF8String] : "?");
        return 0;
    }
    vs = [lib newFunctionWithName:@"ao_vs"];
    fs = [lib newFunctionWithName:@"ao_fs"];
    cs = [lib newFunctionWithName:@"ao_comp_fs"];
    [lib release];
    pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
    s_ao_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    pd.fragmentFunction = cs;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.colorAttachments[1].pixelFormat = MTLPixelFormatRG32Float; /* the record, unblended */
    /* ao_view: the map replaces the colour, alpha kept. */
    pd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen
                                     | MTLColorWriteMaskBlue;
    s_ao_rep_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    /* The occlusion multiplies the colour (dst * src); alpha is the
     * title's (a glow or a later pass may read it), so it is not written. */
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorZero;
    pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceColor;
    s_ao_mul_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    [pd release];
    [vs release];
    [fs release];
    [cs release];
    if (!s_ao_pso || !s_ao_rep_pso || !s_ao_mul_pso) {
        fprintf(stderr, LOGP "render.ao: pipeline failed: %s; off\n",
                err ? [[err localizedDescription] UTF8String] : "?");
        [s_ao_pso release];
        [s_ao_rep_pso release];
        [s_ao_mul_pso release];
        s_ao_pso = s_ao_rep_pso = s_ao_mul_pso = nil;
        return 0;
    }
    s_ao_bad = 0;
    return 1;
}

/* A shared copy of tex (rt's size), for ao_dump (written after the wait). */
static id<MTLBuffer> ao_dump_copy(id<MTLTexture> tex, const RenderTarget *rt)
{
    NSUInteger bpr = (NSUInteger)rt->hw * 4u;
    id<MTLBuffer> b = [s_dev newBufferWithLength:bpr * rt->hh options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> bl;
    if (!b)
        return nil;
    ensure_cmd();
    bl = [s_cmd blitCommandEncoder];
    [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(rt->hw, rt->hh, 1) toBuffer:b destinationOffset:0
 destinationBytesPerRow:bpr destinationBytesPerImage:bpr * rt->hh];
    [bl endEncoding];
    return b;
}

static void ao_dump_write(id<MTLBuffer> b, const RenderTarget *rt, const char *tag)
{
    char path[600];
    FILE *f;
    const uint8_t *p = (const uint8_t *)[b contents];
    uint8_t *row;
    snprintf(path, sizeof path, "%s/ao-%06llu-%s.ppm", s_ao_dump.dir,
             (unsigned long long)s_presents, tag);
    f = fopen(path, "wb");
    row = (uint8_t *)malloc((size_t)rt->hw * 3u);
    if (f && row) {
        fprintf(f, "P6\n%u %u\n255\n", rt->hw, rt->hh);
        for (uint32_t y = 0; y < rt->hh; y++) {
            const uint8_t *s = p + (size_t)y * rt->hw * 4u;
            for (uint32_t x = 0; x < rt->hw; x++) {
                row[x * 3u] = s[x * 4u + 2u];
                row[x * 3u + 1u] = s[x * 4u + 1u];
                row[x * 3u + 2u] = s[x * 4u];
            }
            fwrite(row, 1, (size_t)rt->hw * 3u, f);
        }
    }
    free(row);
    if (f)
        fclose(f);
}

static void ao_gpu_collect(void)
{
    if (s_ao_cmd && [s_ao_cmd status] >= MTLCommandBufferStatusCompleted) {
        double t = [s_ao_cmd GPUEndTime] - [s_ao_cmd GPUStartTime];
        if (t > 0) {
            s_ao_gpu_ns += (uint64_t)(t * 1e9);
            s_ao_gpu_n++;
        }
        [s_ao_cmd release];
        s_ao_cmd = nil;
    }
}

/* Copy rt's colour into *tex, made or remade at rt's size (the open pass
 * ends; the next draw loads it again). 0 when no texture of its size could
 * be made. */
static int ao_copy_to(RenderTarget *rt, id<MTLTexture> *tex)
{
    id<MTLBlitCommandEncoder> bl;
    if (!rt || !rt->tex)
        return 0;
    if (!*tex || [*tex width] != rt->hw || [*tex height] != rt->hh) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:[rt->tex pixelFormat] width:rt->hw height:rt->hh
                                     mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        [*tex release];
        *tex = [s_dev newTextureWithDescriptor:td];
        if (!*tex)
            return 0;
    }
    end_encoder();
    ensure_cmd();
    bl = [s_cmd blitCommandEncoder];
    [bl copyFromTexture:rt->tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(rt->hw, rt->hh, 1) toTexture:*tex
       destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [bl endEncoding];
    return 1;
}

/* Copy rt's colour into s_ao_snap[i]. */
static int ao_copy(RenderTarget *rt, int i)
{
    return ao_copy_to(rt, &s_ao_snap[i]);
}

/* Occlude rt's colour now, from its depth buffer. Between passes: the open
 * one ends, and the next draw on rt opens one that loads the result. */
static void ao_apply(RenderTarget *rt)
{
    const struct nv2a_ao_cfg *c = &s_ao_cfg;
    DepthTarget *dt = rt ? rt->dt : NULL;
    struct nv2a_ao_consts k;
    MTLRenderPassDescriptor *rp;
    id<MTLRenderCommandEncoder> e;
    id<MTLBuffer> pre = nil, post = nil, snap = nil;
    int dump, timed = ao_trace(), top = s_ao.fired > 1, fb = s_ao.fallback, i, flat;
    unsigned cur;

    if (!dt || !dt->readable || dt->hw != rt->hw || dt->hh != rt->hh || !ao_build())
        return;
    /* A fallback needs this target's copy from the event before, at its
     * size; without one it is declined (a full pass would occlude the HUD). */
    if (fb && (s_ao_snap_rt != rt || !s_ao_snap[0] || [s_ao_snap[0] width] != rt->hw
               || [s_ao_snap[0] height] != rt->hh))
        return;
    /* A top-up continues this frame's last pass on rt. With none (it was
     * dropped) this one is the first; with one whose record no longer fits
     * (rt regrown since) the pixels moved under it and it is skipped, since
     * a full pass would occlude them twice. */
    if (top && s_ao_rec_rt != rt)
        top = 0;
    /* A window that held a flat draw (the HUD, a glow: nv2a_ao_flat_draw)
     * keeps the ratio and compares no colour. */
    flat = top && s_ao.top_flat;
    if (top && ([s_ao_rec[0] width] != rt->hw || [s_ao_rec[0] height] != rt->hh
                || (!c->view && !flat && (!s_ao_left || [s_ao_left width] != rt->hw
                                          || [s_ao_left height] != rt->hh)))) {
        s_ao_skips++;
        return;
    }
    for (i = 0; i < 3; i++) {
        id<MTLTexture> *tp = i ? &s_ao_rec[i - 1] : &s_ao_tex;
        if (!*tp || [*tp width] != rt->hw || [*tp height] != rt->hh) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:i ? MTLPixelFormatRG32Float
                                                     : MTLPixelFormatR8Unorm
                                             width:rt->hw height:rt->hh mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModePrivate;
            [*tp release];
            *tp = [s_dev newTextureWithDescriptor:td];
            if (!*tp)
                return;
        }
    }
    /* The first pass writes record 0; each top-up the other one. */
    cur = top ? s_ao_i ^ 1u : 0u;
    nv2a_ao_consts_fill(&s_ao, c, rt->hw, rt->hh, rt->h, rt->n, &k);
    k.p3[3] = fb ? 2.0f : flat ? 3.0f : (float)top;
    /* A fallback's colour now; a top-up's too, against the colour the
     * last pass left (outside ao_view and a flat window, which read
     * neither). */
    if ((fb || (top && !flat && !c->view)) && !ao_copy(rt, 1))
        return;
    dump = ao_dump_due();
    end_encoder();
    if (timed) {
        /* The passes in a command buffer of their own, for their GPU time:
         * the frame's work so far is committed (not waited for). */
        ao_gpu_collect();
        flush(0);
    }
    ensure_cmd();
    if (dump)
        pre = ao_dump_copy(rt->tex, rt);
    if (dump && fb)
        snap = ao_dump_copy(s_ao_snap[0], rt);
    /* No visibilityResultBuffer on these encoders: an open visibility test
     * counts none of the passes' samples (D3D11 pauses its query for the
     * same reason). */
    rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = s_ao_tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    e = [s_cmd renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:s_ao_pso];
    [e setFragmentTexture:dt->tex atIndex:0];
    [e setFragmentBytes:&k length:sizeof k atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt->tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[1].texture = s_ao_rec[cur];
    rp.colorAttachments[1].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[1].storeAction = MTLStoreActionStore;
    e = [s_cmd renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:c->view ? s_ao_rep_pso : s_ao_mul_pso];
    [e setFragmentTexture:dt->tex atIndex:0];
    [e setFragmentTexture:s_ao_tex atIndex:1];
    /* The previous record; the first pass reads none, so any texture but
     * the attachment it writes stands in. */
    [e setFragmentTexture:top ? s_ao_rec[s_ao_i] : s_ao_tex atIndex:2];
    /* The fallback's two colours, or a top-up's; a first pass reads
     * neither. */
    [e setFragmentTexture:fb ? s_ao_snap[0] : top && !flat && !c->view ? s_ao_left : s_ao_tex
                  atIndex:3];
    [e setFragmentTexture:fb || (top && !flat && !c->view) ? s_ao_snap[1] : s_ao_tex atIndex:4];
    [e setFragmentBytes:&k length:sizeof k atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    s_ao_i = cur;
    s_ao_rec_rt = rt;
    /* What this pass left, for the next top-up's compare (one without it
     * is skipped above, as one whose record no longer fits). */
    if (!fb && !c->view) {
        ao_copy_to(rt, &s_ao_left);
    } else if (c->view) {
        [s_ao_left release];    /* stale once ao_view goes off: the next copy remakes it */
        s_ao_left = nil;
    }
    rt->dirty = 1;
    s_ao_runs++;
    if (dump)
        post = ao_dump_copy(rt->tex, rt);
    if (timed) {
        /* A second pass in one frame, or the last one's GPU still running:
         * its time is dropped rather than its buffer leaked. */
        if (s_ao_cmd)
            [s_ao_cmd release];
        s_ao_cmd = [s_cmd retain];
        flush(dump);
    } else if (dump) {
        flush(1);
    }
    if (dump && pre && post) {
        char tag[16];
        /* A top-up's pair beside the first pass's: pre2, post2, ...; a
         * fallback's prefb, postfb. */
        snprintf(tag, sizeof tag, fb ? "prefb" : top ? "pre%u" : "pre", s_ao.fired);
        ao_dump_write(pre, rt, tag);
        snprintf(tag, sizeof tag, fb ? "postfb" : top ? "post%u" : "post", s_ao.fired);
        ao_dump_write(post, rt, tag);
        if (snap)
            ao_dump_write(snap, rt, "snapfb");
    }
    [pre release];
    [post release];
    [snap release];
}

/* A pass the trigger fired; one ao_apply declines (no readable depth of
 * the target's size, a record that no longer fits) goes back to the
 * trigger, which then does not count it as run. */
static void ao_run(const void *fire)
{
    uint64_t r = s_ao_runs;
    ao_apply((RenderTarget *)(uintptr_t)fire);
    if (s_ao_runs == r)
        nv2a_ao_dropped(&s_ao);
}

/* Whether an enabled stage samples a live render target (nv2a_ao_layer_draw's
 * reads_rt): rt_texture's match without its copies and drops, as the step
 * runs before the stages bind. The same scan on D3D11. */
static int ao_reads_rt(void)
{
    for (int k = 0; k < 4; k++) {
        const Stage *t = &s_stage[k];
        if (!t->mode || t->mode == 4 || !t->offset)
            continue;
        for (int i = 0; i < RT_MAX; i++)
            if (s_rt[i].tex && !((s_rt[i].addr ^ t->offset) & 0x07FFFFFFu)
                    && nv2a_rt_tex_reads(t->color, t->pitch, s_rt[i].fmt, s_rt[i].pitch))
                return 1;
    }
    return 0;
}

/* Before a draw on rt: the trigger's step, and the passes if it fires. */
static void ao_on_draw(RenderTarget *rt, int has_depth, int zwrite, int colour, int flat)
{
    const RenderTarget *cand = (const RenderTarget *)s_ao.cand;
    int smp = 0;
    const void *fire;
    if (cand)
        for (int k = 0; k < 4 && !smp; k++) {
            const Stage *t = &s_stage[k];
            smp = t->mode && t->mode != 4 && t->offset
                  && !((cand->addr ^ t->offset) & 0x07FFFFFFu);
        }
    fire = nv2a_ao_draw(&s_ao, rt, rt->w, rt->h, has_depth, zwrite, smp);
    if (fire)
        ao_run(fire);
    if (colour)
        nv2a_ao_drew(&s_ao, rt, flat);
    /* An event the frame may end at below the memo (one short of it, or a
     * count the shape window saw): the colour now, for the flip's
     * fallback if the frame ends here. */
    fire = nv2a_ao_snap(&s_ao);
    if (fire)
        s_ao_snap_rt = ao_copy((RenderTarget *)(uintptr_t)fire, 0) ? fire : NULL;
}

/* One vertex of a depth-writing program batch through the CPU interpreter,
 * for the frame's depth fit: oPos z and w as the hardware got them. */
static void ao_sample(const struct nv2a_pb_vsh *v, uint32_t fmt, const float *vf, uint32_t nf4,
                      const int *slot, uint32_t count, int wmode)
{
    float in[NV2A_VSH_INPUTS][4];
    Nv2aVshOut out;
    const uint32_t (*prog)[4];
    uint32_t start;
    uint32_t j, k;
    int s = nv2a_ao_sample_slot(&s_ao, wmode);
    if (s < 0 || !count)
        return;
    j = (uint32_t)(((uint64_t)s_ao.seen * 2654435761u) % count);
    memset(in, 0, sizeof in);
    for (k = 0; k < nf4; k++)
        if (slot[k] >= 0 && slot[k] < NV2A_VSH_INPUTS)
            memcpy(in[slot[k]], vf + ((size_t)j * nf4 + k) * 4u, 16);
    /* oPos alone, so the program's oPos slice (nv2a_vsh_pos_prog). */
    start = v->start;
    prog = nv2a_vsh_pos_prog((const uint32_t (*)[4])v->prog, &start);
    nv2a_vsh_run(prog, start, (float (*)[4])(uintptr_t)v->c, 0,
                 (const float (*)[4])in, &out);
    nv2a_ao_sample_put(&s_ao, s, out.ok ? out.o[NV2A_VSH_O_POS][2] : 0.0f,
                       out.ok ? out.o[NV2A_VSH_O_POS][3] : 0.0f, nv2a_zmax(fmt));
}

/* At the flip, before the frame is shown: the last pass if the trigger
 * held it to here, then the fit for the next frame. */
static void ao_flip(RenderTarget *shown)
{
    int was = s_ao_on;
    s_ao_cfg = *nv2a_ao_cfg();
    /* Its passes read whole targets: not with the own view's band below
     * the frame (nv2a_host_view_band), whose rows they would mix in. */
    s_ao_on = s_ao_cfg.on && !s_ao_bad && nv2a_host_view_band() == 1u;
    if (was) {
        const void *fire = nv2a_ao_flip(&s_ao, shown);
        int fired;
        if (fire)
            ao_run(fire);
        fired = s_ao.fired;
        if (ao_frames()) {
            /* ran: the passes this frame drew. a pass ao_apply declined
             * is in drop= (ao_run), not here. */
            static uint64_t runs0;
            char line[400];
            nv2a_ao_frame_str(&s_ao, line, sizeof line, ao_rt_id);
            fprintf(stderr, LOGP "ao: flip %llu shown@%x ran=%llu %s\n",
                    (unsigned long long)s_presents, ao_rt_id(shown),
                    (unsigned long long)(s_ao_runs - runs0), line);
            runs0 = s_ao_runs;
        }
        if (ao_dump_due()) {
            if (!s_ao_dump.log) {
                char path[600];
                snprintf(path, sizeof path, "%s/ao-frames.txt", s_ao_dump.dir);
                s_ao_dump.log = fopen(path, "w");
            }
            if (s_ao_dump.log) {
                fprintf(s_ao_dump.log, "%llu fired=%d ord=%u want=%u ok=%d conf=%.3f a=%.6f"
                        " b=%.6g wmode=%d wref=%.4g ns=%u\n", (unsigned long long)s_presents,
                        fired, s_ao.ord, s_ao.want, s_ao.fit.ok, s_ao.fit.conf, s_ao.fit.a,
                        s_ao.fit.b, s_ao.fit.wmode, s_ao.fit.wref, s_ao.ns);
                fflush(s_ao_dump.log);
            }
        }
        nv2a_ao_frame_end(&s_ao, shown ? shown->w : 0, shown ? shown->h : 0);
        s_ao_rec_rt = NULL;     /* a top-up is of this frame's pass only */
        s_ao_snap_rt = NULL;    /* and a fallback of this frame's copy */
        if (ao_trace() && s_presents % 300 == 0) {
            ao_gpu_collect();
            fprintf(stderr, LOGP "ao: flip %llu: %llu frames, %llu occluded, %llu missed,"
                    " %llu refused fits; fit a=%.6f b=%.6g conf=%.2f wmode=%d wref=%.4g;"
                    " %llu passes (%llu top-ups, %llu flat, %llu dropped, %llu of them top-ups that"
                    " no longer fit), GPU %.3f ms each;"
                    " %llu late frames (%llu draws), %llu fallbacks, %llu fired early,"
                    " %llu colour copies asked\n",
                    (unsigned long long)s_presents,
                    (unsigned long long)s_ao.frames, (unsigned long long)s_ao.fired_frames,
                    (unsigned long long)s_ao.missed, (unsigned long long)s_ao.no_fit,
                    s_ao.fit.a, s_ao.fit.b, s_ao.fit.conf, s_ao.fit.wmode, s_ao.fit.wref,
                    (unsigned long long)s_ao_runs, (unsigned long long)s_ao.topups,
                    (unsigned long long)s_ao.flat_topups,
                    (unsigned long long)s_ao.drop_total, (unsigned long long)s_ao_skips,
                    s_ao_gpu_n ? (double)s_ao_gpu_ns / (double)s_ao_gpu_n / 1e6 : 0.0,
                    (unsigned long long)s_ao.late_frames, (unsigned long long)s_ao.late_draws,
                    (unsigned long long)s_ao.fallbacks, (unsigned long long)s_ao.earlies,
                    (unsigned long long)s_ao.snaps);
            s_ao_gpu_ns = s_ao_gpu_n = 0;
        }
    } else if (s_ao_on) {
        nv2a_ao_reset(&s_ao);
        if (shown)
            nv2a_ao_frame_end(&s_ao, shown->w, shown->h);
    }
}

/* RECOMP_TRACE=skip: a draw the walker dispatched (indices and all) that this
 * backend did not issue, and why; the flip line's "skipped" counts them. Tells
 * a title's own empty-clip or no-op draws from one lost here. The flip named
 * is the one that presents the draw (the count is bumped at the flip). */
static void skip_note(const char *why, const struct nv2a_pb_draw *d)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_SKIP_TRACE) != NULL;
    if (on) {
        int a;
        fprintf(stderr, LOGP "flip %llu: draw skipped (%s): prim %u idx %u prog %08X"
                " batches %u inline %u", (unsigned long long)s_presents + 1, why, d->prim,
                d->idx_count,
                d->program ? nv2a_vsh_program_hash(nv2a_pb_vsh_state(), NULL) : 0u,
                d->batches, d->inline_data ? d->inline_bytes : 0u);
        for (a = 0; a < NV_VERTEX_ATTRS; a++)
            if (d->attr[a].size)
                fprintf(stderr, " a%d:t%us%u@%u/%u", a, d->attr[a].type, d->attr[a].size,
                        d->attr[a].offset, d->attr[a].stride);
        fputc('\n', stderr);
    }
}

static void metal_on_draw(const struct nv2a_pb_draw *d)
{
    /* The expanded list: at most three entries per index (a fan or a quad
     * strip), grown to the largest batch so far rather than sized to
     * NV_MAX_INDICES. */
    static uint32_t *idx;
    static uint32_t idx_cap;
    static float (*hxy)[2];        /* hor+: a 2D batch's vertex x, y (full width) */
    static uint32_t hxy_cap;
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    enum nv2a_topology topo;
    MTLPrimitiveType ptype;
    RenderTarget *rt;
    id<MTLRenderPipelineState> pso;
    id<MTLFunction> vfn, ffn;
    int fs_wd = 0;   /* fs_select's w, for the detile re-pick */
    unsigned gn = 0, grid = 0;   /* occ_grid: the target's n, and n for a test draw */
    int split = 0;               /* the test draw writes stencil: drawn again, uncounted */
    id<MTLFunction> sffn = nil;  /* its stock function, for that draw */
    struct nv2a_occ_grid gr = {0, 0, 0};
    struct nv2a_vp_consts vc, vc_band;
    MsPsConsts mpc;
    NSUInteger vb_off, ib_off, vbytes;
    uint32_t lo = 0xFFFF, hi = 0, count, nidx, i, k, nf4 = 0;
    int slot[NV2A_VS_MAX_INPUTS];
    float *vf;
    void *ip;
    int cull = 0, cull_all = 0;
    unsigned bump_src;
    int full_w = 0, guest_tex = 0, flat_rt = 0, two_d = 0, have_x = 0, tris = 0, flat = 0;
    int fill = 0;          /* an untextured clear quad, its box fbox (nv2a_aspect_fill_map) */
    float fbox[4];
    int padded_rt = 0;
    float squeeze = 0.0f;
    int lift = 0, wide = 0;
    int vary_z = 0;     /* a program's 2D batch off one oPos.z (nv2a_aspect_gate) */
    int scan;
    int view = 0;       /* own view: drawn again into the band (nv2a_view_match) */
    uint32_t view_box[4], view_clip[4];
    int place = NV2A_PLACE_CENTRE;
    float lo_x = 0, hi_x = 0;   /* hor+: a 2D batch's x range, surface pixels */
    const RenderTarget *srcs[4] = { NULL, NULL, NULL, NULL };
    /* Stages bound for the combiners' shader only: as cubes, black for a
     * dot stage that reads none, or biased signed. A draw that ends on
     * fs_basic after the stage loop binds them again as 2D. */
    unsigned comb_only = 0;
    VsEntry *ve = NULL;
    /* Stencil only on a Z24S8 zeta surface, as on the CPU. */
    int use_s = v->stencil_enable && ((g->format >> 4) & 0xF) == 2;
    int use_z = v->depth_enable || use_s;
    id<MTLTexture> stex[4];
    uint64_t ct = nv2a_pb_cost_start();   /* RECOMP_TRACE=pb_cost, as d3d11_on_draw */

    if (!init())
        return;
    /* A mod's batch filter (nv2a_backend_common.h); D3D11 asks it at the
     * same point. Nothing without the enhancements layer. */
    if (nv2a_batch_skip(d, g, v))
        return;
    /* A batch that writes nothing is dropped, unless a visibility test is
     * counting it: a test's bounding draws typically mask every write. */
    if (g->color_keep == 0xFFFFFFFFu && !(v->depth_enable && v->depth_mask) && !use_s
            && !s_occ_q)
        return;
    if (!d->idx_count) {
        s_draws_skipped++;
        skip_note("no indices", d);
        return;
    }
    @autoreleasepool {
        /* Vertex function and the float4 inputs it reads, in order. */
        if (d->program) {
            VsEntry *e = vs_cache();
            s_draws_prog += d->batches;
            if (!e) {
                s_draws_skipped++;
                skip_note("no vertex shader", d);
                return;
            }
            ve = e;
            vfn = e->fn;
            for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
                if (e->inputs & (1u << i))
                    slot[nf4++] = (int)i;
        } else {
            vfn = s_vs_pass;
            for (k = 0; k < VTX_F4; k++)
                slot[nf4++] = s_vtx_attr[k];
        }
        rt = surface();
        if (!rt) {
            s_draws_skipped++;
            skip_note("no render target", d);
            return;
        }
        if (occ_grid_on())
            gn = nv2a_occ_grid_scale(rt->w, rt->h, rt->pad, rt->hw, rt->hh,
                                     nv2a_host_draw_scale(rt->n));
        grid = gn && nv2a_occ_grid_batch(s_occ_q != NULL, g->color_keep, v) ? gn : 0;
        split = grid && nv2a_stencil_writes(v, g->format);
        if (split && !nv2a_occ_can_pause(&s_occ))
            grid = split = 0;
        /* A grid count is in guest pixels already: no division. */
        occ_target(grid ? 1u : rt->n);
        s_fs_alo = nv2a_occ_grid_alpha_lo(gn, v);
        build_stages();
        stages_cube_rt();
        /* render.ao: before this batch's rings (a pass can wait, under
         * ao_dump, and a wait resets them). A batch that writes nothing
         * reaches here only under a visibility test, and is no step of the
         * trigger on either backend. A translucent layer's
         * depth write is none to it (nv2a_ao_layer_draw). */
        if (s_ao_on && !is_zonly(rt)
                && (g->color_keep != 0xFFFFFFFFu || (v->depth_enable && v->depth_mask)
                    || use_s))
            ao_on_draw(rt, rt->dt != NULL || use_z,
                       v->depth_enable && v->depth_mask
                           && !nv2a_ao_layer_draw((int)g->blend_enable, g->blend_equation,
                                                  g->blend_sfactor, g->blend_dfactor,
                                                  v->atest_enable, v->atest_func, v->atest_ref,
                                                  ao_reads_rt()),
                       g->color_keep != 0xFFFFFFFFu,
                       nv2a_ao_flat_draw(v->depth_enable, v->depth_func,
                                         (int)g->blend_enable, g->blend_sfactor,
                                         g->blend_dfactor));
        bump_src = nv2a_bump_sources(s_stage, v->rc_set && (v->rc_ctl & 0xFF),
                                     v->other_stage_input);
        {
            static int bump_trace = -1;
            if (bump_trace < 0)
                bump_trace = recomp_env(RENV_BUMP_TRACE) != NULL;
            /* Only a combiner draw samples a bump stage (the basic shader
             * reads every stage as plain 2D), so only those are logged. */
            if (bump_trace && v->rc_set && (v->rc_ctl & 0xFF))
                nv2a_bump_trace(v, s_stage, g->flips);
        }
        nv2a_ps_consts_fill(v, s_stage, &mpc.b, nv2a_host_draw_scale(rt->n));
        for (k = 0; k < 4; k++) {
            /* As the D3D11 MipLODBias: only a mipmapped stage has one. */
            const Stage *t = &s_stage[k];
            float b = t->levels > 1 && filter_mip(t->filter) ? lod_bias(t->filter) : 0.0f;
            mpc.tex_bias[k] = b > 15.99f ? 15.99f : b < -16.0f ? -16.0f : b;
        }
        /* The variant declares the buffer: no buffer, no variant. */
        s_fs_mag = nv2a_tex_mag_on() && d->program && mag_init();
        s_fs_hex = 0;   /* known once the stages are bound, below */
        s_fs_sraw = 0;  /* likewise */
        s_fs_ycvt = 0;  /* likewise */
        fs_wd = nv2a_w_depth_on(v, d->program != 0, v->rc_set && (v->rc_ctl & 0xFF));
        ffn = fs_select(v, fs_wd);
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
        ptype = topo == NV2A_TOPO_POINTS ? MTLPrimitiveTypePoint
              : topo == NV2A_TOPO_LINES  ? MTLPrimitiveTypeLine
              :                            MTLPrimitiveTypeTriangle;
        if (v->cull_enable) {     /* as the D3D11 backend's rasterizer_state */
            if (v->cull_face == 0x405)      cull = 1;   /* BACK */
            else if (v->cull_face == 0x404) cull = 2;   /* FRONT */
            else if (v->cull_face == 0x408) cull_all = 1;
        }
        if (cull_all && ptype == MTLPrimitiveTypeTriangle) {
            s_draws_culled++;
            return;
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_SETUP);

        /* Rings first: an overflow flushes, which ends the open pass. */
        vbytes = (NSUInteger)count * nf4 * 16u;
        if (vbytes < 16)
            vbytes = 16;
        if (s_ring_stress < 0) {
            const char *e = recomp_env(RENV_PB_RING_STRESS);
            s_ring_stress = e ? atoi(e) : 0;
        }
        if (s_ring_stress > 0 && ++s_ring_stress_n % (uint32_t)s_ring_stress == 0)
            s_vb_pos = s_vb_size - vbytes / 2u;   /* too near the end: this overflows */
        vf = (float *)ring_alloc(s_vb, s_vb_size, &s_vb_pos, vbytes, &vb_off);
        {
            uint64_t fl = s_flushes;
            ip = vf ? ring_alloc(s_ib, s_ib_size, &s_ib_pos, (NSUInteger)nidx * 4u, &ib_off)
                    : NULL;
            if (vf && ip && fl != s_flushes) {
                /* The index ring overflowed after the vertices were placed,
                 * and its flush reset the vertex ring: place them again. */
                vf = (float *)ring_alloc(s_vb, s_vb_size, &s_vb_pos, vbytes, &vb_off);
            }
        }
        if (!vf || !ip) {
            s_draws_skipped++;
            skip_note("vertex ring", d);
            return;
        }
        /* Each input as float4, fetched as the CPU path does; a disabled
         * one (or one without data) is its SET_VERTEX_DATA value. Stride 0
         * is an array of one element (fetch_attr). */
        for (k = 0; k < nf4; k++) {
            const VertexAttr *a = &d->attr[slot[k]];
            int on = a->size != 0;
            for (i = 0; i < count; i++) {
                float *o = vf + ((size_t)i * nf4 + k) * 4;
                if (!on || !fetch(d, a, lo + i, o))
                    memcpy(o, v->inl[slot[k]], 16);
            }
        }
        memcpy(ip, idx, (size_t)nidx * 4u);
        nv2a_pb_cost_mark(&ct, NV2A_COST_STREAMS);
        if (s_ao_on && d->program && v->depth_enable && v->depth_mask)
            ao_sample(v, g->format, vf, nf4, slot, count,
                      nv2a_w_depth_on(v, 1, v->rc_set && (v->rc_ctl & 0xFF)));
        nv2a_pb_cost_mark(&ct, NV2A_COST_AO);

        /* Hor+: which batches are 2D, and their x range (nv2a_aspect_place
         * decides from it). A pass-through batch is 2D, its positions in
         * surface pixels; a program batch is 2D when its own output is
         * orthographic (nv2a_aspect_scan). With render.snap_2d above
         * render scale 1 the 2D test runs without hor+ too: a 2D batch's
         * stages sample at their 1x points (nv2a_snap_flat2d). */
        full_w = 0;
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
        if (rt->pad && !d->program && nf4 > 0 && s_vtx_attr[0] == 0 && count) {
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
        } else if (scan && d->program && ve && count
                   && !nv2a_aspect_volume(v->depth_enable, v->depth_mask, v->depth_func,
                                          (int)g->blend_enable, g->blend_dfactor,
                                          g->color_keep)) {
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
            /* a shadow volume (nv2a_aspect_volume): counted, not scanned,
             * so the gate's cadence matches D3D11's */
            nv2a_aspect_scan(&ve->hp, NULL, 0, NULL, NULL, 0, NULL, 0, NULL, &lo_x, &hi_x);
        }
        if (have_x)
            full_w = nv2a_aspect_full(lo_x, hi_x, tris ? (const float (*)[2])hxy : NULL,
                                      tris ? idx : NULL, nidx / 3u, rt->w, rt->h, &wide);
        nv2a_pb_cost_mark(&ct, NV2A_COST_ASPECT);

        /* Depth: the zeta surface's buffer, attached to this target's
         * passes from now on (a new pass if the open one lacks it). */
        if (use_z) {
            DepthTarget *dt = depth_target(rt->w, rt->h);
            if (dt && rt->dt != dt) {
                rt->dt = dt;
                if (s_enc_rt == rt)
                    end_encoder();
            }
        }
        /* Textures before the pass: a self copy is a blit between passes. */
        {
            int textured = 0;
            /* Signed channels go up biased only for the combiners' shader,
             * whose key reads them back (fs_basic ignores them). */
            uint32_t sgk = s_fs_comb ? nv2a_ps_signed_key(s_stage) : 0;
            /* YUV stages go up raw only for its CRYCB_TO_RGB variant (csc),
             * and are bound again converted if the draw falls back to
             * fs_basic (comb_only). */
            uint32_t yuk = s_fs_comb ? nv2a_ps_yuv_key(s_stage, v->control0) : 0;
            for (k = 0; k < 4; k++) {
                const Stage *t = &s_stage[k];
                RenderTarget *src;
                int sg = (int)(sgk >> (4 * k) & 0xFu);
                stex[k] = s_black;
                s_stage_pack[k][0] = s_stage_pack[k][1] = 1;
                s_stage_pack[k][2] = 0;
                s_stage_hash[k] = 0;
                s_stage_detile[k] = 0;
                s_stage_cmp[k] = 0;
                if (!t->mode || t->mode == 4)
                    continue;
                textured = 1;
                /* A cube map's faces are decoded from guest memory: one
                 * over a live target is not bound as a cube (cube_rt).
                 * Only the combiners' shader declares one (s_fs_comb);
                 * fs_basic samples face 0. A dot stage that reads no
                 * texture keeps the black one: nothing to decode. */
                if (s_fs_comb && !nv2a_texmode_samples((int)nv2a_stage_ps_mode(t, k))) {
                    comb_only |= 1u << k;
                    continue;
                } else if (s_fs_comb && nv2a_stage_cube_bind(t, nv2a_stage_ps_mode(t, k))) {
                    s_tex_sgn = sg;
                    stex[k] = tex_bind(t, 1);
                    stage_from_cache(k);
                    comb_only |= 1u << k;
                    if (yuk >> k & 1u)
                        s_fs_ycvt |= 1u << k;
                    if (sg && !(s_tex_last && s_tex_last->biased))
                        s_fs_sraw |= 1u << k;
                } else if (s_fs_comb && nv2a_stage_ps_mode(t, k) == 1u
                           && nv2a_tex_depth_bits(t->color)) {
                    /* A shadow-map stage: only the combiners' shader does
                     * the compare (fs_basic samples the guest bytes, as the
                     * CPU path does). */
                    uint32_t dw, dh, dpad;
                    stex[k] = depth_texture(t, &dw, &dh, &dpad);
                    if (!stex[k]) {
                        s_draws_skipped++;
                        return;
                    }
                    s_stage_cmp[k] = 1 + (int)nv2a_shadow_func_host(v->shadow_func);
                    nv2a_ps_consts_rt(&mpc.b, k, t, dw, dh);
                    if (dpad) {
                        /* Hor+: the map was drawn into a padded buffer, its
                         * guest columns between the pads, as a padded render
                         * target's (the loop below; tex_scale.w, rt_offset). */
                        float sc, off;
                        nv2a_rt_guest_read(dw, dpad, &sc, &off);
                        mpc.b.tex_scale[k][0] *= sc;
                        mpc.b.tex_scale[k][3] = off;
                    }
                    rt_read_shift(&mpc.b, k, stex[k], dw, dh, dpad);
                    s_rtt_binds++;
                    nv2a_census_event(NV2A_EV_DEPTH_TEX);
                } else if ((src = rt_texture(t, rt)) != NULL) {
                    if (sg)
                        s_fs_sraw |= 1u << k;
                    if (yuk >> k & 1u)
                        s_fs_ycvt |= 1u << k;
                    stex[k] = src->tex;
                    nv2a_ps_consts_rt(&mpc.b, k, t, src->w, src->h * tex_band(src));
                    if (nv2a_rt_no_alpha(nv2a_tex_linear_twin(t->color)))
                        mpc.b.alpha_only[k] = 2;
                    srcs[k] = src;
                    if (!src->pad && !src->squeeze)
                        flat_rt = 1;
                    else
                        padded_rt = 1;
                    s_rtt_binds++;
                    nv2a_census_event(NV2A_EV_RTT);
                    nv2a_tex_dump_rt(t);
                } else {
                    s_tex_sgn = sg | (yuk >> k & 1u ? NV2A_TEX_YUV_RAW : 0);
                    stex[k] = tex_bind(t, 0);
                    stage_from_cache(k);
                    if (sg && !(s_tex_last && s_tex_last->biased))
                        s_fs_sraw |= 1u << k;
                    else if (sg)
                        comb_only |= 1u << k;
                    if (yuk >> k & 1u)
                        comb_only |= 1u << k;
                    /* A failed bind (s_black, s_magenta) is no raw texel:
                     * black through nv2a_csc would be green. */
                    if (yuk >> k & 1u
                            && !(s_tex_last && s_tex_last->sgn & NV2A_TEX_YUV_RAW))
                        s_fs_ycvt |= 1u << k;
                    if (nv2a_aspect_picture(t->width, rt->w, bump_src >> k & 1))
                        guest_tex = 1;
                }
            }
            s_tex_sgn = 0;
            if (textured)
                s_draws_tex++;
        }
        /* Hor+: a squeeze pass (nv2a_rt_squeeze_pass), as d3d11's
         * aspect_squeeze. The 2D test above runs on padded targets (and for
         * render.snap_2d), so a batch into an unpadded one is tested here,
         * once its stages are known, when it samples a padded or squeezed
         * target or the target holds a squeezed frame whose mark a covering
         * batch replaces. Without hor+ nothing is padded or marked. */
        if (!rt->pad && (padded_rt || rt->squeeze > 0.0f) && count
                && count <= NV2A_ASPECT_UV_MAX) {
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
                         && nv2a_rt_squeeze_covers((const float (*)[2])bxy, count, rt->w,
                                                   rt->h);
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
                    /* As aspect_copy_tracks: a swizzled texture's
                     * coordinates are normalised, a linear one's texels. */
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
        /* Hor+: a perspective screen quad over padded targets, or over
         * nothing and the whole frame (a clear by drawing), is a
         * full-width pass too (nv2a_aspect_screen_quad, nv2a_aspect_quad_ok)
         * and marks the third it lies in as holding a bar; one drawn
         * without depth in such a third is stretched as a piece of a
         * letterbox band (nv2a_aspect_band). */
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
            if ((quad || band)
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
        /* render.scale: a perspective clear quad over an unpadded target
         * drawn at another size is mapped edge to edge as well
         * (nv2a_aspect_fill_quad, nv2a_aspect_fill_map). */
        if (nv2a_aspect_fill_scaled(rt->pad, rt->w, rt->h, rt->hw, rt->hh) && d->program && ve
            && topo == NV2A_TOPO_TRIANGLES && !two_d && !srcs[0] && !srcs[1] && !srcs[2]
            && !srcs[3]) {
            int untex = 1;
            for (k = 0; k < 4; k++)
                if (s_stage[k].mode && s_stage[k].mode != 4)
                    untex = 0;
            fill = untex
                   && nv2a_aspect_fill_quad((const uint32_t (*)[4])v->prog, v->start,
                                            (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count,
                                            idx, nidx / 3u, rt->w, rt->h, fbox);
        }
        /* Hor+: a flat near layer drawn without depth keeps its place but
         * is clipped to the guest columns like the 2D (nv2a_aspect_flat). */
        flat = 0;
        if (rt->pad && d->program && ve && !two_d && !v->depth_enable && count) {
            float fw;
            flat = nv2a_aspect_flat((const uint32_t (*)[4])v->prog, v->start,
                                    (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count, &fw);
            if (flat && aspect_trace())
                aspect_log_flat(ve->hash, count, fw, rt);
        }
        /* A square target is a reflection, glow or shadow map, never a
         * movie: display.movie applies to the frame only. */
        place = rt->pad ? nv2a_aspect_place(two_d, full_w,
                                            nv2a_aspect_place_tex(guest_tex, padded_rt), flat_rt,
                                            rt->w == rt->h ? NV2A_MOVIE_BLACK
                                                           : nv2a_host_opts()->movie_mode)
                        : NV2A_PLACE_CENTRE;
        if (rt->pad && two_d && place == NV2A_PLACE_CENTRE) {
            int copy_rt = 0;
            for (k = 0; k < 4 && !copy_rt; k++)
                copy_rt = srcs[k]
                          && aspect_copy_tracks(srcs[k], &s_stage[k], k,
                                                d->program ? (const uint32_t (*)[4])v->prog
                                                           : NULL,
                                                v->start, (float (*)[4])(uintptr_t)v->c, vf,
                                                nf4, slot, count, ve ? ve->hash : 0);
            place = nv2a_aspect_place_copy(place, two_d, copy_rt);
        }
        if (nv2a_snap_2d_on(rt->n)) {
            /* render.snap_2d: a centred 2D batch samples guest textures at
             * its guest pixels' 1x points (nv2a_uv_snap), as setup_pixel;
             * but not a render target's or a texture pack's. */
            unsigned keep = 0;
            for (k = 0; k < 4; k++)
                if (srcs[k] || nv2a_snap_pack_aside(s_stage_pack[k][0]))
                    keep |= 1u << k;
            nv2a_ps_consts_snap(&mpc.b, s_stage, keep, rt->n,
                                nv2a_snap_flat2d(two_d && !vary_z, place));
        }
        if (place != NV2A_PLACE_CENTRE)
            s_draws_stretch++;
        /* A HUD mod clipped its elements in guest memory: lift the 4:3
         * clip of the 2D it moved (nv2a_aspect_hud_lift). */
        lift = rt->pad && nv2a_aspect_hud_lift(rt->w, rt->h, two_d, flat, full_w,
                                               have_x ? lo_x : 0.0f,
                                               have_x ? hi_x : (float)rt->w);
        if (two_d && rt->pad && aspect_trace())
            aspect_log(ve ? ve->hash : 0, count, nidx / 3u, lo_x, hi_x, rt, place, lift, wide);
        if (rt->pad && two_d && full_w && guest_tex && padded_rt && aspect_trace())
            aspect_log_post(ve ? ve->hash : 0, rt, place);
        /* A batch sampling a padded target the stock way reads it whole,
         * pads and all, which is what a stretched pass wants, short of a
         * square's overscan (nv2a_rt_stretch_read). Any other reads its
         * guest columns (nv2a_rt_guest_read; tex_scale.w,
         * rt_offset), on an unpadded target too: Burnout 3's 640x464 frame
         * has no pad, but the squares it samples do. */
        for (k = 0; k < 4; k++) {
            const RenderTarget *src = srcs[k];
            float sc, off;
            /* A squeeze pass reads its sources whole; a squeezed target is
             * read whole by a stretch or by a batch into a squeezed target
             * (nv2a_rt_squeeze_remap), its middle by anything else. */
            if (!src || squeeze > 0.0f)
                continue;
            if (!src->pad) {
                if (!nv2a_rt_squeeze_remap(src->squeeze, rt->squeeze,
                                           place == NV2A_PLACE_STRETCH
                                               || place == NV2A_PLACE_COVER))
                    continue;
                nv2a_rt_squeeze_read(src->squeeze, &sc, &off);
            } else if (place != NV2A_PLACE_STRETCH && place != NV2A_PLACE_COVER)
                nv2a_rt_guest_read(src->w, src->pad, &sc, &off);
            /* Not a square's overscan: a stretch spans the ratio's pad. */
            else if (!nv2a_rt_stretch_read(src->w, src->h, src->pad, &sc, &off))
                continue;
            mpc.b.tex_scale[k][0] *= sc;
            mpc.b.tex_scale[k][3] = off;
        }
        for (k = 0; k < 4; k++)
            if (srcs[k])
                rt_read_shift_hw(&mpc.b, k, srcs[k]->tex, srcs[k]->w, srcs[k]->h, srcs[k]->pad,
                                 srcs[k]->hw, srcs[k]->hh);
        /* The variant follows the bound entries, so it is picked again
         * here; the stage loop's choices (s_fs_comb) do not change with it.
         * A hex variant that does not compile keeps the stock function the
         * stages were bound for, never fs_basic (as D3D11's retry), with
         * the point remap of a signed stage bound unbiased (s_fs_sraw) if
         * it has one. The first pick assumed every signed stage biased, so
         * when no variant reads the stock bytes the draw takes fs_basic
         * with comb_only bound again as fs_basic reads them, as D3D11's
         * stages_flat. A YUV stage bound as RGB (s_fs_ycvt) drops nv2a_csc
         * the same way. */
        if ((s_fs_hex = detile_mask(srcs, &mpc.b)) != 0 || s_fs_sraw || s_fs_ycvt) {
            int comb = s_fs_comb, fw = s_fs_w;
            id<MTLFunction> hfn = fs_select(v, fs_wd);
            if (!s_fs_comb && s_fs_hex && s_fs_sraw) {
                s_fs_hex = 0;
                hfn = fs_select(v, fs_wd);
            }
            if (s_fs_comb) {
                ffn = hfn;
            } else if (s_fs_sraw || s_fs_ycvt) {
                ffn = hfn;   /* fs_basic */
                s_fs_hex = 0;
                s_fs_sraw = 0;
                s_fs_ycvt = 0;
                for (k = 0; k < 4; k++)
                    if (comb_only >> k & 1) {
                        stex[k] = tex_bind(&s_stage[k], 0);   /* s_tex_sgn 0 */
                        stage_from_cache(k);
                    }
            } else {
                s_fs_hex = 0;
                s_fs_comb = comb;
                s_fs_w = fw;
            }
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_PX_ASPECT);
        nv2a_vp_consts_fill(v, g->format, rt->w, rt->h, rt->pad, &vc);
        nv2a_aspect_map(&vc, rt->w, rt->h, rt->pad, place);
        nv2a_vp_tie_fill(&vc, rt->hw, rt->hh);
        if (fill && aspect_trace())
            aspect_log_fill(ve ? ve->hash : 0, count, fbox, rt, place);
        if (fill && nv2a_aspect_fill_applies(rt->pad, place))
            nv2a_aspect_fill_map(&vc, fbox, rt->w, rt->h);
        vc.u[7] = s_fs_w ? 1u : 0u;   /* spec_ctl.w: the epilogue's W mode */
        vc_band = vc;   /* the own-view band's copy: drawn to be seen, never counted */
        if (gn && !nv2a_occ_grid_fit(&vc, rt->hw, rt->hh, &gr)) {
            /* placed off the grid (a stretch): counted whole, as before,
             * and its alpha test at the host pixel, as it is unmoved */
            if (grid) {
                grid = split = 0;
                occ_target(rt->n);
            }
            if (s_fs_alo) {
                s_fs_alo = 0;
                ffn = fs_select(v, fs_wd);
            }
        } else if (gn) {
            /* the snap's guest blocks moved with the batch */
            mpc.b.occ_sh[0] = gr.dx;
            mpc.b.occ_sh[1] = gr.dy;
        }
        if (s_occ_q) {
            if (grid)
                s_grid_draws++;
            else
                s_grid_whole++;
        }

        if (!s_enc || s_enc_rt != rt)
            begin_encoder(rt, 0, NULL);
        sffn = ffn;
        if (grid)
            ffn = fs_occ_grid();
        pso = pipeline(vfn, ffn, is_zonly(rt));
        if (!pso) {
            s_draws_skipped++;
            skip_note("no pipeline", d);
            return;
        }
        [s_enc setRenderPipelineState:pso];
        if (s_enc_dt) {
            id<MTLDepthStencilState> dss;
            s_dss_no_swrite = split;
            dss = use_z ? depth_state(v->depth_enable, use_s) : depth_state(0, 0);
            s_dss_no_swrite = 0;
            [s_enc setDepthStencilState:dss];
            [s_enc setStencilReferenceValue:use_s ? (v->stencil_ref & 0xFFu) : 0u];
            if (use_z)
                s_draws_z++;
        }
        {
            MTLViewport vp = {0.0, 0.0, (double)rt->hw, (double)rt->hh, 0.0, 1.0};
            MTLScissorRect sr;
            uint32_t b[4], hb[4];
            [s_enc setViewport:vp];
            /* The surface clip, as the hardware scissors (nv2a_draw_box). */
            if (!nv2a_draw_box(g, rt->w, rt->h, b)) {
                s_draws_skipped++;
                skip_note("empty clip box", d);
                return;
            }
            nv2a_aspect_box(b, rt->w, rt->h, rt->pad, rt->n, place, two_d || flat, lift, hb);
            sr.x = hb[0];
            sr.y = hb[1];
            sr.width = hb[2] - hb[0];
            sr.height = hb[3] - hb[1];
            [s_enc setScissorRect:sr];
            /* Own view (nv2a_view.h): the clips this frame drew with, and
             * whether this batch is the local view's. Not while a
             * visibility test counts: a pass cannot resume its counting,
             * and the tests are invisible. */
            nv2a_view_census(rt->w, rt->h, b);
            view = nv2a_host_view_band() > 1u && !s_occ_q && [rt->tex height] > rt->hh
                   && nv2a_view_match(rt->w, rt->h, b, view_box);
            if (view)
                memcpy(view_clip, b, sizeof view_clip);
        }
        [s_enc setFrontFacingWinding:v->front_face != 0x900
                                     ? MTLWindingCounterClockwise : MTLWindingClockwise];
        [s_enc setCullMode:cull == 1 ? MTLCullModeBack
                         : cull == 2 ? MTLCullModeFront : MTLCullModeNone];
        {
            /* Polygon offset (nv2a_depth_bias); a W batch takes it in its
             * shader instead, the hardware bias not reaching a written
             * depth. A new encoder starts at 0, so a batch without offset
             * sets nothing. */
            static uint64_t bias_enc;
            static float bias_set[2];
            float zb = 0.0f, zs = 0.0f;
            if (!s_fs_w)
                nv2a_depth_bias(v, d->prim, g->format, nv2a_host_draw_scale(rt->n), &zb, &zs);
            if (bias_enc != s_enc_serial) {
                bias_enc = s_enc_serial;
                bias_set[0] = bias_set[1] = 0.0f;
            }
            if (zb != bias_set[0] || zs != bias_set[1]) {
                [s_enc setDepthBias:zb slopeScale:zs clamp:0.0f];
                bias_set[0] = zb;
                bias_set[1] = zs;
            }
        }
        {
            float bf[4];
            (void)nv2a_blend_constant(g->blend_enable, g->blend_sfactor,
                                      g->blend_dfactor, g->blend_color, bf, &(int){0});
            [s_enc setBlendColorRed:bf[0] green:bf[1] blue:bf[2] alpha:bf[3]];
        }
        nv2a_bind_shadow_begin(&s_bind, s_enc_serial, memo_on());
        /* The ring stays bound; only where this batch starts moves. */
        if (nv2a_bind_shadow_set(&s_bind.vb, s_vb))
            [s_enc setVertexBuffer:s_vb offset:vb_off atIndex:0];
        else
            [s_enc setVertexBufferOffset:vb_off atIndex:0];
        nv2a_pb_cost_mark(&ct, NV2A_COST_BIND);
        if (d->program) {
            /* c[192] is 3 KB: under setVertexBytes' 4 KB. An encoder keeps
             * its bindings from draw to draw, so while it is the same
             * encoder, buffer 1 still holds c[] and the generation says
             * nothing wrote c[] since (nv2a_pb_vsh_consts_gen), the 3 KB
             * copy is skipped: most batches of a busy frame. */
            uint32_t cg = nv2a_pb_vsh_consts_gen();
            if (!memo_on() || !s_vc1.ok || s_vc1.enc != s_enc_serial || s_vc1.gen != cg) {
                [s_enc setVertexBytes:v->c length:sizeof v->c atIndex:1];
                s_vc1.enc = s_enc_serial;
                s_vc1.gen = cg;
                s_vc1.ok = 1;
                s_c_uploads++;
            }
            [s_enc setVertexBytes:&vc length:sizeof vc atIndex:2];
        } else {
            [s_enc setVertexBytes:&vc length:sizeof vc atIndex:1];
            s_vc1.ok = 0;              /* buffer 1 is vc now, not c[] */
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_CONSTS);
        /* The D3D11 sampler's MipLODBias for a blended pack chain under a
         * guest of one level (nv2a_stage_lod), known once the stages are
         * bound; such a stage's guest bias was 0 above. */
        for (k = 0; k < 4; k++)
            if (s_stage_pack[k][2] && !(s_stage[k].levels > 1 && filter_mip(s_stage[k].filter)))
                mpc.tex_bias[k] = nv2a_stage_lod(0, 0, 0, s_stage_pack[k][0],
                                                 s_stage_pack[k][1], 1, blend_bias()).bias;
        [s_enc setFragmentBytes:&mpc length:sizeof mpc atIndex:0];
        if (grid) {
            uint32_t gk[4] = { gr.n, gr.kx, gr.ky, 0 };
            [s_enc setFragmentBytes:gk length:sizeof gk atIndex:4];
        }
        if (s_fs_w) {
            struct nv2a_wdepth_consts wc;
            nv2a_wdepth_consts_fill(v, d->prim, g->format, nv2a_host_draw_scale(rt->n), &wc);
            [s_enc setFragmentBytes:&wc length:sizeof wc atIndex:1];
        }
        if (s_fs_hex && s_fs_comb) {
            uint32_t hf[4];
            for (k = 0; k < 4; k++)
                hf[k] = s_fs_hex >> k & 1u;
            [s_enc setFragmentBytes:hf length:sizeof hf atIndex:3];
        }
        for (k = 0; k < 4; k++) {
            id<MTLSamplerState> smp = sampler(&s_stage[k], bump_src >> k & 1,
                                              s_stage_pack[k][0], s_stage_pack[k][1],
                                              (int)s_stage_pack[k][2]);
            if (nv2a_bind_shadow_set(&s_bind.tex[k], stex[k]))
                [s_enc setFragmentTexture:stex[k] atIndex:k];
            if (nv2a_bind_shadow_set(&s_bind.smp[k], smp))
                [s_enc setFragmentSamplerState:smp atIndex:k];
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_PX_BIND);
        /* A read of this batch's inputs only: the dump must not move a frame. */
        if (nv2a_tex_dump_on()) {
            int dump_2d = !d->program;
            if (d->program && nv2a_tex_dump_draw_open(s_stage_hash))
                dump_2d = nv2a_aspect_batch_2d((const uint32_t (*)[4])v->prog, v->start,
                                               (float (*)[4])(uintptr_t)v->c, vf, nf4, slot,
                                               count, v->depth_enable);
            nv2a_tex_dump_draw(s_stage_hash, bump_src, dump_2d);
        }
        if (s_fs_mag && s_fs_comb)
            mag_draw(nv2a_host_draw_scale(rt->n));
        else if (nv2a_tex_mag_on() && !d->program && topo == NV2A_TOPO_TRIANGLES)
            mag_pretransformed(vf, nf4, slot, idx, nidx, nv2a_host_draw_scale(rt->n));
        nv2a_pb_cost_mark(&ct, NV2A_COST_PLACE);
        nv2a_census_draw(d, s_census_rc ? s_census_key : NULL, ve ? ve->hash : 0,
                         s_occ_q != NULL);
        [s_enc drawIndexedPrimitives:ptype indexCount:nidx indexType:MTLIndexTypeUInt32
                         indexBuffer:s_ib indexBufferOffset:ib_off];
        if (view) {
            /* The same batch again into the band below the frame, remapped
             * to fill it (nv2a_view_xf_scene), or moved, for a HUD element
             * (nv2a_view_xf_2d). Pipeline, buffers, textures and the
             * stock constants stay as bound. */
            struct nv2a_view_xf xf;
            struct nv2a_vp_consts dv = vc_band;
            MTLViewport bvp = {0.0, (double)rt->hh, (double)rt->hw, (double)rt->hh, 0.0, 1.0};
            MTLScissorRect bsr;
            uint32_t hb[4];
            float box[4];
            int is_2d = !d->program
                        ? nf4 > 0 && s_vtx_attr[0] == 0
                          && nv2a_view_pass_box(vf, nf4 * 4u, count, box)
                        : nv2a_view_scan((const uint32_t (*)[4])v->prog, v->start,
                                         (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count,
                                         v->depth_enable, box) == 1;
            if (is_2d)
                nv2a_view_xf_2d(view_box, rt->w, rt->h, rt->pad, box, &xf);
            else
                nv2a_view_xf_scene(view_box, rt->w, rt->h, &xf);
            nv2a_view_fold(dv.c, &xf);
            nv2a_vp_tie_fill(&dv, rt->hw, rt->hh);
            if (nv2a_view_box(&xf, view_clip, rt->w, rt->h, rt->pad, rt->n, hb)) {
                bsr.x = hb[0];
                bsr.y = hb[1] + rt->hh;
                bsr.width = hb[2] - hb[0];
                bsr.height = hb[3] - hb[1];
                [s_enc setVertexBytes:&dv length:sizeof dv atIndex:d->program ? 2 : 1];
                if (mpc.b.occ_sh[0] != 0.0f || mpc.b.occ_sh[1] != 0.0f) {
                    /* the band's copy is not moved (vc_band): nor its snap */
                    MsPsConsts bpc = mpc;
                    bpc.b.occ_sh[0] = bpc.b.occ_sh[1] = 0.0f;
                    [s_enc setFragmentBytes:&bpc length:sizeof bpc atIndex:0];
                }
                [s_enc setViewport:bvp];
                [s_enc setScissorRect:bsr];
                [s_enc drawIndexedPrimitives:ptype indexCount:nidx
                                   indexType:MTLIndexTypeUInt32 indexBuffer:s_ib
                           indexBufferOffset:ib_off];
                rt->view_drawn = 1;
                s_view_dups++;
            }
        }
        if (split) {
            /* the stencil writer's own draw, whole and uncounted
             * (nv2a_occ_grid_batch); the grid's draw wrote none */
            id<MTLRenderPipelineState> spso = pipeline(vfn, sffn, is_zonly(rt));
            nv2a_occ_pause(&s_occ);
            if (spso) {
                [s_enc setRenderPipelineState:spso];
                if (s_enc_dt)
                    [s_enc setDepthStencilState:use_z ? depth_state(v->depth_enable, use_s)
                                                      : depth_state(0, 0)];
                [s_enc drawIndexedPrimitives:ptype indexCount:nidx indexType:MTLIndexTypeUInt32
                                 indexBuffer:s_ib indexBufferOffset:ib_off];
                s_grid_splits++;
            }
            nv2a_occ_resume(&s_occ);
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_DRAW);
        s_draws += d->batches;
    }
}

/* ---- flip ---------------------------------------------------------------------- */

/* The render target for the surface the walker picked: the one at its
 * offset and pitch (a field buffer and a frame can share an offset),
 * whatever its size. A larger one covers a smaller frame; a smaller
 * one (a buffer drawn only below the display mode's frame) is grown by
 * present_extent. NULL when this backend never drew there; the guest's own
 * bytes are presented then. */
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

/* The part of rt a flip shows, in guest pixels: the walker's present extent
 * when it names this surface (D3D11's present_extent). A target grown for a
 * larger clip (rt_grow) can be bigger than the frame; the rest of it is not
 * the frame. */
static void present_extent(RenderTarget *rt, uint32_t *w, uint32_t *h)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    /* The walker publishes the display mode's frame, which a title that only
     * ever drew this buffer at a smaller clip has no target that big for:
     * grow it (as a larger clip would) rather than show less than the CPU
     * path, which reads the whole frame from guest memory. A failed grow
     * shows what there is. */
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

static uint32_t s_shown_w, s_shown_h;   /* the last flip's present extent */

/* One row of rt's BGRA8 pixels into a 16-bit guest row: in the target's
 * X1R5G5B5 or R5G6B5 format with its constant bits (nv2a_surf_pack_row),
 * R5G6B5 for any other format seen at a 16-bit pitch. */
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

/* The X8R8G8B8 and X1A7R8G8B8 formats' constant alpha bits over the w x h
 * 32-bit guest pixels just written at dst (nv2a_surf_pack_row, in place):
 * the host alpha is what the combiners made, the guest's what the surface
 * stores. */
static void fix32(const RenderTarget *rt, uint8_t *dst, uint32_t pitch, uint32_t h)
{
    uint32_t f = rt->fmt & 0xFu, y;

    if (f < 0x4 || f > 0x7)
        return;
    for (y = 0; y < h; y++)
        nv2a_surf_pack_row(f, dst + (size_t)y * pitch, rt->w, dst + (size_t)y * pitch);
}

/* rt's pixels into the guest surface at `addr`, `pitch` bytes a row: 32-bit
 * as they are (BGRA8 is X8R8G8B8's byte order) but for the constant alpha
 * bits (fix32), 16-bit packed by pack16. Runs after the wait, on the
 * executor's thread. */
static void write_back(RenderTarget *rt, uint32_t addr, uint32_t pitch)
{
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + addr;
    uint32_t bpp = pitch / rt->w, w = rt->w, y;

    /* det_pipe: the guest bytes change only with every guest thread parked. */
    if (!nv2a_pb_pipe_guest_write(addr, pitch, w * (bpp >= 4 ? 4u : bpp == 2 ? 2u : 0u), rt->h))
        return;

    if (bpp >= 4) {
        [rt->tex getBytes:dst bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, w, rt->h)
              mipmapLevel:0];
        fix32(rt, dst, pitch, rt->h);
    } else if (bpp == 2) {
        static uint32_t *row;
        static uint32_t row_cap;
        if (row_cap < w) {
            uint32_t *n = (uint32_t *)realloc(row, (size_t)w * 4);
            if (!n)
                return;
            row = n;
            row_cap = w;
        }
        for (y = 0; y < rt->h; y++) {
            uint16_t *o = (uint16_t *)(dst + (size_t)y * pitch);
            [rt->tex getBytes:row bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, y, w, 1)
                  mipmapLevel:0];
            pack16(rt, row, o, w);
        }
    } else {
        return;
    }
    tex_cache_stale(addr, pitch * rt->h);
    s_writebacks++;
}

/* A scaled rt (render.scale > 1) read back once at the flip, hw x hh BGRA8
 * tightly packed: the window shows it as it is and the write-back boxes it
 * down to guest size, so one getBytes serves both. NULL on no memory. */
static const uint8_t *host_readback_band(RenderTarget *rt, int band);

static const uint8_t *host_readback(RenderTarget *rt)
{
    return host_readback_band(rt, 0);
}

/* band: the own view's band below the frame (nv2a_view.h) instead of the
 * frame, for the window and the host dump only; the guest's write-back
 * reads the frame. */
static const uint8_t *host_readback_band(RenderTarget *rt, int band)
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
    [rt->tex getBytes:px bytesPerRow:rt->hw * 4u
           fromRegion:MTLRegionMake2D(0, band ? rt->hh : 0, rt->hw, rt->hh) mipmapLevel:0];
    return px;
}

/* write_back for a scaled rt: the host pixels (host_readback) averaged over
 * each n x n block, so the guest -- RECOMP_FB_DUMP, fb_dump_at, the title --
 * sees a w x h frame at its pitch, packed as write_back packs. */
static void write_back_scaled(RenderTarget *rt, const uint8_t *px, uint32_t addr,
                              uint32_t pitch)
{
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + addr;
    uint32_t bpp = pitch / rt->w, w = rt->w, n = rt->n, y;
    uint32_t aw = rt->hw - rt->pad * n;   /* host columns from the guest's first */
    float sh = nv2a_occ_grid_read_shift(occ_grid_on(), rt->w, rt->h, rt->pad, rt->hw, rt->hh);

    /* det_pipe: the guest bytes change only with every guest thread parked. */
    if (!nv2a_pb_pipe_guest_write(addr, pitch, w * (bpp >= 4 ? 4u : bpp == 2 ? 2u : 0u), rt->h))
        return;

    px += (size_t)rt->pad * n * 4u;   /* hor+: the guest columns, centred */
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

/* ---- write-back on demand ---------------------------------------------------
 *
 * Guest memory under a render target is written only when something is about
 * to read it: the executor's dumps (sync_guest), a texture decode over it
 * (tex_bind), the eviction of a target (surface). The title itself
 * was never seen reading its framebuffer (metal-zero-copy-present, design),
 * and D3D11 never writes back at all. metal_writeback=always, or
 * metal_no_rtt, writes the present surface at every flip as before. */
static int s_guard_always;   /* metal_fb_guard saw a title read */

static int wb_always(void)
{
    const char *e = recomp_env(RENV_METAL_WRITEBACK);
    return (e && !strcasecmp(e, "always")) || recomp_env(RENV_METAL_NO_RTT) != NULL
           || s_guard_always;
}

/* rt into guest memory now, at `pitch`, if drawn since the last write-back.
 * Waits for the GPU; the ring positions survive the wait, since a draw may
 * have placed its vertices already (tex_bind runs inside on_draw). */
/* Managed storage (a discrete GPU): queue the copy back of the GPU's
 * contents, which the next wait completes. Nothing on unified memory. */
static void rt_managed_sync(RenderTarget *rt)
{
#if TARGET_OS_OSX
    id<MTLBlitCommandEncoder> b;

    if (s_unified)
        return;
    end_encoder();
    ensure_cmd();
    b = [s_cmd blitCommandEncoder];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [b synchronizeResource:rt->tex];
#pragma clang diagnostic pop
    [b endEncoding];
#else
    (void)rt;   /* no Managed storage on iOS */
#endif
}

static void rt_sync(RenderTarget *rt, uint32_t pitch, enum nv2a_census_wb why)
{
    NSUInteger vb = s_vb_pos, ib = s_ib_pos;
    const uint8_t *px;

    if (!rt->tex || !rt->dirty || !pitch || pitch < rt->w * 2u)
        return;
    guard_open();
    @autoreleasepool {
        rt_managed_sync(rt);
        if (s_cmd)
            flush(1);
        else if (s_last_cmd && [s_last_cmd status] < MTLCommandBufferStatusCompleted)
            [s_last_cmd waitUntilCompleted];
        s_vb_pos = vb;
        s_ib_pos = ib;
        if (rt->hw == rt->w)
            write_back(rt, rt->addr, pitch);
        else if ((px = host_readback(rt)) != NULL)
            write_back_scaled(rt, px, rt->addr, pitch);
        rt->dirty = 0;
        rt_own_reset(rt);
        nv2a_census_wb(why, (uint64_t)pitch * rt->h);
    }
}

/* nv2a_pb_backend.sync_guest: the target present_target would pick for this
 * surface (offset, covering guest w x h), else the most recently used one at its
 * address (a surface dump of a target drawn at another clip). */
static void metal_sync_guest(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    RenderTarget *rt = NULL;
    uint32_t addr = nv2a_pb_dma_resolve(offset) & 0x07FFFFFFu;
    int i;

    guard_open();
    if (s_failed)
        return;
    for (i = 0; i < RT_MAX && !rt; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset && s_rt[i].w >= w && s_rt[i].h >= h)
            rt = &s_rt[i];
    if (!rt) {
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *c = &s_rt[i];
            if (c->tex && (c->addr & 0x07FFFFFFu) == addr
                    && (!rt || c->last_use > rt->last_use))
                rt = c;
        }
    }
    if (rt && !rt_drop_if_stale(rt, "sync"))
        rt_sync(rt, pitch, NV2A_WB_SYNC);
}

/* For tests/nv2a_backend_smoke: write-backs so far, and the host pixels
 * (hw x hh BGRA8, tightly packed) of the target at a colour offset, read
 * back now, so a test can box-filter them itself. */
uint64_t nv2a_pb_metal_writebacks(void) { return s_writebacks; }

/* For tests/nv2a_backend_smoke: blits copied on the GPU and in guest memory,
 * and the live targets. */
void nv2a_pb_metal_blit_stats(uint64_t *gpu, uint64_t *guest, unsigned *targets)
{
    int i;
    *gpu = s_blits_gpu;
    *guest = s_blits_guest;
    *targets = 0;
    for (i = 0; i < RT_MAX; i++)
        *targets += s_rt[i].tex != nil;
}

/* For tests/nv2a_backend_smoke: the target at a colour offset as the Hor+
 * copy rule sees it: -1 none, 0 not a blit copy (or drawn into since), 1
 * a copy a blit filled this flip, 2 one from an earlier flip. */
int nv2a_pb_metal_copy_state(uint32_t offset)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset)
            return !s_rt[i].copy ? 0 : s_rt[i].copy_flip == (uint32_t)s_presents ? 1 : 2;
    return -1;
}

/* For tests/nv2a_backend_smoke: the MSL version the runtime shaders
 * compile at (major << 16 | minor), as the compile options report it: with
 * metal_msl_version=0 that is the OS default (0x40001 on macOS 27). 0 before
 * init and before macOS 13, where the options have no version. */
unsigned nv2a_pb_metal_msl_version(void)
{
    if (!s_dev)
        return 0;
    if (@available(macOS 13.0, iOS 16.0, *))
        return (unsigned)metal_compile_options().languageVersion;
    return 0;
}

/* For tests/nv2a_backend_smoke: the size of the target at a colour offset
 * and the part of it the last flip showed, 0 when there is none (the shape
 * of nv2a_pb_d3d11_shown). */
int nv2a_pb_metal_shown(uint32_t offset, uint32_t *tw, uint32_t *th,
                        uint32_t *sw, uint32_t *sh)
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
const uint8_t *nv2a_pb_metal_host_pixels(uint32_t offset, uint32_t *hw, uint32_t *hh)
{
    int i;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && rt->offset == offset) {
            rt_managed_sync(rt);
            if (s_cmd)
                flush(1);
            *hw = rt->hw;
            *hh = rt->hh;
            return host_readback(rt);
        }
    }
    return NULL;
}

/* ---- metal_fb_guard ----------------------------------------------------------
 *
 * After each lazy flip the present surface's pages are PROT_NONE; the first
 * access from any thread is recorded by the handler, which opens the pages
 * again and lets it proceed. A title READ then switches the run to
 * metal_writeback=always (that read saw the last write-back, or the seed); a
 * write needs nothing from the GPU (the allocator's bzero on re-allocation is
 * one) and is logged once. Debug only: PROT_NONE turns a kernel-side access to
 * those pages (read() into re-allocated memory) into EFAULT. */
static struct {
    uintptr_t plo, phi;          /* the page span made PROT_NONE */
    uint32_t addr;
    volatile int armed, hit;
    uintptr_t far, pc;
    uint32_t write;
    char th[24];
    struct sigaction prev_bus, prev_segv;
} s_guard;

static void guard_handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t f = (uintptr_t)si->si_addr;
    struct sigaction *prev;

    if (s_guard.armed && f >= s_guard.plo && f < s_guard.phi) {
        uint32_t esr = 0;
        uintptr_t pc = 0;
#if defined(__APPLE__) && defined(__aarch64__)
        {
            ucontext_t *uc = (ucontext_t *)ucv;
            esr = uc->uc_mcontext->__es.__esr;
            pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
        }
#endif
        if (!s_guard.hit) {
            s_guard.far = f;
            s_guard.pc = pc;
            s_guard.write = (esr >> 6) & 1u;   /* ESR WnR */
            s_guard.th[0] = 0;
            pthread_getname_np(pthread_self(), s_guard.th, sizeof s_guard.th);
            s_guard.hit = 1;
        }
        mprotect((void *)s_guard.plo, s_guard.phi - s_guard.plo, PROT_READ | PROT_WRITE);
        s_guard.armed = 0;
        return;   /* re-executes the access */
    }
    prev = sig == SIGBUS ? &s_guard.prev_bus : &s_guard.prev_segv;
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, ucv);
            return;
        }
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
        prev->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
}

/* Open the pages before this thread reads or writes them itself. */
static void guard_open(void)
{
    if (s_guard.armed) {
        s_guard.armed = 0;
        mprotect((void *)s_guard.plo, s_guard.phi - s_guard.plo, PROT_READ | PROT_WRITE);
    }
}

/* At the flip: report what the last span saw, then close the new one. */
static void guard_flip(uint32_t addr, uint32_t len)
{
    static int on = -1, said_write;
    uintptr_t pg = (uintptr_t)getpagesize(), lo;

    if (on < 0) {
        on = recomp_env(RENV_METAL_FB_GUARD) != NULL;
        if (on) {
            /* Installed now, after the title's own fault handlers, and
             * chained to them for every fault outside the span. */
            struct sigaction sa;
            memset(&sa, 0, sizeof sa);
            sa.sa_sigaction = guard_handler;
            sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGBUS, &sa, &s_guard.prev_bus);
            sigaction(SIGSEGV, &sa, &s_guard.prev_segv);
            fprintf(stderr, LOGP "fb_guard: armed; a title read of the present surface"
                    " switches to metal_writeback=always\n");
        }
    }
    if (!on)
        return;
    guard_open();
    if (s_guard.hit) {
        Dl_info di;
        const char *sym = dladdr((void *)s_guard.pc, &di) && di.dli_sname ? di.dli_sname : "?";
        unsigned long off = sym[0] != '?' ? (unsigned long)(s_guard.pc - (uintptr_t)di.dli_saddr)
                                          : (unsigned long)s_guard.pc;
        uint32_t ga = (uint32_t)(s_guard.far - (uintptr_t)xbox_GetMemoryOffset());
        if (!s_guard.write) {
            fprintf(stderr, LOGP "fb_guard: guest READ of present surface 0x%08X (at 0x%08X)"
                    " by '%s' pc %s+0x%lX; switching to metal_writeback=always\n",
                    s_guard.addr, ga, s_guard.th, sym, off);
            s_guard_always = 1;
        } else if (!said_write++) {
            fprintf(stderr, LOGP "fb_guard: guest WRITE of present surface 0x%08X (at 0x%08X)"
                    " by '%s' pc %s+0x%lX; ignored\n", s_guard.addr, ga, s_guard.th, sym, off);
        }
        s_guard.hit = 0;
    }
    if (s_guard_always || !addr || !len)
        return;
    lo = (uintptr_t)xbox_GetMemoryOffset() + addr;
    s_guard.addr = addr;
    s_guard.plo = lo & ~(pg - 1);
    s_guard.phi = (lo + len + pg - 1) & ~(pg - 1);
    __atomic_store_n(&s_guard.armed, 1, __ATOMIC_SEQ_CST);
    if (mprotect((void *)s_guard.plo, s_guard.phi - s_guard.plo, PROT_NONE) != 0)
        s_guard.armed = 0;
}

/* ---- Visibility tests: Metal visibility-result counting ---------------------
 *
 * The shared tracker (nv2a_occ, nv2a_backend_common.h) as the D3D11 backend
 * drives it: BeginVisibilityTest is CLEAR_REPORT_VALUE +
 * SET_ZPASS_PIXEL_COUNT_ENABLE(1), EndVisibilityTest is ENABLE(0) +
 * GET_REPORT; each stretch with counting on is one query, and a report sums
 * the stretches since the last clear, completing later (poll at every batch
 * and flip, with a flush on the ack thread's idle tick) or as visible after
 * 250 ms. The count is samples passing depth and stencil, alpha-test discard
 * applied.
 *
 * A query here is a list of slots in s_vis, one per render pass it spans:
 * Metal resets, at the start of a pass, every offset that pass names (even
 * in setVisibilityResultMode:Disabled), so a slot never outlives its pass
 * and a stretch over a pass change takes a new one. Slots accumulate within
 * the pass. A result is in once every slot's command buffer has completed,
 * so GET_REPORT commits the open command buffer: a count held to the flip
 * lands a frame later than D3D11's, and light shafts whose brightness
 * comes from the count come out too bright. A slot freed while
 * its command buffer is still in flight retires until the flip's wait.
 *
 * At the end of each walk, before a semaphore release that follows a
 * report (both on_poll) and at the flip after its wait, nv2a_occ_settle
 * waits for the results while the frame's RECOMP_DEBUG=occ_settle_us budget
 * lasts (8000 by default; asleep until a completed handler, occ_wait, which
 * commits a query still in the open s_cmd), then settles whatever is still pending with the
 * report address's last count (visible the first time), so the title never
 * reads a test as incomplete (nv2a_backend_common.h). At stock
 * almost nothing is left to settle: the reports' command buffers were
 * committed at GET_REPORT. occ_delay_us holds every result back (a test
 * hook for a slow GPU).
 *
 * RECOMP_METAL_OCC=sync waits at GET_REPORT; =fixed leaves reports to the
 * walker (RECOMP_ZPASS_FIXED, every test visible). */
#define OCC_QSLOTS 16
/* Pending and retired reports, a query each at least, and the open ones. */
#define OCC_POOL   (NV2A_OCC_PENDING * 3 + NV2A_OCC_SEG)
typedef struct OccQuery {
    int                   slot[OCC_QSLOTS];
    id<MTLCommandBuffer>  cmd[OCC_QSLOTS];   /* retained */
    int                   n, ovf;
    struct OccQuery      *next;              /* free list */
} OccQuery;
static OccQuery          s_qpool[OCC_POOL];
static OccQuery         *s_qfree;
static int               s_qmade;
static unsigned char     s_vis_used[VIS_SLOTS];
static int               s_vis_next;
static int               s_retire[VIS_SLOTS], s_nretire;
static struct nv2a_occ   s_occ;
static int               s_occ_mode = -1;  /* 0 defer, 1 sync, 2 fixed */
static uint64_t          s_occ_ovf;
/* The settle's wait (occ_wait) sleeps on this; a command buffer holding a
 * visibility slot broadcasts it from its completed handler. */
static pthread_mutex_t   s_occ_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    s_occ_cv = PTHREAD_COND_INITIALIZER;

static int occ_mode(void)
{
    if (s_occ_mode < 0) {
        const char *e = recomp_env(RENV_METAL_OCC);
        s_occ_mode = !e ? 0 : !strcasecmp(e, "sync") ? 1 : !strcasecmp(e, "fixed") ? 2 : 0;
    }
    return s_occ_mode;
}

static int vis_alloc(void)
{
    int i, k;
    for (k = 0; k < VIS_SLOTS; k++) {
        i = (s_vis_next + k) % VIS_SLOTS;
        if (!s_vis_used[i]) {
            s_vis_used[i] = 1;
            s_vis_next = (i + 1) % VIS_SLOTS;
            ((uint64_t *)[s_vis contents])[i] = 0;
            return i;
        }
    }
    return -1;
}

static void occ_pass_begin(void)
{
    OccQuery *q = s_occ_q;
    int i;
    if (!q || !s_enc || s_occ_slot >= 0)
        return;
    if (q->n >= OCC_QSLOTS || (i = vis_alloc()) < 0) {
        q->ovf = 1;
        s_occ_ovf++;
        return;
    }
    q->slot[q->n] = i;
    q->cmd[q->n] = [s_cmd retain];
    q->n++;
    if (!s_cmd_occ_wake) {
        [s_cmd addCompletedHandler:^(id<MTLCommandBuffer> c) {
            (void)c;
            pthread_mutex_lock(&s_occ_mu);
            pthread_cond_broadcast(&s_occ_cv);
            pthread_mutex_unlock(&s_occ_mu);
        }];
        s_cmd_occ_wake = 1;
    }
    [s_enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:(NSUInteger)i * 8u];
    s_occ_slot = i;
}

static void occ_pass_end(void)
{
    if (s_occ_slot >= 0 && s_enc)
        [s_enc setVisibilityResultMode:MTLVisibilityResultModeDisabled
                                offset:(NSUInteger)s_occ_slot * 8u];
    s_occ_slot = -1;
}

static uint64_t occ_now_us(void *ctx)
{
    struct timespec ts;
    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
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
    q->n = 0;
    q->ovf = 0;
    return q;
}

static int cmd_done(id<MTLCommandBuffer> c)
{
    MTLCommandBufferStatus st = [c status];
    return st == MTLCommandBufferStatusCompleted || st == MTLCommandBufferStatusError;
}

static void occ_put(void *ctx, void *qv)
{
    OccQuery *q = (OccQuery *)qv;
    int i;
    (void)ctx;
    if (!q)
        return;
    if (q == s_occ_q) {     /* not expected: the tracker ends a query first */
        occ_pass_end();
        s_occ_q = NULL;
    }
    for (i = 0; i < q->n; i++) {
        if (cmd_done(q->cmd[i]))
            s_vis_used[q->slot[i]] = 0;
        else
            s_retire[s_nretire++] = q->slot[i];
        [q->cmd[i] release];
    }
    q->n = 0;
    q->next = s_qfree;
    s_qfree = q;
}

static void occ_begin(void *ctx, void *qv)
{
    (void)ctx;
    occ_pass_end();
    s_occ_q = (OccQuery *)qv;
    occ_pass_begin();
}

/* The draw's target scale to the tracker: a test spanning targets of two
 * scales counts each in its own query (nv2a_occ_target_scale). */
static void occ_target(unsigned n)
{
    if (s_occ.ops)
        nv2a_occ_target_scale(&s_occ, n);
}

static void occ_end(void *ctx, void *qv)
{
    (void)ctx;
    if (s_occ_q == (OccQuery *)qv) {
        occ_pass_end();
        s_occ_q = NULL;
    }
}

static int occ_result(void *ctx, void *qv, int flush_gpu, uint64_t *count)
{
    OccQuery *q = (OccQuery *)qv;
    const uint64_t *v = (const uint64_t *)[s_vis contents];
    uint64_t sum = 0;
    int i;
    (void)ctx;
    for (i = 0; i < q->n; i++) {
        if (q->cmd[i] == s_cmd) {       /* not committed yet */
            if (!flush_gpu)
                return 0;
            flush(0);
        }
        if (!cmd_done(q->cmd[i]))
            return 0;
    }
    for (i = 0; i < q->n; i++)
        sum += v[q->slot[i]];
    *count = q->ovf ? NV2A_OCC_VISIBLE : sum;
    return 1;
}

static int occ_cmds_done(const OccQuery *q)
{
    int i;
    for (i = 0; i < q->n; i++)
        if (!cmd_done(q->cmd[i]))
            return 0;
    return 1;
}

/* The settle's wait for q (nv2a_occ_ops.wait): commit q's buffer if it is
 * still open, then sleep until the completed handlers say its buffers are
 * done. The old settle polled their status in a loop, 38% of the walker's
 * samples on BLiNX 1's stage 1-3. No wake is lost: Metal sets a
 * buffer's status before its completed handlers run, and the handler
 * broadcasts under s_occ_mu, the lock this checks the status under. The
 * 1 ms slices are defensive only, against a handler that never runs. */
static int occ_wait(void *ctx, void *qv, uint64_t us)
{
    OccQuery *q = (OccQuery *)qv;
    uint64_t end = occ_now_us(NULL) + us, now;
    int i, done;
    (void)ctx;
    for (i = 0; i < q->n; i++)
        if (q->cmd[i] == s_cmd) {
            flush(0);
            break;
        }
    pthread_mutex_lock(&s_occ_mu);
    while (!(done = occ_cmds_done(q)) && (now = occ_now_us(NULL)) < end) {
        uint64_t w = end - now < 1000 ? end - now : 1000;
        struct timespec ts = { 0, (long)(w * 1000) };
        pthread_cond_timedwait_relative_np(&s_occ_cv, &s_occ_mu, &ts);
    }
    pthread_mutex_unlock(&s_occ_mu);
    return done;
}

static const struct nv2a_occ_ops s_occ_ops = {
    occ_get, occ_put, occ_begin, occ_end, occ_result, occ_now_us, NULL, occ_wait
};

static uint64_t occ_env_us(recomp_env_id id, uint64_t def)
{
    long v = recomp_env_int(id, (long)def);
    return v > 0 ? (uint64_t)v : 0;
}

static int occ_ready_on(void)
{
    if (occ_mode() == 2 || !init())
        return 0;
    if (!s_occ.ops) {
        nv2a_occ_init(&s_occ, &s_occ_ops, (uint8_t *)xbox_GetMemoryOffset());
        nv2a_occ_set_delay(&s_occ, occ_env_us(RENV_OCC_DELAY_US, 0));
        if (recomp_env(RENV_OCC_SETTLE_US))
            nv2a_occ_set_settle(&s_occ, occ_env_us(RENV_OCC_SETTLE_US, 0));
        else
            nv2a_occ_set_settle_auto(&s_occ, NV2A_OCC_SETTLE_US_HOST);
        nv2a_occ_set_trace(&s_occ, recomp_env(RENV_ZPASS_TRACE) != NULL);
        nv2a_occ_set_spin(&s_occ, recomp_env(RENV_OCC_SETTLE_SPIN) != NULL);
        nv2a_occ_set_exact(&s_occ, recomp_env_on(RENV_DETERMINISTIC));
        nv2a_occ_set_pace(&s_occ, recomp_env(RENV_DET_PACE));
        nv2a_occ_set_boolean(&s_occ, nv2a_occ_boolean_pick(recomp_env(RENV_OCC_BOOL),
                                                        recomp_env_on(RENV_DETERMINISTIC)));
    }
    return 1;
}

static void metal_on_zpass(int enable)
{
    if (occ_ready_on()) {
        @autoreleasepool {
            nv2a_occ_zpass(&s_occ, enable);
        }
    }
}

static void metal_on_zpass_clear(void)
{
    if (occ_ready_on()) {
        @autoreleasepool {
            nv2a_occ_zpass_clear(&s_occ);
        }
    }
}

static uint64_t s_report_commits;    /* flushes at GET_REPORT */

/* Does the report just pushed at va count in the open command buffer? */
static int report_in_cmd(uint32_t va)
{
    const struct nv2a_occ_report *p;
    int k, i;
    if (!s_occ.npend || s_occ.pend[s_occ.npend - 1].va != va)
        return 0;
    p = &s_occ.pend[s_occ.npend - 1];
    for (k = 0; k < p->n; k++) {
        const OccQuery *q = (const OccQuery *)p->q[k];
        for (i = 0; i < q->n; i++)
            if (q->cmd[i] == s_cmd)
                return 1;
    }
    return 0;
}

static int metal_on_report(uint32_t va)
{
    if (!occ_ready_on())
        return 0;
    @autoreleasepool {
        nv2a_occ_report(&s_occ, va, occ_mode() == 1);
        /* Commit now, so the count can land within the frame, as a D3D11
         * query's does; held to the flip, it lands a frame late. Only when
         * the report counts in s_cmd: each commit ends the pass (a tile
         * store and load), and a report whose queries drew nothing, or
         * drew in a buffer already committed, gains nothing from it. */
        if (occ_mode() == 0 && s_cmd && report_in_cmd(va)) {
            s_report_commits++;
            flush(0);
        }
    }
    return 1;
}

static void occ_settle(int flip);

/* At the end of a walk, before a semaphore release after a report, and
 * every ack pass (retired queries only, unflushed, when nothing is
 * pending). */
static void metal_on_poll(void)
{
    if (s_occ.npend || s_occ.nret) {
        @autoreleasepool {
            occ_settle(0);
        }
    }
}

/* At a run-ahead checkpoint under occ_ckpt_defer: metal_on_report has
 * committed the buffer a report counts in, so an unflushed poll suffices
 * (a commit per checkpoint would end the pass each time). */
static int metal_on_report_pending(void)
{
    if (!s_occ.npend)
        return 0;
    @autoreleasepool {
        nv2a_occ_poll(&s_occ, 0);
    }
    return s_occ.npend;
}

/* After a wait every command buffer is done: retired slots free. */
static void occ_after_wait(void)
{
    while (s_nretire)
        s_vis_used[s_retire[--s_nretire]] = 0;
    if (s_occ.ops)
        nv2a_occ_poll(&s_occ, 0);
}

/* At the end of a walk, before a semaphore release after a report, and at
 * the flip after its wait. Not in occ_after_wait, which also runs at the
 * waits inside a walk (a full ring, a readback), where the title cannot
 * read yet. */
static void occ_settle(int flip)
{
    if (!s_occ.ops)
        return;
    if (flip)
        nv2a_occ_flip(&s_occ);
    else
        nv2a_occ_settle(&s_occ);
}

static void flip_log(uint32_t surface_offset, RenderTarget *rt)
{
    static int on = -1;
    static uint64_t p_draws, p_prog, p_skip, p_cull, p_clears, p_tex, p_up,
                    p_chg, p_re, p_fl, p_occ, p_vis, p_late, p_super, p_sync, p_ovf,
                    p_set, p_stale, p_first, p_cup;
    static int zt = -1;
    if (sh_trace() && (s_sh_flip.lib || s_sh_flip.pso || s_sh_flip.tex_ns >= 5000000))
        fprintf(stderr, LOGP "build flip %llu: %u libraries %.1f ms, %u pipelines %.1f ms,"
                " %u texture uploads %.1f ms\n", (unsigned long long)s_presents,
                s_sh_flip.lib, s_sh_flip.lib_ns / 1e6, s_sh_flip.pso, s_sh_flip.pso_ns / 1e6,
                s_sh_flip.tex, s_sh_flip.tex_ns / 1e6);
    memset(&s_sh_flip, 0, sizeof s_sh_flip);
    mag_flip();
    nv2a_tex_dump_flip(s_presents);
    /* With a pack, its hit count every 600 flips, flip trace or not. */
    if (nv2a_tex_pack_count() && s_presents % 600 == 0) {
        fprintf(stderr, LOGP "textures.pack: %llu hits so far, %llu by level 0\n",
                (unsigned long long)nv2a_tex_pack_hits(),
                (unsigned long long)nv2a_tex_pack_top_hits());
        if (recomp_env(RENV_TEX_PACK_TRACE))
            nv2a_tex_pack_print_misses();
    }
    if (on < 0) {
        on = recomp_env(RENV_FLIP_LOG) != NULL;
        zt = recomp_env(RENV_ZPASS_TRACE) != NULL;
    }
    /* The visibility totals so far: a run killed by its timeout has no
     * exit to print them at, so the last of these is the run's. */
    if ((on || zt) && s_occ.reports && s_presents % 300 == 0) {
        nv2a_occ_summary(&s_occ, "[METAL]");
        if (s_grid_draws || s_grid_whole)
            fprintf(stderr,
                    LOGP "occ_grid: %llu test draws on guest centres (%llu stencil writers "
                    "drawn again), %llu counted whole\n",
                    (unsigned long long)s_grid_draws, (unsigned long long)s_grid_splits,
                    (unsigned long long)s_grid_whole);
    }
    if (!on)
        return;
    fprintf(stderr, "[METAL] flip %llu batches %llu prog %llu skipped %llu"
            " culled %llu clears %llu tex %llu uploads %llu changed %llu rehash %llu"
            " flushes %llu consts %llu occ %llu (visible %llu, pending %d, late %llu, superseded %llu,"
            " settled %llu (stale %llu, first %llu), sync %llu us, slot overflow %llu)"
            " present 0x%08X walker 0x%08X\n",
            (unsigned long long)s_presents,
            (unsigned long long)(s_draws - p_draws),
            (unsigned long long)(s_draws_prog - p_prog),
            (unsigned long long)(s_draws_skipped - p_skip),
            (unsigned long long)(s_draws_culled - p_cull),
            (unsigned long long)(s_clears - p_clears),
            (unsigned long long)(s_draws_tex - p_tex),
            (unsigned long long)(s_tex_uploads - p_up),
            (unsigned long long)(s_tex_changed - p_chg),
            (unsigned long long)(s_tex_rehash - p_re),
            (unsigned long long)(s_flushes - p_fl),
            (unsigned long long)(s_c_uploads - p_cup),
            (unsigned long long)(s_occ.reports - p_occ),
            (unsigned long long)(s_occ.vis - p_vis), s_occ.npend,
            (unsigned long long)(s_occ.late - p_late),
            (unsigned long long)(s_occ.super - p_super),
            (unsigned long long)(s_occ.settled - p_set),
            (unsigned long long)(s_occ.stale - p_stale),
            (unsigned long long)(s_occ.first - p_first),
            (unsigned long long)(s_occ.sync_us - p_sync),
            (unsigned long long)(s_occ_ovf - p_ovf),
            rt ? rt->offset : 0, surface_offset);
    p_occ = s_occ.reports; p_vis = s_occ.vis; p_late = s_occ.late;
    p_super = s_occ.super; p_sync = s_occ.sync_us; p_ovf = s_occ_ovf;
    p_set = s_occ.settled; p_stale = s_occ.stale; p_first = s_occ.first;
    p_draws = s_draws; p_prog = s_draws_prog; p_skip = s_draws_skipped;
    p_cull = s_draws_culled; p_clears = s_clears; p_tex = s_draws_tex;
    p_up = s_tex_uploads; p_chg = s_tex_changed; p_re = s_tex_rehash;
    p_fl = s_flushes; p_cup = s_c_uploads;
    if (rt && rt->pad && aspect_trace()) {
        static uint64_t p_stretch;
        fprintf(stderr, LOGP "flip %llu hor+: target %ux%u pad %u (%ux%u host),"
                " %llu batches off-centre\n", (unsigned long long)s_presents,
                rt->w, rt->h, rt->pad, rt->hw, rt->hh,
                (unsigned long long)(s_draws_stretch - p_stretch));
        p_stretch = s_draws_stretch;
    }
}

static void prof_flip_end(uint64_t t_flip0)
{
    static uint64_t p_wb, p_ds, p_pa;
    int i;
    if (!prof_on())
        return;
    for (i = 0; i < s_prof_ncmd; i++) {
        id<MTLCommandBuffer> c = s_prof_cmd[i];
        if ([c status] == MTLCommandBufferStatusCompleted) {
            CFTimeInterval a = [c GPUStartTime], b = [c GPUEndTime];
            if (b > a)
                s_pa.gpu += (uint64_t)((b - a) * 1e9);
        }
        [c release];
    }
    s_pa.ncmd += (uint64_t)s_prof_ncmd;
    s_prof_ncmd = 0;
    s_pa.flip += prof_now() - t_flip0;
    if (++s_pa.n == 300) {
        double n = (double)s_pa.n;
        fprintf(stderr, LOGP "prof %llu flips: on_flip %.3f ms = wait %.3f + hostrb %.3f"
                " + wb %.3f + winrb %.3f + winpush %.3f + blit %.3f (+rest); gpu %.3f ms"
                " over %.1f cmd buffers/flip; %llu write-backs, %llu decode syncs,"
                " %llu pitch-alias binds; rt ownership hashes %.3f ms/flip\n",
                (unsigned long long)s_presents,
                s_pa.flip / n / 1e6, s_pa.wait / n / 1e6, s_pa.hostrb / n / 1e6,
                s_pa.wb / n / 1e6, s_pa.winrb / n / 1e6, s_pa.winpush / n / 1e6,
                s_pa.blit / n / 1e6, s_pa.gpu / n / 1e6, s_pa.ncmd / n,
                (unsigned long long)(s_writebacks - p_wb),
                (unsigned long long)(s_decode_syncs - p_ds),
                (unsigned long long)(s_pitch_alias_binds - p_pa), s_pa.hash / n / 1e6);
        p_wb = s_writebacks;
        p_ds = s_decode_syncs;
        p_pa = s_pitch_alias_binds;
        memset(&s_pa, 0, sizeof s_pa);
    }
}

/* RECOMP_DEBUG=metal_host_dump=<prefix>: the frame as drawn, host size,
 * every fb_dump_flips flip (20), <prefix>host_NNNNN.png by present count. A
 * guest-size dump (fb_dump) shows only the centre of a padded target. */
static int host_dump_due(void)
{
    static const char *prefix;
    static int every = -1;
    if (every < 0) {
        const char *e = recomp_env(RENV_FB_DUMP_FLIPS);
        prefix = recomp_env(RENV_METAL_HOST_DUMP);
        every = e ? atoi(e) : 0;
        if (every <= 0)
            every = 20;
    }
    return prefix && ((s_presents + 1) % (uint64_t)every) == 0;
}

static void host_dump(RenderTarget *rt, uint32_t hcw, uint32_t hch, int band)
{
    const uint8_t *px = host_readback_band(rt, band);
    char path[1024];

    if (!px || !hcw || !hch)
        return;
    snprintf(path, sizeof path, "%shost_%05llu%s", recomp_env(RENV_METAL_HOST_DUMP),
             (unsigned long long)(s_presents + 1), img_dump_ext());
    /* BGRA rows rt->hw wide; the alpha is dropped, as the 24-bit BMP did. */
    img_dump_write(path, px, (size_t)rt->hw * 4u, hcw, hch, 4, 0);
}

#ifdef XBOXRECOMP_ENHANCE
/* ── The mods' 3D debug draw (nv2a_dbg_draw.h, mod API version 8) ─────────
 *
 * As the D3D11 backend's: at the flip, into the target about to be shown,
 * before the sync, the readbacks and the dumps, in a loading pass on the
 * target that attaches its own depth buffer (rt->dt), whose z is the
 * frame's normalised z, the clip z / w of the game's projection. The
 * vertices are clip space already; the shader only narrows x to the
 * guest's columns of a hor+ target. The vertex buffer is reused: the
 * flip's flush(1) waits for the pass that read it. */
static const char s_dbg_msl[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct DV { packed_float4 p; uchar4 c; };\n"
    "struct VO { float4 p [[position]]; float4 c; };\n"
    "vertex VO dbg_vs(uint id [[vertex_id]], device const DV *v [[buffer(0)]],\n"
    "                 constant float &xs [[buffer(1)]]) {\n"
    "    VO o;\n"
    "    float4 p = float4(v[id].p);\n"
    "    o.p = float4(p.x * xs, p.yzw);\n"
    "    o.c = float4(v[id].c) / 255.0;\n"
    "    return o;\n"
    "}\n"
    "fragment float4 dbg_fs(VO i [[stage_in]]) { return i.c; }\n";

static id<MTLRenderPipelineState> s_dbg_pso[2];     /* without, with a depth attachment */
static id<MTLDepthStencilState> s_dbg_dss[3];       /* test and write, test, off */
static id<MTLBuffer> s_dbg_vb;
static size_t s_dbg_vb_cap;
static int s_dbg_failed;

static int dbg_init(void)
{
    id<MTLFunction> vs, fs;
    int k;

    /* s_dbg_failed, not s_dbg_pso[0], says whether the whole pipeline is
     * there: a depth state can fail after both pipelines were made. */
    if (s_dbg_pso[0] || s_dbg_failed)
        return !s_dbg_failed;
    s_dbg_failed = 1;
    vs = compile_fn(s_dbg_msl, @"dbg_vs", "nv2a_dbg_vs");
    fs = compile_fn(s_dbg_msl, @"dbg_fs", "nv2a_dbg_fs");
    if (!vs || !fs)
        return 0;
    for (k = 0; k < 2; k++) {
        MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
        NSError *err = nil;
        pd.vertexFunction = vs;
        pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        /* Straight alpha: the mods' colours are 0xAARRGGBB as written. */
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        if (k) {
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        }
        s_dbg_pso[k] = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        [pd release];
        if (!s_dbg_pso[k]) {
            fprintf(stderr, LOGP "debug draw pipeline failed (%s); no 3D debug drawing\n",
                    err ? [[err localizedDescription] UTF8String] : "?");
            if (s_dbg_pso[0]) {
                [s_dbg_pso[0] release];
                s_dbg_pso[0] = nil;
            }
            return 0;
        }
    }
    for (k = 0; k < 3; k++) {
        MTLDepthStencilDescriptor *dd = [[MTLDepthStencilDescriptor alloc] init];
        dd.depthCompareFunction = k < 2 ? MTLCompareFunctionLessEqual : MTLCompareFunctionAlways;
        dd.depthWriteEnabled = k == 0 ? YES : NO;
        s_dbg_dss[k] = [s_dev newDepthStencilStateWithDescriptor:dd];
        [dd release];
        if (!s_dbg_dss[k]) {
            fprintf(stderr, LOGP "debug draw depth state failed; no 3D debug drawing\n");
            return 0;
        }
    }
    s_dbg_failed = 0;
    return 1;
}

static void dbg_present(RenderTarget *rt)
{
    const struct nv2a_dbg_list *l = nv2a_dbg_take();
    const size_t stride = sizeof(struct nv2a_dbg_vtx);
    uint32_t first[NV2A_DBG_SEGS], at = 0;
    float xs;
    int s, z;

    if (!l || !l->total || !rt || !rt->tex || !dbg_init())
        return;
    for (s = 0; s < NV2A_DBG_SEGS; s++) {
        first[s] = at;
        at += l->n[s];
    }
    if ((size_t)at * stride > s_dbg_vb_cap) {
        size_t c = s_dbg_vb_cap ? s_dbg_vb_cap : 65536;
        while (c < (size_t)at * stride)
            c *= 2;
        [s_dbg_vb release];
        s_dbg_vb = [s_dev newBufferWithLength:c options:MTLResourceStorageModeShared];
        s_dbg_vb_cap = s_dbg_vb ? c : 0;
        if (!s_dbg_vb)
            return;
    }
    for (s = 0; s < NV2A_DBG_SEGS; s++)
        if (l->n[s])
            memcpy((uint8_t *)[s_dbg_vb contents] + (size_t)first[s] * stride, l->v[s],
                   (size_t)l->n[s] * stride);
    begin_pass(rt, 0, NULL, 0, 1.0f, 0);
    if (!s_enc)
        return;
    z = s_enc_dt != NULL;
    xs = nv2a_dbg_xscale(rt->w, rt->pad);
    {
        MTLViewport vp = {0.0, 0.0, (double)rt->hw, (double)rt->hh, 0.0, 1.0};
        [s_enc setRenderPipelineState:s_dbg_pso[z]];
        [s_enc setViewport:vp];
        [s_enc setCullMode:MTLCullModeNone];
        [s_enc setVertexBuffer:s_dbg_vb offset:0 atIndex:0];
        [s_enc setVertexBytes:&xs length:sizeof xs atIndex:1];
        nv2a_bind_shadow_drop(&s_bind);    /* buffer 0 is no longer the ring */
        s_vc1.ok = 0;                      /* buffer 1 is xs now, not c[] */
    }
    for (s = 0; s < NV2A_DBG_SEGS; s++) {
        int xray = s == NV2A_DBG_TRI_XRAY || s == NV2A_DBG_LINE_XRAY;
        int line = s == NV2A_DBG_LINE || s == NV2A_DBG_LINE_XRAY;
        if (!l->n[s] || (!xray && !z))
            continue;
        if (z)
            [s_enc setDepthStencilState:s_dbg_dss[xray ? 2 : s == NV2A_DBG_TRI_OPAQUE ? 0 : 1]];
        [s_enc drawPrimitives:line ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle
                  vertexStart:first[s]
                  vertexCount:l->n[s]];
    }
    end_encoder();
}
#endif /* XBOXRECOMP_ENHANCE */

static void metal_flip(uint32_t surface_offset, uint32_t pitch)
{
    RenderTarget *rt = NULL;
    uint32_t addr = surface_offset ? nv2a_pb_dma_resolve(surface_offset) : 0;
    const uint8_t *hpx = NULL;   /* a scaled rt's host pixels (host_readback) */
    uint64_t t_flip0 = prof_on() ? prof_now() : 0, t;
    int always = wb_always(), win = 0, layer = 0, hdump = 0;
    uint32_t cw = 0, ch = 0, hcw = 0, hch = 0;   /* the frame, guest and host */
    uint32_t band_y = 0;   /* own view: the band's first host row, when it is shown */

    guard_open();
    if (init()) {
        @autoreleasepool {
            int wb;
            id<MTLTexture> slot = nil;
            rt = present_target(surface_offset);
            /* AO first: the debug overlay draws on the frame and is not scene. */
            ao_flip(rt);
            if (rt) {
                /* The frame's target size, for a HUD canvas on "frame". */
                nv2a_aspect_frame_publish(rt->w, rt->h);
                present_extent(rt, &cw, &ch);
                hcw = (cw + 2u * rt->pad) * rt->n;
                hch = ch * rt->n;
                s_shown_w = cw;
                s_shown_h = ch;
#ifdef XBOXRECOMP_ENHANCE
                dbg_present(rt);
#endif
                /* Own view: the local player's view, drawn below the frame
                 * this frame, is what the window shows (nv2a_view.h). */
                band_y = rt->view_drawn ? rt->hh : 0u;
            }
            nv2a_view_flip(rt ? rt->w : 0u, rt ? rt->h : 0u);
            {
                int i;
                for (i = 0; i < RT_MAX; i++)
                    s_rt[i].view_drawn = 0;
            }
            win = rt && xbox_FramebufferWindowRunning();
            /* Layer mode: the frame goes to the window as a GPU copy into the
             * presenter's back slot (fb_present_metal.m), below. */
            layer = win && s_layer;
            wb = rt && addr && pitch && pitch >= rt->w * 2u && always;
            hdump = rt && host_dump_due();
            if (rt && (wb || hdump || (win && !layer)))
                rt_managed_sync(rt);
            t = prof_t();
            flush(1);
            occ_settle(1);
            prof_add(&s_pa.wait, t);
            if (hdump)
                host_dump(rt, hcw, hch, band_y != 0);
            if (layer) {
                /* After the wait, in a command buffer of its own that nobody
                 * waits for: the flip's wait never includes the copy, nor a
                 * present pass still reading the slot (tracked hazards order
                 * the two on the GPU). Published once committed, so the main
                 * thread's pass that shows it is committed after it. */
                t = prof_t();
                slot = (id<MTLTexture>)xbox_FramebufferWindowBackTexture(hcw, hch, rt->n,
                                                                         rt->pad);
                if (slot) {
                    id<MTLBlitCommandEncoder> b;
                    ensure_cmd();
                    b = [s_cmd blitCommandEncoder];
                    [b copyFromTexture:rt->tex sourceSlice:0 sourceLevel:0
                          sourceOrigin:MTLOriginMake(0, band_y, 0)
                            sourceSize:MTLSizeMake(hcw, hch, 1)
                             toTexture:slot destinationSlice:0 destinationLevel:0
                     destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [b endEncoding];
                    flush(0);
                    xbox_FramebufferWindowPublishTexture();
                    s_window_presents++;
                }
                prof_add(&s_pa.blit, t);
            }
            /* The host-size readback only when something reads it: the
             * write-back below or the readback-mode window. */
            t = prof_t();
            if (rt && rt->hw != rt->w && (wb || (win && !layer)))
                hpx = host_readback(rt);
            prof_add(&s_pa.hostrb, t);
            if (wb) {
                t = prof_t();
                if (rt->hw == rt->w)
                    write_back(rt, addr, pitch);
                else if (hpx)
                    write_back_scaled(rt, hpx, addr, pitch);
                rt->dirty = 0;
                nv2a_census_wb(NV2A_WB_FLIP, (uint64_t)pitch * rt->h);
                prof_add(&s_pa.wb, t);
                if (addr == rt->addr && pitch == rt->pitch)
                    rt_own_reset(rt);
            }
        }
    }
    s_presents++;
    /* The [MEM] exit line's GPU figure: every allocation this device made
     * for the process (the presenter's too, on the shared device). Unified
     * memory has no separate non-local pool. */
    if (s_dev && (s_presents == 1 || s_presents % 60 == 0))
        mem_stats_gpu_note("metal", (uint64_t)[s_dev currentAllocatedSize], MEM_STATS_NA);
    flip_log(surface_offset, rt);
    if (s_presents == 1 || (s_presents % 300) == 0)
        fprintf(stderr, LOGP "present #%llu: surface 0x%08X (%s), %llu clears,"
                " %llu draws (%llu vertex-program), %llu skipped, %llu culled,"
                " %llu texture uploads, %llu rehashes, %llu write-backs (%s),"
                " %llu decode syncs, %llu pitch-alias binds, %llu stale drops,"
                " %llu evictions lost, %llu grows, %llu partial clears;"
                " shaders %llu vs + %llu fs, %llu compile errors;"
                " %llu z-clears, %llu depth draws, %llu rt binds (%llu self copies,"
                " %llu window copies);"
                " %llu window presents (%s); %llu flushes,"
                " %llu at GET_REPORT\n",
                (unsigned long long)s_presents, surface_offset,
                rt ? "drawn here" : "guest bytes",
                (unsigned long long)s_clears, (unsigned long long)s_draws,
                (unsigned long long)s_draws_prog, (unsigned long long)s_draws_skipped,
                (unsigned long long)s_draws_culled,
                (unsigned long long)s_tex_uploads, (unsigned long long)s_tex_rehash,
                (unsigned long long)s_writebacks, always ? "always" : "lazy",
                (unsigned long long)s_decode_syncs, (unsigned long long)s_pitch_alias_binds,
                (unsigned long long)s_stale_drops, (unsigned long long)s_evict_lost,
                (unsigned long long)s_grows,
                (unsigned long long)s_partial_clears,
                (unsigned long long)s_vs_compiled, (unsigned long long)s_fs_compiled,
                (unsigned long long)s_compile_errors,
                (unsigned long long)s_zclears, (unsigned long long)s_draws_z,
                (unsigned long long)s_rtt_binds, (unsigned long long)s_self_copies,
                (unsigned long long)s_win_copies,
                (unsigned long long)s_window_presents,
                s_layer ? "CAMetalLayer slots" : "texture readback",
                (unsigned long long)s_flushes, (unsigned long long)s_report_commits);
    if ((s_presents == 1 || (s_presents % 300) == 0) && (s_blits_gpu || s_blits_guest))
        fprintf(stderr, LOGP "present #%llu: 2D blits %llu target copies, %llu in guest"
                " memory\n", (unsigned long long)s_presents, (unsigned long long)s_blits_gpu,
                (unsigned long long)s_blits_guest);
    if (!always && rt && addr && pitch)
        guard_flip(addr, pitch * rt->h);
    if (!pitch || !addr || layer) {
        prof_flip_end(t_flip0);
        return;
    }
    xbox_FramebufferWindowSet(addr, pitch);
    /* Readback mode (metal_present=readback, or no CAMetalLayer window): a
     * surface drawn here reaches the window by readback, getBytes of rt->tex
     * after the flip's wait, a copy into the window's slot, then
     * SDL_UpdateTexture. It reads the texture, not the guest bytes. A surface
     * the backend never drew (guest bytes) goes as the CPU path presents it,
     * in either mode. */
    if (rt && hpx && win) {
        /* Scaled: the frame's part of the host-size readback above; the
         * own view's band read now, after the write-back took the frame. */
        if (band_y && !(hpx = host_readback_band(rt, 1))) {
            prof_flip_end(t_flip0);
            return;
        }
        t = prof_t();
        xbox_FramebufferWindowPresentPixels(hpx, hcw, hch, rt->hw * 4u, 4u);
        prof_add(&s_pa.winpush, t);
        s_window_presents++;
        prof_flip_end(t_flip0);
        return;
    }
    if (rt && rt->hw == rt->w && win) {
        static uint8_t *px;
        static size_t cap;
        size_t need = (size_t)cw * ch * 4u;
        if (cap < need) {
            uint8_t *n = (uint8_t *)realloc(px, need);
            if (n) {
                px = n;
                cap = need;
            }
        }
        if (cap >= need) {
            t = prof_t();
            [rt->tex getBytes:px bytesPerRow:cw * 4u
                   fromRegion:MTLRegionMake2D(0, band_y, cw, ch) mipmapLevel:0];
            prof_add(&s_pa.winrb, t);
            t = prof_t();
            xbox_FramebufferWindowPresentPixels(px, cw, ch, cw * 4u, 4u);
            prof_add(&s_pa.winpush, t);
            s_window_presents++;
            prof_flip_end(t_flip0);
            return;
        }
    }
    /* Guest bytes go to the window: our read, not the title's (the guard
     * may have armed this surface above). Headless, nothing reads them. */
    if (xbox_FramebufferWindowRunning())
        guard_open();
    xbox_FramebufferWindowPresent(addr, pitch);
    prof_flip_end(t_flip0);
}

/* render.scale changed at this flip: every target and depth buffer was made
 * at the old factor. Targets go with the eviction's write-back, so the next
 * one at that surface seeds from what was drawn at the new scale. After the
 * present, so the frame being shown keeps the targets it was drawn in.
 *
 * The texture cache stays. Its entries are guest texels at guest size, which
 * no scale changes; a render-to-texture input binds the target itself
 * (rt_texture, s_self resized by its own check), and the write-back marks
 * every entry over a target's memory stale (tex_cache_stale). Dropping it
 * made the next flip decode and upload every texture again: 180-550 ms on
 * Jet Set Radio Future's title screen, the freeze seen at each change. */
static void scale_drop(void)
{
    int i;
    @autoreleasepool {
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
            if (!d->tex)
                continue;
            if (s_enc_dt == d)
                end_encoder();
            [d->tex release];
            memset(d, 0, sizeof *d);
        }
    }
    /* Queries issued at the old scale are read at it: a count taken at 2x
     * divided by 1 would report four times the samples. Retired results go
     * unread (nv2a_occ_set_scale). */
    if (s_occ.ops) {
        @autoreleasepool {
            occ_settle(0);
        }
        nv2a_occ_set_scale(&s_occ, nv2a_host_render_scale());
    }
    fprintf(stderr, LOGP "render.scale=%u from this flip: targets dropped\n",
            nv2a_host_render_scale());
}

/* Live options (nv2a_host_opts_request) are applied after the present:
 * the one point where no target is bound and no upload is in flight, and
 * the frame shown was drawn at the old render.scale, which the present
 * sizes its source by (applied first, a 2x frame lowered to 1x would show
 * its top-left quarter for one flip). */
/* Filter, fullscreen and overscan are the SDL presenter's (fb_present_sdl.c
 * reads them each present, on its own thread); aniso and movie are read at
 * each draw, so storing them is the change. */
static void metal_on_flip(uint32_t surface_offset, uint32_t pitch)
{
    unsigned changed;
    metal_flip(surface_offset, pitch);
    changed = nv2a_host_opts_apply();
    if (changed & NV2A_OPT_SCALE)
        scale_drop();
}

/* ---- the 2D engine ---------------------------------------------------------- */

/* nv2a_pb_backend.on_blit. A blit out of a render target copies the
 * target's texture, pads and render scale included, into a target at the
 * destination (the "twin": the source's geometry, made on first use, kept
 * while each blit refills it), which a later draw samples like any target
 * (rt_texture). The guest bytes under the source are stale while it is
 * drawn into, so a guest copy would hand the next pass an old frame; and
 * under Hor+ the wings exist only on the GPU. Quantum Redshift copies its
 * 640x480 R5G6B5 back buffer each frame and refracts the copy through its
 * lens raindrops, which drew black with no copy at all. Anything
 * else (a guest-memory source, a partial copy with no twin to land in,
 * BLEND_AND) runs in guest memory: the source is written back first, the
 * targets over the destination are written back and retired, and the
 * texture cache rehashes the destination. */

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

static int blit_gpu(const struct nv2a_pb_blit *b, RenderTarget *src)
{
    RenderTarget *dst = NULL, *free_rt = NULL, *lru = NULL;
    id<MTLBlitCommandEncoder> e;
    uint32_t box[6];
    int i, whole;

    /* The source rectangle names the target's pixels only at its pitch. The
     * destination may have another (a copy into a wider surface): the twin
     * takes the destination's pitch, so its guest span and any write-back
     * are the blit's. */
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
    /* A partial copy lands in what the destination held: with no twin to
     * hold that, guest memory has it. */
    if (!dst && !whole)
        return 0;
    /* No two live targets share memory (surface()'s rule): what else lies
     * over the destination is written back, then retired. */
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
        free_rt->tex = rt_texture_new(src->hw, src->hh, tex_band(src));
        if (!free_rt->tex)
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
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host), the 2D"
                " blit copy of 0x%08X\n", dst->offset, dst->w, dst->h, dst->hw, dst->hh,
                src->offset);
    }
    end_encoder();
    ensure_cmd();
    e = [s_cmd blitCommandEncoder];
    [e copyFromTexture:src->tex sourceSlice:0 sourceLevel:0
          sourceOrigin:MTLOriginMake(box[0], box[1], 0)
            sourceSize:MTLSizeMake(box[4], box[5], 1)
             toTexture:dst->tex destinationSlice:0 destinationLevel:0
     destinationOrigin:MTLOriginMake(box[2], box[3], 0)];
    [e endEncoding];
    s_tick++;
    dst->last_use = s_tick;
    dst->dirty = 1;   /* the copy is on the GPU only: an eviction writes it back */
    dst->copy = 1;
    dst->copy_flip = (uint32_t)s_presents;
    /* Hor+: a whole copy holds the source's squeezed frame, as it holds its
     * pads; a partial one lands in what the twin held, which keeps its own. */
    if (whole)
        dst->squeeze = src->squeeze;
    rt_own_reset(dst);
    return 1;
}

static void metal_on_blit(const struct nv2a_pb_blit *b)
{
    RenderTarget *src;
    uint64_t span = (uint64_t)(b->out_y + b->h) * b->dst_pitch;
    int i;

    guard_open();
    if (!init()) {
        nv2a_pb_blit_guest(b);
        return;
    }
    @autoreleasepool {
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
                rt_sync(rt, rt->pitch, NV2A_WB_BLIT);   /* a partial blit keeps the rest */
                rt_free(rt);
            }
        }
        nv2a_pb_blit_guest(b);
        tex_cache_stale(b->dst, (uint32_t)span);
        s_blits_guest++;
        nv2a_census_event(NV2A_EV_BLIT_GUEST);
        {
            static int said;
            if (!said++)
                fprintf(stderr, LOGP "2D blit 0x%08X -> 0x%08X %ux%u in guest memory%s\n",
                        b->src_offset, b->dst_offset, b->w, b->h,
                        src ? " (the source target written back)" : "");
        }
    }
}

/* ---- registration ---------------------------------------------------------- */

/* Under Hor+ or render.snap_2d, at a batch's END: whether the walker may
 * hold it for a merged list (nv2a_merge_placed), as d3d11_merge_placed.
 * The program and stages are the ones its draw would look up (both
 * memoised); a stage counts as reading a target when its offset is one,
 * whatever rt_texture would then make of the format. */
static int metal_merge_placed(int program)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    const VsEntry *ve;
    int n, i, rt = 0;

    if (!program || !v->depth_enable || !init())
        return 0;
    @autoreleasepool {
        ve = vs_cache();
    }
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

static const struct nv2a_pb_backend s_metal_backend = {
    metal_on_clear,
    metal_on_zclear,
    metal_on_draw,
    metal_on_flip,
    metal_on_zpass,
    metal_on_zpass_clear,
    metal_on_report,
    metal_on_poll,
    1,                  /* writes_back: dumps read guest memory, after sync_guest */
    metal_sync_guest,
    1,                  /* merge_draws */
    metal_merge_placed,
    metal_on_blit,
    metal_on_report_pending,
};

const struct nv2a_pb_backend *nv2a_pb_metal_backend(void)
{
    if (!s_black && init()) {
        @autoreleasepool {
            s_black = solid_texture(0xFF000000u);
            s_magenta = solid_texture(NV2A_TEX_MAGENTA);
            s_black_cube = solid_cube(0xFF000000u);
        }
    }
    return &s_metal_backend;
}

/* RECOMP_PB_BACKEND=metal routes the executor here. Called once from the
 * executor's first method, on the ack thread. */
void nv2a_pb_metal_register_from_env(void)
{
    if (pb_backend_is("metal")) {
        const struct nv2a_pb_backend *mb = nv2a_pb_metal_backend();
        if (s_failed) {
            fprintf(stderr, LOGP "RECOMP_PB_BACKEND=metal: no device, staying on"
                    " the CPU rasteriser\n");
            return;
        }
        nv2a_pb_set_backend(mb);
        fprintf(stderr, LOGP "RECOMP_PB_BACKEND=metal: executor draws through Metal\n");
    }
}

#endif /* __APPLE__ */
