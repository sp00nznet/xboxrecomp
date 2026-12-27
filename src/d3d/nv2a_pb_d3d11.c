/**
 * A D3D11 backend for the pushbuffer executor (struct nv2a_pb_backend).
 *
 * The executor (src/kernel/nv2a_pb_exec.c) decodes the title's pushbuffer into
 * the state in nv2a_pb_state.h and calls the hooks of struct nv2a_pb_backend;
 * this file answers them with D3D11 instead of the CPU rasteriser:
 *
 *   on_clear  -> ClearRenderTargetView on the surface at color_offset
 *   on_draw   -> the batch's vertex program, translated to HLSL by d3d8_vsh.c
 *                and compiled with D3DCompile (Wine's d3dcompiler_47 under
 *                Proton), or a pass-through for pre-transformed batches
 *   on_flip   -> copy the surface the walker picked for this flip
 *                (nv2a_pb_present_state) into the swap chain, Present
 *
 * Opt-in: RECOMP_PB_BACKEND=d3d11 (see nv2a_pb_d3d11_register_from_env).
 *
 * Depth and stencil: a D32_FLOAT_S8X24_UINT buffer per zeta offset, cleared
 * by on_zclear.
 *
 * Not yet: the clear rectangle (whole surface), guest readback of the rendered
 * surface (the title never sees D3D11's pixels). A 16-bit surface is drawn
 * into a BGRA8 target and bound from there (rt_texture), at 8 bits a channel.
 *
 * Everything runs on the NV2A ack thread: the device, the window and its
 * message pump are created and used there only.
 *
 * Off Windows this file compiles only in the dxvk-native build
 * (XBOXRECOMP_DXVK_NATIVE): dxvk-native's headers and libraries stand in
 * for the Windows SDK's, d3d11_host_sdl.c for d3d11_host_win32.c.
 */
#if defined(_WIN32) || defined(XBOXRECOMP_DXVK_NATIVE)

#define COBJMACROS
#include <windows.h>
#include "recomp_env.h"
#include "pb_backend.h"
#include "img_dump.h"
#include "mem_stats.h"
#include <d3d11.h>
#include <d3d11_1.h>   /* ID3D11DeviceContext1::ClearView, for a partial clear */
#include <d3d11_4.h>   /* ID3D11Fence: the occlusion settle's wait */
#include <dxgi.h>
#include <dxgi1_4.h>  /* IDXGIAdapter3::QueryVideoMemoryInfo, the [MEM] line */
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#define _stricmp strcasecmp   /* the CRT name, for the dxvk-native build */
#endif

#include "d3d8_vsh.h"
#include "d3d8_combiners.h"
#include "d3d8_swizzle.h"
#include "nv2a_basic_hlsl.h"
#include "nv2a_vb_ring.h"
#include "guest_det_device.h"
#include "nv2a_pb_state.h"
#include "nv2a_2d.h"
#include "nv2a_backend_common.h"
#include "nv2a_view.h"
#include "nv2a_pb_cost.h"
#include "nv2a_stats.h"
#include "nv2a_tex_pack.h"
#include "nv2a_host_image.h"
#include "nv2a_tex_dump.h"
#ifdef XBOXRECOMP_ENHANCE
#include "nv2a_dbg_draw.h"
#include "nv2a_overlay.h"
#include "nv2a_present_chain.h"
#define LIBRA_RUNTIME_D3D11
#if defined(XBOXRECOMP_DXVK_NATIVE) && !defined(_WIN32)
/* The header declares its D3D11 API under _WIN32 only. dxvk-native gives
 * the same d3d11.h types (already included above), and the Linux library
 * is built with that runtime (third_party/librashader/build-linux.sh), so
 * the declarations are taken here as on Windows. Re-check this on every
 * librashader bump: _WIN32 may come to gate more than the D3D11 API in the
 * header (Win32-only types or calling conventions), which would then reach
 * the Linux build. */
#define _WIN32 1
#include "librashader.h"
#undef _WIN32
#else
#include "librashader.h"
#endif
#endif
#include "nv2a_vsh_cpu.h"      /* the batch trace runs the CPU interpreter */
#include "nv2a_scene_ao.h"
#include "nv2a_scene_ao_shaders.h"
#include "nv2a_hex_tile.h"   /* nv2a_hex_wrap_ok */
#include "shader_cache.h"
#include "d3d11_host.h"
#ifdef XBOXRECOMP_DXVK_NATIVE
/* dxvk-native's windows.h, included above, already gives the NT vocabulary
 * xbox_memory_layout.h speaks (BOOL, DWORD), in its own Windows shapes:
 * WCHAR is wchar_t and RECT a struct RECT. xbox_winnt.h's POSIX shapes
 * (WCHAR uint16_t, the Xbox's) would redefine them, so this file opts out
 * of them; it passes no WCHAR or RECT to the kernel. */
#define XBOX_WINNT_HOST_TYPES
#include <stddef.h>
/* d3d11_host_sdl.c builds the shader blobs this file calls through
 * ID3D10Blob_GetBufferPointer and friends without DXVK's headers (its own
 * vtable of int32_t/uint32_t returns, in COM's order). A DXVK header that
 * moved a method or widened HRESULT or ULONG would call the wrong slot or
 * read a half-written return, silently; here it stops the build. */
_Static_assert(sizeof(HRESULT) == 4 && sizeof(ULONG) == 4 && sizeof(SIZE_T) == sizeof(size_t),
               "d3d11_host_sdl.c's blob returns int32_t, uint32_t and size_t");
_Static_assert(offsetof(ID3D10Blob, lpVtbl) == 0, "blob: vtable pointer first");
_Static_assert(offsetof(ID3D10BlobVtbl, QueryInterface) == 0 * sizeof(void *)
               && offsetof(ID3D10BlobVtbl, AddRef) == 1 * sizeof(void *)
               && offsetof(ID3D10BlobVtbl, Release) == 2 * sizeof(void *)
               && offsetof(ID3D10BlobVtbl, GetBufferPointer) == 3 * sizeof(void *)
               && offsetof(ID3D10BlobVtbl, GetBufferSize) == 4 * sizeof(void *)
               && sizeof(ID3D10BlobVtbl) == 5 * sizeof(void *),
               "blob: d3d11_host_sdl.c's blob_vtbl order");
#endif
#include "xbox_memory_layout.h"   /* xbox_GetMemoryOffset */

#define LOGP "[d3d11] "

/* RECOMP_TRACE=d3d11_calls: every context call this file makes, counted by
 * kind, for the [D3D11-CALLS] line per flip (flip_log). Under Proton each one
 * is a trip through Wine into DXVK, paid ~6k times a frame in a busy scene,
 * so the count per draw is the number to cut. The wrappers
 * below replace COBJMACROS' own; the count is one add, so it always runs
 * and only the printing waits on the trace. */
enum {
    CC_MAP_VB, CC_MAP_IB, CC_MAP_CB_CONSTS, CC_MAP_CB_VP, CC_MAP_CB_PS, CC_MAP_OTHER,
    CC_UNMAP, CC_UPDATE_SUB,
    CC_IA_VB, CC_IA_IB, CC_IA_IL, CC_IA_TOPO,
    CC_VS_SHADER, CC_PS_SHADER, CC_VS_CB, CC_PS_CB, CC_PS_SRV, CC_PS_SMP,
    CC_OM_RT, CC_OM_BS, CC_OM_DSS, CC_RS_STATE, CC_RS_VP, CC_RS_SR,
    CC_DRAW, CC_DRAW_IDX, CC_COPY, CC_CLEAR, CC_Q_BEGIN, CC_Q_END, CC_Q_GET, CC_OTHER,
    CC_N
};
static const char *const s_cc_name[CC_N] = {
    "map_vb", "map_ib", "map_c", "map_vp", "map_ps", "map_other",
    "unmap", "update",
    "ia_vb", "ia_ib", "ia_il", "ia_topo",
    "vs", "ps", "vs_cb", "ps_cb", "ps_srv", "ps_smp",
    "om_rt", "om_bs", "om_dss", "rs", "rs_vp", "rs_sr",
    "draw", "draw_idx", "copy", "clear", "q_begin", "q_end", "q_get", "other",
};
static uint64_t s_cc[CC_N];
static void cc_map(const void *res);   /* which buffer: after their statics */
#define CC_CALL(k, call) (s_cc[k]++, (call))
/* Bumped by every call that can change or null what the pixel stage's SRV
 * slots hold: an SRV bind from anywhere in this file, an output bind (the
 * runtime nulls an SRV whose resource becomes a target), and an SRV release
 * (a view nulled at its bind is not held by the context, so its address can
 * come back as a new view). setup_pixel skips its bind while this and its
 * four views are unchanged (s_sc.srv). */
static uint32_t s_srv_gen;
#define SRV_CALL(k, call) (s_srv_gen++, CC_CALL(k, call))
#undef ID3D11DeviceContext_Map
#define ID3D11DeviceContext_Map(t, r, ...) (cc_map(r), (t)->lpVtbl->Map(t, r, __VA_ARGS__))
#undef ID3D11DeviceContext_Unmap
#define ID3D11DeviceContext_Unmap(t, ...) CC_CALL(CC_UNMAP, (t)->lpVtbl->Unmap(t, __VA_ARGS__))
#undef ID3D11DeviceContext_UpdateSubresource
#define ID3D11DeviceContext_UpdateSubresource(t, ...) \
    CC_CALL(CC_UPDATE_SUB, (t)->lpVtbl->UpdateSubresource(t, __VA_ARGS__))
#undef ID3D11DeviceContext_IASetVertexBuffers
#define ID3D11DeviceContext_IASetVertexBuffers(t, ...) \
    CC_CALL(CC_IA_VB, (t)->lpVtbl->IASetVertexBuffers(t, __VA_ARGS__))
#undef ID3D11DeviceContext_IASetIndexBuffer
#define ID3D11DeviceContext_IASetIndexBuffer(t, ...) \
    CC_CALL(CC_IA_IB, (t)->lpVtbl->IASetIndexBuffer(t, __VA_ARGS__))
#undef ID3D11DeviceContext_IASetInputLayout
#define ID3D11DeviceContext_IASetInputLayout(t, ...) \
    CC_CALL(CC_IA_IL, (t)->lpVtbl->IASetInputLayout(t, __VA_ARGS__))
#undef ID3D11DeviceContext_IASetPrimitiveTopology
#define ID3D11DeviceContext_IASetPrimitiveTopology(t, ...) \
    CC_CALL(CC_IA_TOPO, (t)->lpVtbl->IASetPrimitiveTopology(t, __VA_ARGS__))
#undef ID3D11DeviceContext_VSSetShader
#define ID3D11DeviceContext_VSSetShader(t, ...) \
    CC_CALL(CC_VS_SHADER, (t)->lpVtbl->VSSetShader(t, __VA_ARGS__))
#undef ID3D11DeviceContext_PSSetShader
#define ID3D11DeviceContext_PSSetShader(t, ...) \
    CC_CALL(CC_PS_SHADER, (t)->lpVtbl->PSSetShader(t, __VA_ARGS__))
#undef ID3D11DeviceContext_VSSetConstantBuffers
#define ID3D11DeviceContext_VSSetConstantBuffers(t, ...) \
    CC_CALL(CC_VS_CB, (t)->lpVtbl->VSSetConstantBuffers(t, __VA_ARGS__))
#undef ID3D11DeviceContext_PSSetConstantBuffers
#define ID3D11DeviceContext_PSSetConstantBuffers(t, ...) \
    CC_CALL(CC_PS_CB, (t)->lpVtbl->PSSetConstantBuffers(t, __VA_ARGS__))
#undef ID3D11DeviceContext_PSSetShaderResources
#define ID3D11DeviceContext_PSSetShaderResources(t, ...) \
    SRV_CALL(CC_PS_SRV, (t)->lpVtbl->PSSetShaderResources(t, __VA_ARGS__))
#undef ID3D11DeviceContext_PSSetSamplers
#define ID3D11DeviceContext_PSSetSamplers(t, ...) \
    CC_CALL(CC_PS_SMP, (t)->lpVtbl->PSSetSamplers(t, __VA_ARGS__))
#undef ID3D11DeviceContext_OMSetRenderTargets
#define ID3D11DeviceContext_OMSetRenderTargets(t, ...) \
    SRV_CALL(CC_OM_RT, (t)->lpVtbl->OMSetRenderTargets(t, __VA_ARGS__))
#undef ID3D11DeviceContext_OMSetBlendState
#define ID3D11DeviceContext_OMSetBlendState(t, ...) \
    CC_CALL(CC_OM_BS, (t)->lpVtbl->OMSetBlendState(t, __VA_ARGS__))
#undef ID3D11DeviceContext_OMSetDepthStencilState
#define ID3D11DeviceContext_OMSetDepthStencilState(t, ...) \
    CC_CALL(CC_OM_DSS, (t)->lpVtbl->OMSetDepthStencilState(t, __VA_ARGS__))
#undef ID3D11DeviceContext_RSSetState
#define ID3D11DeviceContext_RSSetState(t, ...) \
    CC_CALL(CC_RS_STATE, (t)->lpVtbl->RSSetState(t, __VA_ARGS__))
#undef ID3D11DeviceContext_RSSetViewports
#define ID3D11DeviceContext_RSSetViewports(t, ...) \
    CC_CALL(CC_RS_VP, (t)->lpVtbl->RSSetViewports(t, __VA_ARGS__))
#undef ID3D11DeviceContext_RSSetScissorRects
#define ID3D11DeviceContext_RSSetScissorRects(t, ...) \
    CC_CALL(CC_RS_SR, (t)->lpVtbl->RSSetScissorRects(t, __VA_ARGS__))
#undef ID3D11DeviceContext_Draw
#define ID3D11DeviceContext_Draw(t, ...) CC_CALL(CC_DRAW, (t)->lpVtbl->Draw(t, __VA_ARGS__))
#undef ID3D11DeviceContext_DrawIndexed
#define ID3D11DeviceContext_DrawIndexed(t, ...) \
    CC_CALL(CC_DRAW_IDX, (t)->lpVtbl->DrawIndexed(t, __VA_ARGS__))
#undef ID3D11DeviceContext_CopyResource
#define ID3D11DeviceContext_CopyResource(t, ...) \
    CC_CALL(CC_COPY, (t)->lpVtbl->CopyResource(t, __VA_ARGS__))
#undef ID3D11DeviceContext_CopySubresourceRegion
#define ID3D11DeviceContext_CopySubresourceRegion(t, ...) \
    CC_CALL(CC_COPY, (t)->lpVtbl->CopySubresourceRegion(t, __VA_ARGS__))
#undef ID3D11DeviceContext_ClearRenderTargetView
#define ID3D11DeviceContext_ClearRenderTargetView(t, ...) \
    CC_CALL(CC_CLEAR, (t)->lpVtbl->ClearRenderTargetView(t, __VA_ARGS__))
#undef ID3D11DeviceContext_ClearDepthStencilView
#define ID3D11DeviceContext_ClearDepthStencilView(t, ...) \
    CC_CALL(CC_CLEAR, (t)->lpVtbl->ClearDepthStencilView(t, __VA_ARGS__))
#undef ID3D11DeviceContext_Begin
#define ID3D11DeviceContext_Begin(t, ...) CC_CALL(CC_Q_BEGIN, (t)->lpVtbl->Begin(t, __VA_ARGS__))
#undef ID3D11DeviceContext_End
#define ID3D11DeviceContext_End(t, ...) CC_CALL(CC_Q_END, (t)->lpVtbl->End(t, __VA_ARGS__))
#undef ID3D11DeviceContext_GetData
#define ID3D11DeviceContext_GetData(t, ...) \
    CC_CALL(CC_Q_GET, (t)->lpVtbl->GetData(t, __VA_ARGS__))
#undef ID3D11DeviceContext_GSSetShader
#define ID3D11DeviceContext_GSSetShader(t, ...) \
    CC_CALL(CC_OTHER, (t)->lpVtbl->GSSetShader(t, __VA_ARGS__))
#undef ID3D11DeviceContext_SOSetTargets
#define ID3D11DeviceContext_SOSetTargets(t, ...) \
    SRV_CALL(CC_OTHER, (t)->lpVtbl->SOSetTargets(t, __VA_ARGS__))
#undef ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews
#define ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(t, ...) \
    SRV_CALL(CC_OM_RT, (t)->lpVtbl->OMSetRenderTargetsAndUnorderedAccessViews(t, __VA_ARGS__))
#undef ID3D11ShaderResourceView_Release
#define ID3D11ShaderResourceView_Release(v) (s_srv_gen++, (v)->lpVtbl->Release(v))

/* kernel_path.c: <HDD root>/ShaderCache, which the dxbc cache sits under. */
int xbox_path_shader_cache(char *out, size_t n);

/* ---- device ------------------------------------------------------------ */

static int                     s_failed;        /* init failed: draw nothing */
/* Present's stock sync interval. Stock D3D11 presents without waiting for
 * the display (0): the guest's vblank clock paces the frames.
 * RECOMP_PRESENT_VSYNC is the SDL window's knob (default on there); here only
 * a value that turns it on changes anything, so an unset key keeps the stock
 * behaviour. present.vsync (nv2a_host_vsync) replaces it at each present, so
 * the menu's choice takes the next frame; s_sync_said is the last interval
 * named in the log. */
static UINT                    s_sync_interval;
static int                     s_sync_said = -1;
static ID3D11Device           *s_dev;
static ID3D11DeviceContext    *s_ctx;
static ID3D11DeviceContext1   *s_ctx1;   /* NULL below D3D 11.1: partial clears clear it all */
static IDXGISwapChain         *s_swap;
static ID3D11Texture2D        *s_back;
static UINT                    s_back_w, s_back_h;
/* The swap chain size init() created, before any WM_SIZE resize. */
static UINT                    s_made_w, s_made_h;
/* Present (E1, nv2a_host_opts): the back buffer's view, made for the
 * scaling blit only; whether the frame being dumped is the present RT rather
 * than the back buffer (the blit path: the dump stays the frame, not the
 * window). The client size is the host's (d3d11_host_client_size). */
static ID3D11RenderTargetView *s_back_rtv;
static int                     s_dump_rt;

/* The on-disk shader cache (shader_cache.h): D3DCompile under Proton is
 * Wine's, at tens of ms a shader, and a title's first 3D scene asks for a
 * few dozen at once (JSRF's title: 24 vertex programs in its load). A hit
 * is the bytes the same d3dcompiler_47 made from the same source and flags,
 * so what is drawn does not change. The compiler's identity, its path, size
 * and write time, is in every key: a new d3dcompiler (a Proton or Windows
 * update) starts over. RECOMP_DXBC_CACHE=0 turns it off, a path moves it. */
static shader_cache            s_shc;
static char                    s_shc_compiler[1100];
/* Compiles and cache loads since init, with their time, for the log. */
static unsigned                s_sh_compiled, s_sh_cached;
static double                  s_sh_compile_ms, s_sh_cached_ms;

static ID3D11Buffer           *s_cb_consts;     /* b1: c[192]            */
static ID3D11Buffer           *s_cb_vp;         /* b2: viewport, fog, specular */
static ID3D11Buffer           *s_cb_ps;         /* PS b0: PsConsts       */

/* Per-batch CPU memos (RECOMP_D3D11_MEMO=0 turns them off for A/B): a
 * constant buffer is only rewritten when its bytes change, and the shader
 * and texture lookups reuse the last batch's answer when their inputs are
 * the same. Each one returns what the full path would, so the output does
 * not change. */
static int s_memo = -1;
static int memo_on(void)
{
    if (s_memo < 0) {
        const char *e = recomp_env(RENV_D3D11_MEMO);
        s_memo = !(e && *e == '0');
    }
    return s_memo;
}

/* The pipeline state last bound, so a batch binding the same again skips
 * the call. Only state this file alone sets and nothing unbinds behind it;
 * the vertex buffers (new offsets every batch) are always set. The pixel
 * stage's SRVs are shadowed apart (srv, srv_gen), under the s_srv_gen rules
 * by SRV_CALL, since the runtime nulls them on a render-target hazard. The
 * index buffer is s_vb (indices at the end of the batch's map), bound at
 * offset 0 with each draw starting at its indices (s_ib_first), so it is
 * shadowed by buffer (ib); growing s_vb bumps s_state_gen. Releasing a
 * shader or input layout bumps s_state_gen, since a new object can come
 * back at a released one's address. The output merger's targets need no
 * such bump: the context holds a reference to the views it has bound, so a
 * bound view cannot be freed and its address reused. Rebinding the same
 * targets would only unbind SRVs of them, and the runtime already nulls
 * those when they are bound after the targets. All 0xFF is "nothing
 * known". */
static uint32_t s_state_gen;
static struct {
    uint32_t                  gen;
    ID3D11BlendState         *bs;
    float                     bf[4];    /* OMSetBlendState's blend factor */
    ID3D11RasterizerState    *rs;
    ID3D11InputLayout        *il;
    D3D11_PRIMITIVE_TOPOLOGY  topo;
    ID3D11VertexShader       *vs;
    ID3D11PixelShader        *ps;
    ID3D11Buffer             *vs_cb[3], *ps_cb;
    ID3D11SamplerState       *smp[4];
    D3D11_VIEWPORT            vp;
    D3D11_RECT                sr;
    ID3D11RenderTargetView   *rtv;
    ID3D11DepthStencilView   *dsv;
    ID3D11DepthStencilState  *dss;
    UINT                      sref;     /* the stencil reference with dss */
    ID3D11Buffer             *ib;       /* bound at offset 0, or unknown */
    ID3D11ShaderResourceView *srv[4];   /* setup_pixel's, valid at srv_gen */
    uint32_t                  srv_gen;
} s_sc;
static int s_sc_init;

static int sc_on(void)
{
    if (!memo_on())
        return 0;
    if (!s_sc_init || s_sc.gen != s_state_gen) {
        memset(&s_sc, 0xFF, sizeof s_sc);
        s_sc.gen = s_state_gen;
        s_sc_init = 1;
    }
    return 1;
}
static ID3D11Buffer           *s_vb;            /* ring of float4 streams */
static UINT                    s_vb_size, s_vb_pos;
static UINT                    s_ib_first;      /* this batch's first index */

static void cc_map(const void *res)
{
    s_cc[res == (const void *)s_vb ? CC_MAP_VB
         : res == (const void *)s_cb_consts ? CC_MAP_CB_CONSTS
         : res == (const void *)s_cb_vp ? CC_MAP_CB_VP
         : res == (const void *)s_cb_ps ? CC_MAP_CB_PS : CC_MAP_OTHER]++;
}
/* Rasteriser states: [cull][front CCW], cull 0 none, 1 back, 2 front.
 * s_rs_sc are the same with the scissor on: every draw's, whose scissor is
 * the surface clip (nv2a_draw_box). */
static ID3D11RasterizerState  *s_rs[3][2], *s_rs_sc[3][2];
static ID3D11DepthStencilState *s_ds_off;
static ID3D11PixelShader      *s_ps;

/* The pixel shaders' constants (PS b0): struct nv2a_ps_consts, whose
 * layout PS_CB_DECL must match. */
typedef struct nv2a_ps_consts PsConsts;

/* PsConsts and the legacy path's NV2APSConstants are one shader ABI. */
#define PS_ABI_SAME(a, b) \
    _Static_assert(offsetof(PsConsts, a) == offsetof(NV2APSConstants, b) \
                   && sizeof(((PsConsts *)0)->a) \
                      == sizeof(((NV2APSConstants *)0)->b), #a " != " #b)
PS_ABI_SAME(c0, c0);
PS_ABI_SAME(c1, c1);
PS_ABI_SAME(fc0, final_c0);
PS_ABI_SAME(fc1, final_c1);
PS_ABI_SAME(fog_color, fog_color);
PS_ABI_SAME(alpha_ref, alpha_ref);
PS_ABI_SAME(alpha_func, alpha_func);
PS_ABI_SAME(alpha_test_enable, alpha_test_enable);
PS_ABI_SAME(fog_enable, fog_enable);
PS_ABI_SAME(alpha_only, alpha_only);
PS_ABI_SAME(tex_scale, tex_scale);
PS_ABI_SAME(tex_mode, tex_mode);
PS_ABI_SAME(bump, bump);
PS_ABI_SAME(bumpls, bumpls);
PS_ABI_SAME(clip_mode, clip_mode);
PS_ABI_SAME(tex_oy, tex_oy);
PS_ABI_SAME(occ_sh, occ_sh);
_Static_assert(sizeof(PsConsts) == sizeof(NV2APSConstants),
               "PsConsts and NV2APSConstants differ in size");
#undef PS_ABI_SAME

/* PS_CB_DECL (nv2a_basic_hlsl.h) is that layout in HLSL. */
static uint64_t s_presents, s_clears, s_draws, s_draws_skipped;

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
/* Draws dropped because CULL_FACE was FRONT_AND_BACK (D3D11 has no such
 * mode); counted apart from s_draws_skipped, which means "could not draw". */
static uint64_t s_draws_culled;
static uint64_t s_draws_bconst;   /* drawn with a CONSTANT_* blend factor */
static uint64_t s_draws_stretch;  /* hor+: batches placed off-centre (nv2a_aspect_place) */
static uint64_t s_tex_uploads, s_tex_rehash, s_tex_changed;
static uint64_t s_tex_mip_uploads;   /* uploads with more than one level */
static uint64_t s_vb_native, s_vb_expanded;  /* vertex bytes copied / made */
static uint64_t s_draws_prog, s_draws_tex;   /* with a vertex program / a texture */
static uint64_t s_view_dups;                 /* own view: batches drawn again into the band */

/* ---- render targets: one per guest surface ------------------------------ */

/* A post-process chain can draw more than 8 targets a frame; with 8 the
 * LRU cycled them and an off-screen one evicted between its draw and the
 * pass that samples it lost its pixels (this backend writes nothing back).
 * The Metal backend's size. */
#define RT_MAX 16
/* render.scale keeps targets inside D3D11's 2D limit: 16384 at feature
 * level 11_0 and above, 8192 at 10_x (nv2a_host_set_max_dim lowers the
 * scale to the frame's fit, nv2a_host_size the factor for a larger
 * surface). */
#define D3D11_MAX_DIM    16384u
#define D3D11_MAX_DIM_10 8192u
static uint32_t s_max_dim = D3D11_MAX_DIM;
typedef struct {
    uint32_t                offset;     /* color_offset, as the title set it */
    uint32_t                addr;       /* ... resolved to a guest address */
    UINT                    w, h;       /* guest size: the key, the mapping */
    UINT                    hw, hh;     /* host size: the texture, (w + 2 pad) * n x h * n */
    UINT                    pad;        /* hor+ padding, guest pixels a side (nv2a_host_pad) */
    unsigned                n;          /* the render.scale factor used */
    ID3D11Texture2D        *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;      /* for render-to-texture, made lazily */
    uint64_t                last_use;
    uint64_t                last_draw, last_clear;  /* s_seq at the last one */
    uint32_t                pitch;      /* the guest pitch it was made with */
    uint32_t                fmt;        /* the SET_SURFACE_FORMAT word it was drawn with */
    struct nv2a_rt_own      own;        /* is the guest memory under it still its own */
    uint32_t                bar_flip[2]; /* hor+ band bars per third (nv2a_aspect_bar_mark) */
    uint32_t                zeta;       /* the zeta offset of its last depth draw ... */
    int                     has_zeta;   /* ... once it has had one (Metal's rt->dt) */
    int                     copy;       /* made by a 2D blit (d3d11_on_blit), not drawn since */
    uint32_t                copy_flip;  /* the flip of the blit that last filled it */
    int                     full;       /* every pixel set since made or grown (blit_retire) */
    float                   squeeze;    /* hor+: holds the wide frame squeezed, a pad's share (nv2a_rt_squeeze_src) */
    int                     view_drawn; /* own view: the band below the frame drawn since the last flip */
    UINT                    band;       /* texture rows per frame row: 2 with the own view's band, 1 (0: 1) */
} RenderTarget;

typedef struct nv2a_stage Stage;
static RenderTarget s_rt[RT_MAX];
static RenderTarget *s_drawn;   /* what the last flip presented */
/* Own view: the frame-sized copy the present paths get while armed
 * (view_shown). */
static RenderTarget s_vshow;
#ifdef XBOXRECOMP_ENHANCE
/* The last flip's back buffer before the overlay, kept while the guest
 * runs deterministic with the overlay armed: d3d11_on_idle shows it again
 * during a netplay wait. The flipped target itself may already hold the
 * next frame's first draws. */
static ID3D11Texture2D *s_idle_frame;
static struct nv2a_rect s_idle_place;
#endif
static RenderTarget *s_cur;     /* the target of the batch being drawn */
/* Its scale, from the moment on_draw picks it (before s_cur is set): what
 * the bias, snap and tex-mag of the batch take (nv2a_host_draw_scale). */
static unsigned s_draw_n;
static uint64_t      s_tick;
static uint64_t      s_seq;              /* draw/clear order */
static uint64_t      s_rtt_binds;        /* textures served from a render target */
static uint64_t      s_loop_hits;        /* setup_pixel stage loops served by its memo */

/* ---- shaders --------------------------------------------------------------- */

#define VS_MAX 128
typedef struct {
    uint32_t            hash;     /* 0 = pass-through (no program) */
    int                 used;
    int                 bad;      /* failed to compile: skip its batches */
    uint16_t            inputs;   /* ATTR slots the shader reads */
    struct nv2a_aspect_gate hp;   /* hor+: is this program 2D */
    ID3D11VertexShader *vs;
    ID3DBlob           *code;     /* for input layouts made later */
    struct {
        uint8_t            fmt[16];  /* DXGI_FORMAT per ATTR slot, 0 unread */
        ID3D11InputLayout *il;
    } lay[8];                     /* one per combination of stream formats */
    int                 lay_next;
} VsEntry;

static VsEntry s_vs[VS_MAX];

#define BLEND_MAX 32
typedef struct {
    uint32_t          key[5];
    ID3D11BlendState *bs;
} BlendEntry;
static BlendEntry s_blend[BLEND_MAX];
static int        s_blend_n;

/* ------------------------------------------------------------------------- */

/* Opens the cache, after the compiler is found. The key's compiler identity
 * comes from the host (d3d11_host_compiler_id: on Windows the path, size,
 * write time and file version of the d3dcompiler_47.dll in use); when that
 * cannot be asked the cache stays off, since a key without the compiler
 * could hand one compiler's output to another. */
static void shader_cache_setup(void)
{
    const char *e = recomp_env(RENV_DXBC_CACHE);
    shader_cache_env_kind kind = shader_cache_env(e);
    char dir[1024];

    if (kind == SHADER_CACHE_ENV_OFF) {
        fprintf(stderr, LOGP "shader cache: off (RECOMP_DXBC_CACHE=%s)\n", e);
        return;
    }
    if (kind == SHADER_CACHE_ENV_RELATIVE) {
        fprintf(stderr, LOGP "shader cache: off (RECOMP_DXBC_CACHE=%s is not an "
                "absolute directory)\n", e);
        return;
    }
    if (!d3d11_host_compiler_id(s_shc_compiler, sizeof s_shc_compiler)) {
        fprintf(stderr, LOGP "shader cache: off (no compiler identity)\n");
        return;
    }
    if (kind == SHADER_CACHE_ENV_DIR) {
        snprintf(dir, sizeof dir, "%s", e);
    } else if (xbox_path_shader_cache(dir, sizeof dir - 8)) {
        /* Beside the saves, under no name a guest path maps to. */
        strcat(dir, "/dxbc");
    } else {
        fprintf(stderr, LOGP "shader cache: off (no HDD root yet)\n");
        return;
    }
    if (shader_cache_init(&s_shc, dir)) {
        unsigned pruned = shader_cache_prune(&s_shc, SHADER_CACHE_DEFAULT_CAP);
        fprintf(stderr, LOGP "shader cache: %s (%u old files removed)\n", s_shc.dir, pruned);
    }
    else
        fprintf(stderr, LOGP "shader cache: off (cannot make or write %s)\n", dir);
}

static int compile(const char *what, const char *src, const char *target,
                   ID3DBlob **code)
{
    ID3DBlob *err = NULL;
    shader_cache_key key;
    double t0 = d3d11_host_now_ms();
    HRESULT hr;

    key.compiler = s_shc_compiler;
    key.target = target;
    key.entry = "main";
    key.flags1 = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    key.flags2 = 0;
    key.src = src;
    key.src_len = strlen(src);
    if (s_shc.dir[0]) {
        size_t n = 0;
        void *hit = shader_cache_load(&s_shc, &key, &n);
        if (hit && d3d11_host_blob(n, code)) {
            memcpy(ID3D10Blob_GetBufferPointer(*code), hit, n);
            free(hit);
            s_sh_cached++;
            s_sh_cached_ms += d3d11_host_now_ms() - t0;
            return 1;
        }
        free(hit);
    }
    hr = d3d11_host_compile(src, key.src_len, what, key.entry, target,
                            key.flags1, key.flags2, code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, LOGP "compile %s failed hr=0x%08lX\n%s\n", what,
                (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        if (recomp_env(RENV_D3D11_VERBOSE))
            fprintf(stderr, "--- source ---\n%s\n--- end ---\n", src);
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    if (err) ID3D10Blob_Release(err);
    s_sh_compiled++;
    s_sh_compile_ms += d3d11_host_now_ms() - t0;
    if (s_shc.dir[0])
        shader_cache_store(&s_shc, &key, ID3D10Blob_GetBufferPointer(*code),
                           ID3D10Blob_GetBufferSize(*code));
    return 1;
}

static ID3D11Buffer *make_buffer(UINT size, UINT bind)
{
    D3D11_BUFFER_DESC bd;
    ID3D11Buffer *b = NULL;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = size;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = bind;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &b)))
        return NULL;
    return b;
}

/* The basic pixel shader (nv2a_basic_hlsl.h): the stock text, and
 * render.snap_2d's, built when it first draws (snap_ps). */
static const char s_ps_src[] = NV2A_HLSL_PS_BASIC;
static const char s_ps_snap_src[] = NV2A_HLSL_PS_BASIC_SNAP;

/* Batches without a vertex program (nv2a_basic_hlsl.h). */
static const char s_vs_passthrough_src[] = NV2A_HLSL_VS_PASS;

static void create_black_texture(void);
static void internal_client(UINT fw, UINT fh, UINT *cw, UINT *ch);

static int init(void)
{
    static int tried;
    DXGI_SWAP_CHAIN_DESC sd;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr;
    /* display.aspect: a window of the padded frame's shape (854x480 at
     * 16:9), so the pads are on screen at 1:1. */
    RECT r = {0, 0, (LONG)nv2a_host_window_w(640, 480, 1), 480};
    int full = nv2a_host_opts()->fullscreen;
    int internal = nv2a_host_opts()->present_surface == NV2A_PRESENT_SURFACE_INTERNAL;
    UINT bw = (UINT)r.right, bh = 480;

    if (tried)
        return !s_failed;
    tried = 1;
    s_failed = 1;

    if (!d3d11_host_compiler_load())
        return 0;
    shader_cache_setup();

    if (internal) {
        /* present.surface=internal: the swap chain is the frame, and a
         * scaling compositor (gamescope) fits the window to its output with
         * its own filter. The window is the frame's size while that fits the
         * screen (render.scale 1 on the Deck); above it internal_client
         * holds the window to the screen and DXGI shrinks the frame into it,
         * so the pointer reaches the whole window. The device,
         * and so its texture limit, comes with the swap chain: sized for
         * the lowest level's (10_x, 8192), a larger frame is shrunk into
         * it as one larger than the screen is. */
        UINT ww, wh;
        unsigned sn = nv2a_host_scale_fit(nv2a_host_render_scale(),
                                          nv2a_host_window_w(640, 480, 1), 480u,
                                          D3D11_MAX_DIM_10);
        bw = nv2a_host_window_w(640, 480, sn);
        bh = 480u * sn;
        internal_client(bw, bh, &ww, &wh);
        r.right = (LONG)ww;
        r.bottom = (LONG)wh;
    } else if (full) {
        /* present.fullscreen: borderless over the primary monitor (no HWND
         * yet to ask MonitorFromWindow), no exclusive mode. */
        d3d11_host_screen_size(&bw, &bh);
        if (!bw || !bh) {
            bw = nv2a_host_window_w(640, 480, 1);
            bh = 480;
            full = 0;
        }
    }
    /* Borderless at the frame's or the screen's size, or framed around a
     * client area of r. */
    if (!d3d11_host_window_open(full, full && !internal ? bw : (unsigned)r.right,
                                full && !internal ? bh : (unsigned)r.bottom))
        return 0;
    s_sync_interval = (UINT)nv2a_host_vsync_stock(recomp_env(RENV_PRESENT_VSYNC), 0);
    if (recomp_env(RENV_PRESENT_VSYNC))
        fprintf(stderr, LOGP "present vsync %s (RECOMP_PRESENT_VSYNC=%s)\n",
                s_sync_interval ? "on" : "off", recomp_env(RENV_PRESENT_VSYNC));

    memset(&sd, 0, sizeof sd);
    sd.BufferDesc.Width = bw;
    sd.BufferDesc.Height = bh;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = (HWND)d3d11_host_window();
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                       NULL, 0, D3D11_SDK_VERSION, &sd,
                                       &s_swap, &s_dev, &fl, &s_ctx);
    if (FAILED(hr)) {
        fprintf(stderr, LOGP "D3D11CreateDeviceAndSwapChain hr=0x%08lX\n",
                (unsigned long)hr);
        return 0;
    }
    /* The device's level is known only now: a 10_x device lowers
     * render.scale to its 8192 limit before the first target (the swap
     * chain above is within it whatever the level). */
    s_max_dim = fl >= D3D_FEATURE_LEVEL_11_0 ? D3D11_MAX_DIM : D3D11_MAX_DIM_10;
    nv2a_host_set_max_dim(s_max_dim);
    d3d11_host_swap_chain_made(s_swap);
    IDXGISwapChain_GetBuffer(s_swap, 0, &IID_ID3D11Texture2D, (void **)&s_back);
    if (FAILED(ID3D11DeviceContext_QueryInterface(s_ctx, &IID_ID3D11DeviceContext1,
                                                  (void **)&s_ctx1)))
        s_ctx1 = NULL;
    s_back_w = s_made_w = bw;
    s_back_h = s_made_h = bh;

    s_cb_consts = make_buffer(NV2A_VSH_CONSTANTS * 16, D3D11_BIND_CONSTANT_BUFFER);
    s_cb_vp     = make_buffer(80, D3D11_BIND_CONSTANT_BUFFER);
    s_cb_ps     = make_buffer(sizeof(PsConsts), D3D11_BIND_CONSTANT_BUFFER);
    s_vb_size   = 8u << 20;
    /* Also the index buffer: a batch's indices go in its one map of the
     * ring after its streams (d3d11_on_draw). It grows when a batch does
     * not fit (vb_begin). */
    s_vb        = make_buffer(s_vb_size, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER);
    if (!s_cb_consts || !s_cb_vp || !s_cb_ps || !s_vb) {
        fprintf(stderr, LOGP "buffer creation failed\n");
        return 0;
    }
    {
        D3D11_RASTERIZER_DESC rd;
        memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        int c, f;
        /* The vertex programs hand D3D11 real clip-space positions (see the
         * oPos epilogue in d3d8_vsh.c: the title's divide by w is undone, w
         * kept), so the rasteriser clips triangles with vertices behind the
         * eye against the near plane instead of dropping them, as the CPU
         * path has to. Depth clipping stays on for that; NV2A depth runs
         * 0..zmax, which vp_scale.z maps onto D3D's 0..1. */
        rd.DepthClipEnable = TRUE;
        /* Culling as the CPU path does it (nv2a_pb_exec.c), from
         * SET_CULL_FACE_ENABLE / CULL_FACE / FRONT_FACE: rasterizer_state().
         * The vertex program's pixels map onto the target unflipped (y down
         * on both), so a triangle clockwise as displayed is clockwise to
         * D3D11 too. */
        for (c = 0; c < 3; c++)
            for (f = 0; f < 2; f++) {
                rd.CullMode = c == 0 ? D3D11_CULL_NONE
                            : c == 1 ? D3D11_CULL_BACK : D3D11_CULL_FRONT;
                rd.FrontCounterClockwise = f;
                rd.ScissorEnable = FALSE;
                ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs[c][f]);
                rd.ScissorEnable = TRUE;
                ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs_sc[c][f]);
            }
    }
    {
        D3D11_DEPTH_STENCIL_DESC dd;
        memset(&dd, 0, sizeof dd);
        dd.DepthEnable = FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ID3D11Device_CreateDepthStencilState(s_dev, &dd, &s_ds_off);
    }
    {
        ID3DBlob *code = NULL;
        if (!compile("nv2a_ps_diffuse", s_ps_src, "ps_5_0", &code))
            return 0;
        ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                       ID3D10Blob_GetBufferSize(code), NULL,
                                       &s_ps);
        ID3D10Blob_Release(code);
    }

    create_black_texture();
    fprintf(stderr, LOGP "device up: feature level 0x%X, swap chain %ux%u\n",
            (unsigned)fl, s_back_w, s_back_h);
#ifdef XBOXRECOMP_ENHANCE
    nv2a_present_chain_host("D3D11");
#endif
    /* Only once the device is up (d3d11_host_ready: the quit poster). */
    d3d11_host_ready();
    s_failed = 0;
    return 1;
}

/* ---- surfaces ------------------------------------------------------------- */

/* Moves whenever the render-target set could answer a texture lookup
 * (rt_texture) differently: a target made, grown, released or given another
 * format. setup_pixel's stage memo keys on it. */
static uint32_t s_rt_gen;

/* render.ao's trigger (the passes are further down): here so a freed
 * target can leave it. The configuration is latched at each flip
 * (ao_flip): the menu thread may change it at any time, and a frame keeps
 * one value for its depth buffers and passes. */
static struct nv2a_ao_trig s_ao;
static struct nv2a_ao_cfg s_ao_cfg;   /* render.ao_*, as of the last flip */
static int s_ao_on;                   /* s_ao_cfg.on and the passes built */

static void rt_release(RenderTarget *rt)
{
    s_rt_gen++;
    if (s_drawn == rt)
        s_drawn = NULL;
    nv2a_ao_forget(&s_ao, rt);
    if (rt->srv)
        ID3D11ShaderResourceView_Release(rt->srv);
    ID3D11RenderTargetView_Release(rt->rtv);
    ID3D11Texture2D_Release(rt->tex);
    memset(rt, 0, sizeof *rt);
}

/* ---- render-target ownership (nv2a_backend_common.h) ----------------------
 *
 * A target is the title's surface only while the guest memory under it holds
 * what it held when the target was made. A title that frees a target's
 * memory and loads something else there (a menu leaves 512x512 targets
 * behind whose megabytes the next level refills with textures) would otherwise get
 * the old image bound in place of the new texels. This backend never writes
 * guest memory, so a stale target is only dropped. The Metal backend's rule;
 * A/B: RECOMP_DEBUG=rt_alias_check=0. */
static uint64_t s_stale_drops, s_retired, s_evict_lost;
static uint64_t s_grows, s_partial_clears;   /* rt_grow, clear_region (as Metal's) */
static uint64_t s_blits_gpu, s_blits_guest;   /* d3d11_on_blit */

static int alias_check_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_RT_ALIAS_CHECK);
        on = !(e && e[0] == '0');
    }
    return on;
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

/* Drop rt when the title has rewritten its memory; 1 if it was dropped. */
static int rt_drop_if_stale(RenderTarget *rt, const char *why)
{
    static int said;
    const uint8_t *mem;
    if (!alias_check_on() || !rt->tex || !rt->pitch
            || !(mem = rt_check_bytes(rt->addr, rt->pitch, rt->h))
            || !nv2a_rt_own_stale(&rt->own, mem, rt->addr, rt->pitch, rt->h,
                                  (uint32_t)s_presents))
        return 0;
    s_stale_drops++;
    if (said++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target dropped (%s): the title"
                " rewrote its %u bytes; last drawn at flip %u, now %llu\n",
                rt->offset, rt->w, rt->h, why, rt->pitch * rt->h, rt->own.draw_flip,
                (unsigned long long)s_presents);
    rt_release(rt);
    return 1;
}

/* rt made w x h (guest pixels), what it holds kept at its top left. The new
 * area starts black: the guest bytes are there, but this backend never seeds
 * a target from guest memory (the title clears or draws it first). */
static int rt_grow(RenderTarget *rt, UINT w, UINT h)
{
    static const float black[4] = {0, 0, 0, 0};
    static int said;
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *tex = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_BOX b;
    UINT hw, hh, pad, dx = 0;
    unsigned n;

    pad = nv2a_host_pad(w, h);
    n = nv2a_host_size(w + 2u * pad, h, nv2a_host_render_scale(), s_max_dim, &hw, &hh);
    memset(&td, 0, sizeof td);
    td.Width = hw;
    td.Height = hh * nv2a_host_view_band_for(w, h);   /* the own view's band below (nv2a_view.h) */
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &tex))) {
        nv2a_host_target_fail("render target", hw, hh, n);
        return 0;
    }
    if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)tex,
                                                   NULL, &rtv))) {
        ID3D11Texture2D_Release(tex);
        return 0;
    }
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv, black);
    /* The guest columns move with a change of hor+ padding (a 640x464
     * clip growing to 4:3 gains pads): column 0 stays column 0. */
    b.left = rt->pad > pad ? (rt->pad - pad) * n : 0;
    if (pad > rt->pad)
        dx = (pad - rt->pad) * n;
    b.top = 0;
    b.front = 0;
    b.right = rt->hw < hw - dx ? rt->hw : hw - dx;
    b.bottom = rt->hh < hh ? rt->hh : hh;
    b.back = 1;
    if (b.right > b.left)
        ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)tex, 0, dx, 0, 0,
                                                  (ID3D11Resource *)rt->tex, 0, &b);
    s_grows++;
    if (said++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target grown to %ux%u\n",
                rt->offset, rt->w, rt->h, w, h);
    if (rt->srv) {
        ID3D11ShaderResourceView_Release(rt->srv);
        rt->srv = NULL;
    }
    ID3D11RenderTargetView_Release(rt->rtv);
    ID3D11Texture2D_Release(rt->tex);
    rt->tex = tex;
    rt->rtv = rtv;
    s_rt_gen++;
    rt->w = w;
    rt->h = h;
    rt->hw = hw;
    rt->hh = hh;
    rt->pad = pad;
    rt->n = n;
    rt->band = nv2a_host_view_band_for(w, h);
    rt->full = 0;   /* the new area is black, not the guest's */
    rt->squeeze = 0.0f;   /* grown, it holds a frame of its own (nv2a_rt_squeeze_src) */
    if (alias_check_on() && rt->pitch) {
        const uint8_t *mem = rt_check_bytes(rt->addr, rt->pitch, h);
        if (mem)
            nv2a_rt_own_reset(&rt->own, mem, rt->addr, rt->pitch, h,
                              (uint32_t)s_presents);
    }
    /* The draw path's state shadow may name the released view. */
    s_sc_init = 0;
    return 1;
}

/* The colour side of a depth-only pass: a draw with no colour surface
 * (SET_SURFACE_COLOR_OFFSET 0; Breakdown's shadow-map passes, into
 * swizzled Z16 zeta surfaces with colour writes masked) still runs under a
 * target, so its depth lands in the zeta's buffer and a depth texture over
 * it can read it (depth_texture). Never in s_rt: not presented, sampled or
 * matched to guest memory; its colour writes are masked whatever the mask
 * says (blend_state). Two, at their clips' sizes: Breakdown's maps are
 * 512x512 and 256x256 in one frame. */
#define ZONLY_MAX 2
static RenderTarget s_zonly[ZONLY_MAX];

static int is_zonly(const RenderTarget *rt)
{
    return rt >= s_zonly && rt < s_zonly + ZONLY_MAX;
}

static RenderTarget *zonly_surface(UINT w, UINT h)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    unsigned n;
    RenderTarget *z = NULL;
    int i;

    if (!v->zeta_offset || !w || !h)
        return NULL;
    /* The key is the scale the surface is made at, which nv2a_host_size
     * lowers past the texture limit: z->n holds that, never render.scale. */
    n = nv2a_host_scale_fit(nv2a_host_render_scale(), w + 2u * nv2a_host_pad(w, h), h,
                            s_max_dim);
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
        rt_release(z);
    if (!z->tex) {
        D3D11_TEXTURE2D_DESC td;
        static int said;
        z->pad = nv2a_host_pad(w, h);
        z->n = nv2a_host_size(w + 2u * z->pad, h, n, s_max_dim, &z->hw, &z->hh);
        memset(&td, 0, sizeof td);
        td.Width = z->hw;
        z->band = nv2a_host_view_band_for(w, h);
        td.Height = z->hh * z->band;   /* as tall as the depth buffer */
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &z->tex))) {
            nv2a_host_target_fail("depth-only surface", z->hw, z->hh, z->n);
            z->tex = NULL;
            return NULL;
        }
        if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)z->tex, NULL,
                                                       &z->rtv))) {
            ID3D11Texture2D_Release(z->tex);
            z->tex = NULL;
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
    UINT w = g->clip_x + g->clip_w, h = g->clip_y + g->clip_h;
    RenderTarget *free_rt = NULL, *lru = &s_rt[0];
    int i;

    if (!g->color_offset)
        return zonly_surface(w, h);
    if (!w || !h)
        return NULL;
    s_tick++;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && rt->offset == g->color_offset && rt->w == w && rt->h == h) {
            /* First use this flip of a target the title may have rewritten:
             * a stale one is made again. */
            if (rt_drop_if_stale(rt, "reuse"))
                break;
            rt->last_use = s_tick;
            if (rt->fmt != g->format)
                s_rt_gen++;
            rt->fmt = g->format;
            rt->copy = 0;
            nv2a_rt_own_drawn(&rt->own, (uint32_t)s_presents);
            return rt;
        }
    }
    /* The same surface under another clip extent: one target per surface,
     * as large as any clip it was drawn with. A title can draw its 640x480
     * back buffer with clips of 640x464, 623x401, 159x344 and more in one
     * frame; a target per extent split the frame across textures, the
     * overlap rule below dropped each in turn (this backend writes nothing
     * back), and the flip found no target of the frame's size: a black
     * title screen and a frozen race. Draws map guest pixels to NDC through
     * rt->w/h, so a larger target keeps every position. What that asks of
     * the rest: a clear covers only its clear rect or clip (clear_region),
     * and a flip shows only the frame's extent (present_extent). Another
     * pitch at the same offset is a new allocation, not another clip: it
     * gets a target of its own and the overlap rule retires this one. */
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (!rt->tex || rt->offset != g->color_offset || rt->pitch != g->pitch)
            continue;
        if (rt_drop_if_stale(rt, "reuse"))
            break;
        if ((rt->w >= w && rt->h >= h)
                || rt_grow(rt, rt->w > w ? rt->w : w, rt->h > h ? rt->h : h)) {
            rt->last_use = s_tick;
            if (rt->fmt != g->format)
                s_rt_gen++;
            rt->fmt = g->format;
            rt->copy = 0;
            nv2a_rt_own_drawn(&rt->own, (uint32_t)s_presents);
            return rt;
        }
        break;
    }
    /* No two live targets share memory: one the new target overlaps is
     * dropped (this backend has nothing to write back). */
    if (alias_check_on()) {
        uint32_t addr = nv2a_pb_dma_resolve(g->color_offset);
        for (i = 0; i < RT_MAX; i++) {
            RenderTarget *rt = &s_rt[i];
            if (rt->tex && nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, addr, g->pitch * h)) {
                if (s_retired++ < 20)
                    fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target retired:"
                            " 0x%08X %ux%u overlaps it\n", rt->offset, rt->w, rt->h,
                            g->color_offset, w, h);
                rt_release(rt);
            }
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
        /* Nothing is written back: a target drawn into loses its pixels. */
        if (free_rt->last_draw && s_evict_lost++ < 20)
            fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target evicted for"
                    " 0x%08X, its pixels lost (RT_MAX %d full)\n", free_rt->offset,
                    free_rt->w, free_rt->h, g->color_offset, RT_MAX);
        rt_release(free_rt);
    }
    free_rt->pad = nv2a_host_pad(w, h);
    free_rt->n = nv2a_host_size(w + 2u * free_rt->pad, h, nv2a_host_render_scale(),
                                s_max_dim, &free_rt->hw, &free_rt->hh);
    {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = free_rt->hw;
        /* Armed for the own view, twice as tall: the band below the frame
         * (nv2a_host_view_band). Every other path addresses the top hw x hh. */
        free_rt->band = nv2a_host_view_band_for(w, h);
        td.Height = free_rt->hh * free_rt->band;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &free_rt->tex))) {
            nv2a_host_target_fail("render target", free_rt->hw, free_rt->hh, free_rt->n);
            free_rt->tex = NULL;
            return NULL;
        }
        if (FAILED(ID3D11Device_CreateRenderTargetView(
                    s_dev, (ID3D11Resource *)free_rt->tex, NULL, &free_rt->rtv))) {
            ID3D11Texture2D_Release(free_rt->tex);
            free_rt->tex = NULL;
            return NULL;
        }
    }
    s_rt_gen++;
    free_rt->offset = g->color_offset;
    free_rt->addr = nv2a_pb_dma_resolve(g->color_offset);
    free_rt->w = w;
    free_rt->h = h;
    free_rt->pitch = g->pitch;
    free_rt->fmt = g->format;
    free_rt->last_use = s_tick;
    free_rt->full = 0;
    if (alias_check_on() && free_rt->pitch) {
        const uint8_t *mem = rt_check_bytes(free_rt->addr, free_rt->pitch, h);
        if (mem)
            nv2a_rt_own_reset(&free_rt->own, mem, free_rt->addr, free_rt->pitch, h,
                              (uint32_t)s_presents);
    }
    nv2a_rt_own_drawn(&free_rt->own, (uint32_t)s_presents);
    if (free_rt->hw != w)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host)\n",
                g->color_offset, w, h, free_rt->hw, free_rt->hh);
    else
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target\n",
                g->color_offset, w, h);
    return free_rt;
}

/* ---- depth ------------------------------------------------------------------ */

/* One depth-stencil buffer per zeta offset and surface size. The depth half
 * is float, so the test compares the same normalised z (depth units / zmax)
 * the CPU path stores in its float buffer, rather than D24S8's 24-bit fixed
 * point; the 8 stencil bits are the guest's Z24S8 stencil. */
#define DT_MAX 4
typedef struct {
    uint32_t                zeta;
    UINT                    w, h;       /* guest size, as its colour target's */
    UINT                    hw, hh;     /* host size (render.scale, hor+ pads) */
    UINT                    pad;        /* hor+ padding, guest pixels a side (nv2a_host_pad) */
    ID3D11Texture2D        *tex;
    ID3D11DepthStencilView *dsv;
    ID3D11ShaderResourceView *srv;      /* render.ao: the depth, readable */
    int                     readable;   /* made for render.ao (srv may still
                                         * have failed: then never retried) */
    uint64_t                last_use;
    UINT                    band;       /* as its colour target's (RenderTarget.band) */
} DepthTarget;

static DepthTarget s_dt[DT_MAX];
#define DSS_MAX 64
static struct { uint64_t key; ID3D11DepthStencilState *dss; } s_dss[DSS_MAX];
static int s_dss_count;
/* occ_grid's counted draw of a stencil writer (nv2a_occ_grid_batch): its
 * stencil writes masked off, the test as it is. */
static int s_dss_no_swrite;
static uint64_t s_zclears, s_draws_z;

/* A depth texture was bound (depth_texture): from then on every buffer is
 * made readable, so the next frame's shadow map is sampled from the buffer
 * that drew it. Stock titles never set it and keep the stock format. */
static int s_depth_tex_seen;

/* e made (again) as zeta's buffer of w x h: typeless with a float view of
 * the depth half when readable (render.ao, a depth texture), the stock
 * format and no view otherwise. `old` (a reference the caller holds) is
 * the same buffer made readable: its depth is copied in, so a shadow map
 * read in the frame that drew it keeps its picture; else the buffer starts
 * at the far plane, stencil 0, where the CPU path starts its own. */
static int depth_alloc(DepthTarget *e, uint32_t zeta, UINT w, UINT h, int readable,
                       ID3D11Texture2D *old)
{
    D3D11_TEXTURE2D_DESC td;
    unsigned n;

    if (e->tex) {
        if (e->srv)
            ID3D11ShaderResourceView_Release(e->srv);
        ID3D11DepthStencilView_Release(e->dsv);
        ID3D11Texture2D_Release(e->tex);
        memset(e, 0, sizeof *e);
    }
    e->pad = nv2a_host_pad(w, h);
    n = nv2a_host_size(w + 2u * e->pad, h, nv2a_host_render_scale(), s_max_dim, &e->hw, &e->hh);
    memset(&td, 0, sizeof td);
    td.Width = e->hw;
    e->band = nv2a_host_view_band_for(w, h);
    td.Height = e->hh * e->band;   /* with the colour's own view band */
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = readable ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | (readable ? D3D11_BIND_SHADER_RESOURCE : 0);
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &e->tex))) {
        nv2a_host_target_fail("depth buffer", e->hw, e->hh, n);
        e->tex = NULL;
        return 0;
    }
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dd;
        memset(&dd, 0, sizeof dd);
        dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)e->tex,
                                                       readable ? &dd : NULL, &e->dsv))) {
            ID3D11Texture2D_Release(e->tex);
            e->tex = NULL;
            return 0;
        }
    }
    if (readable) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&sd, 0, sizeof sd);
        sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)e->tex, &sd,
                                                         &e->srv)))
            e->srv = NULL;      /* drawn as usual; render.ao and a depth texture skip it */
    }
    e->readable = readable;
    if (old)
        /* The typed and the typeless forms of one format copy. */
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)e->tex, (ID3D11Resource *)old);
    else
        ID3D11DeviceContext_ClearDepthStencilView(s_ctx, e->dsv,
                                                  D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                                  1.0f, 0);
    e->zeta = zeta;
    e->w = w;
    e->h = h;
    e->last_use = s_tick;
    return 1;
}

static DepthTarget *depth_target(UINT w, UINT h)
{
    uint32_t zeta = nv2a_pb_vsh_state()->zeta_offset;
    DepthTarget *e = NULL, *lru = &s_dt[0];
    ID3D11Texture2D *old = NULL;
    /* render.ao reads it in a pass of its own, a depth texture in the
     * title's; off, the stock format and no view. */
    int readable = s_ao_on || s_depth_tex_seen, i;

    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (d->tex && d->zeta == zeta && d->w == w && d->h == h) {
            d->last_use = s_tick;
            if (!readable || d->readable)
                return d;
            /* render.ao turned on at the last flip, or a depth texture
             * was first seen this frame: made again, readable, with its
             * depth kept. */
            e = d;
            old = d->tex;
            ID3D11Texture2D_AddRef(old);
            break;
        }
        if (!d->tex && !e)
            e = d;
        if (d->last_use < lru->last_use)
            lru = d;
    }
    if (!e)
        e = lru;
    if (!depth_alloc(e, zeta, w, h, readable, old)) {
        if (old)
            ID3D11Texture2D_Release(old);
        return NULL;
    }
    if (old) {
        ID3D11Texture2D_Release(old);
        return e;
    }
    fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer\n", zeta, w, h);
    return e;
}

/* GL's stencil op codes as D3D11_STENCIL_OP; anything else keeps, as on the
 * CPU. */
static uint32_t stencil_op(uint32_t op)
{
    return nv2a_stencil_op_from_gl(op) + D3D11_STENCIL_OP_KEEP;
}

/* SET_DEPTH_FUNC takes GL's codes, 0x200 NEVER .. 0x207 ALWAYS, in the order
 * D3D11_COMPARISON_* numbers them from 1, and SET_STENCIL_FUNC the same (the
 * walker keeps its low nibble). Anything else tests as ALWAYS, as on the CPU.
 * Depth and stencil each only when enabled; one state per distinct key. */
static ID3D11DepthStencilState *depth_state(int depth, int stencil)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t f = nv2a_cmp_from_gl(v->depth_func);
    uint64_t key = 0;
    D3D11_DEPTH_STENCIL_DESC dd;
    int i;

    if (depth)
        key |= 1u | f << 1 | (v->depth_mask ? 1u : 0u) << 4;
    if (stencil)
        key |= (uint64_t)(1u | (v->stencil_func & 7u) << 1
                          | stencil_op(v->stencil_op[0]) << 4
                          | stencil_op(v->stencil_op[1]) << 8
                          | stencil_op(v->stencil_op[2]) << 12
                          | (v->stencil_rmask & 0xFFu) << 16
                          | (s_dss_no_swrite ? 0u : v->stencil_wmask & 0xFFu) << 24) << 8;
    for (i = 0; i < s_dss_count; i++)
        if (s_dss[i].key == key)
            return s_dss[i].dss;
    memset(&dd, 0, sizeof dd);
    dd.DepthEnable = depth ? TRUE : FALSE;
    dd.DepthWriteMask = depth && v->depth_mask ? D3D11_DEPTH_WRITE_MASK_ALL
                                               : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = depth ? (D3D11_COMPARISON_FUNC)(f + 1) : D3D11_COMPARISON_ALWAYS;
    if (stencil) {
        dd.StencilEnable = TRUE;
        dd.StencilReadMask = (UINT8)v->stencil_rmask;
        dd.StencilWriteMask = s_dss_no_swrite ? 0 : (UINT8)v->stencil_wmask;
        dd.FrontFace.StencilFailOp = (D3D11_STENCIL_OP)stencil_op(v->stencil_op[0]);
        dd.FrontFace.StencilDepthFailOp = (D3D11_STENCIL_OP)stencil_op(v->stencil_op[1]);
        dd.FrontFace.StencilPassOp = (D3D11_STENCIL_OP)stencil_op(v->stencil_op[2]);
        dd.FrontFace.StencilFunc = (D3D11_COMPARISON_FUNC)((v->stencil_func & 7u) + 1);
        dd.BackFace = dd.FrontFace;             /* GL one-sided stencil */
    }
    if (s_dss_count >= DSS_MAX)
        return s_ds_off;
    if (FAILED(ID3D11Device_CreateDepthStencilState(s_dev, &dd, &s_dss[s_dss_count].dss)))
        return s_ds_off;
    s_dss[s_dss_count].key = key;
    return s_dss[s_dss_count++].dss;
}

/* CLEAR_SURFACE with the Z bit: the clear value scaled as the CPU path
 * scales it, by the zeta format's range. The stencil bit: its low byte. */
static void d3d11_on_zclear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    RenderTarget *rt;
    DepthTarget *dt;
    float z;

    if (!(param & 3u) || !init())
        return;
    rt = surface();
    if (!rt)
        return;
    dt = depth_target(rt->w, rt->h);
    if (!dt)
        return;
    rt->zeta = dt->zeta;
    rt->has_zeta = 1;
    z = nv2a_zclear_depth(g->format, v->zclear);
    ID3D11DeviceContext_ClearDepthStencilView(s_ctx, dt->dsv,
        ((param & 1u) ? D3D11_CLEAR_DEPTH : 0u) | ((param & 2u) ? D3D11_CLEAR_STENCIL : 0u),
        z, (UINT8)(v->zclear & 0xFFu));
    if (param & 1u)
        s_zclears++;
}

static void clear_region(RenderTarget *rt, const struct nv2a_pb_gpu *g, const float c[4])
{
    uint32_t b[4];
    UINT x0, y0, x1, y1;
    D3D11_RECT r;

    /* The clear rect, else the clip (nv2a_clear_box): one target serves every
     * clip of its surface (rt_grow), so a whole-target clear would wipe the
     * parts of the frame another clip drew. */
    if (!nv2a_clear_box(g, rt->w, rt->h, b))
        return;
    x0 = b[0]; y0 = b[1]; x1 = b[2]; y1 = b[3];
    if ((x0 == 0 && y0 == 0 && x1 == rt->w && y1 == rt->h) || !s_ctx1) {
        rt->full = 1;
        rt->squeeze = 0.0f;   /* no squeezed frame left (nv2a_rt_squeeze_mark) */
        static int said;
        if (!s_ctx1 && !said++ && !(x0 == 0 && y0 == 0 && x1 == rt->w && y1 == rt->h))
            fprintf(stderr, LOGP "no D3D 11.1 context: a partial clear clears the"
                    " whole target\n");
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, c);
        return;
    }
    /* Host pixels, as a 3D draw's clip: the guest columns pad*n in, an
     * edge at 0 or w reaching the hor+ pads (nv2a_aspect_box). */
    {
        uint32_t hb[4];
        nv2a_aspect_box(b, rt->w, rt->h, rt->pad, rt->n, NV2A_PLACE_CENTRE, 0, 0, hb);
        r.left = (LONG)hb[0];
        r.top = (LONG)hb[1];
        r.right = (LONG)hb[2];
        r.bottom = (LONG)hb[3];
    }
    ID3D11DeviceContext1_ClearView(s_ctx1, (ID3D11View *)rt->rtv, c, &r, 1);
    s_partial_clears++;
    {
        /* Own view: a clear of the local view clears the band below the
         * frame, which the view fills (nv2a_view.h). */
        uint32_t vb[4];
        if (rt->band > 1u && !is_zonly(rt) && nv2a_view_match(rt->w, rt->h, b, vb)) {
            r.left = 0;
            r.top = (LONG)rt->hh;
            r.right = (LONG)rt->hw;
            r.bottom = (LONG)(2u * rt->hh);
            ID3D11DeviceContext1_ClearView(s_ctx1, (ID3D11View *)rt->rtv, c, &r, 1);
        }
    }
}

static void d3d11_on_clear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    RenderTarget *rt;
    float c[4];
    uint32_t argb;

    if (!(param & 0xF0) || !init())
        return;
    rt = surface();
    if (!rt)
        return;
    argb = nv2a_clear_argb(g);   /* in the surface's format */
    c[0] = (float)((argb >> 16) & 0xFF) / 255.0f;
    c[1] = (float)((argb >> 8) & 0xFF) / 255.0f;
    c[2] = (float)(argb & 0xFF) / 255.0f;
    c[3] = (float)(argb >> 24) / 255.0f;
    clear_region(rt, g, c);
    rt->last_clear = ++s_seq;
    s_clears++;
}

/* ---- vertices -------------------------------------------------------------- */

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

/* Input i of one vertex as the shader sees it: the stream's element, its
 * one element at stride 0, or the SET_VERTEX_DATA value when it has none
 * (the stream upload in d3d11_on_draw, for nv2a_aspect_scan). */
static void vtx_input(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                      unsigned i, uint32_t index, float out[4])
{
    const VertexAttr *a = &d->attr[i];

    if (a->size && a->stride ? fetch(d, a, index, out) : a->size && fetch(d, a, 0, out))
        return;
    memcpy(out, v->inl[i], 16);
}

/* The DXGI format a stream can be read in as it is, so its bytes are copied
 * rather than expanded to float4 (the shader's float4 input gets the same
 * values fetch() would make, missing components (0,0,0,1)). 0 for the types
 * and sizes that have none: S32K (integers read as floats), CMP, and
 * three-component bytes and shorts. *bytes: the size of one element. */
static DXGI_FORMAT native_format(const VertexAttr *a, UINT *bytes)
{
    static const DXGI_FORMAT f32[5] = {0, DXGI_FORMAT_R32_FLOAT,
        DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT,
        DXGI_FORMAT_R32G32B32A32_FLOAT};
    static const DXGI_FORMAT u8[5] = {0, DXGI_FORMAT_R8_UNORM,
        DXGI_FORMAT_R8G8_UNORM, 0, DXGI_FORMAT_R8G8B8A8_UNORM};
    static const DXGI_FORMAT s16[5] = {0, DXGI_FORMAT_R16_SNORM,
        DXGI_FORMAT_R16G16_SNORM, 0, DXGI_FORMAT_R16G16B16A16_SNORM};

    if (a->size < 1 || a->size > 4)
        return 0;
    switch (a->type) {
    case NV2A_VTX_D3DCOLOR: *bytes = 4;           return DXGI_FORMAT_B8G8R8A8_UNORM;
    case NV2A_VTX_FLOAT:    *bytes = 4 * a->size; return f32[a->size];
    case NV2A_VTX_UBYTE:    *bytes = a->size;     return u8[a->size];
    case NV2A_VTX_S1:       *bytes = 2 * a->size; return s16[a->size];
    default:                return 0;
    }
}

static void *ring_map(ID3D11Buffer *b, UINT size, UINT *pos, UINT need,
                      UINT align)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int wrap;
    UINT at;

    if (need > size)
        return NULL;
    at = nv2a_vb_ring_at(*pos, size, need, align, &wrap);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)b, 0,
                   wrap ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)))
        return NULL;
    *pos = at + need;
    return (uint8_t *)m.pData + at;
}

/* A batch's vertex streams and indices, written through one Map of s_vb
 * (nv2a_vb_ring.h has the rule and why): vb_begin reserves the upper
 * bound d3d11_on_draw takes for them, wrapping first when it does not fit
 * before the end and growing the ring when it does not fit in it at all;
 * vb_alloc hands out 16-aligned pieces of the reservation; vb_end unmaps.
 * A wrap can only happen at a batch's one Map, so no draw ever references
 * a piece an orphaning DISCARD has taken away. */
static uint8_t *s_vbm_base;
static UINT     s_vbm_at, s_vbm_used, s_vbm_cap;
static int      s_ring_stress = -1;   /* RECOMP_PB_RING_STRESS: every Nth batch wraps */
static uint32_t s_ring_stress_n;

static int vb_begin(UINT bytes)
{
    s_vbm_base = NULL;
    if (!bytes)
        return 0;
    if (bytes > s_vb_size) {
        UINT size = nv2a_vb_ring_grow(s_vb_size, bytes);
        ID3D11Buffer *b = size ? make_buffer(size, D3D11_BIND_VERTEX_BUFFER
                                                   | D3D11_BIND_INDEX_BUFFER) : NULL;
        if (!b)
            return 0;
        /* Draws already queued keep the old one: the runtime holds what is
         * bound and what pending work reads until the GPU is done. */
        ID3D11Buffer_Release(s_vb);
        s_vb = b;
        s_vb_size = size;
        s_vb_pos = 0;
        s_state_gen++;      /* s_sc.ib may name the old buffer */
        fprintf(stderr, LOGP "vertex ring grown to %u MB for a %u-byte batch\n",
                size >> 20, bytes);
    }
    if (s_ring_stress < 0) {
        const char *e = recomp_env(RENV_PB_RING_STRESS);
        s_ring_stress = e ? atoi(e) : 0;
    }
    if (s_ring_stress > 0 && ++s_ring_stress_n % (uint32_t)s_ring_stress == 0)
        s_vb_pos = s_vb_size - bytes / 2u;   /* too near the end: this map wraps */
    s_vbm_base = (uint8_t *)ring_map(s_vb, s_vb_size, &s_vb_pos, bytes, 16);
    if (!s_vbm_base)
        return 0;
    s_vbm_at = s_vb_pos - bytes;
    s_vbm_used = 0;
    s_vbm_cap = bytes;
    return 1;
}

static void *vb_alloc(UINT bytes, UINT *off)
{
    UINT o;
    if (!s_vbm_base || !nv2a_vb_ring_sub(s_vbm_used, s_vbm_cap, bytes, &o))
        return NULL;
    s_vbm_used = o + bytes;
    *off = s_vbm_at + o;
    return s_vbm_base + o;
}

static void vb_end(void)
{
    if (s_vbm_base) {
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);
        s_vb_pos = s_vbm_at + s_vbm_used;
        s_vbm_base = NULL;
    }
}

/* Triangle, line and point lists from any NV097 primitive. Returns the
 * index count (into out, rebased by -base) and the topology. */
static uint32_t convert_indices(const struct nv2a_pb_draw *d, uint32_t base,
                                uint32_t *out, D3D11_PRIMITIVE_TOPOLOGY *topo)
{
    enum nv2a_topology t;
    uint32_t k = nv2a_prim_to_list(d->prim, d->idx, d->idx_count, base, out, &t);
    *topo = t == NV2A_TOPO_POINTS ? D3D11_PRIMITIVE_TOPOLOGY_POINTLIST
          : t == NV2A_TOPO_LINES  ? D3D11_PRIMITIVE_TOPOLOGY_LINELIST
          :                         D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    return k;
}

/* ---- shaders --------------------------------------------------------------- */

static uint32_t program_hash(const struct nv2a_pb_vsh *v)
{
    uint32_t h = nv2a_vsh_program_hash(v, NULL);
    return h ? h : 1;
}

static VsEntry *vertex_shader(int program)
{
    static NV2AVshProgram parsed;
    static char hlsl[65536];
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t hash = 0;
    VsEntry *e = NULL;
    ID3DBlob *code = NULL;
    const char *src;
    char name[32];
    int i;
    static struct { int valid, program; uint32_t dwords, start; VsEntry *e; } memo;

    if (memo_on() && memo.valid && memo.program == program
            && memo.dwords == v->prog_dwords && memo.start == v->start)
        return memo.e;
    if (program)
        hash = program_hash(v);
    for (i = 0; i < VS_MAX; i++) {
        if (s_vs[i].used && s_vs[i].hash == hash) {
            memo.valid = 1;
            memo.program = program;
            memo.dwords = v->prog_dwords;
            memo.start = v->start;
            memo.e = s_vs[i].bad ? NULL : &s_vs[i];
            return memo.e;
        }
        if (!s_vs[i].used && !e)
            e = &s_vs[i];
    }
    if (!e)
        return NULL;    /* full; a title with this many programs wants LRU */
    e->used = 1;
    e->hash = hash;
    e->bad = 1;
    e->hp.two_d = -1;
    e->hp.n = 0;

    if (program) {
        d3d8_vsh_parse(&v->prog[v->start][0],
                       NV2A_VSH_SLOTS - (int)v->start, &parsed);
        if (d3d8_vsh_generate_hlsl_ex(&parsed, NV2A_VSH_HLSL_SCREEN_SPACE,
                                      hlsl, sizeof hlsl) <= 0) {
            fprintf(stderr, LOGP "program %08X: no HLSL\n", hash);
            return NULL;
        }
        src = hlsl;
        e->inputs = parsed.inputs_read;
        snprintf(name, sizeof name, "nv2a_vsh_%08X", hash);
    } else {
        src = s_vs_passthrough_src;
        e->inputs = (1u << 0) | (1u << 3) | (1u << 4) | (0xFu << 9);
        snprintf(name, sizeof name, "nv2a_vsh_passthrough");
    }
    if (!compile(name, src, "vs_5_0", &code))
        return NULL;
    if (FAILED(ID3D11Device_CreateVertexShader(
                s_dev, ID3D10Blob_GetBufferPointer(code),
                ID3D10Blob_GetBufferSize(code), NULL, &e->vs))) {
        ID3D10Blob_Release(code);
        return NULL;
    }
    e->code = code;     /* input layouts come per draw: input_layout() */
    fprintf(stderr, LOGP "compiled %s (inputs 0x%04X)\n", name, e->inputs);
    e->bad = 0;
    return e;
}

/* The input layout for a shader and the formats its streams arrive in this
 * batch (one input slot per ATTR), made the first time that pair is seen.
 * NULL if the shader reads nothing. */
static ID3D11InputLayout *input_layout(VsEntry *e, const uint8_t fmt[16])
{
    D3D11_INPUT_ELEMENT_DESC el[NV2A_VS_MAX_INPUTS];
    int i, n, k;

    for (k = 0; k < 8; k++)
        if (e->lay[k].il && !memcmp(e->lay[k].fmt, fmt, 16))
            return e->lay[k].il;
    for (i = 0, n = 0; i < NV2A_VS_MAX_INPUTS; i++) {
        if (!(e->inputs & (1u << i)))
            continue;
        memset(&el[n], 0, sizeof el[n]);
        el[n].SemanticName = "ATTR";
        el[n].SemanticIndex = (UINT)i;
        el[n].Format = (DXGI_FORMAT)fmt[i];
        el[n].InputSlot = (UINT)i;
        el[n].AlignedByteOffset = 0;
        el[n].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
        n++;
    }
    if (!n)
        return NULL;
    k = e->lay_next;
    e->lay_next = (k + 1) % 8;
    if (e->lay[k].il) {
        ID3D11InputLayout_Release(e->lay[k].il);
        s_state_gen++;
    }
    e->lay[k].il = NULL;
    memcpy(e->lay[k].fmt, fmt, 16);
    if (FAILED(ID3D11Device_CreateInputLayout(
                s_dev, el, (UINT)n, ID3D10Blob_GetBufferPointer(e->code),
                ID3D10Blob_GetBufferSize(e->code), &e->lay[k].il))) {
        fprintf(stderr, LOGP "vs %08X: CreateInputLayout failed\n", e->hash);
        e->lay[k].il = NULL;
    }
    return e->lay[k].il;
}

/* ---- rasteriser state ----------------------------------------------------- */

/* The state for the pgraph cull setting: CULL_FACE 0x404 FRONT, 0x405 BACK,
 * 0x408 FRONT_AND_BACK; FRONT_FACE 0x900 CW, 0x901 CCW. *all is set when the
 * draw culls every triangle (FRONT_AND_BACK), which D3D11 cannot express.
 * Character shadow volumes need it: each body part's shadow volume is
 * drawn twice into destination alpha, back faces (CULL_FRONT) added and
 * front faces (CULL_BACK) reverse-subtracted, which leaves alpha only where
 * the floor lies inside a volume. With no culling both passes cover the
 * whole volume and its screen footprint comes out as one dark wedge. */
/* A scissored state with polygon offset (nv2a_depth_bias), made the first
 * time a (cull, winding, bias, slope) is drawn: titles use one or two. Past
 * RS_BIAS_MAX distinct ones the batch draws without its offset, logged
 * once. */
#define RS_BIAS_MAX 16
static ID3D11RasterizerState *rs_biased(int c, int f, float zb, float zs)
{
    static struct { int c, f; float zb, zs; ID3D11RasterizerState *rs; } e[RS_BIAS_MAX];
    static int n;
    D3D11_RASTERIZER_DESC rd;
    int i;

    for (i = 0; i < n; i++)
        if (e[i].c == c && e[i].f == f && e[i].zb == zb && e[i].zs == zs)
            return e[i].rs;
    if (n == RS_BIAS_MAX) {
        static int logged;
        if (!logged) {
            logged = 1;
            fprintf(stderr, "[D3D11] polygon offset: %d bias states in use; (%g, %g)"
                    " and any later ones draw without their offset\n",
                    RS_BIAS_MAX, (double)zb, (double)zs);
        }
        return s_rs_sc[c][f];
    }
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.DepthClipEnable = TRUE;   /* as the stock states (init) */
    rd.CullMode = c == 0 ? D3D11_CULL_NONE : c == 1 ? D3D11_CULL_BACK : D3D11_CULL_FRONT;
    rd.FrontCounterClockwise = f;
    rd.ScissorEnable = TRUE;
    /* D32F: units of 2^(e - 23) at the triangle's largest z, which
     * nv2a_depth_bias has already scaled to. */
    rd.DepthBias = (INT)(zb < 0.0f ? zb - 0.5f : zb + 0.5f);
    rd.SlopeScaledDepthBias = zs;
    rd.DepthBiasClamp = 0.0f;
    if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &e[n].rs)))
        return s_rs_sc[c][f];
    e[n].c = c;
    e[n].f = f;
    e[n].zb = zb;
    e[n].zs = zs;
    return e[n++].rs;
}

/* w: the W variant is bound (s_ps_w), whose shader applies the offset
 * itself, the hardware bias not reaching a written depth. Any other pixel
 * shader (a W compile failure, debug_ps, snap_ps, the basic shader) keeps
 * the stock z and takes the bias in hardware, as Metal decides after
 * fs_select. */
static ID3D11RasterizerState *rasterizer_state(const struct nv2a_pb_draw *d, int w, int *all)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    static int off = -1;
    int c = 0, f = v->front_face != 0x900;
    float zb = 0.0f, zs = 0.0f;

    static int flip = -1;
    if (off < 0)
        off = recomp_env(RENV_D3D11_NO_CULL) != NULL;  /* A/B: cull nothing */
    if (flip < 0)
        flip = recomp_env(RENV_D3D11_CULL_FLIP) != NULL;  /* A/B: other winding */
    f ^= flip;
    *all = 0;
    if (v->cull_enable && !off) {
        if (v->cull_face == 0x405)      c = 1;
        else if (v->cull_face == 0x404) c = 2;
        else if (v->cull_face == 0x408) *all = 1;
    }
    if (!w)
        nv2a_depth_bias(v, d->prim, nv2a_pb_gpu_state()->format,
                        nv2a_host_draw_scale(s_draw_n), &zb, &zs);
    if (zb != 0.0f || zs != 0.0f)
        return rs_biased(c, f, zb, zs);
    return s_rs_sc[c][f];
}

/* ---- blending -------------------------------------------------------------- */

/* SET_BLEND_EQUATION as a D3D11 blend op. The signed variants (0xF005
 * REVERSE_SUBTRACT_SIGNED, 0xF006 ADD_SIGNED) have no D3D11 form and fall
 * back to their unsigned ones. */
static D3D11_BLEND_OP blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B:
    case 0xF005: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;
    }
}

static D3D11_BLEND blend_factor(uint32_t gl, int alpha)
{
    static const D3D11_BLEND map[NV2A_BF_UNKNOWN + 1] = {
        D3D11_BLEND_ZERO, D3D11_BLEND_ONE,
        D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
        D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
        D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
        D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR,
        D3D11_BLEND_SRC_ALPHA_SAT,
        /* No CONSTANT_ALPHA: blend_color() puts the right value in. */
        D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
        D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
        D3D11_BLEND_ONE,                        /* unknown */
    };
    uint32_t bf = nv2a_blend_from_gl(gl);
    return map[alpha ? nv2a_blend_for_alpha(bf) : bf];
}

/* `masked`: every colour write off (the depth-only target, s_zonly). */
static ID3D11BlendState *blend_state(int masked)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t key[5];
    D3D11_BLEND_DESC bd;
    ID3D11BlendState *bs = NULL;
    int i;

    key[0] = g->blend_enable ? 1 : 0;
    key[1] = key[0] ? g->blend_sfactor : 0;
    key[2] = key[0] ? g->blend_dfactor : 0;
    key[3] = masked ? 0xFFFFFFFFu : g->color_keep;   /* SET_COLOR_MASK, inverted */
    key[4] = key[0] ? (uint32_t)blend_op(g->blend_equation) : 0;
    for (i = 0; i < s_blend_n; i++)
        if (!memcmp(s_blend[i].key, key, sizeof key))
            return s_blend[i].bs;
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].BlendEnable = key[0];
    bd.RenderTarget[0].SrcBlend = blend_factor(key[1], 0);
    bd.RenderTarget[0].DestBlend = blend_factor(key[2], 0);
    bd.RenderTarget[0].BlendOp = key[0] ? (D3D11_BLEND_OP)key[4] : D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = blend_factor(key[1], 1);
    bd.RenderTarget[0].DestBlendAlpha = blend_factor(key[2], 1);
    bd.RenderTarget[0].BlendOpAlpha = bd.RenderTarget[0].BlendOp;
    bd.RenderTarget[0].RenderTargetWriteMask = (UINT8)(
        ((key[3] & 0x00FF0000u) ? 0 : D3D11_COLOR_WRITE_ENABLE_RED)
      | ((key[3] & 0x0000FF00u) ? 0 : D3D11_COLOR_WRITE_ENABLE_GREEN)
      | ((key[3] & 0x000000FFu) ? 0 : D3D11_COLOR_WRITE_ENABLE_BLUE)
      | ((key[3] & 0xFF000000u) ? 0 : D3D11_COLOR_WRITE_ENABLE_ALPHA));
    if (!key[0]) {
        bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    }
    if (FAILED(ID3D11Device_CreateBlendState(s_dev, &bd, &bs)))
        return NULL;
    if (s_blend_n < BLEND_MAX) {
        i = s_blend_n++;
    } else {
        /* Full: replace one round robin, as the sampler cache does. A
         * released state's address can come back, so the bound-state
         * filter starts over. */
        static unsigned next;
        i = (int)(next++ % BLEND_MAX);
        ID3D11BlendState_Release(s_blend[i].bs);
        s_state_gen++;
    }
    memcpy(s_blend[i].key, key, sizeof key);
    s_blend[i].bs = bs;
    return bs;
}

/* The factor D3D11_BLEND_BLEND_FACTOR reads: SET_BLEND_COLOR, unpacked
 * from ARGB to RGBA. D3D11 has no CONSTANT_ALPHA, so when only the
 * _ALPHA factors are in use the alpha is replicated into all four; a
 * draw mixing _COLOR and _ALPHA keeps the colour (logged once). With
 * no constant factor the default (1,1,1,1) is used, so a colour the title
 * sets without using it does not rebind the blend state. Returns whether a
 * constant factor is in use. */
static int blend_color(float bf[4])
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    int mixed, on = nv2a_blend_constant(g->blend_enable, g->blend_sfactor,
                                        g->blend_dfactor, g->blend_color,
                                        bf, &mixed);
    if (mixed) {
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, LOGP "blend: CONSTANT_COLOR and CONSTANT_ALPHA mixed"
                    " (sfactor 0x%04X dfactor 0x%04X); the _ALPHA side uses the"
                    " colour\n", g->blend_sfactor, g->blend_dfactor);
        }
    }
    return on;
}

/* ---- textures -------------------------------------------------------------
 *
 * Four stages, decoded from the texture registers the title last wrote, the
 * way the CPU path's vsh_build_stages does: offset, format, size (from the
 * format word for swizzled and DXT, from IMAGE_RECT for linear), pitch,
 * wrap modes, enable, and a texture-shader mode from SET_SHADER_STAGE_PROGRAM.
 *
 * Each texture is decoded to A8R8G8B8 on the CPU -- the same per-format
 * arithmetic as the CPU sampler, so both paths see the same texels -- and
 * uploaded as B8G8R8A8_UNORM (the same bytes). Cache key and invalidation
 * follow nv2a_pb_state.h: offset + format + width + height + pitch; on a new
 * flip generation the whole texture is hashed again and re-uploaded if it
 * changed (the letterboxed movie changes only in the middle).
 *
 * Mipmaps: a swizzled or DXT texture brings the levels SET_TEXTURE_FORMAT
 * counts (clamped as xemu does: to CONTROL0's MAX_LOD_CLAMP + 1 and to the
 * level that reaches 1x1), packed one after another, each swizzled or
 * block-compressed at its own size (DXT levels round up to whole 4x4
 * blocks). The level count is part of the cache key and every level is in
 * the hash. Linear textures have one level. RECOMP_D3D11_NO_MIPS=1 uploads
 * level 0 only, for A/B.
 *
 * ponytail: DXT is decoded rather than uploaded as BC1-3; a texture
 * rewritten between two batches of one flip is not seen; 3D textures are
 * slice 0 only, and so is a cube map but where nv2a_stage_cube_bind binds
 * all six faces (CUBEMAP and the cube-reading dot-product modes). */

static Stage s_stage[4];
/* What each stage's SRV came from, for the batch trace. */
static const char   *s_stage_src[4];
static RenderTarget *s_stage_rt[4];
/* Per stage: 1 + the host compare function (nv2a_shadow_func_host) of a
 * shadow-map stage bound this draw (depth_texture), 0 for a plain stage:
 * the sampler's comparison function and its key, and the loop memo's
 * refusal (such a draw is never remembered). */
static int s_stage_cmp[4];
/* A shadow-map stage of this draw has nothing to bind (depth_far could not
 * make its texture): the draw is skipped, since a colour view in a depth
 * slot is no answer. Set by depth_texture, cleared by setup_pixel. */
static int s_stage_fail;


#define TEX_MAX_TEXELS (2048u * 2048u)
#define TEX_CACHE 512   /* array bound; entries in use: tex_cache_n() */
typedef struct {
    uint32_t offset, color, width, height, pitch, palette, levels;
    int      cube;          /* six faces in a cube texture (nv2a_stage_cube_bind) */
    uint32_t gen;
    uint64_t used;          /* s_tc_clock at its last bind (nv2a_tex_cache_older) */
    uint32_t pack_gen;      /* nv2a_tex_pack_gen() it was uploaded under */
    uint64_t hash;
    int      live;
    /* What tex holds: the guest size, or a pack entry's (textures.pack);
     * a re-upload of another size or format makes a new texture. */
    uint32_t tex_w, tex_h, tex_levels;
    int      tex_bc, tex_cube;      /* tex_bc: XRTP_BC_* */
    /* What the sampler follows (nv2a_stage_lod): the entry's scale over the
     * guest texture, and its chain. 1 and tex_levels for guest texels. */
    uint32_t pack_scale, pack_levels;
    /* The entry is marked XRTP_FLAG_MIP_BLEND (nv2a_stage_lod's blend). */
    int pack_blend;
    /* The pack entry it holds is marked XRTP_FLAG_DETILE_HEX: kept whatever
     * textures.detile says, so the menu's toggle needs no re-upload. */
    int      pack_detile;
    /* The signed channels it was bound for (s_tex_sgn), in the key: the
     * same texels bound unsigned are another entry. `biased`: they went up
     * biased (nv2a_tex_signed_bias); a pack entry's never do. */
    int      sgn, biased;
    ID3D11Texture2D          *tex;
    ID3D11ShaderResourceView *srv;
} TexEntry;
/* A 32-bit used wraps within hours of play (NV2A_TEX_CACHE_MIN), which the
 * ctest cannot see. */
_Static_assert(sizeof(((TexEntry *)0)->used) == 8, "TexEntry.used must be 64-bit");

static TexEntry  s_tc[TEX_CACHE];

/* Entries in use: RECOMP_DEBUG=tex_cache=n, NV2A_TEX_CACHE_MIN..TEX_CACHE
 * (nv2a_tex_cache_entries). Default 512: a busy frame binds ~100 textures
 * and 64 thrashed. */
static uint32_t tex_cache_n(void)
{
    static long n = -1;
    if (n < 0)
        n = nv2a_tex_cache_entries(recomp_env_int(RENV_TEX_CACHE, 512), TEX_CACHE);
    return (uint32_t)n;
}
static uint64_t  s_tc_clock;
/* Key hash -> entry + 1, checked before the scan (nv2a_tex_cache_slot). */
static uint16_t  s_tc_hint[NV2A_TEX_CACHE_HINTS];

static uint32_t tc_slot(const Stage *t, int cube)
{
    return nv2a_tex_cache_slot(t->offset, t->color, t->width, t->height, t->pitch, t->palette,
                               t->levels, cube);
}
static uint32_t *s_texels;
static size_t    s_texels_cap;
static ID3D11ShaderResourceView *s_black_srv;   /* too large: (0,0,0,1) */
static ID3D11ShaderResourceView *s_magenta_srv; /* format not decoded */
static ID3D11ShaderResourceView *s_black_cube_srv; /* a cube stage's fallback */

static int no_mips(void)
{
    static int off = -1;
    if (off < 0)
        off = recomp_env(RENV_D3D11_NO_MIPS) != NULL;
    return off;
}

/* Moves each time build_stages decodes s_stage again. */
static uint32_t s_stage_gen;

static void build_stages(void)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);
    const uint32_t *regs = nv2a_pb_tex_regs();
    const uint8_t  *sets = nv2a_pb_tex_regs_set();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    /* The stages are a function of the texture registers, the shader
     * program and the DMA resolve, whose answer moves only with the
     * contiguous arena's high-water mark. Unchanged, the last decode
     * stands: ~1.3 ms a flip on the Deck at 10k batches. */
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
    s_stage_gen++;
    for (n = 0; n < 4; n++) {
        Stage *t = &s_stage[n];
        int mode;

        nv2a_stage_decode(n, &regs[(0x40u * n) / 4], &sets[(0x40u * n) / 4],
                          v->shader_set, v->shader_prog, nv2a_pb_dma_resolve,
                          NV2A_STAGE_P8_PALETTE | NV2A_STAGE_PITCH_LINEAR
                          | (no_mips() ? 0u : NV2A_STAGE_MIPS), t);
        mode = t->raw_mode;
        if (mode && mode != 4 && (!t->on || !t->valid)) {
            /* The program asks for a texture this stage cannot give: it
             * reads (0, 0, 0, 1) now, as a NONE stage. Said once per stage, mode and format, since a
             * world drawn in flat vertex colour starts exactly here. */
            static uint8_t said[4][32][32];
            uint8_t bit = (uint8_t)(1u << (t->color & 7));
            if (!(said[n][mode & 31][(t->color >> 3) & 31] & bit)) {
                said[n][mode & 31][(t->color >> 3) & 31] |= bit;
                fprintf(stderr, LOGP "\x1b[1;35mstage %d: mode %d with no texture"
                        " (enabled %d, offset 0x%08X, format 0x%02X, %ux%u, pitch %u)"
                        "\x1b[0m\n", n, mode, t->on, t->offset, t->color,
                        t->width, t->height, t->pitch);
            }
        }
        if (t->mode == 5)
            t->mode = 0;    /* CLIP_PLANE: no texture, the register reads 0;
                             * the kill is clip_mode's (nv2a_ps_consts_fill) */
    }
}

/* nv2a_stage.cube_rt for this draw's stages, against the live targets: a
 * cube whose faces lie under one is read as 2D (nv2a_stage_cube_bind), as
 * the Metal backend does, so the key, the shader and the bind agree. Set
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

/* Bytes of guest memory the texture occupies (all six faces of a cube
 * map); 0 if it cannot be decoded. */
static uint32_t tex_extent(const Stage *t, int cube)
{
    if (!t->valid || (uint64_t)t->width * t->height > TEX_MAX_TEXELS)
        return 0;
    if (cube)
        return nv2a_stage_cube_extent(t);
    return nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
}

/* The base t's guest bytes and palette are read from: guest memory, or on
 * det.pipe's render half the copy taken at the hand-off when it holds them
 * (nv2a_pb_pipe_read_base2). As Metal's. */
static const uint8_t *tex_read_mem(const Stage *t, int cube)
{
    uint32_t bytes = cube ? nv2a_stage_cube_extent(t)
                          : nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    return nv2a_pb_pipe_read_base2(t->offset, bytes, t->palette,
                                   t->color == NV2A_TEX_P8 ? t->pal_len * 4u : 0);
}

/* The signed channels (nv2a_tex_filter_signed) the next tex_bind uploads
 * biased: the stage's, set by setup_pixel's stage loop for a combiner
 * draw, whose shader key says how to read them back; 0 for everything
 * else. With NV2A_TEX_YUV_RAW the stage's YUV texels go up raw for a
 * CRYCB_TO_RGB combiner draw (nv2a_ps_yuv_key). As Metal's. */
static int s_tex_sgn;

/* The whole texture into s_texels (A8R8G8B8): level 0 (width x height),
 * then each further level packed after it; `faces` of them (6 for a cube
 * map), each nv2a_stage_face_stride on from the last, one after another. */
static int decode_texture(const Stage *t, uint32_t faces)
{
    const uint8_t *base = tex_read_mem(t, faces > 1);
    const uint8_t *mem = base + t->offset;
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
        pal = (const uint32_t *)(base + t->palette);
    if (s_tex_sgn & NV2A_TEX_YUV_RAW) {   /* YUV is linear 2D: one face */
        nv2a_tex_decode_yuv_raw(mem, t->color, t->width, t->height, t->pitch, s_texels);
        return 1;
    }
    for (f = 0; f < faces; f++)
        nv2a_tex_decode(mem + f * stride, t->color, t->width, t->height, t->pitch, t->levels,
                        pal, pal ? t->pal_len : 0, s_texels + n * f);
    return 1;
}

/* e's texture at this size: a new one is made before the old one is
 * released, so a refusal leaves e as it was. `bc`: XRTP_BC_*, a pack entry's
 * blocks (XRTP_FLAG_BC1, XRTP_FLAG_BC3) rather than A8R8G8B8 texels. */
static int tex_alloc(TexEntry *e, uint32_t width, uint32_t height, uint32_t levels,
                     int bc, int cube)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *tex = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    if (e->tex && e->tex_w == width && e->tex_h == height && e->tex_levels == levels
            && e->tex_bc == bc && e->tex_cube == cube)
        return 1;
    memset(&td, 0, sizeof td);
    td.Width = width;
    td.Height = height;
    td.MipLevels = levels;
    /* A cube map: six array slices in the NV2A's face order (+X -X +Y -Y
     * +Z -Z, D3D's), viewed as a TEXTURECUBE (the default view of a
     * TEXTURECUBE resource). */
    td.ArraySize = cube ? 6 : 1;
    td.MiscFlags = cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
    td.Format = bc == XRTP_BC_3 ? DXGI_FORMAT_BC3_UNORM
              : bc == XRTP_BC_1 ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &tex)))
        return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)tex, NULL, &srv))) {
        ID3D11Texture2D_Release(tex);
        return 0;
    }
    if (e->srv)
        ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex)
        ID3D11Texture2D_Release(e->tex);
    e->tex = tex;
    e->srv = srv;
    e->tex_w = width;
    e->tex_h = height;
    e->tex_levels = levels;
    e->tex_bc = bc;
    e->tex_cube = cube;
    return 1;
}

/* `hash` is the entry's texel hash: with a texture pack loaded
 * (enhancements, textures.pack) an entry it holds is uploaded from the
 * pack's texels at the pack's size instead of the guest's. If the device
 * refuses a texture of the entry's size, the guest texels go up instead:
 * the pack only ever adds detail, never a black texture. */
/* Moves whenever a cache entry's view may change (an upload or a free), so
 * a view remembered from tex_bind is never one since released. */
static uint32_t s_tc_gen;
/* The entry tex_bind's last view came from (NULL for magenta or black). */
static TexEntry *s_tex_last;

static int tex_upload(TexEntry *e, const Stage *t, uint64_t hash)
{
    s_tc_gen++;
    const uint32_t *src = NULL;
    const uint8_t *p;
    uint32_t width = t->width, height = t->height, levels = t->levels;
    uint32_t l, f;
    int bc = XRTP_BC_NONE;
    struct nv2a_tex_pack_entry *pe = NULL;
    const uint8_t *mem = tex_read_mem(t, e->cube);
    if (e->cube) {
        /* No pack entry is a cube map: the six faces go up from the guest.
         * tex_dump writes face 0, the first texels decoded. */
        if (!decode_texture(t, 6) || !tex_alloc(e, width, height, levels, 0, 1))
            return 0;
        if (nv2a_tex_dump_on())
            nv2a_tex_dump_upload(t, hash, s_texels);
        nv2a_tex_signed_bias(s_texels, nv2a_tex_texels(width, height, levels) * 6,
                             s_tex_sgn & 0xF);
        e->biased = (s_tex_sgn & 0xF) != 0;
        p = (const uint8_t *)s_texels;
        for (f = 0; f < 6; f++)
            for (l = 0; l < levels; l++) {
                uint32_t w = nv2a_tex_level_dim(width, l), h = nv2a_tex_level_dim(height, l);
                ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex,
                                                      l + f * levels,
                                                      NULL, p, w * 4u, 0);
                p += (size_t)w * h * 4u;
            }
        e->pack_scale = 1;
        e->pack_levels = levels;
        e->pack_blend = 0;
        e->pack_detile = 0;
        s_tex_uploads++;
        nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
        if (levels > 1)
            s_tex_mip_uploads++;
        return 1;
    }
    /* A provider's host image (nv2a_host_image.h: a texture the game
     * writes as it runs, drawn at the render scale) comes before the pack,
     * whose entries cannot key such a texture. Its buffer is the
     * provider's, never s_texels. A size the device refuses falls through
     * to the pack and then the guest, as on Metal (tex_alloc keeps the
     * texture it made, so the upload below does not make it again). */
    if (nv2a_host_image_count() && !(s_tex_sgn & NV2A_TEX_YUV_RAW)) {
        struct nv2a_host_image hi;
        if (nv2a_host_image_get(mem, t, hash, nv2a_host_render_scale(), &hi)
                && tex_alloc(e, hi.width, hi.height, 1, XRTP_BC_NONE, 0)) {
            src = hi.texels;
            width = hi.width;
            height = hi.height;
            levels = 1;
        }
    }
    /* A pack entry holds RGB: a stage bound raw YUV goes up from the
     * guest. */
    if (!src && nv2a_tex_pack_count() && !(s_tex_sgn & NV2A_TEX_YUV_RAW)) {
        /* The exact entry, else a P8 plane's recolour entry under the
         * palette bound now (into the pack's buffer, never s_texels). */
        pe = nv2a_stage_pack_find(mem, t, hash);
        /* D3D11 has no ASTC (a pack v7 entry for GLES phones): the guest
         * texels go up, the entry counted refused. */
        if (pe && pe->bc == XRTP_BC_ASTC)
            pe = NULL;
        if (pe && (src = nv2a_stage_pack_texels(mem, t, pe)) != NULL) {
            width = pe->width;
            height = pe->height;
            levels = pe->levels;
            bc = pe->bc;
        } else {
            nv2a_tex_pack_miss(hash, t->width, t->height, t->color, t->levels);
        }
    }
    if (src && !tex_alloc(e, width, height, levels, bc, 0)) {
        /* A refused entry is a miss too, tagged so in the trace. A
         * recolour entry's output buffer is done with all the same: past
         * its threshold, release frees it. */
        if (pe) {
            nv2a_tex_pack_miss(hash, t->width, t->height, t->color, t->levels);
            if (pe->flags & XRTP_FLAG_RECOLOUR)
                nv2a_tex_pack_release(pe);
        }
        src = NULL;
        width = t->width;
        height = t->height;
        levels = t->levels;
        bc = XRTP_BC_NONE;
    }
    /* RECOMP_DEBUG=tex_dump writes the guest's texels, never the pack's:
     * under a hit they are decoded for it alone, once. s_texels is free
     * for that, since src points into the pack's buffer. */
    if (src && nv2a_tex_dump_on())
        nv2a_stage_dump_upload(mem, t, hash, nv2a_tex_dump_wants(t, hash) && decode_texture(t, 1)
                                             ? s_texels : NULL);
    if (!src) {
        if (!decode_texture(t, 1) || !tex_alloc(e, width, height, levels, 0, 0))
            return 0;
        src = s_texels;
        /* tex_dump writes RGB texels: never a raw YUV upload's. */
        if (nv2a_tex_dump_on() && !(s_tex_sgn & NV2A_TEX_YUV_RAW))
            nv2a_stage_dump_upload(mem, t, hash, s_texels);
        nv2a_tex_signed_bias(s_texels, nv2a_tex_texels(width, height, levels), s_tex_sgn & 0xF);
    }
    /* Block levels go up as they are, one row of 4x4 blocks per pitch. */
    p = (const uint8_t *)src;
    for (l = 0; l < levels; l++) {
        uint32_t w = nv2a_tex_level_dim(width, l), h = nv2a_tex_level_dim(height, l);
        uint32_t row = bc ? (w + 3u) / 4u * (bc == XRTP_BC_1 ? 8u : 16u) : w * 4u;
        uint32_t rows = bc ? (h + 3u) / 4u : h;
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)e->tex,
                                              l, NULL, p, row, 0);
        p += (size_t)row * rows;
    }
    /* src is the guest's when the entry was refused above. */
    e->pack_scale = src != s_texels ? nv2a_stage_pack_scale(t->width, width) : 1u;
    e->pack_levels = levels;
    e->pack_blend = pe && src != s_texels && (pe->flags & XRTP_FLAG_MIP_BLEND);
    e->pack_detile = pe && src != s_texels && (pe->flags & XRTP_FLAG_DETILE_HEX);
    e->biased = src == s_texels && (s_tex_sgn & 0xF) != 0;
    if (pe && src != s_texels)
        nv2a_tex_pack_release(pe);
    s_tex_uploads++;
    nv2a_stats_add(NV2A_STAT_TEX_UPLOADS, 1);
    if (levels > 1)
        s_tex_mip_uploads++;
    return 1;
}

static void tex_free(TexEntry *e)
{
    s_tc_gen++;
    if (e->srv) ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex) ID3D11Texture2D_Release(e->tex);
    memset(e, 0, sizeof *e);
}

/* The texels' hash, and for P8 the palette's folded in: a palette swap is a
 * new texture. */
static uint64_t tex_hash_pal(const uint8_t *mem, const Stage *t, uint32_t bytes)
{
    return nv2a_stage_hash(mem, t, bytes);
}

/* The view for a stage's texture, decoded and uploaded if it is new or its
 * bytes changed since it was last checked (once per flip). `cube`: t goes
 * up as a cube map (nv2a_stage_cube_bind), its six faces hashed and decoded
 * together; the fallbacks are 2D, so such a stage gets the black cube. */
static ID3D11ShaderResourceView *tex_bind_body(const Stage *t, int cube);

static ID3D11ShaderResourceView *tex_bind(const Stage *t, int cube)
{
    ID3D11ShaderResourceView *v = tex_bind_body(t, cube);
    return cube && (v == s_black_srv || v == s_magenta_srv) ? s_black_cube_srv : v;
}

static ID3D11ShaderResourceView *tex_bind_body(const Stage *t, int cube)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = tex_read_mem(t, cube);
    uint32_t bytes = tex_extent(t, cube), i;
    TexEntry *e = NULL, *victim = &s_tc[0];
    uint32_t slot;

    s_tex_last = NULL;

    if (!bytes) {
        /* A format with no decoder is magenta, and said once, loudly: white
         * or black passes for a texture that decoded to that. */
        static uint8_t said[256];
        if ((uint64_t)t->width * t->height > TEX_MAX_TEXELS)
            return s_black_srv;
        if (!said[t->color & 0xFF]) {
            said[t->color & 0xFF] = 1;
            fprintf(stderr, LOGP "\x1b[1;35mtexture format 0x%02X (%ux%u at"
                    " 0x%08X) not decoded: drawn magenta\x1b[0m\n",
                    t->color, t->width, t->height, t->offset);
        }
        return s_magenta_srv ? s_magenta_srv : s_black_srv;
    }
    slot = tc_slot(t, cube);
    if (memo_on() && s_tc_hint[slot]) {
        TexEntry *c = &s_tc[s_tc_hint[slot] - 1];
        if (c->live && c->offset == t->offset && c->color == t->color
                && c->width == t->width && c->height == t->height
                && c->pitch == t->pitch && c->palette == t->palette
                && c->levels == t->levels && c->cube == cube && c->sgn == s_tex_sgn)
            e = c;
    }
    uint32_t n = tex_cache_n();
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
                s_tex_changed++;
                /* The hash moves only with the texels: a failed upload keeps
                 * the old texture and is tried again next flip. */
                if (!tex_upload(e, t, h))
                    return s_black_srv;
                e->hash = h;
                e->pack_gen = pg;
            }
        }
    } else {
        e = victim;
        tex_free(e);
        e->offset = t->offset;
        e->color = t->color;
        e->width = t->width;
        e->height = t->height;
        e->pitch = t->pitch;
        e->palette = t->palette;
        e->levels = t->levels;
        e->cube = cube;
        e->sgn = s_tex_sgn;
        e->gen = g->flips;
        e->hash = tex_hash_pal(mem, t, bytes);
        e->pack_gen = nv2a_tex_pack_gen();
        if (!tex_upload(e, t, e->hash)) {
            tex_free(e);
            return s_black_srv;
        }
        e->live = 1;
    }
    e->used = ++s_tc_clock;
    s_tc_hint[slot] = (uint16_t)(e - s_tc + 1);
    s_tex_last = e;
    return e->srv;
}

/* NV2A wrap modes: 1 wrap, 2 mirror, 3 clamp to edge, 4 border, 5 clamp.
 * Border takes the stage's SET_TEXTURE_BORDER_COLOR (nv2a_stage_decode). */
static D3D11_TEXTURE_ADDRESS_MODE address_mode(uint32_t m)
{
    switch (m) {
    case 1:  return D3D11_TEXTURE_ADDRESS_WRAP;
    case 2:  return D3D11_TEXTURE_ADDRESS_MIRROR;
    case NV2A_ADDR_BORDER: return D3D11_TEXTURE_ADDRESS_BORDER;
    default: return D3D11_TEXTURE_ADDRESS_CLAMP;
    }
}

/* SET_TEXTURE_FILTER: LOD bias in bits 0-12 (signed, 8 fraction bits), MIN
 * in bits 16-21, MAG in bits 24-27. MIN: 1 nearest and 2 linear on level 0,
 * 3/4 nearest/linear within the nearest level, 5/6 nearest/linear blended
 * between two levels, 7 convolution on level 0 (taken as linear). MAG: 1
 * nearest, 2 linear, 4 convolution (linear). The LOD range is CONTROL0's
 * clamps, as xemu's sampler: 0..0 when MIN does not mipmap. RECOMP_DEBUG=d3d11_point
 * forces nearest texels (the CPU path with RECOMP_DEBUG=pb_bilinear=0) for every
 * stage. */
#define filter_linear nv2a_tex_filter_linear   /* nv2a_backend_common.h */
#define filter_mip    nv2a_tex_filter_mip
#define lod_bias      nv2a_tex_lod_bias

#define SMP_MAX 256
static struct { uint64_t key; uint32_t border; ID3D11SamplerState *s; } s_smp[SMP_MAX];
static int s_smp_n;
static int s_smp_last[4];   /* per stage: the entry it got last */

/* e: the cache entry bound to the stage, or NULL (a render target, a black
 * or magenta one): a pack entry there moves the clamps (nv2a_stage_lod). */
/* RECOMP_TRACE=tex_mag (nv2a_tex_dump.h): a program batch's combiners take
 * the trace's variant. A pre-transformed one has its figure from its vertices
 * (mag_pretransformed), exact, with no atomics to pay. */
static int mag_shader(const struct nv2a_pb_draw *d)
{
    return nv2a_tex_mag_on() && d && d->program;
}

static ID3D11Buffer              *s_mag_buf, *s_mag_read[2], *s_mag_cb;
static ID3D11UnorderedAccessView *s_mag_uav;
static struct nv2a_tex_mag_draw  *s_mag_rec[2];
static unsigned s_mag_n[2], s_mag_cur;
static int      s_mag_copied[2], s_mag_state;   /* s_mag_state: 0 not tried, 1 ok, -1 failed */
/* What setup_pixel bound, for the trace's draw and the dump's facts. */
static uint64_t s_mag_hash[NV2A_TEX_MAG_STAGES];
static uint32_t s_mag_scale[NV2A_TEX_MAG_STAGES];

static int mag_init(void)
{
    D3D11_BUFFER_DESC bd;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud;
    static const UINT zero[4] = { 0, 0, 0, 0 };
    int k, ok = 1;

    if (s_mag_state)
        return s_mag_state > 0;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = NV2A_TEX_MAG_BYTES;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ok = ok && SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_mag_buf));
    memset(&ud, 0, sizeof ud);
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = NV2A_TEX_MAG_BYTES / 4u;
    ok = ok && SUCCEEDED(ID3D11Device_CreateUnorderedAccessView(s_dev, (ID3D11Resource *)s_mag_buf,
                                                                &ud, &s_mag_uav));
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (k = 0; k < 2; k++) {
        ok = ok && SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_mag_read[k]));
        s_mag_rec[k] = (struct nv2a_tex_mag_draw *)malloc(NV2A_TEX_MAG_DRAWS * sizeof *s_mag_rec[k]);
        ok = ok && s_mag_rec[k];
    }
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = ok && SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_mag_cb));
    s_mag_state = ok ? 1 : -1;
    if (ok)
        ID3D11DeviceContext_ClearUnorderedAccessViewUint(s_ctx, s_mag_uav, zero);
    else
        fprintf(stderr, LOGP "tex_mag: no device buffer; the trace reads nothing\n");
    return ok;
}

/* textures.detile: the hex variant's per-stage flags (b4, TexDetile in
 * nv2a_hex_tile.h). Their own buffer, so PsConsts and the stock layout stay
 * as they are; written only when the mask changes. */
static ID3D11Buffer *s_detile_cb;
static unsigned      s_detile_mask = ~0u;   /* what s_detile_cb holds */
static int           s_detile_state;        /* 0 not tried, 1 ok, -1 failed */

/* The stages of this draw that sample hex-tiled: those bound to a pack entry
 * marked detile, read as plain 2D at their own coordinate with wrap on both
 * axes (nv2a_hex_wrap_ok). A render target, a cube (flat_mask), a snapped or
 * rect stage (tex_scale.z), a hor+ read (tex_scale.w) and a clamped or
 * mirrored stage keep the stock sample. */
static unsigned detile_mask(TexEntry *const e[4], RenderTarget *const rt[4], unsigned flat_mask,
                            const PsConsts *pc)
{
    unsigned mask = 0;
    int n;
    if (!nv2a_host_opts()->detile || !nv2a_tex_pack_detile_count())
        return 0;
    for (n = 0; n < 4; n++)
        if (e[n] && e[n]->pack_detile && !rt[n] && !(flat_mask >> n & 1)
            && nv2a_hex_wrap_ok(s_stage[n].addr_u, s_stage[n].addr_v)
            && pc->tex_scale[n][2] == 0.0f && pc->tex_scale[n][3] == 0.0f)
            mask |= 1u << n;
    return mask;
}

/* Binds the flags for a hex draw; 0 when the buffer could not be made, and
 * the draw then takes the stock variant. */
static int detile_bind(unsigned mask)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (!s_detile_state) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        s_detile_state = SUCCEEDED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_detile_cb))
                         ? 1 : -1;
        if (s_detile_state < 0)
            fprintf(stderr, LOGP "textures.detile: no constant buffer; stock sampling\n");
    }
    if (s_detile_state < 0)
        return 0;
    if (mask != s_detile_mask) {
        uint32_t f[4];
        int n;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_detile_cb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return 0;
        for (n = 0; n < 4; n++)
            f[n] = mask >> n & 1u;
        memcpy(m.pData, f, sizeof f);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_detile_cb, 0);
        s_detile_mask = mask;
    }
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 4, 1, &s_detile_cb);
    return 1;
}

/* Reads one vertex's position (surface pixels) and stage k's texcoord. */
static void mag_pretransformed(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                               uint32_t lo, const uint32_t *idx, uint32_t nidx)
{
    unsigned rs = nv2a_host_draw_scale(s_draw_n);
    uint32_t k, i;
    struct nv2a_tex_span span;
    for (k = 0; k < NV2A_TEX_MAG_STAGES; k++) {
        const Stage *t = &s_stage[k];
        int norm = nv2a_tex_size_from_format(t->color);
        nv2a_tex_span_begin(&span);
        /* A few triangles of each: a 2D batch's pieces share their scale. */
        for (i = 0; s_mag_hash[k] && i + 3 <= nidx && i < 3u * 64u; i += 3) {
            float xy[3][2], uv[3][2], o[4];
            int c;
            for (c = 0; c < 3; c++) {
                vtx_input(d, v, 0, lo + idx[i + (uint32_t)c], o);
                xy[c][0] = o[0];
                xy[c][1] = o[1];
                vtx_input(d, v, 9 + k, lo + idx[i + (uint32_t)c], o);
                uv[c][0] = norm ? o[0] * (float)t->width : o[0];
                uv[c][1] = norm ? o[1] * (float)t->height : o[1];
                nv2a_tex_span_take(&span, uv[c], t->width, t->height);
            }
            nv2a_tex_mag_note(s_mag_hash[k], nv2a_tex_mag_triangle((const float (*)[2])xy,
                                                                   (const float (*)[2])uv) * rs,
                              rs);
        }
        nv2a_tex_span_end(&span, s_mag_hash[k]);
    }
}

/* The next draw's id, and the buffer it writes. The depth and colour targets
 * stay what they are. */
static void mag_draw(unsigned rs)
{
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned id;
    if (!mag_init())
        return;
    id = nv2a_tex_mag_draw_id(s_mag_rec[s_mag_cur], &s_mag_n[s_mag_cur], s_mag_hash, s_mag_scale,
                              rs);
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_mag_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;
    *(uint32_t *)m.pData = id;
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_mag_cb, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 3, 1, &s_mag_cb);
    ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews(
        s_ctx, D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, NULL, NULL, 7, 1, &s_mag_uav, NULL);
}

/* The frame's buffer into a staging copy, the frame before's folded: one
 * frame behind, so the Map does not wait for this frame's work. */
static void mag_flip(void)
{
    static const UINT zero[4] = { 0, 0, 0, 0 };
    unsigned other = 1u - s_mag_cur;
    D3D11_MAPPED_SUBRESOURCE m;

    if (s_mag_state <= 0)
        return;
    if (s_mag_copied[other]) {
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_mag_read[other], 0,
                                              D3D11_MAP_READ, 0, &m))) {
            nv2a_tex_mag_fold(s_mag_rec[other], s_mag_n[other], (const uint32_t *)m.pData,
                              nv2a_host_render_scale());
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_mag_read[other], 0);
        }
        s_mag_copied[other] = 0;
    }
    if (s_mag_n[s_mag_cur]) {
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_mag_read[s_mag_cur],
                                         (ID3D11Resource *)s_mag_buf);
        ID3D11DeviceContext_ClearUnorderedAccessViewUint(s_ctx, s_mag_uav, zero);
        s_mag_copied[s_mag_cur] = 1;
    }
    s_mag_cur = other;
    s_mag_n[other] = 0;
}

static ID3D11SamplerState *sampler(const Stage *t, int bump_source, const TexEntry *e)
{
    static int point = -1;
    static float blend_bias = 1e9f;
    static ID3D11SamplerState *fallback;
    D3D11_SAMPLER_DESC sd;
    uint32_t u = t->addr_u & 0xF, v = t->addr_v & 0xF;
    int mn, mg, mip, guest_mip, i;
    unsigned an;
    uint64_t key;
    uint32_t border;
    ID3D11SamplerState *st = NULL;
    struct nv2a_stage_lod lod;
    /* A shadow-map stage compares (SampleCmp) with this function: the
     * comparison filter, linear taps blending the compare results. */
    int cmp = s_stage_cmp[t - s_stage];

    if (point < 0)
        point = recomp_env(RENV_D3D11_POINT) != NULL;
    if (blend_bias > 1e8f)
        blend_bias = nv2a_stage_blend_bias(recomp_env(RENV_PACK_MIP_BIAS));
    mn = !point && filter_linear(t->filter, 0);
    mg = !point && filter_linear(t->filter, 1);
    guest_mip = t->levels > 1 ? filter_mip(t->filter) : 0;
    lod = nv2a_stage_lod(guest_mip, t->lod_min, t->lod_max, e ? e->pack_scale : 1u,
                         e ? e->pack_levels : 1u, e && e->pack_blend, blend_bias);
    mip = lod.mip;
    /* render.aniso: anisotropic filtering on the world's surfaces, seen at
     * an angle (nv2a_stage_aniso has the rule). In the key, so a stage that
     * is a bump source in one draw and plain in the next gets its own. */
    an = nv2a_stage_aniso(t, guest_mip, mn, bump_source);
    key = u | v << 4 | (uint64_t)mn << 8 | (uint64_t)mg << 9
        | (uint64_t)mip << 10 | (uint64_t)an << 35 | lod.key | (uint64_t)cmp << 52;
    if (guest_mip)
        key |= (uint64_t)(t->filter & 0x1FFFu) << 12
             | (uint64_t)t->lod_min << 25 | (uint64_t)t->lod_max << 29;
    /* The colour is part of the state only where an axis uses it. */
    border = (u == NV2A_ADDR_BORDER || v == NV2A_ADDR_BORDER) ? t->border : 0;
    if (s_smp_last[t - s_stage] < s_smp_n
            && s_smp[s_smp_last[t - s_stage]].key == key
            && s_smp[s_smp_last[t - s_stage]].border == border)
        return s_smp[s_smp_last[t - s_stage]].s;
    for (i = 0; i < s_smp_n; i++)
        if (s_smp[i].key == key && s_smp[i].border == border) {
            s_smp_last[t - s_stage] = i;
            return s_smp[i].s;
        }
    memset(&sd, 0, sizeof sd);
    sd.Filter = (D3D11_FILTER)((mn ? 0x10 : 0) | (mg ? 0x4 : 0)
                               | (mip == 2 ? 0x1 : 0));
    if (an) {
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = an;
    }
    sd.AddressU = address_mode(u);
    sd.AddressV = address_mode(v);
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    nv2a_argb_to_float4(border, sd.BorderColor);
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (cmp) {
        sd.Filter = (D3D11_FILTER)((mn ? 0x10 : 0) | (mg ? 0x4 : 0) | 0x80);
        sd.MaxAnisotropy = 0;
        sd.ComparisonFunc = (D3D11_COMPARISON_FUNC)(D3D11_COMPARISON_NEVER + (cmp - 1));
    }
    sd.MipLODBias = guest_mip ? lod_bias(t->filter) : lod.bias;
    if (sd.MipLODBias > 15.99f) sd.MipLODBias = 15.99f;
    if (sd.MipLODBias < -16.0f) sd.MipLODBias = -16.0f;
    sd.MinLOD = lod.min;
    sd.MaxLOD = lod.max;
    ID3D11Device_CreateSamplerState(s_dev, &sd, &st);
    if (!st)
        return fallback;
    if (s_smp_n < SMP_MAX) {
        i = s_smp_n++;
    } else {
        /* Full: replace one round robin. A released state's address can
         * come back, so the bound-state filter starts over. */
        static int next;
        i = next++ % SMP_MAX;
        if (s_smp[i].s == fallback)
            fallback = NULL;
        ID3D11SamplerState_Release(s_smp[i].s);
        s_state_gen++;
    }
    s_smp[i].key = key;
    s_smp[i].border = border;
    s_smp[i].s = st;
    s_smp_last[t - s_stage] = i;
    if (!fallback)
        fallback = st;
    return st;
}

/* ---- depth textures -----------------------------------------------------
 *
 * A stage over a depth texture (nv2a_tex_depth_bits: D16, D24S8 and their
 * linear forms) is the NV2A's shadow-map read: the texel compared with the
 * stage's projected z under SET_SHADOW_DEPTH_FUNC, 1 or 0 out (the
 * combiner generators emit it). The guest bytes under such a texture are a
 * zeta surface this backend never writes back, so the zeta's own buffer
 * is bound (depth_alloc's float view) with a comparison sampler. Breakdown
 * draws three swizzled Z16 shadow maps a frame (two 512x512, one 256x256),
 * colour writes off, and reads them as D16 over the character and the
 * room. A depth texture with no buffer behind it (never drawn, or the
 * buffer of the pass being drawn, which D3D11 cannot bind both ways) reads
 * the far plane; with no far plane to read either (its 1x1 could not be
 * made) the draw is skipped (s_stage_fail), never given a colour view. */
static ID3D11ShaderResourceView *s_depth_far_srv;   /* 1x1 depth 1.0 */

static ID3D11ShaderResourceView *depth_far(void)
{
    static const float far_plane = 1.0f;
    static int said;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *t = NULL;
    if (s_depth_far_srv)
        return s_depth_far_srv;
    memset(&td, 0, sizeof td);
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    memset(&sd, 0, sizeof sd);
    sd.pSysMem = &far_plane;
    sd.SysMemPitch = 4;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &t))) {
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL,
                                                         &s_depth_far_srv)))
            s_depth_far_srv = NULL;
        ID3D11Texture2D_Release(t);
    }
    if (!s_depth_far_srv && !said++)
        fprintf(stderr, LOGP "far-plane depth texture could not be made: the draws reading it"
                " are skipped\n");
    return s_depth_far_srv;
}

/* The view a shadow-map stage t samples (NULL: nothing to bind, the draw
 * is skipped), the buffer's guest size for nv2a_ps_consts_rt (the texture's
 * own when it reads the far plane) and the buffer's hor+ pad (0 for the
 * far plane), so the stage reads its guest columns (nv2a_rt_guest_read). */
static ID3D11ShaderResourceView *depth_texture(const Stage *t, uint32_t *w, uint32_t *h,
                                               uint32_t *pad)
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
    if (!d->srv) {
        /* Made before any depth texture was seen: made again readable,
         * its depth kept (depth_alloc), on the spot. */
        ID3D11Texture2D *old = d->tex;
        uint32_t zeta = d->zeta;
        UINT dw = d->w, dh = d->h;
        ID3D11Texture2D_AddRef(old);
        if (!depth_alloc(d, zeta, dw, dh, 1, old) || !d->srv) {
            ID3D11Texture2D_Release(old);
            return depth_far();
        }
        ID3D11Texture2D_Release(old);
    }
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
     * (DepthTarget.band), so the guest rows are its top half. */
    *h = d->h * (d->band ? d->band : 1u);
    *pad = d->pad;
    return d->srv;
}

static ID3D11ShaderResourceView *solid_texture(uint32_t argb)
{
    ID3D11ShaderResourceView *v = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *t = NULL;
    memset(&td, 0, sizeof td);
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = &argb;
    sd.SysMemPitch = 4;
    sd.SysMemSlicePitch = 4;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &t))) {
        ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL, &v);
        ID3D11Texture2D_Release(t);
    }
    return v;
}

static void create_black_texture(void)
{
    static const uint32_t black = 0xFF000000u;
    s_magenta_srv = solid_texture(0xFFFF00FFu);
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *t = NULL;
    memset(&td, 0, sizeof td);
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = &black;
    sd.SysMemPitch = 4;
    sd.SysMemSlicePitch = 4;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &t))) {
        ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL,
                                              &s_black_srv);
        ID3D11Texture2D_Release(t);
    }
    {
        /* the same, as a cube map of six 1x1 faces */
        D3D11_SUBRESOURCE_DATA faces[6];
        int f;
        for (f = 0; f < 6; f++)
            faces[f] = sd;
        td.ArraySize = 6;
        td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
        t = NULL;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, faces, &t))) {
            ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL,
                                                  &s_black_cube_srv);
            ID3D11Texture2D_Release(t);
        }
    }
}

/* ---- pixel stage --------------------------------------------------------- */

/* Register-combiner pixel shaders, generated by d3d8_combiners.c from the
 * combiner registers and keyed by a hash of the parsed state (constants are
 * not part of it: they go in the constant buffer). */
#define RC_MAX 64
typedef struct {
    uint32_t           hash;
    int                used, bad;
    uint64_t           last_use;
    NV2ACombinerState  st;
    ID3D11PixelShader *ps;
} RcEntry;
static RcEntry  s_rc[RC_MAX];
static uint64_t s_rc_compiles;
static RcEntry *s_rc_last;      /* the entry combiner_ps last returned from */

static uint32_t rc_hash(const NV2ACombinerState *st)
{
    const uint8_t *p = (const uint8_t *)st;
    uint32_t h = 0x811C9DC5u;
    size_t i;
    for (i = 0; i < sizeof *st; i++)
        h = (h ^ p[i]) * 0x01000193u;
    return h ? h : 1;
}

/* s_ps with render.snap_2d's sampling (s_ps_snap_src), built the first
 * time the setting draws so a stock run never compiles it. NULL when it
 * cannot be built: the caller falls back to s_ps. */
static ID3D11PixelShader *snap_ps(void)
{
    static int tried;
    static ID3D11PixelShader *ps;
    ID3DBlob *code = NULL;

    if (tried)
        return ps;
    tried = 1;
    if (compile("nv2a_ps_diffuse_snap", s_ps_snap_src, "ps_5_0", &code)) {
        ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                       ID3D10Blob_GetBufferSize(code), NULL, &ps);
        ID3D10Blob_Release(code);
    }
    if (!ps)
        fprintf(stderr, LOGP "nv2a_ps_diffuse_snap: FAILED to build, render.snap_2d"
                " draws the stock shader\n");
    return ps;
}

/* ---- occ_grid (nv2a_backend_common.h), as metal_on_draw ----
 *
 * Above 1x every batch on a target scaled by a whole factor is placed with
 * guest pixel centres on host pixel centres (set_vp), and a visibility
 * test's bounding draw counts only those pixels (occ_grid_ps): the count is
 * 1x's at every scale. */
static int occ_grid_build(void);

/* On (RECOMP_DEBUG=occ_grid) and the grid's shader built, which the first
 * batch tries: without it nothing is moved or counted on the grid. */
static int occ_grid_on(void)
{
    static int on = -1;
    if (on < 0)
        on = nv2a_occ_grid_pick(recomp_env(RENV_OCC_GRID));
    return on && occ_grid_build();
}

static unsigned s_grid_gn;               /* this batch's target grid (0: none) */
static unsigned s_grid_alo;              /* its alpha_lo (nv2a_occ_grid_alpha_lo) */
static struct nv2a_occ_grid s_grid_fit;  /* set_vp's fit; n 0 when off the grid */
static uint64_t s_grid_draws, s_grid_whole, s_grid_splits;

/* set_vp's map of a batch placed `place` on rt, before the own view's fold
 * and the grid's fit. */
static void vp_map(const struct nv2a_pb_vsh *v, uint32_t format, const RenderTarget *rt,
                   int place, const float *fill_box, struct nv2a_vp_consts *vc)
{
    nv2a_vp_consts_fill(v, format, rt->w, rt->h, rt->pad, vc);
    nv2a_aspect_map(vc, rt->w, rt->h, rt->pad, place);
    nv2a_vp_tie_fill(vc, rt->hw, rt->hh);
    if (fill_box && nv2a_aspect_fill_applies(rt->pad, place))
        nv2a_aspect_fill_map(vc, fill_box, rt->w, rt->h);
}

/* Stage n reads a target occ_grid moved (nv2a_occ_grid_read_shift): its
 * coordinate moves with the texels, in the texture's normalised units. w x
 * h are the guest pixels nv2a_ps_consts_rt spread over the tw x th texture
 * (the own view's band doubles both heights), padded pad columns a side. */
static void rt_read_shift(PsConsts *pc, int n, uint32_t w, uint32_t h, uint32_t pad, uint32_t tw,
                          uint32_t th)
{
    float sh = nv2a_occ_grid_read_shift(occ_grid_on(), w, h, pad, tw, th);
    if (sh != 0.0f) {
        pc->tex_scale[n][3] += sh / (float)tw;
        pc->tex_oy[n] += sh / (float)th;
    }
}

/* rt_read_shift for a depth buffer's view, whose texture gives the size. */
static void rt_read_shift_srv(PsConsts *pc, int n, ID3D11ShaderResourceView *srv, uint32_t w,
                              uint32_t h, uint32_t pad)
{
    ID3D11Resource *res = NULL;
    D3D11_TEXTURE2D_DESC td;
    if (!srv || !occ_grid_on() || nv2a_host_render_scale() < 2)
        return;
    ID3D11ShaderResourceView_GetResource(srv, &res);
    if (!res)
        return;
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &td);
    ID3D11Resource_Release(res);
    rt_read_shift(pc, n, w, h, pad, td.Width, td.Height);
}

/* The basic shader's alpha_lo variant at scale n over the stock text src
 * (d3d8_alo_basic_hlsl), built the first time it is asked for. NULL when it
 * cannot be: the caller keeps the stock one. */
static ID3D11PixelShader *basic_alo_ps(const char *src, int snap, unsigned n)
{
    static int tried[2][16];
    static ID3D11PixelShader *ps[2][16];
    static char text[sizeof s_ps_snap_src + 4096];
    ID3DBlob *code = NULL;

    if (n >= 16)
        return NULL;
    if (!tried[snap][n]) {
        tried[snap][n] = 1;
        if (d3d8_alo_basic_hlsl(src, n, text, (int)sizeof text) > 0
                && compile(snap ? "nv2a_ps_diffuse_snap_alo" : "nv2a_ps_diffuse_alo", text,
                           "ps_5_0", &code)) {
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                           ID3D10Blob_GetBufferSize(code), NULL, &ps[snap][n]);
            ID3D10Blob_Release(code);
        }
        if (!ps[snap][n])
            fprintf(stderr, LOGP "nv2a_ps_diffuse alpha_lo %u: FAILED to build, the stock"
                    " shader draws\n", n);
    }
    return ps[snap][n];
}

static ID3D11PixelShader *s_grid_ps;
static ID3D11Buffer *s_grid_cb;

/* The grid's pixel shader and its constant buffer, built the first time
 * (nv2a_occ_grid_built); 0 when they cannot be. */
static int occ_grid_build(void)
{
    static int tried;
    if (!tried) {
        ID3DBlob *code = NULL;
        tried = 1;
        if (compile("nv2a_ps_occ_grid", NV2A_HLSL_PS_OCC_GRID, "ps_5_0", &code)) {
            ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                           ID3D10Blob_GetBufferSize(code), NULL, &s_grid_ps);
            ID3D10Blob_Release(code);
        }
        s_grid_cb = make_buffer(16, D3D11_BIND_CONSTANT_BUFFER);
        if (!s_grid_ps || !s_grid_cb)
            fprintf(stderr, LOGP "nv2a_ps_occ_grid: FAILED to build, tests counted whole\n");
        nv2a_occ_grid_built(s_grid_ps && s_grid_cb);
    }
    return s_grid_ps && s_grid_cb;
}

/* The grid's pixel shader with its constants at b5 for the fit g: keeps
 * only the host pixel at each guest pixel centre. NULL when it did not
 * build (the test is then counted whole). */
static ID3D11PixelShader *occ_grid_ps(const struct nv2a_occ_grid *g)
{
    static uint32_t cb_k[4];
    D3D11_MAPPED_SUBRESOURCE m;
    uint32_t k[4] = { g->n, g->kx, g->ky, 0 };
    ID3D11PixelShader *ps;
    ID3D11Buffer *cb;

    if (!occ_grid_build())
        return NULL;
    ps = s_grid_ps;
    cb = s_grid_cb;
    if (memcmp(cb_k, k, sizeof k) != 0) {
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)cb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return NULL;
        memcpy(m.pData, k, sizeof k);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)cb, 0);
        memcpy(cb_k, k, sizeof k);
    }
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 5, 1, &cb);
    return ps;
}

/* NULL when the shader cannot be built: the caller falls back to s_ps. */
static ID3D11PixelShader *combiner_ps(const NV2ACombinerState *st)
{
    static char src[32768];
    uint32_t h = rc_hash(st);
    RcEntry *e = NULL, *lru = &s_rc[0];
    ID3DBlob *code = NULL;
    int i;

    for (i = 0; i < RC_MAX; i++) {
        RcEntry *c = &s_rc[i];
        if (c->used && c->hash == h && !memcmp(&c->st, st, sizeof *st)) {
            c->last_use = s_tick;
            s_rc_last = c;
            return c->bad ? NULL : c->ps;
        }
        if (!c->used) {
            if (!e) e = c;
        } else if (c->last_use < lru->last_use) {
            lru = c;
        }
    }
    if (!e) {
        e = lru;
        if (e->ps) {
            ID3D11PixelShader_Release(e->ps);
            s_state_gen++;
        }
    }
    memset(e, 0, sizeof *e);
    s_rc_last = e;
    e->used = 1;
    e->hash = h;
    e->st = *st;
    e->last_use = s_tick;
    s_rc_compiles++;
    if (d3d8_combiners_generate_hlsl(st, src, (int)sizeof src) < 0
     || !compile("nv2a_ps_combiner", src, "ps_5_0", &code)) {
        fprintf(stderr, LOGP "combiner shader %08X failed (%d stages)\n",
                (unsigned)h, st->num_stages);
        e->bad = 1;
        return NULL;
    }
    if (FAILED(ID3D11Device_CreatePixelShader(s_dev,
                   ID3D10Blob_GetBufferPointer(code),
                   ID3D10Blob_GetBufferSize(code), NULL, &e->ps)))
        e->bad = 1;
    ID3D10Blob_Release(code);
    if (recomp_env(RENV_D3D11_VERBOSE))
        fprintf(stderr, LOGP "combiner shader %08X: %d stages\n%s\n",
                (unsigned)h, st->num_stages, src);
    return e->bad ? NULL : e->ps;
}

/* Render to texture: a stage whose texture lies where a surface this backend
 * renders into starts samples that surface. The guest's copy of those bytes
 * is stale (nothing here writes guest memory), so decoding it would show
 * whatever was there before -- or nothing at all. A 32-bit texture at the
 * surface's address only, and never the surface being drawn into. */
/* The surface being drawn into, sampled by the same batch (a full-screen
 * post pass reading the frame so far). D3D11 cannot bind one texture as both
 * target and resource, and the guest memory under it is empty -- the frame
 * lives on the GPU -- so the batch gets a copy taken just before it draws.
 * The CPU path reads the same thing: the surface memory as drawn so far. */
static RenderTarget     s_self;         /* tex/srv/w/h of the copy */
static uint64_t         s_self_copies;
/* A texture that starts inside a target, at a whole number of rows down
 * (nv2a_rt_tex_window): the base match above finds no target, and the
 * guest bytes under the window are empty too, so the batch gets a copy of
 * that rectangle of the target, at host scale, the texture's size. Made
 * from the target being drawn into as well (a copy, not a read, of a
 * bound target). Breakdown's post pass reads its frame 16 rows down. A
 * window across the target's width keeps the target's hor+ pads
 * (nv2a_rt_window_pad), as s_self does, so the pass is stretched over the
 * wide frame instead of centred over its 4:3 columns. */
static RenderTarget     s_win;          /* tex/srv/w/h of the window copy */
static uint64_t         s_win_copies;

static RenderTarget *rt_self_copy(RenderTarget *rt)
{
    if (s_self.tex && (s_self.w != rt->w || s_self.h != rt->h
                       || s_self.hw != rt->hw || s_self.hh != rt->hh)) {
        if (s_self.srv) ID3D11ShaderResourceView_Release(s_self.srv);
        ID3D11Texture2D_Release(s_self.tex);
        s_self.tex = NULL;
        s_self.srv = NULL;
    }
    if (!s_self.tex) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(rt->tex, &td);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_self.tex)))
            return NULL;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                    s_dev, (ID3D11Resource *)s_self.tex, NULL, &s_self.srv))) {
            ID3D11Texture2D_Release(s_self.tex);
            s_self.tex = NULL;
            return NULL;
        }
        s_self.w = rt->w;
        s_self.h = rt->h;
        s_self.hw = rt->hw;     /* GetDesc gave the copy the source's size */
        s_self.hh = rt->hh;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_self.tex,
                                     (ID3D11Resource *)rt->tex);
    s_self.offset = rt->offset;
    s_self.pad = rt->pad;   /* the copy has the frame's pads (Metal's s_self too) */
    s_self.band = rt->band;   /* GetDesc made it as tall as the source */
    s_self.squeeze = rt->squeeze;   /* a feedback pass reads it as it reads the target */
    s_self.addr = rt->addr;
    s_self.last_draw = rt->last_draw;
    s_self.last_clear = rt->last_clear;
    s_self_copies++;
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "surface 0x%08X sampled while drawn into:"
                    " bound as a copy\n", rt->offset);
    }
    return &s_self;
}

static RenderTarget *rt_window_copy(RenderTarget *rt, const Stage *t, UINT x, UINT y)
{
    D3D11_BOX box;
    UINT n = rt->n ? rt->n : 1u;
    UINT pad = nv2a_rt_window_pad(x, t->width, rt->w, rt->pad);
    UINT hw = (t->width + 2u * pad) * n, hh = t->height * n;

    if (s_win.tex && (s_win.w != t->width || s_win.h != t->height
                      || s_win.hw != hw || s_win.hh != hh)) {
        if (s_win.srv) ID3D11ShaderResourceView_Release(s_win.srv);
        ID3D11Texture2D_Release(s_win.tex);
        s_win.tex = NULL;
        s_win.srv = NULL;
    }
    if (!s_win.tex) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(rt->tex, &td);
        td.Width = hw;
        td.Height = hh;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_win.tex)))
            return NULL;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                    s_dev, (ID3D11Resource *)s_win.tex, NULL, &s_win.srv))) {
            ID3D11Texture2D_Release(s_win.tex);
            s_win.tex = NULL;
            return NULL;
        }
        s_win.w = t->width;
        s_win.h = t->height;
        s_win.hw = hw;
        s_win.hh = hh;
    }
    /* The window's columns, with the target's hor+ pads when the copy
     * keeps them (a frame-wide window) and past them when not (a narrower
     * window: an unpadded target to the placement, as a square is). */
    box.left = (rt->pad + x - pad) * n;
    box.top = y * n;
    box.front = 0;
    box.right = box.left + hw;
    box.bottom = box.top + hh;
    box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)s_win.tex, 0, 0, 0, 0,
                                              (ID3D11Resource *)rt->tex, 0, &box);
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
    s_win.last_draw = rt->last_draw;
    s_win.last_clear = rt->last_clear;
    s_win_copies++;
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "surface 0x%08X sampled %ux%u at +%u,%u (texture 0x%08X):"
                    " bound as a copy of that window%s\n", rt->offset, t->width, t->height,
                    x, y, t->offset, pad ? " with its hor+ pads" : "");
    }
    return &s_win;
}

static int aspect_trace(void);
static void aspect_log_squeeze(uint32_t hash, const RenderTarget *rt, float f);

static RenderTarget *rt_texture(const Stage *t)
{
    static int off = -1;
    RenderTarget *self = NULL;
    int i;

    if (off < 0)
        off = recomp_env(RENV_D3D11_NO_RTT) != NULL;   /* A/B: decode memory */
    if (off || !t->offset)
        return NULL;
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        /* Low 27 bits: the same memory through either window. A 16-bit
         * texture binds too: this backend writes nothing back, so one
         * decoded from the guest bytes under a 16-bit surface reads black. */
        if (!rt->tex || ((rt->addr ^ t->offset) & 0x07FFFFFFu))
            continue;
        if (!nv2a_rt_tex_reads(t->color, t->pitch, rt->fmt, rt->pitch)) {
            /* Decoded from guest memory instead, which this backend never
             * writes a target back to: that reads black. The format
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
        if (rt == s_cur) {
            self = rt;
            continue;
        }
        if (!rt->srv && FAILED(ID3D11Device_CreateShaderResourceView(
                    s_dev, (ID3D11Resource *)rt->tex, NULL, &rt->srv)))
            return NULL;
        return rt;
    }
    if (self)
        return rt_self_copy(self);
    /* No target starts at the texture: one may hold it as a window. */
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        uint32_t x, y;
        if (!rt->tex || !nv2a_rt_tex_window(t->offset, t->color, t->pitch, t->width, t->height,
                                            rt->addr, rt->fmt, rt->pitch, rt->w, rt->h, &x, &y))
            continue;
        if (rt_drop_if_stale(rt, "bind"))
            continue;
        return rt_window_copy(rt, t, x, y);
    }
    return NULL;
}

/* The combiner state of the batch being drawn (for the trace), and whether
 * it ran through combiners at all. */
static NV2ACombinerState s_last_rc;
static int               s_last_rc_on;

/* RECOMP_D3D11_DEBUG_PS=<what>: every batch draws one input of the pixel
 * stage instead of its real shader, to see which one goes wrong:
 *   d0 / d1     the interpolated diffuse / specular colour
 *   t0 .. t3    stage n's texture at its coordinates (alpha forced to 1)
 *   tc0 .. tc3  stage n's coordinates as colour (frac of s, t)
 * Unknown values draw white. */
/* RECOMP_D3D11_DEBUG_PS_SKIP_POST=1: batches that look like post passes --
 * depth test off, at most 8 vertices (a full-screen quad or two) -- keep
 * their real shader, so a glow or blur drawn over the scene does not
 * cover what the debug shader shows. Set per batch by on_draw. */
static int s_dbg_post;

static ID3D11PixelShader *debug_ps(void)
{
    static int tried;
    static ID3D11PixelShader *ps;
    const char *w;
    char src[4096], expr[256];
    ID3DBlob *code = NULL;

    if (tried)
        return ps;
    tried = 1;
    w = recomp_env(RENV_D3D11_DEBUG_PS);
    if (!w || !*w)
        return NULL;
    if (!strcmp(w, "d0"))
        snprintf(expr, sizeof expr, "float4(i.oD0.rgb, 1)");
    else if (!strcmp(w, "d1"))
        snprintf(expr, sizeof expr, "float4(i.oD1.rgb, 1)");
    else if (w[0] == 't' && w[1] >= '0' && w[1] <= '3' && !w[2])
        snprintf(expr, sizeof expr,
                 "float4(tex%c.Sample(samp%c, nv2a_snap_uv(i.oT%c.xy, i.oPos.xy - occ_sh.xy, tex_scale[%c])"
                 " * tex_scale[%c].xy).rgb, 1)",
                 w[1], w[1], w[1], w[1], w[1]);
    else if (w[0] == 't' && w[1] == 'c' && w[2] >= '0' && w[2] <= '3' && !w[3])
        snprintf(expr, sizeof expr, "float4(frac(i.oT%c.xy), 0, 1)", w[2]);
    else
        snprintf(expr, sizeof expr, "float4(1, 1, 1, 1)");
    snprintf(src, sizeof src, "%s%s%s"
             "Texture2D tex0 : register(t0); Texture2D tex1 : register(t1);\n"
             "Texture2D tex2 : register(t2); Texture2D tex3 : register(t3);\n"
             "SamplerState samp0 : register(s0); SamplerState samp1 : register(s1);\n"
             "SamplerState samp2 : register(s2); SamplerState samp3 : register(s3);\n"
             "float4 main(VS_OUT i) : SV_Target { return %s; }\n",
             VS_OUT_DECL, PS_CB_DECL, D3D8_HLSL_SNAP_UV, expr);
    if (compile("nv2a_ps_debug", src, "ps_5_0", &code)) {
        ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                       ID3D10Blob_GetBufferSize(code), NULL, &ps);
        ID3D10Blob_Release(code);
    }
    fprintf(stderr, LOGP "d3d11_debug_ps=%s: every batch draws %s%s\n",
            w, expr, ps ? "" : " (FAILED to build)");
    return ps;
}

/* Stages, textures, samplers and PS constants for the batch about to be
 * drawn. Returns the pixel shader to use. */
static PsConsts s_cb_ps_shadow;
static int      s_cb_ps_ok;

/* Hor+ (display.aspect): a batch's placement needs to know whether a stage
 * samples a guest texture, which only the stage binding below finds out;
 * d3d11_on_draw fills two_d and full_w, setup_pixel the placement (as
 * Metal's metal_on_draw does in one place). */
struct aspect_batch {
    int two_d, full_w;
    int place;          /* nv2a_aspect_place */
    int guest_tex;      /* a stage samples a guest picture (nv2a_aspect_picture) */
    /* A small 3D program triangle batch on a padded target, or on an
     * unpadded one drawn at another size (nv2a_aspect_fill_scaled), which
     * setup_pixel checks for a screen quad (nv2a_aspect_screen_quad) once
     * it knows the stages; NULL d for any other. */
    const struct nv2a_pb_draw *d;
    const VsEntry *vs;
    const uint32_t *idx;
    uint32_t lo, count, nidx;
    float lo_x, hi_x;
    /* An untextured clear quad (aspect_quad), its box for
     * nv2a_aspect_fill_map. */
    int fill;
    float fill_box[4];
    int vary_z;         /* a program's 2D batch off one oPos.z (nv2a_aspect_gate) */
    unsigned bump_src;  /* setup_pixel's nv2a_bump_sources, for the dump's facts */
    int post_tex;       /* a full-width 2D pass whose picture nv2a_aspect_place_tex dropped */
    /* The batch, for the copy test (aspect_copy_tracks): any batch. */
    const struct nv2a_pb_draw *draw;
    uint32_t draw_lo, draw_count;
};

/* Hor+: whether stage k of hp's 2D batch reads src as a frame copy where
 * the batch lies, as metal_on_draw's aspect_copy_tracks: src is padded, a
 * blit filled it in this flip and nothing has drawn into it since, and the
 * batch's texcoords track its screen position (nv2a_aspect_uv_tracks). A
 * copy from an earlier flip is a still frame (BLiNX 2's display-buffer
 * copies). NV2A_ASPECT_UV_MAX vertices, spread over the batch, are
 * gathered for it. */
static int aspect_copy_tracks(const struct aspect_batch *hp, const struct nv2a_pb_vsh *v,
                              const RenderTarget *src, const Stage *t, unsigned k)
{
    float vf[NV2A_ASPECT_UV_MAX * NV2A_VS_MAX_INPUTS * 4];
    float xy[NV2A_ASPECT_UV_MAX][2], uv[NV2A_ASPECT_UV_MAX][2];
    int slot[NV2A_VS_MAX_INPUTS];
    const struct nv2a_pb_draw *d = hp->draw;
    uint32_t n = 0, step, j, m;
    unsigned nf4 = 0, i;
    int norm, ok;

    if (!src->copy || !src->pad || src->copy_flip != (uint32_t)s_presents || !d
            || !hp->draw_count)
        return 0;
    if (d->program) {
        if (!hp->vs)
            return 0;
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (hp->vs->inputs & (1u << i))
                slot[nf4++] = (int)i;
    } else {
        slot[nf4++] = 0;
        slot[nf4++] = 9 + (int)k;
    }
    step = hp->draw_count > NV2A_ASPECT_UV_MAX ? hp->draw_count / NV2A_ASPECT_UV_MAX : 1;
    for (j = 0; j < hp->draw_count && n < NV2A_ASPECT_UV_MAX; j += step, n++)
        for (i = 0; i < nf4; i++)
            vtx_input(d, v, (unsigned)slot[i], hp->draw_lo + j, vf + ((size_t)n * nf4 + i) * 4u);
    m = nv2a_aspect_uv_sample(d->program ? (const uint32_t (*)[4])v->prog : NULL, v->start,
                              (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, n, k, xy, uv,
                              NV2A_ASPECT_UV_MAX);
    /* A swizzled texture's coordinates are normalised, a linear one's are
     * texels (the NV2A's rect textures). */
    norm = nv2a_tex_size_from_format(t->color);
    ok = nv2a_aspect_uv_tracks((const float (*)[2])xy, (const float (*)[2])uv, m,
                               norm ? (float)t->width : 1.0f, norm ? (float)t->height : 1.0f,
                               src->w, src->h);
    if (aspect_trace() && m) {
        static int said;
        if (said++ < 64)
            fprintf(stderr, LOGP "aspect: vs %08X stage %u reads copy 0x%08X: %u verts,"
                    " xy (%.1f,%.1f) uv (%.3f,%.3f), xy (%.1f,%.1f) uv (%.3f,%.3f): %s\n",
                    hp->vs ? hp->vs->hash : 0u, k, src->offset, hp->draw_count, xy[0][0],
                    xy[0][1], uv[0][0], uv[0][1], xy[m - 1][0], xy[m - 1][1], uv[m - 1][0],
                    uv[m - 1][1], ok ? "tracks, stretched" : "does not track");
    }
    return ok;
}

/* Whether hp's batch is a full-width screen quad (nv2a_aspect_screen_quad;
 * quad: the stages allow one; padded_rt: they sample a padded render
 * target, else the quad must cover the whole frame, nv2a_aspect_quad_fills,
 * as in metal_on_draw), which marks its third on rt as holding a bar, or a
 * piece of a letterbox band (nv2a_aspect_band; band: the stages and depth
 * allow one, in the thirds bars), its x range then in hp->lo_x, hi_x. */
static int aspect_quad(struct aspect_batch *hp, const struct nv2a_pb_vsh *v, RenderTarget *rt,
                       int quad, int padded_rt, unsigned bars)
{
    float vf[NV2A_ASPECT_QUAD_MAX * NV2A_VS_MAX_INPUTS * 4], xy[NV2A_ASPECT_QUAD_MAX][2];
    int slot[NV2A_VS_MAX_INPUTS];
    unsigned nf4 = 0, i;
    uint32_t k;

    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
        if (hp->vs->inputs & (1u << i))
            slot[nf4++] = (int)i;
    for (k = 0; k < hp->count; k++)
        for (i = 0; i < nf4; i++)
            vtx_input(hp->d, v, (unsigned)slot[i], hp->lo + k, vf + ((size_t)k * nf4 + i) * 4u);
    if (!nv2a_aspect_screen_quad((const uint32_t (*)[4])v->prog, v->start,
                                 (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, hp->count, xy,
                                 &hp->lo_x, &hp->hi_x))
        return 0;
    if (quad && nv2a_aspect_quad_span(hp->lo_x, hp->hi_x, rt->w)
        && nv2a_aspect_full_tris((const float (*)[2])xy, hp->idx, hp->nidx / 3u, rt->w)
        && (padded_rt
            || (hp->fill = nv2a_aspect_quad_fills((const float (*)[2])xy, hp->count, rt->w,
                                                  rt->h, hp->fill_box)))) {
        nv2a_aspect_bar_mark(rt->bar_flip,
                             nv2a_aspect_third((const float (*)[2])xy, hp->count, rt->h),
                             nv2a_pb_gpu_state()->flips);
        return 1;
    }
    return bars && nv2a_aspect_band((const float (*)[2])xy, hp->count, rt->w, rt->h, bars);
}

/* hp's batch as a clear quad over the unpadded scaled rt, its box in
 * hp->fill_box (nv2a_aspect_fill_quad). The target, the batch's size and
 * its stages (untextured, no render-target source) are tested before any
 * vertex is fetched, so a padded target or a textured batch costs nothing. */
static int aspect_fill_quad(struct aspect_batch *hp, const struct nv2a_pb_vsh *v,
                            const RenderTarget *rt)
{
    float vf[NV2A_ASPECT_QUAD_MAX * NV2A_VS_MAX_INPUTS * 4];
    int slot[NV2A_VS_MAX_INPUTS];
    unsigned nf4 = 0, i;
    uint32_t k;
    int n;

    if (!hp->d || hp->two_d || hp->nidx < 3u || !hp->count || hp->count > NV2A_ASPECT_QUAD_MAX
            || !nv2a_aspect_fill_scaled(rt->pad, rt->w, rt->h, rt->hw, rt->hh))
        return 0;
    for (n = 0; n < 4; n++)
        if ((s_stage[n].mode && s_stage[n].mode != 4) || s_stage_rt[n])
            return 0;
    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
        if (hp->vs->inputs & (1u << i))
            slot[nf4++] = (int)i;
    for (k = 0; k < hp->count; k++)
        for (i = 0; i < nf4; i++)
            vtx_input(hp->d, v, (unsigned)slot[i], hp->lo + k, vf + ((size_t)k * nf4 + i) * 4u);
    return nv2a_aspect_fill_quad((const uint32_t (*)[4])v->prog, v->start,
                                 (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, hp->count,
                                 hp->idx, hp->nidx / 3u, rt->w, rt->h, hp->fill_box);
}

/* Hor+: the share a side of the wide frame that hp's batch squeezes into
 * the unpadded rt (nv2a_rt_squeeze_pass), or 0 when it is no squeeze pass,
 * with rt's mark updated (nv2a_rt_squeeze_mark), as metal_on_draw. The 2D
 * test in d3d11_on_draw runs on padded targets (and for render.snap_2d), so
 * the batch is tested here, once its stages are known, when it samples a
 * padded or squeezed target or rt holds a squeezed frame whose mark a
 * covering batch replaces. Without hor+ nothing is padded or marked. */
static float aspect_squeeze(const struct aspect_batch *hp, const struct nv2a_pb_vsh *v,
                            RenderTarget *rt, unsigned bump_src)
{
    float vf[NV2A_ASPECT_UV_MAX * NV2A_VS_MAX_INPUTS * 4];
    float bxy[NV2A_ASPECT_UV_MAX][2];
    int slot[NV2A_VS_MAX_INPUTS];
    struct nv2a_squeeze_stage st[4];
    const struct nv2a_pb_draw *d = hp->draw;
    float f;
    unsigned nf4 = 0, i;
    uint32_t k, count = hp->draw_count;
    int n, want = rt->squeeze > 0.0f, covers = 0;

    for (n = 0; n < 4 && !want; n++)
        want = s_stage_rt[n] && (s_stage_rt[n]->pad || s_stage_rt[n]->squeeze > 0.0f);
    if (!want || !d || !count || count > NV2A_ASPECT_UV_MAX || (d->program && !hp->vs))
        return 0.0f;
    if (d->program) {
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (hp->vs->inputs & (1u << i))
                slot[nf4++] = (int)i;
    } else {
        /* Position and the four texcoords, as Metal's pass-through inputs
         * (nv2a_aspect_uv_sample finds them by slot). */
        slot[nf4++] = 0;
        for (i = 0; i < 4; i++)
            slot[nf4++] = 9 + (int)i;
    }
    for (k = 0; k < count; k++)
        for (i = 0; i < nf4; i++)
            vtx_input(d, v, (unsigned)slot[i], hp->draw_lo + k, vf + ((size_t)k * nf4 + i) * 4u);
    if (d->program) {
        /* A gate of its own: the program's cadence is the 2D test's. */
        struct nv2a_aspect_gate g = { .two_d = 1 };
        float lo, hi;
        covers = nv2a_aspect_scan(&g, (const uint32_t (*)[4])v->prog, v->start,
                                  (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, count, bxy, &lo,
                                  &hi)
                 && nv2a_rt_squeeze_covers((const float (*)[2])bxy, count, rt->w, rt->h);
    } else {
        for (k = 0; k < count; k++) {
            bxy[k][0] = vf[(size_t)k * nf4 * 4u];
            bxy[k][1] = vf[(size_t)k * nf4 * 4u + 1];
        }
        covers = nv2a_rt_squeeze_covers((const float (*)[2])bxy, count, rt->w, rt->h);
    }
    for (n = 0; n < 4; n++) {
        const Stage *t = &s_stage[n];
        const RenderTarget *src = s_stage_rt[n];
        memset(&st[n], 0, sizeof st[n]);
        if (src) {
            float uxy[NV2A_ASPECT_UV_MAX][2], uv[NV2A_ASPECT_UV_MAX][2];
            uint32_t m = covers ? nv2a_aspect_uv_sample(
                                      d->program ? (const uint32_t (*)[4])v->prog : NULL,
                                      v->start, (float (*)[4])(uintptr_t)v->c, vf, nf4, slot,
                                      count, (unsigned)n, uxy, uv, NV2A_ASPECT_UV_MAX)
                                : 0u;
            /* As aspect_copy_tracks: a swizzled texture's coordinates are
             * normalised, a linear one's texels. */
            int norm = nv2a_tex_size_from_format(t->color);
            st[n].kind = NV2A_SQUEEZE_RT;
            st[n].w = src->w;
            st[n].h = src->h;
            st[n].pad = src->pad;
            st[n].squeeze = src->squeeze;
            st[n].spans = nv2a_rt_squeeze_spans((const float (*)[2])uv, m,
                                                norm ? (float)t->width : 1.0f,
                                                norm ? (float)t->height : 1.0f, t->width,
                                                t->height);
        } else if (t->mode && t->mode != 4
                   && nv2a_aspect_picture(t->width, rt->w, bump_src >> n & 1)) {
            st[n].kind = NV2A_SQUEEZE_PICTURE;
        }
    }
    f = nv2a_rt_squeeze_pass(st, rt->w, rt->pad, count, covers);
    if (f > 0.0f && aspect_trace())
        aspect_log_squeeze(hp->vs ? hp->vs->hash : 0u, rt, f);
    {
        const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
        rt->squeeze = nv2a_rt_squeeze_mark(
            rt->squeeze, f,
            covers && nv2a_blend_replaces((int)g->blend_enable, g->blend_sfactor,
                                          g->blend_dfactor, g->blend_equation));
    }
    return f;
}

/* For a pixel shader that declares 2D textures (the basic shader, the
 * debug ones) after setup_pixel bound for the combiners': the stages in
 * mask, bound as cubes or black for a dot stage that reads none, get their
 * texture (a cube's face 0) as 2D, as before cubes and dot stages were
 * bound; a signed stage bound biased gets its stock bytes (s_tex_sgn is 0
 * here), since these shaders do not undo the bias. */
static void stages_flat(unsigned mask)
{
    int n;
    for (n = 0; n < 4; n++)
        if (mask >> n & 1) {
            ID3D11ShaderResourceView *flat = tex_bind(&s_stage[n], 0);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, (UINT)n, 1, &flat);
        }
}

/* The pixel shader setup_pixel returned is the combiners' W variant: the
 * vertex side's W mode (set_vp, vp u[7]) goes with it and with nothing
 * else, so a fallback keeps the stock z. */
static int s_ps_w;

/* A W variant is bound: its constants at PS b1 (nv2a_wdepth_consts). */
static int st_w_on(int w, const struct nv2a_pb_draw *d)
{
    static ID3D11Buffer *cb;
    static struct nv2a_wdepth_consts shadow;
    static int ok;
    struct nv2a_wdepth_consts wc;
    D3D11_MAPPED_SUBRESOURCE m;

    if (!w)
        return 0;
    if (!cb && !(cb = make_buffer(sizeof wc, D3D11_BIND_CONSTANT_BUFFER)))
        return 0;
    nv2a_wdepth_consts_fill(nv2a_pb_vsh_state(), d->prim, nv2a_pb_gpu_state()->format,
                            nv2a_host_draw_scale(s_draw_n), &wc);
    if (!(memo_on() && ok && !memcmp(&shadow, &wc, sizeof wc))) {
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)cb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return 0;
        memcpy(m.pData, &wc, sizeof wc);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)cb, 0);
        shadow = wc;
        ok = 1;
    }
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 1, 1, &cb);
    return 1;
}

static ID3D11PixelShader *setup_pixel(struct aspect_batch *hp, const struct nv2a_pb_draw *d,
                                      int w, uint64_t *ct)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    ID3D11ShaderResourceView *srv[4];
    ID3D11SamplerState *smp[4];
    D3D11_MAPPED_SUBRESOURCE m;
    PsConsts pc;
    int n, textured = 0;
    unsigned bump_src;
    float squeeze = 0.0f;

    s_ps_w = 0;
    build_stages();
    stages_cube_rt();
    bump_src = nv2a_bump_sources(s_stage, v->rc_set && (v->rc_ctl & 0xFF),
                                 v->other_stage_input);
    hp->bump_src = bump_src;
    {
        static int bump_trace = -1;
        if (bump_trace < 0)
            bump_trace = recomp_env(RENV_BUMP_TRACE) != NULL;
        /* Only a combiner draw samples a bump stage (the basic shader
         * reads every stage as plain 2D), so only those are logged. */
        if (bump_trace && v->rc_set && (v->rc_ctl & 0xFF))
            nv2a_bump_trace(v, s_stage, nv2a_pb_gpu_state()->flips);
    }
    nv2a_ps_consts_fill(v, s_stage, &pc, nv2a_host_draw_scale(s_draw_n));
    /* The stage loop's views, while nothing they come from has moved: the
     * same decoded stages (s_stage_gen) in the same flip (tex_bind checks
     * the texels once a flip), no texture uploaded or freed and no render
     * target made, grown, dropped or reformatted since. Only a batch whose
     * stages all came from the texture cache is remembered: a render
     * target's view (and the self copy, made per draw) goes through
     * rt_texture every time. Most batches of a busy frame repeat the last
     * one's textures; the loop was ~2.4 ms a flip at 10k batches on the
     * Deck. */
    static struct {
        uint32_t stage_gen, rt_gen, tc_gen, pack_gen;
        uint64_t flip;
        int ok, textured, combiner;
        unsigned flat_mask, zero_mask;
        uint32_t yuk;   /* nv2a_ps_yuv_key: SET_CONTROL0 is no stage register */
        ID3D11ShaderResourceView *srv[4];
        TexEntry *e[4];
        /* By value: stages_flat's 2D re-binds run after the loop and can
         * evict one of these entries, and the dump must not read a freed or
         * reused slot's hash. */
        uint64_t hash[4];
        uint32_t scale[4];
        const char *src[4];
    } lm;
    /* A combiner draw binds cube maps as cubes, the basic shader as face 0. */
    int combiner = v->rc_set && (v->rc_ctl & 0xFF);
    unsigned flat_mask = 0;   /* stages bound as cubes, or black for no read:
                               * the basic shader wants their 2D texture */
    unsigned zero_mask = 0;   /* dot stages that read no texture */
    uint32_t rt_gen0 = s_rt_gen;   /* what cube_rt was decided against */
    /* Signed channels go up biased only for a combiner draw, whose key
     * reads them back; sraw: the signed stages bound as the stock bytes
     * (a render target, a pack entry, a fallback). */
    uint32_t sgk = combiner ? nv2a_ps_signed_key(s_stage) : 0;
    /* YUV stages go up raw only for a CRYCB_TO_RGB combiner draw, whose
     * shader converts its output (csc); a fallback shader re-binds them
     * converted, as it does the biased ones. */
    uint32_t yuk = combiner ? nv2a_ps_yuv_key(s_stage, v->control0) : 0;
    unsigned yraw = 0;
    unsigned sraw = 0;
    unsigned sbias = 0;   /* bound biased: a fallback shader re-binds them */
    int lhit = memo_on() && lm.ok && lm.combiner == combiner && lm.yuk == yuk
              && lm.stage_gen == s_stage_gen && lm.rt_gen == s_rt_gen
              && lm.tc_gen == s_tc_gen && lm.pack_gen == nv2a_tex_pack_gen()
              && lm.flip == nv2a_pb_gpu_state()->flips;
    s_stage_fail = 0;
    if (lhit) {
        for (n = 0; n < 4; n++) {
            srv[n] = lm.srv[n];
            s_stage_rt[n] = NULL;
            s_stage_cmp[n] = 0;   /* a remembered draw has no shadow-map stage */
            s_stage_src[n] = lm.src[n];
            if (lm.e[n])
                lm.e[n]->used = ++s_tc_clock;   /* the LRU sees the use */
            smp[n] = sampler(&s_stage[n], bump_src >> n & 1, lm.e[n]);
        }
        textured = lm.textured;
        flat_mask = lm.flat_mask;
        zero_mask = lm.zero_mask;
        s_loop_hits++;
    }
    for (n = 0; !lhit && n < 4; n++) {
        const Stage *t = &s_stage[n];
        /* A cube map's faces are decoded from guest memory: one over a
         * live target is not bound as a cube (cube_rt) and reads the
         * target as 2D. Only the combiners' shader declares one; the
         * basic shader samples face 0. A dot stage that reads no texture
         * gets black, as on Metal: nothing to decode. */
        uint32_t ps_mode = nv2a_stage_ps_mode(t, n);
        int zero = combiner && t->mode && t->mode != 4 && !nv2a_texmode_samples((int)ps_mode);
        int cube = combiner && nv2a_stage_cube_bind(t, ps_mode);
        /* A shadow-map stage: only the combiners' shader does the compare
         * (fs_basic samples the guest bytes, as the CPU path does). */
        int depth = combiner && t->mode && t->mode != 4 && !cube && !zero && ps_mode == 1u
                    && nv2a_tex_depth_bits(t->color) != 0;
        RenderTarget *src = (t->mode && t->mode != 4 && !cube && !zero && !depth)
                            ? rt_texture(t) : NULL;
        lm.e[n] = NULL;
        lm.hash[n] = 0;
        lm.scale[n] = 1u;
        s_stage_rt[n] = src;
        s_stage_cmp[n] = 0;
        s_stage_src[n] = !t->mode ? "none" : t->mode == 4 ? "passthru" : "cache";
        if (depth) {
            uint32_t dw, dh, dpad;
            srv[n] = depth_texture(t, &dw, &dh, &dpad);
            if (!srv[n])
                s_stage_fail = 1;
            s_stage_src[n] = "depth-target";
            s_stage_cmp[n] = 1 + (int)nv2a_shadow_func_host(v->shadow_func);
            nv2a_ps_consts_rt(&pc, n, t, dw, dh);
            if (dpad) {
                /* Hor+: the map was drawn into a padded buffer, its guest
                 * columns between the pads, as a padded render target's
                 * (the loop below; tex_scale.w, rt_offset). */
                float sc, off;
                nv2a_rt_guest_read(dw, dpad, &sc, &off);
                pc.tex_scale[n][0] *= sc;
                pc.tex_scale[n][3] = off;
            }
            rt_read_shift_srv(&pc, n, srv[n], dw, dh, dpad);
            textured = 1;
        } else if (src) {
            s_stage_src[n] = src == &s_self ? "render-target(self copy)"
                             : src == &s_win ? "render-target(window copy)"
                                             : "render-target";
            /* Armed, a target has the own view's band below its frame
             * (RenderTarget.band); s_win holds the frame's rows alone. */
            nv2a_ps_consts_rt(&pc, n, t, src->w, src->h * (src->band ? src->band : 1u));
            if (nv2a_rt_no_alpha(nv2a_tex_linear_twin(t->color)))
                pc.alpha_only[n] = 2;
            srv[n] = src->srv;
            s_rtt_binds++;
            nv2a_tex_dump_rt(t);
            textured = 1;
        } else if (zero) {
            srv[n] = s_black_srv;
            s_stage_src[n] = "none(dot)";
            flat_mask |= 1u << n;
            zero_mask |= 1u << n;
        } else if (t->mode && t->mode != 4) {
            s_tex_sgn = (int)(sgk >> (4 * n) & 0xFu) | (yuk >> n & 1u ? NV2A_TEX_YUV_RAW : 0);
            srv[n] = tex_bind(t, cube);
            s_tex_sgn = 0;
            flat_mask |= (unsigned)cube << n;
            lm.e[n] = s_tex_last;
            if (lm.e[n]) {
                lm.hash[n] = lm.e[n]->hash;
                lm.scale[n] = lm.e[n]->pack_scale;
            }
            if (srv[n] == s_magenta_srv) s_stage_src[n] = "MAGENTA(undecoded)";
            else if (srv[n] == s_black_srv || srv[n] == s_black_cube_srv)
                s_stage_src[n] = "BLACK(too large/failed)";
            textured = 1;
        } else {
            srv[n] = s_black_srv;
        }
        smp[n] = sampler(t, bump_src >> n & 1, lm.e[n]);
    }
    for (n = 0; n < 4; n++) {
        if (sgk >> (4 * n) & 0xFu) {
            if (lm.e[n] && lm.e[n]->biased && !s_stage_rt[n])
                sbias |= 1u << n;
            else
                sraw |= 1u << n;
        }
        if (lm.e[n] && (lm.e[n]->sgn & NV2A_TEX_YUV_RAW) && !s_stage_rt[n])
            yraw |= 1u << n;
    }
    sbias |= yraw;
    if (nv2a_tex_mag_on() || nv2a_tex_dump_on())
        for (n = 0; n < 4; n++) {
            s_mag_hash[n] = lm.hash[n];
            s_mag_scale[n] = lm.scale[n];
        }
    if (!lhit) {
        /* Taken after the loop: tex_bind's own uploads moved the counters. */
        lm.ok = !s_stage_rt[0] && !s_stage_rt[1] && !s_stage_rt[2] && !s_stage_rt[3]
                && !s_stage_cmp[0] && !s_stage_cmp[1] && !s_stage_cmp[2] && !s_stage_cmp[3];
        /* Nor one that got a fallback view: tex_bind gives black for a
         * failed re-upload only once, then the entry's old view for the
         * rest of the flip, which a remembered black would hide. */
        for (n = 0; n < 4; n++)
            if (s_stage[n].mode && s_stage[n].mode != 4 && !(zero_mask >> n & 1)
                && (srv[n] == s_black_srv || srv[n] == s_magenta_srv
                    || srv[n] == s_black_cube_srv))
                lm.ok = 0;
        /* Nor one whose loop dropped a stale target (rt_texture): cube_rt
         * was decided with it live, so a later draw, seeing it gone, keys
         * a cube shader the remembered 2D view would not match. */
        if (s_rt_gen != rt_gen0)
            lm.ok = 0;
        lm.stage_gen = s_stage_gen;
        lm.rt_gen = s_rt_gen;
        lm.tc_gen = s_tc_gen;
        lm.pack_gen = nv2a_tex_pack_gen();
        lm.flip = nv2a_pb_gpu_state()->flips;
        lm.textured = textured;
        lm.combiner = combiner;
        lm.yuk = yuk;
        lm.flat_mask = flat_mask;
        lm.zero_mask = zero_mask;
        memcpy(lm.srv, srv, sizeof srv);
        memcpy(lm.src, s_stage_src, sizeof lm.src);
    }
    nv2a_pb_cost_mark(ct, NV2A_COST_PX_STAGES);
    hp->place = NV2A_PLACE_CENTRE;
    hp->post_tex = 0;
    if (s_cur && s_cur->pad) {
        int guest_tex = 0, flat_rt = 0, padded_rt = 0, copy_rt = 0, untex = 1;
        for (n = 0; n < 4; n++) {
            if (s_stage[n].mode && s_stage[n].mode != 4)
                untex = 0;
            if (s_stage[n].mode && s_stage[n].mode != 4 && !s_stage_rt[n]
                && nv2a_aspect_picture(s_stage[n].width, s_cur->w, bump_src >> n & 1))
                guest_tex = 1;
            if (s_stage_rt[n] && !s_stage_rt[n]->pad && !s_stage_rt[n]->squeeze)
                flat_rt = 1;
            else if (s_stage_rt[n])
                padded_rt = 1;
        }
        hp->guest_tex = guest_tex;
        /* A perspective screen quad over padded targets, or over nothing
         * and the whole frame (a clear by drawing), is a full-width pass
         * too (nv2a_aspect_screen_quad, nv2a_aspect_quad_ok) and marks its
         * third as holding a bar; one drawn without depth in such a third is
         * stretched as a piece of a letterbox band (nv2a_aspect_band), as
         * in metal_on_draw. */
        if (hp->d && !hp->two_d) {
            int quad = nv2a_aspect_quad_ok(padded_rt, flat_rt, guest_tex, untex);
            unsigned bars = v->depth_enable || flat_rt || guest_tex
                                ? 0u
                                : nv2a_aspect_bars(s_cur->bar_flip, nv2a_pb_gpu_state()->flips);
            if ((quad || bars) && aspect_quad(hp, v, s_cur, quad, padded_rt, bars))
                hp->two_d = hp->full_w = 1;
        }
        /* A square target is a reflection, glow or shadow map, never a
         * movie: display.movie applies to the frame only. */
        hp->place = nv2a_aspect_place(hp->two_d, hp->full_w,
                                      nv2a_aspect_place_tex(guest_tex, padded_rt), flat_rt,
                                      s_cur->w == s_cur->h ? NV2A_MOVIE_BLACK
                                                           : nv2a_host_opts()->movie_mode);
        if (hp->two_d && hp->place == NV2A_PLACE_CENTRE)
            for (n = 0; n < 4 && !copy_rt; n++)
                copy_rt = s_stage_rt[n]
                          && aspect_copy_tracks(hp, v, s_stage_rt[n], &s_stage[n], (unsigned)n);
        hp->place = nv2a_aspect_place_copy(hp->place, hp->two_d, copy_rt);
        hp->post_tex = hp->two_d && hp->full_w && guest_tex && padded_rt;
    } else if (s_cur) {
        squeeze = aspect_squeeze(hp, v, s_cur, bump_src);
        /* render.scale: a perspective clear quad over an unpadded target
         * drawn at another size is mapped edge to edge as well
         * (nv2a_aspect_fill_quad, nv2a_aspect_fill_map), as in
         * metal_on_draw. */
        hp->fill = aspect_fill_quad(hp, v, s_cur);
    }
    if (s_cur && nv2a_snap_2d_on(s_cur->n)) {
        /* render.snap_2d: a centred 2D batch samples guest textures at its
         * guest pixels' 1x points (nv2a_uv_snap), as metal_on_draw; but
         * not a render target's or a texture pack's. */
        unsigned keep = 0;
        for (n = 0; n < 4; n++)
            if (s_stage_rt[n] || nv2a_snap_pack_aside(lm.scale[n]))
                keep |= 1u << n;
        nv2a_ps_consts_snap(&pc, s_stage, keep, s_cur->n,
                            nv2a_snap_flat2d(hp->two_d && !hp->vary_z, hp->place));
    }
    /* A batch sampling a padded target the stock way reads it whole, pads
     * and all, which is what a stretched pass wants, short of a square's
     * overscan (nv2a_rt_stretch_read). Any other reads its
     * guest columns (nv2a_rt_guest_read; tex_scale.w, rt_offset), on an
     * unpadded target too: Burnout 3's 640x464 frame has no pad, but the
     * squares it samples do. */
    for (n = 0; n < 4; n++) {
        const RenderTarget *src = s_stage_rt[n];
        float sc, off;
        /* A squeeze pass reads its sources whole; a squeezed target is
         * read whole by a stretch or by a batch into a squeezed target
         * (nv2a_rt_squeeze_remap), its middle by anything else. */
        if (!src || squeeze > 0.0f)
            continue;
        if (!src->pad) {
            if (!nv2a_rt_squeeze_remap(src->squeeze, s_cur ? s_cur->squeeze : 0.0f,
                                       hp->place == NV2A_PLACE_STRETCH
                                           || hp->place == NV2A_PLACE_COVER))
                continue;
            nv2a_rt_squeeze_read(src->squeeze, &sc, &off);
        } else if (hp->place != NV2A_PLACE_STRETCH && hp->place != NV2A_PLACE_COVER)
            nv2a_rt_guest_read(src->w, src->pad, &sc, &off);
        /* Not a square's overscan: a stretch spans the ratio's pad. */
        else if (!nv2a_rt_stretch_read(src->w, src->h, src->pad, &sc, &off))
            continue;
        pc.tex_scale[n][0] *= sc;
        pc.tex_scale[n][3] = off;
    }
    for (n = 0; n < 4; n++) {
        const RenderTarget *src = s_stage_rt[n];
        if (src)
            rt_read_shift(&pc, n, src->w, src->h * (src->band ? src->band : 1u), src->pad,
                          src->hw, src->hh * (src->band ? src->band : 1u));
    }
    /* The grid's move of this batch (set_vp fits it the same way): the
     * snap's guest blocks move with it, and a batch placed off the grid
     * (a stretch) keeps its alpha test at the host pixel. */
    if (s_grid_gn && s_cur) {
        struct nv2a_vp_consts pv;
        struct nv2a_occ_grid pg;
        vp_map(v, nv2a_pb_gpu_state()->format, s_cur, hp->place,
               hp->fill ? hp->fill_box : NULL, &pv);
        if (nv2a_occ_grid_fit(&pv, s_cur->hw, s_cur->hh, &pg)) {
            pc.occ_sh[0] = pg.dx;
            pc.occ_sh[1] = pg.dy;
        } else {
            s_grid_alo = 0;
        }
    }
    nv2a_pb_cost_mark(ct, NV2A_COST_PX_ASPECT);
    if (memo_on() && s_cb_ps_ok && !memcmp(&s_cb_ps_shadow, &pc, sizeof pc)) {
        /* the buffer already holds these bytes */
    } else if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_ps, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &pc, sizeof pc);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_ps, 0);
        s_cb_ps_shadow = pc;
        s_cb_ps_ok = 1;
    }
    /* 84% of BLiNX 1's batches bind the views the last one did. */
    if (!sc_on() || s_sc.srv_gen != s_srv_gen || memcmp(s_sc.srv, srv, sizeof s_sc.srv)) {
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 4, srv);
        memcpy(s_sc.srv, srv, sizeof s_sc.srv);
        s_sc.srv_gen = s_srv_gen;
    }
    if (!sc_on() || memcmp(s_sc.smp, smp, sizeof smp)) {
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, smp);
        memcpy(s_sc.smp, smp, sizeof smp);
    }
    if (!sc_on() || s_sc.ps_cb != s_cb_ps) {
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_cb_ps);
        s_sc.ps_cb = s_cb_ps;
    }
    if (textured)
        s_draws_tex++;
    nv2a_pb_cost_mark(ct, NV2A_COST_PX_BIND);

    if (v->rc_set && (v->rc_ctl & 0xFF)) {
        NV2ACombinerState st;
        ID3D11PixelShader *ps;
        struct nv2a_ps_key_var var;
        /* The registers and modes that make the state: the same as the last
         * batch's give the same state and so the same shader. 2D textures,
         * cube maps where a stage binds one, and the texture shader's
         * dependent reads (BUMPENVMAP and the dot-product family,
         * OTHER_STAGE_INPUT naming the input stage); other sampling modes
         * read 2D at (s, t), as the CPU path does (nv2a_ps_stage_key). */
        static struct {
            uint32_t r[39];
            int      key_ok, ps_ok;   /* s_last_rc is r's state; ps is its shader */
            ID3D11PixelShader *ps;
            RcEntry *e;
            uint64_t compiles;
        } memo;
        uint32_t key[NV2A_PS_KEY_WORDS];
        int hit;
        unsigned hexmask = detile_mask(lm.e, s_stage_rt, flat_mask, &pc);
        if (hexmask && !detile_bind(hexmask))
            hexmask = 0;
        var.w = w;
        var.mag = mag_shader(d);
        var.hex = hexmask != 0;
        var.yraw = yraw != 0;
        var.sraw = sraw;
        var.alo = s_grid_alo;
        nv2a_ps_key_build(key, v, s_stage, &var);
        hit = memo_on() && memo.key_ok && !memcmp(memo.r, key, sizeof key);
        if (!hit) {
            nv2a_ps_key_state(key, &st);
            if (st.csc)
                nv2a_csc_note("d3d11", v->control0, yraw, v->rc_fcw0, v->rc_fcw1);
            s_last_rc = st;
            memcpy(memo.r, key, sizeof key);
            memo.key_ok = 1;
            memo.ps_ok = 0;
        }
        s_last_rc_on = 1;
        if (!s_dbg_post && (ps = debug_ps()) != NULL) {
            /* the debug shaders declare 2D and read no signed stage */
            stages_flat(flat_mask | sbias);
            return ps;
        }
        /* A compile since may have evicted the entry remembered. */
        if (hit && memo.ps_ok && memo.compiles == s_rc_compiles) {
            memo.e->last_use = s_tick;   /* as combiner_ps's hit does */
            ps = memo.ps;
        } else {
            ps = combiner_ps(&s_last_rc);
            memo.ps = ps;
            memo.e = s_rc_last;
            memo.compiles = s_rc_compiles;
            memo.ps_ok = 1;
        }
        int hex_failed = 0;
        if (!ps && s_last_rc.hex_tile) {
            /* The hex variant did not compile: the same state's stock text,
             * which reads the textures already bound, rather than
             * stages_flat. combiner_ps remembers the failure. */
            static NV2ACombinerState sh;
            sh = s_last_rc;
            sh.hex_tile = 0;
            ps = combiner_ps(&sh);
            hex_failed = 1;
        }
        if (ps && (!w || st_w_on(w, d))) {
            s_ps_w = w;
            return ps;
        }
        if (ps) {
            /* No W constants (a failed Map): the stock variant, with the
             * stock z and the hardware bias, rather than the W shader
             * reading a stale b1. */
            static NV2ACombinerState st0;
            st0 = s_last_rc;
            st0.w_depth = 0;
            if (hex_failed)
                st0.hex_tile = 0;
            ps = combiner_ps(&st0);
            if (ps)
                return ps;
        }
        /* No combiners' shader (no HLSL, a compile failure): the basic
         * shader reads a signed stage as the stock bytes, as Metal's. */
        stages_flat(flat_mask | sbias);
    }
    if (!(v->rc_set && (v->rc_ctl & 0xFF)))
        s_last_rc_on = 0;
    {
        ID3D11PixelShader *ps = s_dbg_post ? NULL : debug_ps();
        if (ps)
            return ps;
    }
    if (nv2a_snap_2d_on(nv2a_host_render_scale())) {
        ID3D11PixelShader *ps = snap_ps();
        if (ps && s_grid_alo) {
            ID3D11PixelShader *lo = basic_alo_ps(s_ps_snap_src, 1, s_grid_alo);
            if (lo)
                return lo;
        }
        if (ps)
            return ps;
    }
    if (s_grid_alo) {
        ID3D11PixelShader *lo = basic_alo_ps(s_ps_src, 0, s_grid_alo);
        if (lo)
            return lo;
    }
    return s_ps;
}


/* ---- batch trace ------------------------------------------------------------
 *
 * The full state of one batch, for the pixel trace below (RECOMP_TRACE=px):
 * the state, every stage and where its SRV came from, the input layout, the
 * vertex program's outputs for the first three vertices twice -- from the CPU
 * interpreter on the same inputs, and read back from the GPU through stream
 * output -- the generated HLSL (once per program/combiner), and the colour
 * of the first triangle's centroid before the draw. Lines start
 * "[D3D11-WHITE]", after the investigation it was written for. */

static uint32_t read_tex_pixel(ID3D11Texture2D *tex, UINT x, UINT y)
{
    static ID3D11Texture2D *st;
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_BOX b;
    uint32_t px = 0xDEADBEEFu;

    if (!st) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = td.Height = 1;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
            return px;
    }
    b.left = x; b.right = x + 1;
    b.top = y; b.bottom = y + 1;
    b.front = 0; b.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)st, 0, 0, 0, 0,
                                              (ID3D11Resource *)tex, 0, &b);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0,
                                          D3D11_MAP_READ, 0, &m))) {
        px = *(const uint32_t *)m.pData;   /* B,G,R,A bytes: 0xAARRGGBB */
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    return px;
}

static uint32_t read_pixel(RenderTarget *rt, int x, int y)
{
    if (x < 0 || y < 0 || (UINT)x >= rt->w || (UINT)y >= rt->h)
        return 0xDEADBEEFu;
    /* Guest coordinates; a scaled target holds the pixel's first sample at
     * N times them. */
    return read_tex_pixel(rt->tex, ((UINT)x + rt->pad) * rt->n, (UINT)y * rt->n);
}

/* The first three vertices of the bound batch through the VS, read back by
 * stream output: 7 float4 each (SV_POSITION, COLOR0/1, TEXCOORD0..3). */
static int trace_stream_out(VsEntry *vs, D3D11_PRIMITIVE_TOPOLOGY topo,
                            float out[3][7][4])
{
    static const D3D11_SO_DECLARATION_ENTRY so[7] = {
        {0, "SV_POSITION", 0, 0, 4, 0}, {0, "COLOR", 0, 0, 4, 0},
        {0, "COLOR", 1, 0, 4, 0},       {0, "TEXCOORD", 0, 0, 4, 0},
        {0, "TEXCOORD", 1, 0, 4, 0},    {0, "TEXCOORD", 2, 0, 4, 0},
        {0, "TEXCOORD", 3, 0, 4, 0},
    };
    static ID3D11Buffer *buf, *stage;
    UINT stride = 7 * 16, zero = 0;
    ID3D11GeometryShader *gs = NULL;
    ID3D11Buffer *none = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr;
    int ok = 0;

    if (!buf) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.ByteWidth = 3 * 7 * 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &buf)))
            return 0;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &stage)))
            return 0;
    }
    hr = ID3D11Device_CreateGeometryShaderWithStreamOutput(
        s_dev, ID3D10Blob_GetBufferPointer(vs->code), ID3D10Blob_GetBufferSize(vs->code),
        so, 7, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, NULL, &gs);
    if (FAILED(hr)) {
        fprintf(stderr, "[D3D11-WHITE]  stream output: hr 0x%08lX\n", (unsigned long)hr);
        return 0;
    }
    ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &buf, &zero);
    ID3D11DeviceContext_GSSetShader(s_ctx, gs, NULL, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ID3D11DeviceContext_DrawIndexed(s_ctx, 3, s_ib_first, 0);
    ID3D11DeviceContext_SOSetTargets(s_ctx, 1, &none, &zero);
    ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, topo);
    ID3D11GeometryShader_Release(gs);
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)buf);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)stage, 0,
                                          D3D11_MAP_READ, 0, &m))) {
        memcpy(out, m.pData, 3 * 7 * 16);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)stage, 0);
        ok = 1;
    }
    return ok;
}

static void trace_print_hlsl_once(uint32_t key, const char *what, const char *src)
{
    static uint32_t seen[64];
    static int n;
    int i;
    for (i = 0; i < n; i++)
        if (seen[i] == key)
            return;
    if (n < 64)
        seen[n++] = key;
    fprintf(stderr, "[D3D11-WHITE] ---- %s %08X ----\n%s\n[D3D11-WHITE] ---- end ----\n",
            what, key, src);
}

/* Before the draw: everything but the pixel. Returns the pixel to read back
 * after it in *px, *py (-1 if none). */
static void trace_batch(const struct nv2a_pb_draw *d, VsEntry *vs, RenderTarget *rt,
                        const uint8_t fmts[16], const UINT strides[16],
                        const UINT offs[16], D3D11_PRIMITIVE_TOPOLOGY topo,
                        int *px, int *py)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    float so[3][7][4];
    int k, i, have_so;

    *px = *py = -1;
    fprintf(stderr, "[D3D11-WHITE] batch prim %u n %u prog %08X start %u | rc %d ctl %08X"
            " shader %08X | depth %d func 0x%X mask %d | blend %d 0x%X 0x%X eq 0x%X"
            " | cull %d 0x%X front 0x%X | ctl0 %08X poly %d %g %g | atest %d"
            " 0x%X %u | surface 0x%08X %ux%u | fog en %d colour %08X\n",
            d->prim, d->idx_count, vs->hash, v->start, s_last_rc_on, v->rc_ctl,
            v->shader_prog, v->depth_enable, v->depth_func, v->depth_mask,
            g->blend_enable, g->blend_sfactor, g->blend_dfactor, g->blend_equation,
            v->cull_enable, v->cull_face, v->front_face, v->control0,
            v->poly_offset, v->poly_factor, v->poly_bias, v->atest_enable,
            v->atest_func, v->atest_ref, rt->offset, rt->w, rt->h, v->fog_enable,
            v->fog_color);
    for (k = 0; k < 4; k++) {
        const Stage *t = &s_stage[k];
        fprintf(stderr, "[D3D11-WHITE]  tex%d mode %d on %d fmt %02X %ux%u off %08X pitch %u"
                " addr %u/%u filter %08X pal %08X src %s", k, t->mode, t->on, t->color,
                t->width, t->height, t->offset, t->pitch, t->addr_u, t->addr_v,
                t->filter, t->palette,
                s_stage_src[k] ? s_stage_src[k] : "?");
        fprintf(stderr, " levels %u lod %u-%u", t->levels, t->lod_min, t->lod_max);
        if (s_stage_rt[k])
            fprintf(stderr, " (surface 0x%08X %ux%u, drawn %llu, cleared %llu)",
                    s_stage_rt[k]->offset, s_stage_rt[k]->w, s_stage_rt[k]->h,
                    (unsigned long long)s_stage_rt[k]->last_draw,
                    (unsigned long long)s_stage_rt[k]->last_clear);
        fprintf(stderr, "\n");
    }
    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++) {
        const VertexAttr *a = &d->attr[i];
        if (!(vs->inputs & (1u << i)) && !a->size)
            continue;
        fprintf(stderr, "[D3D11-WHITE]  attr%d %s type %u size %u stride %u offset 0x%X"
                " inline %d | IA dxgi %u stride %u at %u | inl %g %g %g %g\n", i,
                (vs->inputs & (1u << i)) ? "read" : "unread", a->type, a->size,
                a->stride, a->offset, d->inline_data, fmts[i], strides[i], offs[i],
                v->inl[i][0], v->inl[i][1], v->inl[i][2], v->inl[i][3]);
    }
    fprintf(stderr, "[D3D11-WHITE]  c58 %g %g %g %g c59 %g %g %g %g\n",
            v->c[58][0], v->c[58][1], v->c[58][2], v->c[58][3],
            v->c[59][0], v->c[59][1], v->c[59][2], v->c[59][3]);
    {   /* RECOMP_D3D11_PX_CONSTS=a-b,c,...: those vertex constants too */
        const char *e = recomp_env(RENV_D3D11_PX_CONSTS);
        while (e && *e) {
            char *end;
            long lo = strtol(e, &end, 10), hi = lo, c;
            if (end == e)
                break;
            if (*end == '-')
                hi = strtol(end + 1, &end, 10);
            for (c = lo; c <= hi && c >= 0 && c < NV2A_VSH_CONSTANTS; c++)
                fprintf(stderr, "[D3D11-WHITE]  c%ld %g %g %g %g\n", c,
                        v->c[c][0], v->c[c][1], v->c[c][2], v->c[c][3]);
            e = *end == ',' ? end + 1 : NULL;
        }
    }

    have_so = trace_stream_out(vs, topo, so);
    {   /* RECOMP_D3D11_PX_VERTS=1: the program's first 16 slots and every
         * vertex's screen position, for working a draw out by hand */
        static int all = -1;
        if (all < 0)
            all = recomp_env(RENV_D3D11_PX_VERTS) != NULL;
        for (k = 0; all && k < 16; k++)
            fprintf(stderr, "[D3D11-P] %d %08X %08X %08X %08X\n", k,
                    v->prog[v->start + k][0], v->prog[v->start + k][1],
                    v->prog[v->start + k][2], v->prog[v->start + k][3]);
        for (k = 0; all && (uint32_t)k < d->idx_count; k++) {
            float in[NV2A_VSH_INPUTS][4];
            Nv2aVshOut o;
            memset(in, 0, sizeof in);
            for (i = 0; i < NV2A_VSH_INPUTS && i < NV2A_VS_MAX_INPUTS; i++) {
                const VertexAttr *a = &d->attr[i];
                if (!a->size || !fetch(d, a, d->idx[k], in[i]))
                    memcpy(in[i], v->inl[i], 16);
            }
            nv2a_vsh_run((const uint32_t (*)[4])v->prog, v->start,
                         (float (*)[4])v->c, 0, (const float (*)[4])in, &o);
            fprintf(stderr, "[D3D11-V] %u %g %g %g %g\n", d->idx[k],
                    o.o[0][0], o.o[0][1], o.o[0][2], o.o[0][3]);
        }
    }
    for (k = 0; k < 3 && (uint32_t)k < d->idx_count; k++) {
        float in[NV2A_VSH_INPUTS][4];
        Nv2aVshOut o;
        uint32_t index = d->idx[k];
        memset(in, 0, sizeof in);
        for (i = 0; i < NV2A_VSH_INPUTS && i < NV2A_VS_MAX_INPUTS; i++) {
            const VertexAttr *a = &d->attr[i];
            if (!a->size || !fetch(d, a, index, in[i]))
                memcpy(in[i], v->inl[i], 16);
        }
        nv2a_vsh_run((const uint32_t (*)[4])v->prog, v->start,
                     (float (*)[4])v->c, 0, (const float (*)[4])in, &o);
        fprintf(stderr, "[D3D11-WHITE]  vert %u (index %u):", k, index);
        for (i = 0; i < 16; i++)
            if (d->attr[i].size)
                fprintf(stderr, " v%d(%g %g %g %g)", i, in[i][0], in[i][1], in[i][2], in[i][3]);
        fprintf(stderr, "\n[D3D11-WHITE]   cpu pos %g %g %g %g D0 %g %g %g %g D1 %g %g %g %g"
                " T0 %g %g %g %g T1 %g %g %g %g\n",
                o.o[0][0], o.o[0][1], o.o[0][2], o.o[0][3],
                o.o[3][0], o.o[3][1], o.o[3][2], o.o[3][3],
                o.o[4][0], o.o[4][1], o.o[4][2], o.o[4][3],
                o.o[9][0], o.o[9][1], o.o[9][2], o.o[9][3],
                o.o[10][0], o.o[10][1], o.o[10][2], o.o[10][3]);
        if (have_so)
            fprintf(stderr, "[D3D11-WHITE]   gpu clip %g %g %g %g D0 %g %g %g %g D1 %g %g %g %g"
                    " T0 %g %g %g %g T1 %g %g %g %g\n",
                    so[k][0][0], so[k][0][1], so[k][0][2], so[k][0][3],
                    so[k][1][0], so[k][1][1], so[k][1][2], so[k][1][3],
                    so[k][2][0], so[k][2][1], so[k][2][2], so[k][2][3],
                    so[k][3][0], so[k][3][1], so[k][3][2], so[k][3][3],
                    so[k][4][0], so[k][4][1], so[k][4][2], so[k][4][3]);
    }
    if (have_so && d->idx_count >= 3) {
        float sx = 0, sy = 0;
        int ok = 1;
        for (k = 0; k < 3; k++) {
            float w = so[k][0][3];
            if (w <= 0.0f) { ok = 0; break; }
            sx += (so[k][0][0] / w * 0.5f + 0.5f) * (float)rt->w;
            sy += (0.5f - so[k][0][1] / w * 0.5f) * (float)rt->h;
        }
        if (ok) {
            *px = (int)(sx / 3.0f);
            *py = (int)(sy / 3.0f);
        }
    }
    {
        static NV2AVshProgram parsed;
        static char hlsl[65536];
        d3d8_vsh_parse(&v->prog[v->start][0],
                       NV2A_VSH_SLOTS - (int)v->start, &parsed);
        if (d3d8_vsh_generate_hlsl_ex(&parsed, NV2A_VSH_HLSL_SCREEN_SPACE,
                                      hlsl, sizeof hlsl) > 0)
            trace_print_hlsl_once(vs->hash, "vertex program", hlsl);
        if (s_last_rc_on && d3d8_combiners_generate_hlsl(&s_last_rc, hlsl, (int)sizeof hlsl) >= 0) {
            uint32_t h = 2166136261u;
            const char *c;
            for (c = hlsl; *c; c++) { h ^= (uint8_t)*c; h *= 16777619u; }
            fprintf(stderr, "[D3D11-WHITE]  combiner %08X\n", h);
            trace_print_hlsl_once(h, "combiner", hlsl);
        }
    }
    {
        for (k = 0; k < 8; k++)
            fprintf(stderr, "%s%08X/%08X%s", k ? " " : "[D3D11-WHITE]  factors c0/c1: ",
                    v->rc_f0[k], v->rc_f1[k], k == 7 ? "\n" : "");
        fprintf(stderr, "[D3D11-WHITE]  final cw %08X %08X, sf %08X %08X\n",
                v->rc_fcw0, v->rc_fcw1, v->rc_sf[0], v->rc_sf[1]);
        for (k = 0; k < (int)(v->rc_ctl & 0xFF) && k < 8; k++)
            fprintf(stderr, "[D3D11-WHITE]  stage %d icw %08X ocw %08X aicw %08X aocw %08X\n",
                    k, v->rc_cicw[k], v->rc_cocw[k], v->rc_aicw[k], v->rc_aocw[k]);
    }
    if (*px >= 0)
        fprintf(stderr, "[D3D11-WHITE]  px (%d,%d) before %08X\n", *px, *py,
                read_pixel(rt, *px, *py));
}

/* ---- draw ------------------------------------------------------------------ */

/* ---- pixel probe ------------------------------------------------------------
 *
 * RECOMP_D3D11_PX=x,y[;x,y...] (up to 4) with RECOMP_D3D11_PX_FLIPS=a-b
 * (this backend's present count, the "[D3D11] flip N" number; default 0-0
 * means the first frame only): every batch drawn in that window that covers
 * one of the pixels is redrawn twice into eight float targets, with the same
 * vertex shader, inputs, textures and samplers, depth tested LESS_EQUAL
 * without writes against the depth the real draw left, and the pixel's
 * interpolated inputs read back:
 *   pass A  oD0, oD1, oT0..oT3 as interpolated, SV_Position, fog
 *   pass B  stage 0..3 texels as the combiner samples them (q divide for
 *           true 2D stages, tex_scale) and the coordinates it samples at
 * Lines start "[D3D11-PX]": the colour before and after the real draw, then
 * the inputs; then the batch's full [D3D11-WHITE] block (stages with mode,
 * enable, address and filter, attributes, vertex outputs, combiner factors;
 * the HLSL once per program/combiner).
 * RECOMP_D3D11_PX_MAX caps the batches printed (default 400). Alpha test and
 * stencil are not applied to the probe, so "covered" can include a fragment
 * the real draw discarded: compare before/after. */
static int s_px_n = -1, s_px_x[4], s_px_y[4], s_px_max;
static uint64_t s_px_f0, s_px_f1;

static int px_on(void)
{
    if (s_px_n < 0) {
        const char *e = recomp_env(RENV_D3D11_PX), *f = recomp_env(RENV_D3D11_PX_FLIPS);
        const char *m = recomp_env(RENV_D3D11_PX_MAX);
        s_px_n = 0;
        while (e && *e && s_px_n < 4) {
            int x, y;
            if (sscanf(e, "%d,%d", &x, &y) != 2)
                break;
            s_px_x[s_px_n] = x;
            s_px_y[s_px_n] = y;
            s_px_n++;
            e = strchr(e, ';');
            if (e) e++;
        }
        if (f) {
            unsigned long long a = 0, b = 0;
            int k = sscanf(f, "%llu-%llu", &a, &b);
            s_px_f0 = a;
            s_px_f1 = k == 2 ? b : a;
        }
        s_px_max = m ? atoi(m) : 400;
        if (s_px_n)
            fprintf(stderr, LOGP "px: %d pixel(s), flips %llu-%llu\n",
                    s_px_n, (unsigned long long)s_px_f0,
                    (unsigned long long)s_px_f1);
    }
    return s_px_n > 0 && s_px_max > 0 && s_presents >= s_px_f0 && s_presents <= s_px_f1;
}

static ID3D11PixelShader *px_shader(int pass)
{
    static ID3D11PixelShader *ps[2];
    static int tried[2];
    char src[6144];
    ID3DBlob *code = NULL;

    if (tried[pass])
        return ps[pass];
    tried[pass] = 1;
    snprintf(src, sizeof src, "%s%s%s"
        "Texture2D tex0 : register(t0); Texture2D tex1 : register(t1);\n"
        "Texture2D tex2 : register(t2); Texture2D tex3 : register(t3);\n"
        "SamplerState samp0 : register(s0); SamplerState samp1 : register(s1);\n"
        "SamplerState samp2 : register(s2); SamplerState samp3 : register(s3);\n"
        "struct PO { float4 o0 : SV_Target0; float4 o1 : SV_Target1;\n"
        "    float4 o2 : SV_Target2; float4 o3 : SV_Target3; float4 o4 : SV_Target4;\n"
        "    float4 o5 : SV_Target5; float4 o6 : SV_Target6; float4 o7 : SV_Target7; };\n"
        "float2 uvof(float4 t, uint n, float2 pos) {\n"
        "    float2 uv = t.xy;\n"
        "    if (tex_mode[n] == 1u && t.w != 0.0 && t.w != 1.0) uv /= t.w;\n"
        "    return nv2a_snap_uv(uv, pos - occ_sh.xy, tex_scale[n]) * tex_scale[n].xy\n"
    "         + float2(tex_scale[n].w, tex_oy[n]);\n"
        "}\n"
        "PO main(VS_OUT i) {\n"
        "    PO o;\n"
        "%s"
        "    return o;\n"
        "}\n",
        VS_OUT_DECL, PS_CB_DECL, D3D8_HLSL_SNAP_UV,
        pass == 0
        ? "    o.o0 = i.oD0; o.o1 = i.oD1; o.o2 = i.oT0; o.o3 = i.oT1;\n"
          "    o.o4 = i.oT2; o.o5 = i.oT3; o.o6 = i.oPos;\n"
          "    o.o7 = float4(i.oFog, 1, 0, 0);\n"
        : "    float2 u0 = uvof(i.oT0, 0, i.oPos.xy), u1 = uvof(i.oT1, 1, i.oPos.xy);\n"
          "    float2 u2 = uvof(i.oT2, 2, i.oPos.xy), u3 = uvof(i.oT3, 3, i.oPos.xy);\n"
          "    o.o0 = tex0.Sample(samp0, u0); o.o1 = tex1.Sample(samp1, u1);\n"
          "    o.o2 = tex2.Sample(samp2, u2); o.o3 = tex3.Sample(samp3, u3);\n"
          "    o.o4 = float4(u0, 0, 0); o.o5 = float4(u1, 0, 0);\n"
          "    o.o6 = float4(u2, 0, 0); o.o7 = float4(u3, 0, 0);\n");
    if (compile("nv2a_ps_probe", src, "ps_5_0", &code)) {
        ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                       ID3D10Blob_GetBufferSize(code), NULL, &ps[pass]);
        ID3D10Blob_Release(code);
    }
    if (!ps[pass])
        fprintf(stderr, LOGP "px: probe shader %d FAILED to build\n", pass);
    return ps[pass];
}

static void px_probe(const struct nv2a_pb_draw *d, VsEntry *vs, RenderTarget *rt,
                     const uint8_t fmts[16], const UINT strides[16], const UINT offs[16],
                     D3D11_PRIMITIVE_TOPOLOGY topo, UINT nidx,
                     ID3D11DepthStencilView *dsv, const uint32_t before[4])
{
    static ID3D11Texture2D *tex[8], *st;
    static ID3D11RenderTargetView *rtv[8];
    static UINT tw, th;
    static ID3D11DepthStencilState *dss_le;
    static const char *names[2][8] = {
        {"D0", "D1", "T0", "T1", "T2", "T3", "pos", "fog/cover"},
        {"tex0", "tex1", "tex2", "tex3", "uv0", "uv1", "uv2", "uv3"}};
    float val[2][4][8][4];
    const float zero[4] = {0, 0, 0, 0};
    D3D11_MAPPED_SUBRESOURCE m;
    int pass, k, n, any = 0;

    if (!px_shader(0) || !px_shader(1))
        return;
    /* At the target's host size: they are bound with its depth view, and
     * D3D11 wants every attachment the same size. */
    if (!tex[0] || tw != rt->hw || th != rt->hh) {
        D3D11_TEXTURE2D_DESC td;
        for (k = 0; k < 8; k++) {
            if (rtv[k]) ID3D11RenderTargetView_Release(rtv[k]);
            if (tex[k]) ID3D11Texture2D_Release(tex[k]);
            rtv[k] = NULL;
            tex[k] = NULL;
        }
        memset(&td, 0, sizeof td);
        td.Width = rt->hw;
        td.Height = rt->hh;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        for (k = 0; k < 8; k++)
            if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &tex[k]))
                    || FAILED(ID3D11Device_CreateRenderTargetView(
                        s_dev, (ID3D11Resource *)tex[k], NULL, &rtv[k])))
                return;
        tw = rt->hw;
        th = rt->hh;
    }
    if (!st) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = 8;
        td.Height = 4;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
            return;
    }
    if (!dss_le) {
        D3D11_DEPTH_STENCIL_DESC dd;
        memset(&dd, 0, sizeof dd);
        dd.DepthEnable = TRUE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        ID3D11Device_CreateDepthStencilState(s_dev, &dd, &dss_le);
    }

    for (pass = 0; pass < 2; pass++) {
        for (k = 0; k < 8; k++)
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rtv[k], zero);
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 8, rtv, dsv);
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, dsv ? dss_le : s_ds_off, 0);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFF);
        ID3D11DeviceContext_PSSetShader(s_ctx, px_shader(pass), NULL, 0);
        ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_ib_first, 0);
        for (n = 0; n < s_px_n; n++) {
            D3D11_BOX b;
            if (s_px_x[n] < 0 || s_px_y[n] < 0
                    || (UINT)s_px_x[n] >= rt->w || (UINT)s_px_y[n] >= rt->h)
                continue;
            b.left = ((UINT)s_px_x[n] + rt->pad) * rt->n; b.right = b.left + 1;
            b.top = (UINT)s_px_y[n] * rt->n; b.bottom = b.top + 1;
            b.front = 0; b.back = 1;
            for (k = 0; k < 8; k++)
                ID3D11DeviceContext_CopySubresourceRegion(
                    s_ctx, (ID3D11Resource *)st, 0, (UINT)k, (UINT)n, 0,
                    (ID3D11Resource *)tex[k], 0, &b);
        }
        memset(val[pass], 0, sizeof val[pass]);
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0,
                                              D3D11_MAP_READ, 0, &m))) {
            for (n = 0; n < s_px_n; n++)
                memcpy(val[pass][n], (const uint8_t *)m.pData + (size_t)n * m.RowPitch,
                       sizeof val[pass][n]);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        }
    }
    /* back to the real draw's state; the state-call filter's view of it
     * stays true for everything restored here */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rt->rtv, dsv);
    {
        /* Recomputed, not s_sc.bs/.bf: setup_pixel can evict a shader
         * after the blend bind, and sc_on() then resets s_sc to 0xFF. The
         * pgraph state is unchanged since the draw, so these are the same. */
        float bf[4];
        blend_color(bf);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, blend_state(is_zonly(rt)), bf, 0xFFFFFFFF);
    }
    ID3D11DeviceContext_PSSetShader(s_ctx, s_sc.ps, NULL, 0);
    s_state_gen++;              /* and the next draw rebinds everything */

    for (n = 0; n < s_px_n; n++) {
        uint32_t after;
        if (val[0][n][7][1] != 1.0f)
            continue;           /* not covered */
        after = read_pixel(rt, s_px_x[n], s_px_y[n]);
        if (!any) {
            s_px_max--;
            fprintf(stderr, "[D3D11-PX] flip %llu draw %llu surface 0x%08X prog %08X"
                    " prim %u n %u\n", (unsigned long long)s_presents,
                    (unsigned long long)s_draws, rt->offset,
                    d->program ? vs->hash : 0u, d->prim, d->idx_count);
        }
        any = 1;
        fprintf(stderr, "[D3D11-PX]  px (%d,%d) before %08X after %08X\n",
                s_px_x[n], s_px_y[n], before[n], after);
        for (pass = 0; pass < 2; pass++)
            for (k = 0; k < 8; k++)
                fprintf(stderr, "[D3D11-PX]   %-9s %g %g %g %g\n", names[pass][k],
                        val[pass][n][k][0], val[pass][n][k][1],
                        val[pass][n][k][2], val[pass][n][k][3]);
    }
    if (any) {
        int px, py;
        trace_batch(d, vs, rt, fmts, strides, offs, topo, &px, &py);
    }
}

static int aspect_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_ASPECT_TRACE) != NULL;
    return on;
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

/* RECOMP_ASPECT_TRACE: each 2D batch's placement, once per program,
 * stage-0 texture and placement (Metal's aspect_log, same line). */
static void aspect_log(uint32_t hash, uint32_t count, uint32_t ntri, float lo_x,
                       float hi_x, const RenderTarget *rt, int place, int lift, int wide)
{
    static const char *const names[] = { "centre", "stretch", "cover" };
    enum { SET = 4096 };
    static uint64_t set[SET];
    static unsigned used;
    const Stage *t0 = &s_stage[0];
    uint64_t key = ((uint64_t)hash << 32 | (t0->mode ? t0->offset : 0)) * 0x9E3779B97F4A7C15ull
                   + (uint64_t)(place | lift << 4 | wide << 5) + 1u;
    unsigned h = (unsigned)(key >> 52) & (SET - 1u);
    while (set[h] && set[h] != key)
        h = (h + 1u) & (SET - 1u);
    if (set[h] || used >= SET / 2u)
        return;
    set[h] = key;
    used++;
    fprintf(stderr, "[aspect.program] %08X flip %llu: %u vertices %u tris x %g..%g on %ux%u"
            " pad %u at 0x%08X pitch %u, stage 0 %s 0x%08X fmt %X %ux%u pitch %u -> %s%s%s\n", hash,
            (unsigned long long)s_presents, count, ntri, lo_x, hi_x, rt->w, rt->h, rt->pad,
            rt->addr, rt->pitch,
            !t0->mode || t0->mode == 4 ? "none" : s_stage_rt[0] ? "rt" : "tex", t0->offset,
            t0->color, t0->width, t0->height, t0->pitch, names[place], lift ? " lift" : "",
            wide ? " wide" : "");
}

/* RECOMP_ASPECT_TRACE: each program and target size the first time
 * nv2a_aspect_place_tex drops a guest picture: a full-width 2D pass that
 * samples a padded target and a picture, placed as a post pass, not a
 * movie (Metal's aspect_log_post, same line). */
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

/* RECOMP_ASPECT_TRACE: each program, the first 4 times a clear quad of it
 * matches for nv2a_aspect_fill_map (nv2a_aspect_quad_fills on a padded
 * target, nv2a_aspect_fill_quad on an unpadded scaled one): its snapped
 * box, the target and whether the placement took the map (Metal's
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

/* RECOMP_ASPECT_TRACE: each program and w the first time a flat near
 * layer of it is clipped to the guest columns (Metal's aspect_log_flat,
 * same line). */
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

/* Whether a program batch (count vertices from lo) is a flat near layer
 * (nv2a_aspect_flat). Its inputs are gathered for the vertices the helper
 * samples only, and the first alone settles a world batch. */
static int aspect_flat(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                       const VsEntry *vs, const RenderTarget *rt, uint32_t lo, uint32_t count)
{
    /* nv2a_aspect_flat's sample (nv2a_aspect_flat_step), gathered here;
     * at most NV2A_ASPECT_FLAT_MAX vertices, which the helper then takes
     * at step 1, so both backends run the same vertices. */
    static float vf[NV2A_ASPECT_FLAT_MAX * NV2A_VS_MAX_INPUTS * 4];
    int slot[NV2A_VS_MAX_INPUTS];
    uint32_t step = nv2a_aspect_flat_step(count), j, n = 0;
    unsigned nf4 = 0, i;
    float w;

    if (!count)
        return 0;
    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
        if (vs->inputs & (1u << i))
            slot[nf4++] = (int)i;
    for (i = 0; i < nf4; i++)
        vtx_input(d, v, (unsigned)slot[i], lo, vf + (size_t)i * 4u);
    /* The first vertex alone rules out the world's batches. */
    if (!nv2a_aspect_flat((const uint32_t (*)[4])v->prog, v->start,
                          (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, 1, NULL))
        return 0;
    for (j = 0; j < count && n < NV2A_ASPECT_FLAT_MAX; j += step, n++)
        for (i = 0; i < nf4; i++)
            vtx_input(d, v, (unsigned)slot[i], lo + j, vf + ((size_t)n * nf4 + i) * 4u);
    if (!nv2a_aspect_flat((const uint32_t (*)[4])v->prog, v->start,
                          (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, n, &w))
        return 0;
    if (aspect_trace())
        aspect_log_flat(vs->hash, count, w, rt);
    return 1;
}

/* The pixels->NDC mapping at b2 and the scissor for one placement
 * (nv2a_aspect_map, nv2a_aspect_box; with pad 0 both are stock). cb is
 * the surface clip (nv2a_draw_box). fill_box, when not NULL, is the box of
 * an untextured clear quad (aspect_quad), mapped edge to edge
 * (nv2a_aspect_fill_map) as metal_on_draw does. */
static void set_vp(const struct nv2a_pb_vsh *v, const struct nv2a_pb_gpu *g,
                   const RenderTarget *rt, int place, int two_d, int lift,
                   const uint32_t cb[4], const float *fill_box,
                   const struct nv2a_view_xf *xf)
{
    static uint8_t vp_shadow[80];
    static int vp_ok;
    D3D11_MAPPED_SUBRESOURCE m;
    struct nv2a_vp_consts vc;
    D3D11_RECT sr;
    uint32_t hb[4];
    uint8_t vp[80];

    vp_map(v, g->format, rt, place, fill_box, &vc);
    if (xf) {
        /* Own view: the batch again, into the band (view_dup); the caller
         * sets its viewport and scissor. Drawn to be seen, never counted:
         * off the grid. */
        nv2a_view_fold(vc.c, xf);
        nv2a_vp_tie_fill(&vc, rt->hw, rt->hh);
    } else if (s_grid_gn) {
        if (!nv2a_occ_grid_fit(&vc, rt->hw, rt->hh, &s_grid_fit))
            s_grid_fit.n = 0;
    }
    vc.u[7] = s_ps_w ? 1u : 0u;   /* spec_ctl.w: the epilogue's W mode */
    memcpy(vp, vc.c, sizeof vc.c);
    memcpy(vp + sizeof vc.c, vc.u, sizeof vc.u);
    if (memo_on() && vp_ok && !memcmp(vp_shadow, vp, sizeof vp)) {
        /* unchanged */
    } else if (SUCCEEDED(ID3D11DeviceContext_Map(
            s_ctx, (ID3D11Resource *)s_cb_vp, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, vp, sizeof vp);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_vp, 0);
        memcpy(vp_shadow, vp, sizeof vp);
        vp_ok = 1;
    }
    if (xf)
        return;
    nv2a_aspect_box(cb, rt->w, rt->h, rt->pad, rt->n, place, two_d, lift, hb);
    sr.left = (LONG)hb[0];
    sr.top = (LONG)hb[1];
    sr.right = (LONG)hb[2];
    sr.bottom = (LONG)hb[3];
    if (!sc_on() || memcmp(&s_sc.sr, &sr, sizeof sr)) {
        ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sr);
        s_sc.sr = sr;
    }
}

/* ---- render.ao: the scene stage (nv2a_scene_ao.h) ------------------------- */

/* The trigger and fit are shared with Metal; here are the passes. Off
 * (stock), d3d11_on_draw and d3d11_flip test s_ao_on and do nothing else. */
static int s_ao_bad;          /* the passes failed to build: off for the run */
static ID3D11VertexShader *s_ao_vs;
static ID3D11PixelShader *s_ao_ps, *s_ao_comp_ps;
static ID3D11BlendState *s_ao_mul_bs, *s_ao_rep_bs;
static ID3D11Buffer *s_ao_cb;
/* Index 0 the R8 occlusion map; 1 and 2 the RG32F records (total
 * occlusion, depth) of this frame's last two passes on s_ao_rec_rt,
 * s_ao_i (0 or 1) the newest: a top-up reads one and writes the other. */
static ID3D11Texture2D *s_ao_tex[3];
static ID3D11RenderTargetView *s_ao_rtv[3];
static ID3D11ShaderResourceView *s_ao_srv[3];
static UINT s_ao_w, s_ao_h;
static unsigned s_ao_i;
static const void *s_ao_rec_rt;
/* The fallback's colours: 0 copied at the newest event
 * nv2a_ao_snap picked below the memo, of s_ao_snap_rt; 1 the same
 * target's at the flip. A fallback occludes where the two are close (nv2a_ao_fb_keep). */
static ID3D11Texture2D *s_ao_snap[2];
static ID3D11ShaderResourceView *s_ao_snap_srv[2];
static UINT s_ao_snap_w[2], s_ao_snap_h[2];
static const void *s_ao_snap_rt;
/* The colour the last pass on s_ao_rec_rt left: a top-up gives the full
 * map, not the ratio, where the colour moved since. */
static ID3D11Texture2D *s_ao_left;
static ID3D11ShaderResourceView *s_ao_left_srv;
static UINT s_ao_left_w, s_ao_left_h;
/* ao trace: one pair of timestamps in flight, read without waiting. */
static ID3D11Query *s_ao_q[3];
static int s_ao_q_busy;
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
        d3d11_host_mkdir(s_ao_dump.dir); /* an existing one is fine */
    }
    return 1;
}

/* The HLSL with one of its entry points named main (compile's entry). */
static int ao_compile(const char *entry, const char *target, ID3DBlob **code)
{
    static const char body[] = NV2A_AO_HLSL;
    char *src = (char *)malloc(sizeof body + 64);
    int ok;
    if (!src)
        return 0;
    snprintf(src, sizeof body + 64, "#define %s main\n%s", entry, body);
    ok = compile(entry, src, target, code);
    free(src);
    return ok;
}

static int ao_build(void)
{
    ID3DBlob *b = NULL;
    D3D11_BLEND_DESC bd;
    int ok = 1;
    if (s_ao_comp_ps)
        return 1;
    if (s_ao_bad)
        return 0;
    s_ao_bad = 1;
    if (ao_compile("ao_vs", "vs_5_0", &b)) {
        ok &= SUCCEEDED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                                        ID3D10Blob_GetBufferSize(b), NULL,
                                                        &s_ao_vs));
        ID3D10Blob_Release(b);
    } else
        ok = 0;
    if (ok && ao_compile("ao_fs", "ps_5_0", &b)) {
        ok &= SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                                       ID3D10Blob_GetBufferSize(b), NULL,
                                                       &s_ao_ps));
        ID3D10Blob_Release(b);
    } else
        ok = 0;
    if (ok && ao_compile("ao_comp_fs", "ps_5_0", &b)) {
        ok &= SUCCEEDED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(b),
                                                       ID3D10Blob_GetBufferSize(b), NULL,
                                                       &s_ao_comp_ps));
        ID3D10Blob_Release(b);
    } else
        ok = 0;
    /* ao_view: the map replaces the colour, alpha kept. */
    memset(&bd, 0, sizeof bd);
    /* Valid factors on every slot: with independent blend on, a zeroed
     * (invalid) slot may fail CreateBlendState on some drivers. */
    for (int i = 0; i < 8; i++) {
        bd.RenderTarget[i].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[i].DestBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    }
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED
        | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    /* Target 1 is the record, written as is. */
    bd.IndependentBlendEnable = TRUE;
    bd.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ok &= SUCCEEDED(ID3D11Device_CreateBlendState(s_dev, &bd, &s_ao_rep_bs));
    /* The occlusion multiplies the colour (dst * src); alpha is the
     * title's (a glow or a later pass may read it), so it is not written. */
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
    ok &= SUCCEEDED(ID3D11Device_CreateBlendState(s_dev, &bd, &s_ao_mul_bs));
    s_ao_cb = make_buffer(sizeof(struct nv2a_ao_consts), D3D11_BIND_CONSTANT_BUFFER);
    if (!ok || !s_ao_cb) {
        fprintf(stderr, LOGP "render.ao: the passes failed to build; off\n");
        return 0;
    }
    s_ao_bad = 0;
    return 1;
}

/* rt's depth buffer, if it has a readable one of its size. */
static DepthTarget *ao_depth(const RenderTarget *rt)
{
    int i;
    if (!rt->has_zeta)
        return NULL;
    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (d->tex && d->srv && d->zeta == rt->zeta && d->w == rt->w && d->h == rt->h
                && d->hw == rt->hw && d->hh == rt->hh)
            return d;
    }
    return NULL;
}

/* tex (rt's size: rt's colour or a copy of it) as DIR/ao-<flip>-<tag>.ppm. */
static void ao_dump_write(ID3D11Texture2D *tex, const RenderTarget *rt, const char *tag)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *st = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    char path[600];
    FILE *f;
    uint8_t *row;
    ID3D11Texture2D_GetDesc(tex, &td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st, (ID3D11Resource *)tex);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0,
                                          &m))) {
        snprintf(path, sizeof path, "%s/ao-%06llu-%s.ppm", s_ao_dump.dir,
                 (unsigned long long)s_presents, tag);
        f = fopen(path, "wb");
        row = (uint8_t *)malloc((size_t)rt->hw * 3u);
        if (f && row) {
            fprintf(f, "P6\n%u %u\n255\n", rt->hw, rt->hh);
            for (UINT y = 0; y < rt->hh; y++) {
                const uint8_t *s = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
                for (UINT x = 0; x < rt->hw; x++) {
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
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
}

static void ao_gpu_collect(void)
{
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    UINT64 t0, t1;
    if (!s_ao_q_busy)
        return;
    if (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ao_q[0], &dj, sizeof dj,
                                    D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK
            || ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ao_q[1], &t0,
                                           sizeof t0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK
            || ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_ao_q[2], &t1,
                                           sizeof t1, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return;
    s_ao_q_busy = 0;
    if (!dj.Disjoint && dj.Frequency && t1 > t0) {
        s_ao_gpu_ns += (uint64_t)((double)(t1 - t0) * 1e9 / (double)dj.Frequency);
        s_ao_gpu_n++;
    }
}

/* Copy rt's colour into *tex (made or remade at rt's size, with its view
 * *srv). 0 when no texture of its size could be made. */
static int ao_copy_to(RenderTarget *rt, ID3D11Texture2D **tex, ID3D11ShaderResourceView **srv,
                      UINT *w, UINT *h)
{
    if (!rt || !rt->tex)
        return 0;
    if (!*tex || *w != rt->hw || *h != rt->hh) {
        D3D11_TEXTURE2D_DESC td;
        if (*srv) ID3D11ShaderResourceView_Release(*srv);
        if (*tex) ID3D11Texture2D_Release(*tex);
        *srv = NULL;
        *tex = NULL;
        *w = *h = 0;
        ID3D11Texture2D_GetDesc(rt->tex, &td);
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, tex)))
            return 0;
        if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)*tex, NULL,
                                                         srv))) {
            ID3D11Texture2D_Release(*tex);
            *tex = NULL;
            return 0;
        }
        *w = rt->hw;
        *h = rt->hh;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)*tex, (ID3D11Resource *)rt->tex);
    return 1;
}

/* Copy rt's colour into s_ao_snap[i]. */
static int ao_copy(RenderTarget *rt, int i)
{
    return ao_copy_to(rt, &s_ao_snap[i], &s_ao_snap_srv[i], &s_ao_snap_w[i], &s_ao_snap_h[i]);
}

/* Occlude rt's colour now, from its depth buffer. The draw that follows
 * rebinds everything (s_state_gen). */
static void ao_apply(RenderTarget *rt)
{
    const struct nv2a_ao_cfg *c = &s_ao_cfg;
    DepthTarget *dt = rt ? ao_depth(rt) : NULL;
    struct nv2a_ao_consts k;
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *srv[5], *none[5] = {NULL, NULL, NULL, NULL, NULL};
    ID3D11RenderTargetView *rtv[2];
    int dump, timed = ao_trace() && !s_ao_q_busy, top = s_ao.fired > 1, fb = s_ao.fallback;
    int flat;
    unsigned cur;
    char tag[16];

    if (!dt || !ao_build())
        return;
    /* A fallback needs this target's copy from the event before, at its
     * size; without one it is declined (a full pass would occlude the HUD). */
    if (fb && (s_ao_snap_rt != rt || !s_ao_snap[0] || s_ao_snap_w[0] != rt->hw
               || s_ao_snap_h[0] != rt->hh))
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
    if (top && (s_ao_w != rt->hw || s_ao_h != rt->hh
                || (!c->view && !flat && (!s_ao_left || s_ao_left_w != rt->hw
                                          || s_ao_left_h != rt->hh)))) {
        s_ao_skips++;
        return;
    }
    if (!s_ao_tex[2] || s_ao_w != rt->hw || s_ao_h != rt->hh) {
        D3D11_TEXTURE2D_DESC td;
        int i, bad = 0;
        for (i = 0; i < 3; i++) {
            if (s_ao_srv[i]) ID3D11ShaderResourceView_Release(s_ao_srv[i]);
            if (s_ao_rtv[i]) ID3D11RenderTargetView_Release(s_ao_rtv[i]);
            if (s_ao_tex[i]) ID3D11Texture2D_Release(s_ao_tex[i]);
            s_ao_srv[i] = NULL;
            s_ao_rtv[i] = NULL;
            s_ao_tex[i] = NULL;
        }
        s_ao_rec_rt = NULL;
        s_ao_w = s_ao_h = 0;
        memset(&td, 0, sizeof td);
        td.Width = rt->hw;
        td.Height = rt->hh;
        td.MipLevels = td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (i = 0; i < 3 && !bad; i++) {
            td.Format = i ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R8_UNORM;
            bad = FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_ao_tex[i]))
                  || FAILED(ID3D11Device_CreateRenderTargetView(
                          s_dev, (ID3D11Resource *)s_ao_tex[i], NULL, &s_ao_rtv[i]))
                  || FAILED(ID3D11Device_CreateShaderResourceView(
                          s_dev, (ID3D11Resource *)s_ao_tex[i], NULL, &s_ao_srv[i]));
        }
        if (bad)
            return;             /* s_ao_w 0: rebuilt on the next pass */
        s_ao_w = rt->hw;
        s_ao_h = rt->hh;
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
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_ao_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;
    memcpy(m.pData, &k, sizeof k);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ao_cb, 0);
    dump = ao_dump_due();
    /* A top-up's pair beside the first pass's: pre2, post2, ...; a
     * fallback's prefb, postfb. */
    if (dump) {
        snprintf(tag, sizeof tag, fb ? "prefb" : top ? "pre%u" : "pre", s_ao.fired);
        ao_dump_write(rt->tex, rt, tag);
        if (fb)
            ao_dump_write(s_ao_snap[0], rt, "snapfb");
    }
    if (timed) {
        if (!s_ao_q[0]) {
            D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            ID3D11Device_CreateQuery(s_dev, &qd, &s_ao_q[0]);
            qd.Query = D3D11_QUERY_TIMESTAMP;
            ID3D11Device_CreateQuery(s_dev, &qd, &s_ao_q[1]);
            ID3D11Device_CreateQuery(s_dev, &qd, &s_ao_q[2]);
        }
        timed = s_ao_q[0] && s_ao_q[1] && s_ao_q[2];
        if (timed) {
            ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_ao_q[0]);
            ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ao_q[1]);
        }
    }
    vp.TopLeftX = vp.TopLeftY = 0;
    vp.Width = (float)rt->hw;
    vp.Height = (float)rt->hh;
    vp.MinDepth = 0;
    vp.MaxDepth = 1;
    /* Pass 1 into the R8 map. The depth buffer is unbound first: a view
     * bound for writing cannot also be read. */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_ao_rtv[0], NULL);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0][0]);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_ao_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ao_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_ao_cb);
    srv[0] = dt->srv;
    srv[1] = srv[2] = srv[3] = srv[4] = NULL;
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 5, srv);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    /* Pass 2 over the colour, and the record. */
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 5, none);
    rtv[0] = rt->rtv;
    rtv[1] = s_ao_rtv[1 + cur];
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 2, rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, c->view ? s_ao_rep_bs : s_ao_mul_bs, NULL,
                                        0xFFFFFFFF);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ao_comp_ps, NULL, 0);
    srv[1] = s_ao_srv[0];
    /* The previous record; the first pass reads none (the one it writes
     * cannot also be bound for reading). */
    srv[2] = top ? s_ao_srv[1 + s_ao_i] : NULL;
    /* The fallback's two colours, or a top-up's; a first pass reads
     * neither. */
    srv[3] = fb ? s_ao_snap_srv[0] : top && !flat && !c->view ? s_ao_left_srv : NULL;
    srv[4] = fb || (top && !flat && !c->view) ? s_ao_snap_srv[1] : NULL;
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 5, srv);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 5, none);
    rtv[1] = NULL;      /* the record is read by the next top-up */
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 2, rtv, NULL);
    s_ao_i = cur;
    s_ao_rec_rt = rt;
    /* What this pass left, for the next top-up's compare (one without it
     * is skipped above, as one whose record no longer fits). */
    if (!fb && !c->view)
        ao_copy_to(rt, &s_ao_left, &s_ao_left_srv, &s_ao_left_w, &s_ao_left_h);
    else if (c->view)
        s_ao_left_w = 0;        /* stale once ao_view goes off: the next copy remakes it */
    if (timed) {
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ao_q[2]);
        ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_ao_q[0]);
        s_ao_q_busy = 1;
    }
    s_state_gen++;              /* the next draw rebinds everything */
    s_ao_runs++;
    if (dump) {
        snprintf(tag, sizeof tag, fb ? "postfb" : top ? "post%u" : "post", s_ao.fired);
        ao_dump_write(rt->tex, rt, tag);
    }
}

static struct nv2a_occ s_occ;           /* see "Visibility tests" below */

/* A pass the trigger fired; one ao_apply declines (no readable depth of
 * the target's size, a record that no longer fits) goes back to the
 * trigger, which then does not count it as run. */
static void ao_run(const void *fire)
{
    uint64_t r = s_ao_runs;
    /* The passes fire mid-frame, before the draw that stops writing depth:
     * often a visibility test's own proxy draw (BLiNX 1's lamp flares), its
     * query open. Their fullscreen triangles would count into it, so a lamp
     * behind a wall reads in full view. Metal's passes run in
     * their own encoders, which count nothing. */
    nv2a_occ_pause(&s_occ);
    ao_apply((RenderTarget *)(uintptr_t)fire);
    nv2a_occ_resume(&s_occ);
    if (s_ao_runs == r)
        nv2a_ao_dropped(&s_ao);
}

/* Whether an enabled stage samples a live render target (nv2a_ao_layer_draw's
 * reads_rt): rt_texture's match without its copies and drops, as the step
 * runs before the stages bind. The same scan on Metal. */
static int ao_reads_rt(void)
{
    build_stages();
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
    if (cand) {
        build_stages();
        for (int k = 0; k < 4 && !smp; k++) {
            const Stage *t = &s_stage[k];
            smp = t->mode && t->mode != 4 && t->offset
                  && !((cand->addr ^ t->offset) & 0x07FFFFFFu);
        }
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
static void ao_sample(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                      unsigned inputs, uint32_t lo, uint32_t count, uint32_t fmt, int wmode)
{
    float in[NV2A_VSH_INPUTS][4];
    Nv2aVshOut out;
    const uint32_t (*prog)[4];
    uint32_t start;
    unsigned i;
    int s = nv2a_ao_sample_slot(&s_ao, wmode);
    uint32_t j;
    if (s < 0 || !count)
        return;
    j = (uint32_t)(((uint64_t)s_ao.seen * 2654435761u) % count);
    memset(in, 0, sizeof in);
    for (i = 0; i < NV2A_VSH_INPUTS && i < NV2A_VS_MAX_INPUTS; i++)
        if (inputs & (1u << i))
            vtx_input(d, v, i, lo + j, in[i]);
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
        if (ao_trace()) {
            ao_gpu_collect();
            if (s_presents % 300 == 0) {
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
        }
    } else if (s_ao_on) {
        nv2a_ao_reset(&s_ao);
        if (shown)
            nv2a_ao_frame_end(&s_ao, shown->w, shown->h);
    }
}

/* Own view (nv2a_view.h): a batch of the local view drawn again into the
 * band below the frame, remapped to fill it (nv2a_view_xf_scene), or moved,
 * for a HUD element (nv2a_view_xf_2d). Everything else stays as bound. A
 * program batch is 2D by nv2a_view_scan, its first vertex alone first, as a
 * 3D one fails there. */
static void view_dup(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                     const struct nv2a_pb_gpu *g, const VsEntry *vs, RenderTarget *rt,
                     const uint32_t cb[4], const uint32_t view_box[4], uint32_t lo,
                     uint32_t count, uint32_t nidx, int place, int lift,
                     const float *fill_box)
{
    static float *vf;
    static size_t vf_cap;
    struct nv2a_view_xf xf;
    int slot[NV2A_VS_MAX_INPUTS];
    unsigned nf4 = 0, i;
    uint32_t k, n, hb[4];
    float box[4];
    int is_2d = 0;
    D3D11_VIEWPORT vp;
    D3D11_RECT sr;

    if (d->program) {
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (vs->inputs & (1u << i))
                slot[nf4++] = (int)i;
    } else {
        slot[nf4++] = 0;
    }
    if ((size_t)count * nf4 * 4u > vf_cap) {
        float *grown = (float *)realloc(vf, (size_t)count * nf4 * 16u);
        if (!grown)
            return;
        vf = grown;
        vf_cap = (size_t)count * nf4 * 4u;
    }
    /* n = 1 then, still 2D, the rest of the batch. */
    for (n = 1; count && n <= count; n = n == 1 && count > 1 ? count : count + 1) {
        for (k = n == 1 ? 0 : 1; k < n; k++)
            for (i = 0; i < nf4; i++)
                vtx_input(d, v, (unsigned)slot[i], lo + k, vf + ((size_t)k * nf4 + i) * 4u);
        is_2d = d->program
                ? nv2a_view_scan((const uint32_t (*)[4])v->prog, v->start,
                                 (float (*)[4])(uintptr_t)v->c, vf, nf4, slot, n,
                                 v->depth_enable, box) == 1
                : nv2a_view_pass_box(vf, nf4 * 4u, n, box);
        if (!is_2d)
            break;
    }
    if (is_2d)
        nv2a_view_xf_2d(view_box, rt->w, rt->h, rt->pad, box, &xf);
    else
        nv2a_view_xf_scene(view_box, rt->w, rt->h, &xf);
    if (!nv2a_view_box(&xf, cb, rt->w, rt->h, rt->pad, rt->n, hb))
        return;
    set_vp(v, g, rt, place, is_2d, lift, cb, fill_box, &xf);
    if (s_cb_ps_ok && (s_cb_ps_shadow.occ_sh[0] != 0.0f || s_cb_ps_shadow.occ_sh[1] != 0.0f)) {
        /* The band's copy is not moved (set_vp's fold, no fit): nor its
         * snap. The shadow then names these bytes, so the next batch's
         * constants go up again. */
        D3D11_MAPPED_SUBRESOURCE m;
        PsConsts bpc = s_cb_ps_shadow;
        bpc.occ_sh[0] = bpc.occ_sh[1] = 0.0f;
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_cb_ps, 0,
                                              D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &bpc, sizeof bpc);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_ps, 0);
            s_cb_ps_shadow = bpc;
        }
    }
    vp.TopLeftX = 0;
    vp.TopLeftY = (float)rt->hh;
    vp.Width = (float)rt->hw;
    vp.Height = (float)rt->hh;
    vp.MinDepth = 0;
    vp.MaxDepth = 1;
    sr.left = (LONG)hb[0];
    sr.top = (LONG)(hb[1] + rt->hh);
    sr.right = (LONG)hb[2];
    sr.bottom = (LONG)(hb[3] + rt->hh);
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sr);
    ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_ib_first, 0);
    /* The next draw sets its own: the shadows name the band's. */
    s_sc.vp = vp;
    s_sc.sr = sr;
    rt->view_drawn = 1;
    s_view_dups++;
}

static void d3d11_on_draw(const struct nv2a_pb_draw *d)
{
    /* As Metal's: at most three list entries per index, grown to the
     * largest batch so far rather than sized to NV_MAX_INDICES. */
    static uint32_t *idx;
    static uint32_t idx_cap;
    static float (*hxy)[2];        /* hor+: a 2D batch's vertex x, y (full width) */
    static uint32_t hxy_cap;
    static float *hvf;             /* hor+: a program batch's inputs, for the scan */
    static size_t hvf_cap;
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    struct aspect_batch hp = {0, 0, NV2A_PLACE_CENTRE, 0, NULL};
    int have_x = 0, tris = 0, flat = 0, lift = 0, wide = 0, scan;
    int view = 0;                  /* own view: drawn again into the band (view_dup) */
    uint32_t view_box[4];
    float lo_x = 0, hi_x = 0;      /* hor+: a 2D batch's x range, surface pixels */
    D3D11_PRIMITIVE_TOPOLOGY topo;
    ID3D11Buffer *vbs[NV2A_VS_MAX_INPUTS];
    UINT strides[NV2A_VS_MAX_INPUTS], offs[NV2A_VS_MAX_INPUTS];
    RenderTarget *rt;
    VsEntry *vs;
    ID3D11RasterizerState *rs;
    ID3D11Buffer *ib;
    int cull_all, w_on;
    unsigned grid;                 /* occ_grid: n for a test's draw on the grid, else 0 */
    int split = 0;                 /* that draw writes stencil: drawn again, uncounted */
    ID3D11PixelShader *sps = NULL;          /* its stock shader, for that draw */
    ID3D11DepthStencilState *sdss = NULL;   /* and its stencil writes */
    uint8_t fmts[16];
    uint32_t lo = 0xFFFF, hi = 0, count, nidx, i, k;
    UINT at_ib;
    void *p;
    uint64_t ct = nv2a_pb_cost_start();   /* RECOMP_TRACE=pb_cost */

    if (!init())
        return;
    /* A mod's batch filter (nv2a_backend_common.h); Metal asks it at the
     * same point. Nothing without the enhancements layer. */
    if (nv2a_batch_skip(d, g, v))
        return;
    rt = surface();
    vs = vertex_shader(d->program);
    if (!rt || !vs || !d->idx_count) {
        s_draws_skipped++;
        skip_note(!rt ? "no render target" : !vs ? "no vertex shader" : "no indices", d);
        return;
    }
    s_draw_n = rt->n;
    s_grid_gn = occ_grid_on() ? nv2a_occ_grid_scale(rt->w, rt->h, rt->pad, rt->hw, rt->hh,
                                                    nv2a_host_draw_scale(rt->n))
                              : 0;
    s_grid_fit.n = 0;
    grid = s_grid_gn && s_occ.ops && nv2a_occ_grid_batch(s_occ.open, g->color_keep, v)
           ? s_grid_gn : 0;
    split = grid && nv2a_stencil_writes(v, g->format);
    if (split && !nv2a_occ_can_pause(&s_occ))
        grid = split = 0;
    s_grid_alo = nv2a_occ_grid_alpha_lo(s_grid_gn, v);
    /* A grid count is in guest pixels already: no division. */
    if (s_occ.ops)
        nv2a_occ_target_scale(&s_occ, grid ? 1u : rt->n);
    /* render.ao: before this batch binds anything (a pass rebinds it all),
     * and before the cull and empty-list drops, at the point Metal steps
     * it. A batch that writes nothing (a visibility test's bounding box) is
     * no step, as Metal drops it first: the two backends count the same
     * events for one frame. A translucent layer's depth write
     * is none to it (nv2a_ao_layer_draw). */
    if (s_ao_on && !is_zonly(rt)
            && (g->color_keep != 0xFFFFFFFFu || (v->depth_enable && v->depth_mask)
                || (v->stencil_enable && ((g->format >> 4) & 0xF) == 2)))
        ao_on_draw(rt, rt->has_zeta || v->depth_enable,
                   v->depth_enable && v->depth_mask
                       && !nv2a_ao_layer_draw((int)g->blend_enable, g->blend_equation,
                                              g->blend_sfactor, g->blend_dfactor,
                                              v->atest_enable, v->atest_func, v->atest_ref,
                                              ao_reads_rt()),
                   g->color_keep != 0xFFFFFFFFu,
                   nv2a_ao_flat_draw(v->depth_enable, v->depth_func, (int)g->blend_enable,
                                     g->blend_sfactor, g->blend_dfactor));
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
    nidx = convert_indices(d, lo, idx, &topo);
    w_on = nv2a_w_depth_on(v, d->program != 0, v->rc_set && (v->rc_ctl & 0xFF));
    /* For cull_all; the state drawn with is chosen once the pixel shader
     * is known (setup_pixel's s_ps_w). */
    rasterizer_state(d, w_on, &cull_all);
    if (!nidx) {
        s_draws_skipped++;
        skip_note("no indices after conversion", d);
        return;
    }
    if (cull_all && (topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
                     || topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP)) {
        s_draws_culled++;
        return;
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_SETUP);

    /* render.ao's depth samples (the trigger stepped above). */
    if (s_ao_on) {
        if (d->program && v->depth_enable && v->depth_mask)
            ao_sample(d, v, vs->inputs, lo, count, g->format, w_on);
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_AO);

    /* Streams: each one the shader reads. One in a format the input
     * assembler reads natively is copied as it is: vertices lo..hi of its
     * buffer in one block, shared by every stream interleaved in it (same
     * stride, within one stride of each other), bound at their own offsets.
     * The rest go as float4 per vertex, or one float4 at stride 0: a
     * stride-0 array's one element (every vertex reads it, as fetch_attr
     * does), or the current SET_VERTEX_DATA value if disabled. */
    memset(vbs, 0, sizeof vbs);
    memset(strides, 0, sizeof strides);
    memset(offs, 0, sizeof offs);
    memset(fmts, 0, sizeof fmts);
    {   /* The most the streams and indices below can take, so one map holds
         * the whole batch (nv2a_vb_ring.h). A native block is at most
         * count * stride + 15 bytes (its streams sit within one stride of
         * each other, each at most 16 bytes), a float4 stream count * 16,
         * a stride-0 one 16, and each piece pads up to 15 to align. */
        uint64_t bound = 0;
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++) {
            const VertexAttr *a = &d->attr[i];
            if (!(vs->inputs & (1u << i)))
                continue;
            bound += (a->size && a->stride)
                   ? (uint64_t)count * (a->stride > 16 ? a->stride : 16) + 48 : 32;
        }
        bound += (uint64_t)nidx * 4u + 16u;   /* and the indices */
        if (!vb_begin(bound <= NV2A_VB_RING_MAX ? (UINT)bound : 0)) {
            s_draws_skipped++;
            skip_note("vertex buffer full", d);
            return;
        }
    }
    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++) {
        const VertexAttr *a = &d->attr[i];
        int on = a->size && a->stride;
        UINT bytes = on ? count * 16u : 16u, esz, at;
        float *f;

        if (!(vs->inputs & (1u << i)) || fmts[i])
            continue;
        if (on && (d->inline_data || a->offset) && !(a->stride & 3)
                && native_format(a, &esz)) {
            uint32_t lo_off = a->offset, hi_end = a->offset + esz, group = 0, j;
            const uint8_t *base = d->inline_data
                ? (const uint8_t *)d->inline_buf
                : d->vtx_mem ? d->vtx_mem : (const uint8_t *)xbox_GetMemoryOffset();
            for (j = i; j < NV2A_VS_MAX_INPUTS; j++) {
                const VertexAttr *b = &d->attr[j];
                UINT bsz;
                if (!(vs->inputs & (1u << j)) || fmts[j] || !b->size
                        || b->stride != a->stride || !native_format(b, &bsz)
                        || (!d->inline_data && !b->offset)
                        || (b->offset > a->offset ? b->offset - a->offset
                                                  : a->offset - b->offset) >= a->stride)
                    continue;
                group |= 1u << j;
                if (b->offset < lo_off) lo_off = b->offset;
                if (b->offset + bsz > hi_end) hi_end = b->offset + bsz;
            }
            bytes = (count - 1u) * a->stride + (hi_end - lo_off);
            if (!d->inline_data
                    || (size_t)lo_off + (size_t)lo * a->stride + bytes <= d->inline_bytes) {
                uint8_t *dst = (uint8_t *)vb_alloc(bytes, &at);
                if (!dst) {   /* past the bound: never, but not outside the map */
                    vb_end();
                    s_draws_skipped++;
                    skip_note("vertex buffer full", d);
                    return;
                }
                memcpy(dst, base + lo_off + (size_t)lo * a->stride, bytes);
                for (j = i; j < NV2A_VS_MAX_INPUTS; j++) {
                    if (!(group & (1u << j)))
                        continue;
                    fmts[j] = (uint8_t)native_format(&d->attr[j], &esz);
                    offs[j] = at + (d->attr[j].offset - lo_off);
                    strides[j] = a->stride;
                    vbs[j] = s_vb;
                }
                s_vb_native += bytes;
                continue;
            }
            bytes = count * 16u;
        }
        fmts[i] = (uint8_t)DXGI_FORMAT_R32G32B32A32_FLOAT;
        f = (float *)vb_alloc(bytes, &at);
        if (!f) {
            vb_end();
            s_draws_skipped++;
            skip_note("vertex buffer full", d);
            return;
        }
        offs[i] = at;
        if (on) {
            for (k = 0; k < count; k++) {
                if (!fetch(d, a, lo + k, f + 4 * k))
                    memcpy(f + 4 * k, v->inl[i], 16);
            }
            strides[i] = 16;
        } else {
            if (!a->size || !fetch(d, a, 0, f))
                memcpy(f, v->inl[i], 16);
            strides[i] = 0;
        }
        s_vb_expanded += bytes;
        vbs[i] = s_vb;
    }
    /* The indices: the end of the batch's map (vb_alloc keeps them
     * 16-aligned, so they start at a whole index). */
    p = vb_alloc(nidx * 4u, &at_ib);
    if (p)
        memcpy(p, idx, nidx * 4u);
    vb_end();
    nv2a_pb_cost_mark(&ct, NV2A_COST_STREAMS);
    if (!p) {
        s_draws_skipped++;
        skip_note("vertex buffer full", d);
        return;
    }
    ib = s_vb;
    s_ib_first = at_ib / 4u;
    nv2a_pb_cost_mark(&ct, NV2A_COST_IB);

    /* Hor+: which batches are 2D, and their x range (nv2a_aspect_place
     * decides from it), as metal_on_draw does. A pass-through batch is 2D,
     * its positions in surface pixels; a program batch is 2D when its own
     * output is orthographic (nv2a_aspect_scan). Its inputs are gathered
     * as float4 only when the gate is due to run it. With render.snap_2d
     * above render scale 1 the 2D test runs without hor+ too: a 2D batch's
     * stages sample at their 1x points (nv2a_snap_flat2d). */
    scan = rt->pad || nv2a_snap_2d_on(rt->n);
    tris = rt->pad && topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    if (tris && count > hxy_cap) {
        float (*grown)[2] = (float (*)[2])realloc(hxy, (size_t)count * sizeof *hxy);
        if (grown) {
            hxy = grown;
            hxy_cap = count;
        } else {
            tris = 0;
        }
    }
    if (rt->pad && !d->program && (vs->inputs & 1u)) {
        for (k = 0; k < count; k++) {
            float o[4];
            vtx_input(d, v, 0, lo + k, o);
            if (!k || o[0] < lo_x) lo_x = o[0];
            if (!k || o[0] > hi_x) hi_x = o[0];
            if (tris) {
                hxy[k][0] = o[0];
                hxy[k][1] = o[1];
            }
        }
        hp.two_d = have_x = 1;
    } else if (!rt->pad && scan && !d->program) {
        hp.two_d = 1;
    } else if (scan && d->program && nv2a_aspect_due(&vs->hp)
               && !nv2a_aspect_volume(v->depth_enable, v->depth_mask, v->depth_func,
                                      (int)g->blend_enable, g->blend_dfactor, g->color_keep)) {
        int slot[NV2A_VS_MAX_INPUTS];
        unsigned nf4 = 0;
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (vs->inputs & (1u << i))
                slot[nf4++] = (int)i;
        if ((size_t)count * nf4 * 4u > hvf_cap) {
            float *grown = (float *)realloc(hvf, (size_t)count * nf4 * 16u);
            if (grown) {
                hvf = grown;
                hvf_cap = (size_t)count * nf4 * 4u;
            }
        }
        if ((size_t)count * nf4 * 4u <= hvf_cap) {
            for (k = 0; k < count; k++)
                for (i = 0; i < nf4; i++)
                    vtx_input(d, v, (unsigned)slot[i], lo + k, hvf + ((size_t)k * nf4 + i) * 4u);
            hp.two_d = have_x = nv2a_aspect_scan(&vs->hp, (const uint32_t (*)[4])v->prog,
                                                 v->start, (float (*)[4])(uintptr_t)v->c,
                                                 hvf, nf4, slot, count, NULL,
                                                 &lo_x, &hi_x);
            hp.vary_z = have_x && vs->hp.vary_z;
            /* Full-width bounds: every vertex, for the per-triangle test
             * (a 2D program is scanned every batch, so the gate passes). */
            if (have_x && tris && nv2a_aspect_full_width(lo_x, hi_x, rt->w))
                nv2a_aspect_scan(&vs->hp, (const uint32_t (*)[4])v->prog, v->start,
                                 (float (*)[4])(uintptr_t)v->c, hvf, nf4, slot, count, hxy,
                                 &lo_x, &hi_x);
        }
    } else if (scan && d->program) {
        /* not due: count the batch so the gate's cadence holds */
        nv2a_aspect_scan(&vs->hp, NULL, 0, NULL, NULL, 0, NULL, 0, NULL, &lo_x, &hi_x);
    }
    hp.draw = d;
    hp.vs = vs;
    hp.draw_lo = lo;
    hp.draw_count = count;
    if (have_x)
        hp.full_w = nv2a_aspect_full(lo_x, hi_x, tris ? (const float (*)[2])hxy : NULL,
                                     tris ? idx : NULL, nidx / 3u, rt->w, rt->h, &wide);
    else if ((rt->pad || nv2a_aspect_fill_scaled(rt->pad, rt->w, rt->h, rt->hw, rt->hh))
             && d->program && topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
             && count <= NV2A_ASPECT_QUAD_MAX) {
        hp.d = d;
        hp.vs = vs;
        hp.idx = idx;
        hp.lo = lo;
        hp.count = count;
        hp.nidx = nidx;
    }

    nv2a_pb_cost_mark(&ct, NV2A_COST_ASPECT);

    /* Constants: the program's c[192] at b1. The pixels->NDC mapping at b2
     * waits for the placement (setup_pixel, below). */
    {
        static uint8_t consts_shadow[sizeof v->c];
        static int consts_ok;
        static uint32_t consts_gen;
        uint32_t gen = nv2a_pb_vsh_consts_gen();
        D3D11_MAPPED_SUBRESOURCE m;
        /* Most batches find c[] untouched since the last upload (BLiNX 2's
         * 1-2 writes it before one batch in fifteen of its ~10k a frame),
         * and the 3 KB compare that finds that out was ~2 ms a frame under
         * Proton, whose memcmp goes 8 bytes at a time. No write since the
         * upload: nothing to compare. */
        if (!d->program || (memo_on() && consts_ok && consts_gen == gen)) {
            /* the buffer already holds these bytes */
        } else if (memo_on() && consts_ok
                   && !memcmp(consts_shadow, v->c, sizeof v->c)) {
            consts_gen = gen;
        } else if (SUCCEEDED(ID3D11DeviceContext_Map(
                s_ctx, (ID3D11Resource *)s_cb_consts, 0,
                D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, v->c, sizeof v->c);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_cb_consts, 0);
            memcpy(consts_shadow, v->c, sizeof v->c);
            consts_ok = 1;
            consts_gen = gen;
        }
    }
    nv2a_pb_cost_mark(&ct, NV2A_COST_CONSTS);

    {
        D3D11_VIEWPORT vp;
        ID3D11Buffer *cbs[3];
        uint32_t cb[4];
        vp.TopLeftX = 0;
        vp.TopLeftY = 0;
        vp.Width = (float)rt->hw;
        vp.Height = (float)rt->hh;
        vp.MinDepth = 0;
        vp.MaxDepth = 1;
        /* The surface clip, as the hardware scissors (nv2a_draw_box). */
        if (!nv2a_draw_box(g, rt->w, rt->h, cb)) {
            s_draws_skipped++;
            skip_note("empty clip box", d);
            return;
        }
        cbs[0] = NULL;
        cbs[1] = s_cb_consts;
        cbs[2] = s_cb_vp;
        ID3D11DepthStencilView *dsv = NULL;
        ID3D11DepthStencilState *dss = s_ds_off;
        /* Stencil only on a Z24S8 zeta surface, as on the CPU. */
        int use_s = v->stencil_enable && ((g->format >> 4) & 0xF) == 2;
        if (v->depth_enable || use_s) {
            DepthTarget *dt = depth_target(rt->w, rt->h);
            if (dt) {
                dsv = dt->dsv;
                dss = depth_state(v->depth_enable, use_s);
                if (split) {
                    /* occ_grid's counted draw writes no stencil */
                    sdss = dss;
                    s_dss_no_swrite = 1;
                    dss = depth_state(v->depth_enable, use_s);
                    s_dss_no_swrite = 0;
                }
                s_draws_z++;
                rt->zeta = dt->zeta;
                rt->has_zeta = 1;
            }
        }
        {
            /* BLiNX 2's 1-2 rebinds the same target and depth state for
             * nearly all of its ~10k batches a frame: ~2 ms a frame of
             * DXVK under Proton on the Deck. */
            UINT sref = use_s ? v->stencil_ref & 0xFFu : 0;
            int sc = sc_on();
            if (!sc || s_sc.rtv != rt->rtv || s_sc.dsv != dsv) {
                ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rt->rtv, dsv);
                s_sc.rtv = rt->rtv;
                s_sc.dsv = dsv;
            }
            if (!sc || s_sc.dss != dss || s_sc.sref != sref) {
                ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, dss, sref);
                s_sc.dss = dss;
                s_sc.sref = sref;
            }
        }
        {
            ID3D11BlendState *bs = blend_state(is_zonly(rt));
            ID3D11InputLayout *il = input_layout(vs, fmts);
            int sc = sc_on();
            float bf[4];
            s_draws_bconst += (uint64_t)blend_color(bf);
            if (!sc || s_sc.bs != bs || memcmp(s_sc.bf, bf, sizeof bf)) {
                ID3D11DeviceContext_OMSetBlendState(s_ctx, bs, bf, 0xFFFFFFFF);
                s_sc.bs = bs;
                memcpy(s_sc.bf, bf, sizeof bf);
            }
            if (!sc || memcmp(&s_sc.vp, &vp, sizeof vp)) {
                ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
                s_sc.vp = vp;
            }
            if (!sc || s_sc.il != il) {
                ID3D11DeviceContext_IASetInputLayout(s_ctx, il);
                s_sc.il = il;
            }
            ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, NV2A_VS_MAX_INPUTS,
                                                   vbs, strides, offs);
            /* Bound at offset 0, each draw starting at its first index: one
             * bind serves every batch until the other ring's turn or something
             * else binds an index buffer (and resets s_sc_init). */
            if (!sc || s_sc.ib != ib) {
                ID3D11DeviceContext_IASetIndexBuffer(s_ctx, ib, DXGI_FORMAT_R32_UINT, 0);
                s_sc.ib = ib;
            }
            if (!sc || s_sc.topo != topo) {
                ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, topo);
                s_sc.topo = topo;
            }
            if (!sc || s_sc.vs != vs->vs) {
                ID3D11DeviceContext_VSSetShader(s_ctx, vs->vs, NULL, 0);
                s_sc.vs = vs->vs;
            }
            if (!sc || memcmp(s_sc.vs_cb, cbs, sizeof cbs)) {
                ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 3, cbs);
                memcpy(s_sc.vs_cb, cbs, sizeof cbs);
            }
        }
        s_cur = rt;
        nv2a_pb_cost_mark(&ct, NV2A_COST_BIND);
        {
            static int skip_post = -1;
            ID3D11PixelShader *ps;
            if (skip_post < 0)
                skip_post = recomp_env(RENV_D3D11_DEBUG_PS_SKIP_POST) != NULL;
            s_dbg_post = skip_post && !v->depth_enable && d->idx_count <= 8;
            ps = setup_pixel(&hp, d, w_on, &ct);
            sps = ps;
            if (s_stage_fail) {
                s_draws_skipped++;
                return;
            }
            nv2a_pb_cost_mark(&ct, NV2A_COST_PX_SHADER);
            /* setup_pixel may have compiled (and evicted) a shader */
            if (!sc_on() || s_sc.ps != ps) {
                ID3D11DeviceContext_PSSetShader(s_ctx, ps, NULL, 0);
                s_sc.ps = ps;
            }
            rs = rasterizer_state(d, s_ps_w, &cull_all);
            if (!sc_on() || s_sc.rs != rs) {
                ID3D11DeviceContext_RSSetState(s_ctx, rs);
                s_sc.rs = rs;
            }
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_PIXEL);
        if (hp.place != NV2A_PLACE_CENTRE)
            s_draws_stretch++;
        if (hp.two_d && !have_x) {
            lo_x = hp.lo_x;     /* a screen quad (aspect_quad) */
            hi_x = hp.hi_x;
        }
        /* A flat near layer drawn without depth keeps its place but is
         * clipped to the guest columns like the 2D (nv2a_aspect_flat), as
         * in metal_on_draw. */
        flat = rt->pad && d->program && !hp.two_d && !v->depth_enable
               && aspect_flat(d, v, vs, rt, lo, count);
        /* A HUD mod clipped its elements in guest memory: lift the 4:3
         * clip of the 2D it moved (nv2a_aspect_hud_lift). */
        lift = rt->pad && nv2a_aspect_hud_lift(rt->w, rt->h, hp.two_d, flat, hp.full_w,
                                               have_x ? lo_x : 0.0f,
                                               have_x ? hi_x : (float)rt->w);
        if (hp.two_d && rt->pad && aspect_trace())
            aspect_log(vs->hash, count, nidx / 3u, lo_x, hi_x, rt, hp.place, lift, wide);
        if (hp.post_tex && aspect_trace())
            aspect_log_post(vs->hash, rt, hp.place);
        if (hp.fill && aspect_trace())
            aspect_log_fill(vs->hash, count, hp.fill_box, rt, hp.place);
        set_vp(v, g, rt, hp.place, hp.two_d || flat, lift, cb, hp.fill ? hp.fill_box : NULL,
               NULL);
        if (grid) {
            /* The test's draw on guest centres, unless set_vp placed it off
             * the grid (a stretch) or the shader did not build: then counted
             * whole, as before. */
            ID3D11PixelShader *gps = s_grid_fit.n ? occ_grid_ps(&s_grid_fit) : NULL;
            if (gps) {
                if (!sc_on() || s_sc.ps != gps) {
                    ID3D11DeviceContext_PSSetShader(s_ctx, gps, NULL, 0);
                    s_sc.ps = gps;
                }
            } else {
                grid = 0;
                nv2a_occ_target_scale(&s_occ, rt->n);
                if (split && sdss) {
                    /* counted whole: its stencil writes back on */
                    UINT sref = use_s ? v->stencil_ref & 0xFFu : 0;
                    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, sdss, sref);
                    s_sc.dss = sdss;
                    s_sc.sref = sref;
                }
                split = 0;
            }
        }
        if (s_occ.ops && s_occ.open) {
            if (grid)
                s_grid_draws++;
            else
                s_grid_whole++;
        }
        /* Own view (nv2a_view.h): the clips this frame drew with, and
         * whether this batch is the local view's. Not while a visibility
         * test counts: the copy would count too, and the tests are
         * invisible. */
        nv2a_view_census(rt->w, rt->h, cb);
        view = rt->band > 1u && !is_zonly(rt) && !s_occ.en && !s_occ.open
               && nv2a_view_match(rt->w, rt->h, cb, view_box);
        if (nv2a_tex_dump_on()) {
            /* Its own buffer use comes after the Hor+ scan's, which it never
             * feeds: the dump must not move a frame. */
            int dump_2d = !d->program;
            if (d->program && nv2a_tex_dump_draw_open(s_mag_hash)) {
                int slot[NV2A_VS_MAX_INPUTS];
                unsigned nf4 = 0;
                dump_2d = -1;
                for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
                    if (vs->inputs & (1u << i))
                        slot[nf4++] = (int)i;
                if ((size_t)count * nf4 * 4u > hvf_cap) {
                    float *grown = (float *)realloc(hvf, (size_t)count * nf4 * 16u);
                    if (grown) {
                        hvf = grown;
                        hvf_cap = (size_t)count * nf4 * 4u;
                    }
                }
                if ((size_t)count * nf4 * 4u <= hvf_cap) {
                    for (k = 0; k < count; k++)
                        for (i = 0; i < nf4; i++)
                            vtx_input(d, v, (unsigned)slot[i], lo + k,
                                      hvf + ((size_t)k * nf4 + i) * 4u);
                    dump_2d = nv2a_aspect_batch_2d((const uint32_t (*)[4])v->prog, v->start,
                                                   (float (*)[4])(uintptr_t)v->c, hvf, nf4,
                                                   slot, count, v->depth_enable);
                }
            }
            nv2a_tex_dump_draw(s_mag_hash, hp.bump_src, dump_2d);
        }
        if (mag_shader(d))
            mag_draw(nv2a_host_draw_scale(s_draw_n));
        else if (nv2a_tex_mag_on() && topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
            mag_pretransformed(d, v, lo, idx, nidx);
        nv2a_pb_cost_mark(&ct, NV2A_COST_PLACE);
        if (px_on()) {
            uint32_t before[4];
            int n;
            for (n = 0; n < s_px_n; n++)
                before[n] = read_pixel(rt, s_px_x[n], s_px_y[n]);
            ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_ib_first, 0);
            px_probe(d, vs, rt, fmts, strides, offs, topo, nidx, dsv, before);
        } else {
            ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_ib_first, 0);
        }
        if (view)
            view_dup(d, v, g, vs, rt, cb, view_box, lo, count, nidx, hp.place, lift,
                     hp.fill ? hp.fill_box : NULL);
        if (split && sps) {
            /* the stencil writer's own draw, whole and uncounted
             * (nv2a_occ_grid_batch); the grid's draw wrote none */
            nv2a_occ_pause(&s_occ);
            ID3D11DeviceContext_PSSetShader(s_ctx, sps, NULL, 0);
            s_sc.ps = sps;
            if (sdss) {
                UINT sref = use_s ? v->stencil_ref & 0xFFu : 0;
                ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, sdss, sref);
                s_sc.dss = sdss;
                s_sc.sref = sref;
            }
            ID3D11DeviceContext_DrawIndexed(s_ctx, nidx, s_ib_first, 0);
            nv2a_occ_resume(&s_occ);
            s_grid_splits++;
        }
        nv2a_pb_cost_mark(&ct, NV2A_COST_DRAW);
    }
    rt->last_draw = ++s_seq;
    s_cur = NULL;
    s_draw_n = 0;
    s_draws += d->batches;
    if (d->program)
        s_draws_prog += d->batches;
}

/* ---- flip ------------------------------------------------------------------ */

/* RECOMP_D3D11_DUMP=<prefix>: every 60th presented frame as <prefix>NNNN.png,
 * read back from the swap chain's buffer. Proof of what reached the screen.
 * The prefix is prepended to the file name as is; one ending in / or \ is a
 * directory, and the files in it are named frame_NNNN.png (.bmp with
 * dump_format=bmp, img_dump.h). The flips listed
 * in RECOMP_FB_DUMP_AT are written too, as <prefix>flip_NNNNN.png named by
 * present number (= flip number), so a golden run can pick its frames by an
 * event's flip rather than every 60th present. */
/* w x h 32-bit pixels (B8G8R8A8, `pitch` bytes a row) as an RGB debug image
 * (img_dump.h), with the dump's one line either way. The alpha is dropped,
 * as Metal's dumps drop it and as the display does (an HWND swap chain and
 * DXVK's opaque composite ignore it): the target's alpha is whatever the
 * game left there, not part of the picture. Breakdown's post pass writes its
 * glow luminance to it, near 0 in the dark, and an RGBA PNG of that frame
 * shows near-white over a viewer's white background. */
static int write_bmp32(const char *path, const uint8_t *px, size_t pitch, UINT w, UINT h)
{
    int ok = img_dump_write(path, px, pitch, w, h, 4, 0);

    /* A PNG is still being deflated here; its bytes are reserved, so the
     * file lands (img_dump.h). */
    if (ok)
        fprintf(stderr, LOGP "dumped %s%s\n", path,
                strstr(path, ".png") ? " (queued)" : "");
    else
        fprintf(stderr, LOGP "dump %s: not written (an error or the dump budget)\n", path);
    return ok;
}

/* The frame of this flip as an image: the back buffer after the direct copy
 * (the stock path, as always), or the present RT itself when the flip went
 * through the scaling blit, so a window size or a filter never reaches the
 * dump (under render.scale the RT is host-sized: dumps are hw x hh). */
static int dump_texture(ID3D11Texture2D *src, const char *path)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *st = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    int ok = 0;

    if (!src) {
        /* No back buffer after a failed resize (d3d11_on_flip said so). */
        return 0;
    }
    ID3D11Texture2D_GetDesc(src, &td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return 0;
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)st,
                                     (ID3D11Resource *)src);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0,
                                          D3D11_MAP_READ, 0, &m))) {
        ok = write_bmp32(path, (const uint8_t *)m.pData, m.RowPitch, td.Width, td.Height);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
    return ok;
}

static UINT s_shown_w, s_shown_h;   /* the last flip's present extent */

#ifdef XBOXRECOMP_ENHANCE
/* The HUD capture's picture (nv2a_backend_common.h): rt's frame, cw x ch
 * guest pixels (its present extent, the hor+ pads left out), at guest size.
 * Under render.scale each n x n block of host pixels is averaged, as
 * Metal's write-back does, so the image is the guest surface that Metal and
 * the CPU path write from guest memory and a guest-pixel bbox lands on the
 * same pixels on every backend. A grown target or a crop never changes its
 * size. The take maps a staging copy here, synchronously. */
static int dump_guest_frame(RenderTarget *rt, UINT cw, UINT ch, const char *path)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_BOX b;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *st = NULL;
    unsigned n = rt->n ? rt->n : 1;
    int ok = 0;

    if (!rt->tex || !cw || !ch || (rt->pad + cw) * n > rt->hw || ch * n > rt->hh)
        return 0;
    ID3D11Texture2D_GetDesc(rt->tex, &td);
    td.Width = cw * n;
    td.Height = ch * n;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return 0;
    b.left = rt->pad * n;
    b.top = 0;
    b.front = 0;
    b.right = b.left + cw * n;
    b.bottom = ch * n;
    b.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)st, 0, 0, 0, 0,
                                              (ID3D11Resource *)rt->tex, 0, &b);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0,
                                          &m))) {
        if (n == 1) {
            ok = write_bmp32(path, (const uint8_t *)m.pData, m.RowPitch, cw, ch);
        } else {
            uint8_t *px = (uint8_t *)malloc((size_t)cw * ch * 4u);
            if (px) {
                nv2a_downscale_box32((const uint8_t *)m.pData, m.RowPitch, cw, ch, n, px,
                                     cw * 4u);
                ok = write_bmp32(path, px, (size_t)cw * 4u, cw, ch);
                free(px);
            }
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
    }
    ID3D11Texture2D_Release(st);
    return ok;
}
#endif

static void dump_back_buffer(const char *path)
{
    dump_texture(s_dump_rt && s_drawn && s_drawn->tex ? s_drawn->tex : s_back, path);
}

#ifdef XBOXRECOMP_ENHANCE
static int s_chained;                   /* this flip went through present.shader */
#endif

static void dump_frame(void)
{
    static const char *prefix;
    static int checked;
    char path[MAX_PATH];
    size_t n;
    int dir;

    if (!checked) {
        checked = 1;
        prefix = recomp_env(RENV_D3D11_DUMP);
    }
#ifdef XBOXRECOMP_ENHANCE
    /* The HUD capture's picture of the guest frame this present shows
     * (nv2a_backend_common.h): the guest render target, before any scaling
     * blit or shader, at guest size. Taken under the walker's flip number,
     * which the request names: s_presents misses the flips before init().
     * No frame (no target picked): the picture fails, never the window's
     * back buffer at another size. One load while nothing is posted. */
    if (nv2a_cap_pending()) {
        char cpath[NV2A_CAP_PATH];
        int slot = nv2a_cap_take(nv2a_pb_flips(), cpath, sizeof cpath);
        if (slot >= 0)
            nv2a_cap_done(slot, s_drawn && dump_guest_frame(s_drawn, s_shown_w, s_shown_h,
                                                            cpath));
    }
#endif
    if (!prefix) {
        /* fb_dump_at and fb_dump_prog leave their flips to this backend,
         * which writes them only next to its d3d11_dump frames. */
        static int warned;
        if (!warned && nv2a_pb_dump_at_listed((uint32_t)s_presents)) {
            warned = 1;
            fprintf(stderr, LOGP "WARNING: %s is set without d3d11_dump;"
                    " no flips will be dumped\n",
                    recomp_env(RENV_FB_DUMP_AT) ? "fb_dump_at" : "fb_dump_prog");
        }
        return;
    }
    n = strlen(prefix);
    dir = n && (prefix[n - 1] == '/' || prefix[n - 1] == '\\');
    if ((s_presents % 60) == 1) {
        snprintf(path, sizeof path, "%s%s%04u%s", prefix, dir ? "frame_" : "",
                 (unsigned)(s_presents / 60), img_dump_ext());
        dump_back_buffer(path);
    }
    if (nv2a_pb_dump_at_listed((uint32_t)s_presents)) {
        snprintf(path, sizeof path, "%sflip_%05u%s", prefix,
                 (unsigned)s_presents, img_dump_ext());
        dump_back_buffer(path);
        /* What present.shader or the scaling blit put on screen, the
         * overlay not yet drawn: the window's picture, where the flip_
         * file stays the frame (the blit's filter and down taps show
         * only here). */
        if (s_dump_rt) {
            snprintf(path, sizeof path, "%spresent_%05u%s", prefix, (unsigned)s_presents,
                     img_dump_ext());
            dump_texture(s_back, path);
        }
    }
}


/* The surface a flip puts on screen: the walker's pick (present_pick in
 * nv2a_pb_exec.c, the same for every backend), as the render target at that
 * offset and pitch (a field buffer and a frame can share an offset),
 * whatever its size: a smaller one (a buffer drawn only below the
 * display mode's frame) is grown by present_extent. The walker hands its
 * offset over as `surface_offset`. With no render target for it here yet,
 * the frame on screen stays. */
static RenderTarget *present_target(uint32_t surface_offset)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    int i;

    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && surface_offset && rt->offset == surface_offset
                && (!p->offset || rt->pitch == p->pitch))
            return rt;
    }
    /* The frame on screen stays, even when it is the pick's offset at
     * another pitch (a field buffer for a frame): a NULL here would present
     * an undefined back buffer. present_extent matches the pitch too, so it
     * neither grows nor crops that target as if it were the pick. */
    return s_drawn;
}

/* RECOMP_FLIP_LOG: a line per flip, just before the walker's "[GPU] flip"
 * one, with what this backend did since the last. The walker's own "batches"
 * counts the CPU rasteriser's batches, so under this backend it reads 0;
 * "batches" here is the same quantity for D3D11 (3D frames have them, movie
 * frames do not); "vb" is vertex bytes copied as they are / expanded to
 * float4; the flip number is this backend's present count. */
static void flip_log(uint32_t surface_offset)
{
    static int on = -1;
    static uint64_t p_draws, p_prog, p_tex, p_rtt, p_clears, p_up, p_chg,
                    p_re, p_vn, p_ve, p_skip, p_cull, p_self, p_mip,
                    p_occ, p_occ_vis, p_occ_us, p_occ_late, p_occ_super,
                    p_occ_set, p_occ_stale, p_occ_first, p_loop;
    static int zt = -1;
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
        nv2a_occ_summary(&s_occ, "[D3D11]");
        if (s_grid_draws || s_grid_whole)
            fprintf(stderr,
                    LOGP "occ_grid: %llu test draws on guest centres (%llu stencil writers "
                    "drawn again), %llu counted whole\n",
                    (unsigned long long)s_grid_draws, (unsigned long long)s_grid_splits,
                    (unsigned long long)s_grid_whole);
    }
    {
        static int cc_on = -1;
        static uint64_t p_cc[CC_N];
        if (cc_on < 0)
            cc_on = recomp_env(RENV_D3D11_CALLS) != NULL;
        if (cc_on) {
            char line[1024];
            uint64_t sum = 0;
            int n = snprintf(line, sizeof line, "[D3D11-CALLS] flip %llu",
                             (unsigned long long)s_presents);
            for (int k = 0; k < CC_N; k++) {
                uint64_t c = s_cc[k] - p_cc[k];
                sum += c;
                if (c && n > 0 && (size_t)n < sizeof line)
                    n += snprintf(line + n, sizeof line - (size_t)n, " %s %llu", s_cc_name[k],
                                  (unsigned long long)c);
            }
            if (n > 0 && (size_t)n < sizeof line)
                snprintf(line + n, sizeof line - (size_t)n, " sum %llu", (unsigned long long)sum);
            fprintf(stderr, "%s\n", line);
            memcpy(p_cc, s_cc, sizeof p_cc);
        }
    }
    if (!on)
        return;
    fprintf(stderr, "[D3D11] flip %llu batches %llu prog %llu tex %llu rtt %llu (self %llu)"
            " skipped %llu culled %llu clears %llu uploads %llu (mip %llu) changed %llu rehash %llu"
            " memo %llu vb %llu/%llu bytes occ %llu (visible %llu, pending %d, late %llu, superseded %llu,"
            " settled %llu (stale %llu, first %llu), sync %llu us)"
            " present 0x%08X walker 0x%08X\n",
            (unsigned long long)s_presents,
            (unsigned long long)(s_draws - p_draws),
            (unsigned long long)(s_draws_prog - p_prog),
            (unsigned long long)(s_draws_tex - p_tex),
            (unsigned long long)(s_rtt_binds - p_rtt),
            (unsigned long long)(s_self_copies - p_self),
            (unsigned long long)(s_draws_skipped - p_skip),
            (unsigned long long)(s_draws_culled - p_cull),
            (unsigned long long)(s_clears - p_clears),
            (unsigned long long)(s_tex_uploads - p_up),
            (unsigned long long)(s_tex_mip_uploads - p_mip),
            (unsigned long long)(s_tex_changed - p_chg),
            (unsigned long long)(s_tex_rehash - p_re),
            (unsigned long long)(s_loop_hits - p_loop),
            (unsigned long long)(s_vb_native - p_vn),
            (unsigned long long)(s_vb_expanded - p_ve),
            (unsigned long long)(s_occ.reports - p_occ),
            (unsigned long long)(s_occ.vis - p_occ_vis), s_occ.npend,
            (unsigned long long)(s_occ.late - p_occ_late),
            (unsigned long long)(s_occ.super - p_occ_super),
            (unsigned long long)(s_occ.settled - p_occ_set),
            (unsigned long long)(s_occ.stale - p_occ_stale),
            (unsigned long long)(s_occ.first - p_occ_first),
            (unsigned long long)(s_occ.sync_us - p_occ_us),
            s_drawn ? s_drawn->offset : 0, surface_offset);
    if (s_drawn && s_drawn->pad && aspect_trace()) {
        static uint64_t p_stretch;
        fprintf(stderr, LOGP "flip %llu hor+: target %ux%u pad %u (%ux%u host),"
                " %llu batches off-centre\n", (unsigned long long)s_presents,
                s_drawn->w, s_drawn->h, s_drawn->pad, s_drawn->hw, s_drawn->hh,
                (unsigned long long)(s_draws_stretch - p_stretch));
        p_stretch = s_draws_stretch;
    }
    p_draws = s_draws; p_prog = s_draws_prog; p_tex = s_draws_tex;
    p_rtt = s_rtt_binds; p_skip = s_draws_skipped; p_cull = s_draws_culled; p_clears = s_clears;
    p_up = s_tex_uploads; p_chg = s_tex_changed; p_re = s_tex_rehash; p_loop = s_loop_hits;
    p_vn = s_vb_native; p_ve = s_vb_expanded; p_self = s_self_copies;
    p_mip = s_tex_mip_uploads;
    p_occ = s_occ.reports; p_occ_vis = s_occ.vis; p_occ_us = s_occ.sync_us;
    p_occ_late = s_occ.late; p_occ_super = s_occ.super;
    p_occ_set = s_occ.settled; p_occ_stale = s_occ.stale; p_occ_first = s_occ.first;
}

/* ---- present: the scaling blit and the resize (E1) ------------------------
 *
 * Stock (render.scale 1, nearest, the window as created) presents by copy,
 * as it always did. Anything else -- a scaled frame, a resized or
 * fullscreen window, linear or integer filtering -- draws the present RT
 * into nv2a_present_rect's rectangle of a cleared back buffer with one
 * full-screen triangle. */
static const char s_blit_vs_src[] =
    "struct VO { float4 p : SV_Position; float2 t : TEXCOORD0; };\n"
    /* xy: the share of the target shown; zw: where it starts, the
     * display.overscan crop's offset (0 without one) */
    "cbuffer C : register(b0) { float4 uv_scale; };\n"
    "VO main(uint i : SV_VertexID) {\n"
    "    VO o;\n"
    "    o.t = float2((i << 1) & 2, i & 2);\n"
    "    o.p = float4(o.t * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.t = o.t * uv_scale.xy + uv_scale.zw;\n"
    "    return o;\n"
    "}\n";
/* down: a shrunk frame above 1x (nv2a_present_down_taps) averages zw taps
 * xy apart in uv, centred on the pixel, over the host pixels it covers;
 * zw of 1 x 1 is the one tap it always was. Metal's fs_blit matches. */
static const char s_blit_ps_src[] =
    "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
    "cbuffer C : register(b0) { float4 uv_scale; float4 down; };\n"
    "float4 main(float4 p : SV_Position, float2 t : TEXCOORD0) : SV_Target {\n"
    "    int nx = (int)down.z, ny = (int)down.w;\n"
    "    if (nx * ny <= 1)\n"
    "        return float4(t0.Sample(s0, t).rgb, 1);\n"
    "    float3 c = 0;\n"
    "    float2 o = t - (float2(nx, ny) - 1) * 0.5 * down.xy;\n"
    "    for (int j = 0; j < ny; j++)\n"
    "        for (int i = 0; i < nx; i++)\n"
    "            c += t0.SampleLevel(s0, o + float2(i, j) * down.xy, 0).rgb;\n"
    "    return float4(c / (nx * ny), 1);\n"
    "}\n";
static ID3D11VertexShader *s_blit_vs;
static ID3D11PixelShader  *s_blit_ps;
static ID3D11SamplerState *s_blit_smp[2];   /* point, linear */
static ID3D11Buffer       *s_blit_cb;       /* b0: the share of the target shown, the down taps */
static int                 s_blit_failed;

static int blit_init(void)
{
    ID3DBlob *code = NULL;
    D3D11_SAMPLER_DESC sd;
    int k;

    if (s_blit_ps || s_blit_failed)
        return s_blit_ps != NULL;
    s_blit_failed = 1;
    if (!compile("nv2a_present_vs", s_blit_vs_src, "vs_5_0", &code))
        return 0;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                    ID3D10Blob_GetBufferSize(code), NULL, &s_blit_vs);
    ID3D10Blob_Release(code);
    if (!s_blit_vs || !compile("nv2a_present_ps", s_blit_ps_src, "ps_5_0", &code))
        return 0;
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                   ID3D10Blob_GetBufferSize(code), NULL, &s_blit_ps);
    ID3D10Blob_Release(code);
    for (k = 0; k < 2; k++) {
        memset(&sd, 0, sizeof sd);
        sd.Filter = k ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        ID3D11Device_CreateSamplerState(s_dev, &sd, &s_blit_smp[k]);
        if (!s_blit_smp[k])
            return 0;
    }
    s_blit_cb = make_buffer(32, D3D11_BIND_CONSTANT_BUFFER);
    if (!s_blit_ps || !s_blit_cb)
        return 0;
    s_blit_failed = 0;
    return 1;
}

/* Resize the swap chain to cw x ch (FLIP_DISCARD keeps no contents worth
 * keeping) and re-read the back buffer's size. */
static UINT s_resize_fail_w, s_resize_fail_h;   /* the size ResizeBuffers last refused */

static void swap_resize(UINT cw, UINT ch)
{
    HRESULT hr;

    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    s_sc_init = 0;                  /* behind the draw path's state shadow */
    if (s_back_rtv) {
        ID3D11RenderTargetView_Release(s_back_rtv);
        s_back_rtv = NULL;
    }
    if (s_back) {
        ID3D11Texture2D_Release(s_back);
        s_back = NULL;
    }
#ifdef XBOXRECOMP_ENHANCE
    if (s_idle_frame) {
        ID3D11Texture2D_Release(s_idle_frame);
        s_idle_frame = NULL;
    }
#endif
    hr = IDXGISwapChain_ResizeBuffers(s_swap, 0, cw, ch, DXGI_FORMAT_UNKNOWN, 0);
    /* Said once per size: output_surface retries every flip while it
     * fails, and a line per flip would bury the log. */
    if (FAILED(hr) && (cw != s_resize_fail_w || ch != s_resize_fail_h))
        fprintf(stderr, LOGP "ResizeBuffers %ux%u hr=0x%08lX\n", cw, ch, (unsigned long)hr);
    s_resize_fail_w = FAILED(hr) ? cw : 0;
    s_resize_fail_h = FAILED(hr) ? ch : 0;
    IDXGISwapChain_GetBuffer(s_swap, 0, &IID_ID3D11Texture2D, (void **)&s_back);
    if (s_back) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(s_back, &td);
        s_back_w = td.Width;
        s_back_h = td.Height;
    } else {
        /* No buffer: no size either, so the next caller that compares
         * sizes (output_surface, present_resize) tries again. */
        s_back_w = s_back_h = 0;
    }
}

/* The window's client size (WM_SIZE) is not the swap chain's: resize it. */
static void present_resize(void)
{
    UINT cw, ch;

    d3d11_host_client_size(&cw, &ch);
    /* present.surface=internal: the swap chain stays the frame's size; the
     * compositor scales it to whatever the window became. */
    if (nv2a_host_opts()->present_surface == NV2A_PRESENT_SURFACE_INTERNAL)
        return;
    if (!cw || !ch || (cw == s_back_w && ch == s_back_h))
        return;
    swap_resize(cw, ch);
    fprintf(stderr, LOGP "window resized: swap chain %ux%u\n", s_back_w, s_back_h);
}

/* The client area for a present.surface=internal frame of fw x fh: the
 * frame's own size, fitted into the screen when it is larger.
 * Under gamescope the screen is Xwayland's, the size gamescope shows: a
 * 1920x1440 window (render.scale 3) on the Deck's 1280x800 put its lower
 * part and its right side past the pointer's reach, which X keeps on the
 * screen, so a touch could not land on what the menu drew there. The
 * swap chain stays the frame's size and DXGI shrinks it into the client
 * area; the overlay's view (ovl_present) maps the pointer through that. */
static void internal_client(UINT fw, UINT fh, UINT *cw, UINT *ch)
{
    UINT sw, sh;
    d3d11_host_screen_size(&sw, &sh);
    *cw = fw;
    *ch = fh;
    if (!sw || !sh || !fw || !fh || (fw <= sw && fh <= sh))
        return;
    if ((uint64_t)fw * sh > (uint64_t)fh * sw) {
        *cw = sw;
        *ch = (UINT)(((uint64_t)fh * sw * 2 + fw) / ((uint64_t)fw * 2));
    } else {
        *ch = sh;
        *cw = (UINT)(((uint64_t)fw * sh * 2 + fh) / ((uint64_t)fh * 2));
    }
}

/* present.surface=internal after a render.scale change (the in-game menu):
 * the swap chain and the client area follow the frame's host size, so the
 * compositor keeps getting the whole frame rather than a scaling blit into
 * the starting size (Metal's drawable follows the frame the same way). A
 * frame cropped from a grown target (rt_grow) is not the frame's size, so it
 * leaves both alone. */
static void internal_resize(const RenderTarget *rt, UINT cw, UINT ch)
{
    UINT ww, wh;

    if (!s_back || (rt->hw == s_back_w && rt->hh == s_back_h))
        return;
    if (cw != rt->w || ch != rt->h || !rt->hw || !rt->hh)
        return;
    internal_client(rt->hw, rt->hh, &ww, &wh);
    d3d11_host_set_client_size(ww, wh, !nv2a_host_opts()->fullscreen);
    swap_resize(rt->hw, rt->hh);
    fprintf(stderr, LOGP "render scale change: back buffer %ux%u (surface internal)\n",
            s_back_w, s_back_h);
}

/* The part of rt a flip shows, in guest pixels: the walker's present extent
 * when it names this surface. A target grown for a larger clip (rt_grow) can
 * be bigger than the frame; the rest of it, and its black grow margin, is not
 * the frame. */
static void present_extent(RenderTarget *rt, UINT *w, UINT *h)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    /* The walker publishes the display mode's frame, which a title that only
     * ever drew this buffer at a smaller clip has no target that big for:
     * grow it (as a larger clip would) rather than show less than the CPU
     * path, which reads the whole frame from guest memory. A failed grow
     * shows what there is. */
    if (rt != &s_vshow && p->offset && p->offset == rt->offset && p->pitch == rt->pitch
            && p->w && p->h && (p->w > rt->w || p->h > rt->h))
        rt_grow(rt, rt->w > p->w ? rt->w : p->w, rt->h > p->h ? rt->h : p->h);
    *w = rt->w;
    *h = rt->h;
    if (p->offset && p->offset == rt->offset && p->pitch == rt->pitch && p->w && p->h) {
        if (p->w < *w) *w = p->w;
        if (p->h < *h) *h = p->h;
    }
}

/* rt's present extent into the back buffer at nv2a_present_rect's place,
 * filtered, less display.overscan's edges (nv2a_present_crop). Under
 * present.surface=internal the back buffer is the frame: the crop fills it,
 * point-sampled for integer as Metal's internal present is. */
#ifdef XBOXRECOMP_ENHANCE
static struct nv2a_rect s_ovl_place;    /* where this present put the frame; 0x0: nothing copied */
static int s_held;                      /* the last present held the output (output_surface) */
static int s_held_end;                  /* this present ended a hold */
static int s_hold_win;                  /* output_surface kept the window at the hold's start */
#endif

#ifdef XBOXRECOMP_ENHANCE
/* The held blit shrinks the frame: the part of rt a flip shows (cw x ch
 * guest pixels, at rt's host scale) is larger than the back buffer on
 * either axis, so the aspect fit scales it below 1. A grown target's
 * margin is not shown and does not count. */
static int held_down(const RenderTarget *rt, UINT cw, UINT ch)
{
    if (!rt->w || !rt->h)
        return 0;
    return (uint64_t)cw * rt->hw > (uint64_t)rt->w * s_back_w
        || (uint64_t)ch * rt->hh > (uint64_t)rt->h * s_back_h;
}
#endif
static void present_blit(RenderTarget *rt, int filter, unsigned overscan, int internal)
{
    static const float black[4] = {0, 0, 0, 1};
    ID3D11ShaderResourceView *none = NULL;
    struct nv2a_rect r;
    D3D11_VIEWPORT vp;
    UINT cw, ch, hcw, hch;
    struct nv2a_crop c;
    unsigned tx, ty;
    int whole;

    if (!s_back || !blit_init())
        return;
    if (!s_back_rtv && FAILED(ID3D11Device_CreateRenderTargetView(
                s_dev, (ID3D11Resource *)s_back, NULL, &s_back_rtv)))
        return;
    if (!rt->srv && FAILED(ID3D11Device_CreateShaderResourceView(
                s_dev, (ID3D11Resource *)rt->tex, NULL, &rt->srv)))
        return;
    present_extent(rt, &cw, &ch);
    /* hor+: the pads go to the screen with the frame (Metal's present) */
    hcw = (cw + 2u * rt->pad) * rt->n;
    hch = ch * rt->n;
    nv2a_present_crop(hcw, hch, rt->hw, rt->hh, rt->n, rt->pad, overscan, filter, &c);
    whole = nv2a_present_rect(c.fit_w, c.fit_h, s_back_w, s_back_h, filter, &r);
    if (overscan && internal) {
        r.x = r.y = 0;
        r.w = (int32_t)s_back_w;
        r.h = (int32_t)s_back_h;
        whole = 1;
    }
    /* A shrunk frame above 1x averages the host pixels each output pixel
     * covers; the blit's viewport is r, so a tap step is that
     * pixel's share of the shown uv over the taps. */
    nv2a_present_down_taps(c.w, c.h, r.w, r.h, rt->n, &tx, &ty);
    {
        D3D11_MAPPED_SUBRESOURCE m;
        float uv[8] = {c.u_scale, c.v_scale, c.u_off, c.v_off,
                       r.w > 0 ? c.u_scale / (float)r.w / (float)tx : 0.0f,
                       r.h > 0 ? c.v_scale / (float)r.h / (float)ty : 0.0f,
                       (float)tx, (float)ty};
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_blit_cb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        memcpy(m.pData, uv, sizeof uv);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_blit_cb, 0);
    }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_back_rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
    vp.TopLeftX = (float)r.x;
    vp.TopLeftY = (float)r.y;
    vp.Width = (float)r.w;
    vp.Height = (float)r.h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0][0]);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_blit_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_blit_cb);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_blit_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_blit_cb);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &rt->srv);
    /* Point for nearest and whole multiples; linear for linear, for an
     * integer frame that had to shrink to fit, and for the down taps. */
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1,
        &s_blit_smp[filter == NV2A_PRESENT_LINEAR || tx * ty > 1
                    || (filter == NV2A_PRESENT_INTEGER && !whole)]);
    ID3D11DeviceContext_Draw(s_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    /* Every binding above went behind the draw path's state shadow. */
    s_sc_init = 0;
#ifdef XBOXRECOMP_ENHANCE
    s_ovl_place = r;
#endif
}

#ifdef XBOXRECOMP_ENHANCE
/* ── present.shader (nv2a_present_chain.h) ──────────────────────────────
 *
 * librashader's D3D11 filter chain draws the frame into a texture the size
 * of the scaling blit's rectangle, which is then copied into that rectangle
 * of the cleared back buffer, in place of the blit's triangle. Its input is
 * the frame at render.scale's host size, pads included: the whole target
 * when the frame fills it, else a copy of the frame's part (a grown target
 * holds more); for a CRT preset at render.scale > 1, the frame resolved to
 * the guest's lines (nv2a_present_chain_source). Built on this thread when
 * the request's generation moves; "none" never loads the library. On
 * dxvk-native the same runtime runs over dxvk's D3D11 (librashader.so, a
 * Linux build of it), so the chain is shared; only the output surface's
 * hold below is Win32's. */
static libra_d3d11_filter_chain_t s_lrs_chain;
static unsigned s_lrs_gen;
static size_t s_lrs_frames;
static int s_lrs_lines;             /* the chain's preset draws per source line */
static int s_lrs_said;              /* the chain's first frame said how it was fed */
static ID3D11Texture2D *s_lrs_src;
static ID3D11ShaderResourceView *s_lrs_srv;
static ID3D11RenderTargetView *s_lrs_src_rtv;   /* when s_lrs_src is a resolve */
/* The chain's output, the rectangle's size: librashader gives the last pass
 * the whole render target's size as OutputSize and FinalViewportSize, not
 * the viewport's, so drawn straight into a letterboxed rectangle of the back
 * buffer the mask (crt-lottes: vTexCoord / OutputSize.zw) was laid out for
 * the whole back buffer and squeezed into the rectangle, and a
 * viewport-scaled pass came out at the back buffer's size. */
static ID3D11Texture2D *s_lrs_out;
static ID3D11RenderTargetView *s_lrs_out_rtv;
static ID3D11PixelShader *s_lrs_res_ps;
static ID3D11Buffer *s_lrs_res_cb;
static int s_lrs_res_failed;
static PFN_libra_d3d11_filter_chain_frame s_lrs_ff;   /* with the chain */
static PFN_libra_d3d11_filter_chain_set_param s_lrs_sp;
static unsigned s_lrs_pgen;         /* the parameter generation applied */
static int s_lrs_ov_said;

/* The chain, its input copy and its output: after a switch to none or a
 * failure the copy (host size, tens of MB at scale 4) is not kept for the
 * session. */
static void lrs_free(void)
{
    const struct nv2a_lrs *l;
    PFN_libra_d3d11_filter_chain_free fr;
    if (s_lrs_srv)
        ID3D11ShaderResourceView_Release(s_lrs_srv);
    if (s_lrs_src_rtv)
        ID3D11RenderTargetView_Release(s_lrs_src_rtv);
    if (s_lrs_src)
        ID3D11Texture2D_Release(s_lrs_src);
    if (s_lrs_out_rtv)
        ID3D11RenderTargetView_Release(s_lrs_out_rtv);
    if (s_lrs_out)
        ID3D11Texture2D_Release(s_lrs_out);
    s_lrs_srv = NULL;
    s_lrs_src_rtv = NULL;
    s_lrs_src = NULL;
    s_lrs_out_rtv = NULL;
    s_lrs_out = NULL;
    s_lrs_ff = NULL;
    s_lrs_sp = NULL;
    if (!s_lrs_chain)
        return;
    nv2a_present_chain_params_clear();
    l = nv2a_present_chain_lib();
    fr = l ? (PFN_libra_d3d11_filter_chain_free)l->sym("libra_d3d11_filter_chain_free") : NULL;
    if (fr)
        fr(&s_lrs_chain);
    s_lrs_chain = NULL;
}

/* The chain for the current request, or NULL (none, a missing library, a
 * preset that failed: said once, then not retried until the next request). */
static libra_d3d11_filter_chain_t lrs_chain(void)
{
    unsigned gen = nv2a_present_chain_gen();
    const struct nv2a_lrs *l;
    PFN_libra_preset_create pc;
    PFN_libra_preset_free pf;
    PFN_libra_d3d11_filter_chain_create cc;
    libra_shader_preset_t preset = NULL;
    libra_error_t e;
    filter_chain_d3d11_opt_t co;
    char path[1024], msg[512];
    int found;

    if (gen == s_lrs_gen)
        return s_lrs_chain;
    lrs_free();
    s_lrs_gen = gen;
    s_lrs_frames = 0;
    if (!nv2a_present_chain_wanted())
        return NULL;
    found = nv2a_present_chain_preset_lines(path, sizeof path, NULL, &s_lrs_lines);
    s_lrs_said = 0;
    l = found > 0 ? nv2a_present_chain_lib() : NULL;
    if (!l) {
        nv2a_present_chain_failed(gen);
        return NULL;
    }
    pc = (PFN_libra_preset_create)l->sym("libra_preset_create");
    pf = (PFN_libra_preset_free)l->sym("libra_preset_free");
    cc = (PFN_libra_d3d11_filter_chain_create)l->sym("libra_d3d11_filter_chain_create");
    s_lrs_ff = (PFN_libra_d3d11_filter_chain_frame)l->sym("libra_d3d11_filter_chain_frame");
    s_lrs_sp = (PFN_libra_d3d11_filter_chain_set_param)l->sym("libra_d3d11_filter_chain_set_param");
    if (!pc || !pf || !cc || !s_lrs_ff) {
        fprintf(stderr, "[SHADER] present.shader off: the library has no D3D11 runtime\n");
        nv2a_present_chain_failed(gen);
        return NULL;
    }
    memset(&co, 0, sizeof co);
    co.version = LIBRASHADER_CURRENT_VERSION;
    e = pc(path, &preset);
    /* The parameters before the chain: creating it consumes the preset. */
    if (!e)
        nv2a_present_chain_params_publish(&preset, gen);
    if (!e)
        e = cc(&preset, s_dev, &co, &s_lrs_chain);
    if (preset)
        pf(&preset);
    s_sc_init = 0;
    if (e) {
        nv2a_present_chain_error(e, msg, sizeof msg);
        fprintf(stderr, "[SHADER] present.shader off: %s: %s\n", path, msg);
        s_lrs_chain = NULL;
        nv2a_present_chain_params_clear();
        nv2a_present_chain_failed(gen);
        return NULL;
    }
    /* A new chain starts at the preset's values: apply every override. */
    s_lrs_pgen = nv2a_present_chain_params_gen() - 1;
    fprintf(stderr, "[SHADER] present.shader: %s (D3D11)\n", path);
    return s_lrs_chain;
}

/* nv2a_present_chain_params_apply's setter. librashader refuses a name the
 * chain lacks (UnknownShaderParameter), but the names come from the table
 * read off this chain's own preset, so none is unknown; an error here would
 * repeat on every change, so it is dropped unlogged. */
static void lrs_set_param(void *ctx, const char *name, float v)
{
    libra_error_t e;
    char msg[256];
    if (!s_lrs_sp)
        return;
    e = s_lrs_sp((libra_d3d11_filter_chain_t *)ctx, name, v);
    if (e)
        nv2a_present_chain_error(e, msg, sizeof msg);
}

static int s_popup;                     /* output_surface made the window a popup */
static int s_hold_on;                   /* output_surface holds the output */
static UINT s_hold_bw, s_hold_bh;       /* the swap chain at the hold's start */
static UINT s_hold_cw, s_hold_ch;       /* the client area at the hold's start */

/* The hold's end: exactly the window and swap chain the hold found, not a
 * size worked out again from the frame. internal_resize leaves a frame
 * cropped from a grown target (rt_grow) alone, so a size derived after
 * the hold kept the output's 1280x800 and stretched the 4:3 frame to
 * 16:10 until the next render.scale change; and a window the player sized
 * under present.surface=internal must not snap back to the frame's size.
 * A render.scale change made during the hold is internal_resize's, on the
 * next present. Under gamescope the style stays borderless (only the
 * client area is shown, and a restyle is most of the switch's cost). */
static void output_release(void)
{
    const struct nv2a_host_opts *eo = nv2a_host_opts();
    double t0 = d3d11_host_now_ms(), t1;

    if (s_popup && s_hold_win) {
        d3d11_host_hold_restore(!recomp_env_on(RENV_HOST_GAMESCOPE));
    } else if (!s_hold_win) {
        /* present.fullscreen changed during the hold (fullscreen_switch
         * then sized the window for the output): the window the frame's
         * size gets under the new mode. */
        UINT fw, fh;
        internal_client(s_hold_bw, s_hold_bh, &fw, &fh);
        d3d11_host_fullscreen(eo->fullscreen, 1, fw, fh, nv2a_host_window_w(640, 480, 1), 480);
    }
    t1 = d3d11_host_now_ms();
    if (s_hold_bw && s_hold_bh && (s_hold_bw != s_back_w || s_hold_bh != s_back_h))
        swap_resize(s_hold_bw, s_hold_bh);
    fprintf(stderr, LOGP "output surface released: back buffer %ux%u"
            " (window %.1f ms, swap chain %.1f ms)\n", s_back_w, s_back_h, t1 - t0,
            d3d11_host_now_ms() - t1);
    s_popup = 0;
    s_hold_on = 0;
}

/* While a chain is built or the menu is open (nv2a_overlay_hold_output,
 * with a short tail after it closes) under present.surface=internal the
 * surface is the output, not the frame. The chain draws its mask and
 * scanlines per output pixel, the menu its text; drawn into a frame-sized
 * surface and scaled after by the compositor (gamescope on the Deck:
 * 640x480 to 1280x800, bilinear), the one is resampled into colour fringes
 * and moire, the other is soft at render.scale 1 and changes with every
 * scale. The hold never changes the picture's size, shape or
 * place: under gamescope a borderless window grows to the
 * largest rectangle of the client area's shape in the monitor
 * (nv2a_present_hold_size), which gamescope fits to its output as it
 * fitted the client. The monitor itself was letterboxed: Wine reports
 * gamescope's nested size (1920x1080 on the Deck's 1280x800). Elsewhere,
 * present.fullscreen included (its internal window is the frame's size,
 * d3d11_host_fullscreen), the screen shows the client area 1:1, so the
 * swap chain takes the client's size and the window stays. At the end
 * output_release puts back what the hold found. The SDL host (dxvk-native)
 * holds the same way: its popup and restore are resize requests
 * the presenter's main thread makes, a frame or two later, and dxvk scales
 * the swap chain into the window meanwhile. Each switch logs its cost,
 * split into the window's and the swap chain's. present.surface=window
 * already draws at the client size (present_resize). Returns 1 while the
 * surface is the output. */
static int output_surface(int on, int internal)
{
    int over = recomp_env_on(RENV_HOST_GAMESCOPE);
    double t0 = d3d11_host_now_ms(), t1;
    UINT w, h;

    if (!on || !internal) {
        if (s_hold_on)
            output_release();
        return 0;
    }
    if (!s_hold_on) {
        s_hold_bw = s_back_w;
        s_hold_bh = s_back_h;
        d3d11_host_client_size(&s_hold_cw, &s_hold_ch);
        d3d11_host_hold_save();
        s_hold_win = 1;
        s_hold_on = 1;
    }
    d3d11_host_client_size(&w, &h);
    if (over) {
        int x, y;
        UINT mw, mh;
        uint32_t hw, hh;
        d3d11_host_monitor_rect(&x, &y, &mw, &mh);
        nv2a_present_hold_size(1, s_hold_cw, s_hold_ch, mw, mh, &hw, &hh);
        if (!s_popup && hw && hh) {
            d3d11_host_popup(x, y, hw, hh);
            s_popup = 1;
        }
        /* Only while the hold still owns the window: a present.fullscreen
         * switch from the open menu (fullscreen_switch) resizes it, and a
         * swap chain kept at the hold's size would stretch into it. */
        if (s_popup && s_hold_win) {
            w = hw;
            h = hh;
        }
    }
    t1 = d3d11_host_now_ms();
    if (w && h && (w != s_back_w || h != s_back_h)) {
        unsigned crw, crh;
        swap_resize(w, h);
        /* swap_resize said it, once. A failed ResizeBuffers can leave the
         * old buffer in place: no size line then, or it would print every
         * flip while the retry keeps failing. */
        if (!s_back || s_back_w != w || s_back_h != h)
            return 1;
        /* The client area beside it: a window the compositor sees at
         * another size than the swap chain is scaled by it. */
        d3d11_host_client_rect(&crw, &crh);
        fprintf(stderr, "[SHADER] present.shader: back buffer %ux%u (the output's size),"
                " client %ldx%ld (window %.1f ms, swap chain %.1f ms)\n", s_back_w, s_back_h,
                (long)crw, (long)crh, t1 - t0, d3d11_host_now_ms() - t1);
    }
    return 1;
}

/* The resolve to the guest's lines: each output row the mean of its n host
 * rows, at the whole host width (the extra sharpness stays across). */
static const char s_lrs_res_src[] =
    "Texture2D t0 : register(t0);\n"
    "cbuffer C : register(b0) { int4 k; };\n"   /* k.x: host rows per guest line */
    "float4 main(float4 p : SV_Position, float2 t : TEXCOORD0) : SV_Target {\n"
    "    int2 q = int2(p.xy);\n"
    "    float3 c = 0;\n"
    "    for (int i = 0; i < k.x; i++)\n"
    "        c += t0.Load(int3(q.x, q.y * k.x + i, 0)).rgb;\n"
    "    return float4(c / k.x, 1);\n"
    "}\n";

static int lrs_res_init(void)
{
    ID3DBlob *code = NULL;

    if (s_lrs_res_ps || s_lrs_res_failed)
        return s_lrs_res_ps != NULL;
    s_lrs_res_failed = 1;
    if (!blit_init() || !compile("nv2a_present_lines_ps", s_lrs_res_src, "ps_5_0", &code))
        return 0;
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                   ID3D10Blob_GetBufferSize(code), NULL, &s_lrs_res_ps);
    ID3D10Blob_Release(code);
    s_lrs_res_cb = make_buffer(16, D3D11_BIND_CONSTANT_BUFFER);
    if (!s_lrs_res_ps || !s_lrs_res_cb) {
        fprintf(stderr, "[SHADER] the guest-line resolve failed; the chain reads the host rows\n");
        return 0;
    }
    s_lrs_res_failed = 0;
    return 1;
}

/* s_lrs_src at w x h of format f, made again when any of them changed.
 * rtv: bindable as a render target (the resolve draws into it). */
static int lrs_src_make(UINT w, UINT h, DXGI_FORMAT f, int rtv)
{
    D3D11_TEXTURE2D_DESC td;

    if (s_lrs_src) {
        ID3D11Texture2D_GetDesc(s_lrs_src, &td);
        if (td.Width == w && td.Height == h && td.Format == f && !rtv == !s_lrs_src_rtv)
            return 1;
        ID3D11ShaderResourceView_Release(s_lrs_srv);
        if (s_lrs_src_rtv)
            ID3D11RenderTargetView_Release(s_lrs_src_rtv);
        ID3D11Texture2D_Release(s_lrs_src);
        s_lrs_srv = NULL;
        s_lrs_src_rtv = NULL;
        s_lrs_src = NULL;
    }
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = f;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (rtv ? D3D11_BIND_RENDER_TARGET : 0);
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_lrs_src)))
        return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_lrs_src,
                                                     NULL, &s_lrs_srv))
        || (rtv && FAILED(ID3D11Device_CreateRenderTargetView(
                s_dev, (ID3D11Resource *)s_lrs_src, NULL, &s_lrs_src_rtv)))) {
        if (s_lrs_srv)
            ID3D11ShaderResourceView_Release(s_lrs_srv);
        ID3D11Texture2D_Release(s_lrs_src);
        s_lrs_srv = NULL;
        s_lrs_src_rtv = NULL;
        s_lrs_src = NULL;
        return 0;
    }
    return 1;
}

/* The chain's input: rt's w x h corner at host size, or with sh < h that
 * corner resolved to sh rows (sh = h / n, nv2a_present_chain_source).
 * *resolved: 1 when it was, 0 when it is the host rows (sh == h, or the
 * resolve shader failed to build). */
static ID3D11ShaderResourceView *lrs_source(RenderTarget *rt, UINT w, UINT h, UINT sh,
                                            int *resolved)
{
    static ID3D11ShaderResourceView *const none = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_BOX b;

    ID3D11Texture2D_GetDesc(rt->tex, &td);
    *resolved = 0;
    if (sh < h && lrs_res_init()) {
        D3D11_MAPPED_SUBRESOURCE m;
        D3D11_VIEWPORT vp;
        int k[4] = { (int)(h / sh), 0, 0, 0 };
        float uv[4] = { 1, 1, 0, 0 };

        if (!lrs_src_make(w, sh, td.Format, 1))
            return NULL;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_lrs_res_cb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return NULL;
        memcpy(m.pData, k, sizeof k);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_lrs_res_cb, 0);
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_blit_cb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return NULL;
        memcpy(m.pData, uv, sizeof uv);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_blit_cb, 0);
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_lrs_src_rtv, NULL);
        vp.TopLeftX = vp.TopLeftY = 0.0f;
        vp.Width = (float)w;
        vp.Height = (float)sh;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
        ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0][0]);
        ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFF);
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
        ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(s_ctx, s_blit_vs, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_blit_cb);
        ID3D11DeviceContext_PSSetShader(s_ctx, s_lrs_res_ps, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_lrs_res_cb);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &rt->srv);
        ID3D11DeviceContext_Draw(s_ctx, 3, 0);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        /* Every binding above went behind the draw path's state shadow. */
        s_sc_init = 0;
        *resolved = 1;
        return s_lrs_srv;
    }
    if (td.Width == w && td.Height == h)
        return rt->srv;
    if (!lrs_src_make(w, h, td.Format, 0))
        return NULL;
    b.left = b.top = b.front = 0;
    b.right = w;
    b.bottom = h;
    b.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)s_lrs_src, 0, 0, 0, 0,
                                              (ID3D11Resource *)rt->tex, 0, &b);
    return s_lrs_srv;
}

/* s_lrs_out at w x h, the back buffer's format. */
static int lrs_out_make(UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC td;

    if (s_lrs_out) {
        ID3D11Texture2D_GetDesc(s_lrs_out, &td);
        if (td.Width == w && td.Height == h)
            return 1;
        ID3D11RenderTargetView_Release(s_lrs_out_rtv);
        ID3D11Texture2D_Release(s_lrs_out);
        s_lrs_out_rtv = NULL;
        s_lrs_out = NULL;
    }
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_lrs_out)))
        return 0;
    if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_lrs_out, NULL,
                                                   &s_lrs_out_rtv))) {
        ID3D11Texture2D_Release(s_lrs_out);
        s_lrs_out = NULL;
        return 0;
    }
    return 1;
}

/* rt through the chain into the back buffer at the stock present's place
 * (nv2a_present_chain_rect; the filter only sizes the rectangle: the chain
 * samples). internal: the back buffer is the frame's size (no chain
 * surface), so the chain fills it; surface_internal: the config asked for
 * present.surface=internal. 0 when it did not draw, and the caller presents
 * as without a shader. */
static int present_chain(RenderTarget *rt, int filter, int internal, int surface_internal)
{
    static const float black[4] = {0, 0, 0, 1};
    libra_d3d11_filter_chain_t chain;
    ID3D11ShaderResourceView *src;
    frame_d3d11_opt_t fo;
    libra_viewport_t lv;
    libra_error_t e;
    struct nv2a_rect r;
    UINT cw, ch, hcw, hch, sw, sh;
    int resolved;
    char msg[512];

    chain = lrs_chain();
    if (!chain || !s_back)
        return 0;
    nv2a_present_chain_params_apply(&s_lrs_pgen, lrs_set_param, &s_lrs_chain);
    if (!s_back_rtv && FAILED(ID3D11Device_CreateRenderTargetView(
                s_dev, (ID3D11Resource *)s_back, NULL, &s_back_rtv)))
        return 0;
    if (!rt->srv && FAILED(ID3D11Device_CreateShaderResourceView(
                s_dev, (ID3D11Resource *)rt->tex, NULL, &rt->srv)))
        return 0;
    present_extent(rt, &cw, &ch);
    hcw = (cw + 2u * rt->pad) * rt->n;
    hch = ch * rt->n;
    if (hcw > rt->hw)
        hcw = rt->hw;
    if (hch > rt->hh)
        hch = rt->hh;
    nv2a_present_chain_source(hcw, hch, rt->n, s_lrs_lines, &sw, &sh);
    src = lrs_source(rt, hcw, hch, sh, &resolved);
    if (!src)
        return 0;
    /* Said at the first frame, once the source is known: a height that is
     * no multiple of the scale, or a resolve that did not build, feeds the
     * host rows even to a CRT preset. */
    if (s_lrs_lines && !s_lrs_said) {
        s_lrs_said = 1;
        if (resolved || rt->n <= 1)
            fprintf(stderr, "[SHADER] present.shader: fed the guest's lines (%u of %u rows)\n",
                    resolved ? sh : hch, hch);
        else
            fprintf(stderr, "[SHADER] present.shader: fed the host's %u rows (%s)\n", hch,
                    sh < hch ? "the guest-line resolve failed" : "not a multiple of render.scale");
    }
    /* The rectangle keeps the host frame's shape: a resolved source is
     * hcw wide and only ch high. */
    nv2a_present_chain_rect(hcw, hch, s_back_w, s_back_h, filter, surface_internal, &r);
    if (internal) {
        r.x = r.y = 0;
        r.w = (int32_t)s_back_w;
        r.h = (int32_t)s_back_h;
    }
    if (r.w <= 0 || r.h <= 0 || !lrs_out_make((UINT)r.w, (UINT)r.h))
        return 0;
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
    lv.x = 0.0f;
    lv.y = 0.0f;
    lv.width = (uint32_t)r.w;
    lv.height = (uint32_t)r.h;
    memset(&fo, 0, sizeof fo);
    fo.version = LIBRASHADER_CURRENT_VERSION;
    fo.total_subframes = 1;
    fo.current_subframe = 1;
    fo.frames_per_second = nv2a_present_chain_rate((uint64_t)(d3d11_host_now_ms() * 1e6));
    e = s_lrs_ff(&s_lrs_chain, s_ctx, s_lrs_frames++, src, s_lrs_out_rtv, &lv, NULL, &fo);
    /* Every binding the chain made went behind the draw path's state shadow. */
    s_sc_init = 0;
    if (e) {
        nv2a_present_chain_error(e, msg, sizeof msg);
        fprintf(stderr, "[SHADER] present.shader off: frame: %s\n", msg);
        nv2a_present_chain_failed(s_lrs_gen);
        lrs_free();
        return 0;
    }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)s_back, 0, (UINT)r.x,
                                              (UINT)r.y, 0, (ID3D11Resource *)s_lrs_out, 0,
                                              NULL);
    s_ovl_place = r;
    return 1;
}
#endif /* XBOXRECOMP_ENHANCE */

#ifdef XBOXRECOMP_ENHANCE
/* ── The overlay (nv2a_overlay.h) ─────────────────────────────────────────
 *
 * This flip is the overlay's presenting thread here: it polls (the strip
 * and toasts compose in the poll), then draws the visible lists over the
 * frame's rectangle after dump_frame, so d3d11_dump never has them, and
 * before Present. A menu edit therefore shows at the next guest flip, not
 * within 100 ms as on SDL and Metal (F-9). */
static ID3D11VertexShader *s_ovl_vs;
static ID3D11PixelShader  *s_ovl_ps;
static ID3D11InputLayout  *s_ovl_il;
static ID3D11BlendState   *s_ovl_bs;
static ID3D11Buffer       *s_ovl_cb, *s_ovl_vb, *s_ovl_ib;
static UINT                s_ovl_vb_cap, s_ovl_ib_cap;
static ID3D11ShaderResourceView *s_ovl_srv[1 + NV2A_OVL_IMAGES];
static uint64_t            s_ovl_srv_gen[1 + NV2A_OVL_IMAGES];
static int                 s_ovl_failed;

static const char s_ovl_vs_src[] =
    "cbuffer C : register(b0) { float4 xf; };\n"
    "struct VI { float2 p : POSITION; float2 t : TEXCOORD0; float4 c : COLOR0; };\n"
    "struct VO { float4 p : SV_Position; float2 t : TEXCOORD0; float4 c : COLOR0; };\n"
    "VO main(VI i) {\n"
    "    VO o;\n"
    "    o.p = float4(i.p * xf.xy + xf.zw, 0, 1);\n"
    "    o.t = i.t;\n"
    "    o.c = i.c;\n"
    "    return o;\n"
    "}\n";
static const char s_ovl_ps_src[] =
    "Texture2D t : register(t0);\n"
    "SamplerState s : register(s0);\n"
    "struct VO { float4 p : SV_Position; float2 t : TEXCOORD0; float4 c : COLOR0; };\n"
    "float4 main(VO i) : SV_Target { return t.Sample(s, i.t) * i.c; }\n";

static int ovl_init(void)
{
    static const D3D11_INPUT_ELEMENT_DESC il[3] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3DBlob *code = NULL;
    D3D11_BLEND_DESC bd;

    if (s_ovl_ps || s_ovl_failed)
        return s_ovl_ps != NULL;
    s_ovl_failed = 1;
    if (!blit_init() || !compile("nv2a_overlay_vs", s_ovl_vs_src, "vs_5_0", &code))
        return 0;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                    ID3D10Blob_GetBufferSize(code), NULL, &s_ovl_vs);
    ID3D11Device_CreateInputLayout(s_dev, il, 3, ID3D10Blob_GetBufferPointer(code),
                                   ID3D10Blob_GetBufferSize(code), &s_ovl_il);
    ID3D10Blob_Release(code);
    if (!s_ovl_vs || !s_ovl_il || !compile("nv2a_overlay_ps", s_ovl_ps_src, "ps_5_0", &code))
        return 0;
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                   ID3D10Blob_GetBufferSize(code), NULL, &s_ovl_ps);
    ID3D10Blob_Release(code);
    /* Premultiplied alpha. */
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11Device_CreateBlendState(s_dev, &bd, &s_ovl_bs);
    s_ovl_cb = make_buffer(16, D3D11_BIND_CONSTANT_BUFFER);
    if (!s_ovl_ps || !s_ovl_bs || !s_ovl_cb) {
        fprintf(stderr, LOGP "overlay pipeline failed; no overlay drawn\n");
        return 0;
    }
    s_ovl_failed = 0;
    return 1;
}

/* Texture k of the overlay (0 the atlas, 1.. the image slots), re-made when
 * its gen moves. */
static ID3D11ShaderResourceView *ovl_srv(uint16_t k)
{
    const uint32_t *px;
    uint32_t w, h;
    uint64_t gen;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    ID3D11Texture2D *t = NULL;

    if (k == 0) {
        const struct nv2a_ovl_atlas *a = nv2a_overlay_atlas();
        if (!a)
            return NULL;
        px = a->px, w = a->w, h = a->h, gen = a->gen;
    } else {
        const struct nv2a_ovl_image *im = k <= NV2A_OVL_IMAGES ? nv2a_overlay_image(k) : NULL;
        if (!im || !im->px)
            return NULL;
        px = im->px, w = im->w, h = im->h, gen = im->gen;
    }
    if (s_ovl_srv[k] && s_ovl_srv_gen[k] == gen)
        return s_ovl_srv[k];
    if (s_ovl_srv[k])
        ID3D11ShaderResourceView_Release(s_ovl_srv[k]);
    s_ovl_srv[k] = NULL;
    s_ovl_srv_gen[k] = gen;
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = px;
    sd.SysMemPitch = w * 4;
    sd.SysMemSlicePitch = 0;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(s_dev, &td, &sd, &t))) {
        ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)t, NULL, &s_ovl_srv[k]);
        ID3D11Texture2D_Release(t);
    }
    return s_ovl_srv[k];
}

static int ovl_fill(ID3D11Buffer **b, UINT *cap, UINT bind, const void *src, UINT n)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (n > *cap) {
        UINT c = *cap ? *cap : 4096;
        while (c < n)
            c *= 2;
        if (*b)
            ID3D11Buffer_Release(*b);
        *b = make_buffer(c, bind);
        *cap = *b ? c : 0;
        if (!*b)
            return 0;
    }
    if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)*b, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return 0;
    memcpy(m.pData, src, n);
    ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)*b, 0);
    return 1;
}

static int s_gamescope = -1;   /* RENV_HOST_GAMESCOPE, read at the first present */

/* After dump_frame, before Present. On the stock copy path this is the
 * only draw into the back buffer: it binds its own target and viewport
 * and leaves the draw path's state shadow stale, as present_blit does. */
static void ovl_present(void)
{
    const struct nv2a_ovl_list *ls[NV2A_OVL_COUNT];
    struct nv2a_rect r;
    ID3D11ShaderResourceView *none = NULL;
    D3D11_VIEWPORT vp;
    UINT stride = sizeof(struct nv2a_ovl_vtx), off = 0, cb_cap = 16;
    int n, i;
    uint32_t c;

    if (!s_back || !nv2a_overlay_armed())
        return;
    int copied = s_ovl_place.w > 0 && s_ovl_place.h > 0;

    nv2a_overlay_set_presenter("D3D11");
    /* The whole back buffer, not the frame's rectangle in it: the frame's
     * size follows render.scale, display.filter and present.shader (its
     * scale passes), and the overlay's size and hit areas must follow none
     * of them. Metal places on the whole drawable the same way. */
    r.x = r.y = 0;
    r.w = (int32_t)s_back_w;
    r.h = (int32_t)s_back_h;
    nv2a_overlay_set_placement(r.x, r.y, r.w, r.h);
    /* A back buffer of another size than the client area is stretched into
     * it by DXGI (the legacy description's scaling): under
     * present.surface=internal whenever the window is resized, and for the
     * one flip between a WM_SIZE and present_resize otherwise. The pointer's
     * client pixels map through that stretch (Metal's fit is the same
     * call); the same sizes publish none. */
    {
        UINT vw, vh;
        d3d11_host_client_size(&vw, &vh);
        if (vw && vh && (vw != s_back_w || vh != s_back_h))
            nv2a_overlay_set_view(0, 0, (int)vw, (int)vh, (int)s_back_w, (int)s_back_h);
        else
            nv2a_overlay_set_view(0, 0, 0, 0, 0, 0);
        /* Under gamescope the client area is scaled once more, to fit the
         * screen: the overlay sizes by the lines shown there, so the menu
         * keeps its size at any render.scale. */
        if (s_gamescope < 0)
            s_gamescope = recomp_env_on(RENV_HOST_GAMESCOPE) ? 1 : 0;
        if (s_gamescope && vw && vh)
            nv2a_overlay_set_compositor((int)vw, (int)vh);
        else
            nv2a_overlay_set_compositor(0, 0);
    }
    nv2a_overlay_poll(d3d11_host_ticks_ms());
    if (!nv2a_overlay_visible() || !(n = nv2a_overlay_lists(ls)) || !ovl_init())
        return;
    if (!s_back_rtv && FAILED(ID3D11Device_CreateRenderTargetView(
                s_dev, (ID3D11Resource *)s_back, NULL, &s_back_rtv)))
        return;
    /* Nothing copied this present: a flip-model back buffer holds whatever
     * an older frame left, so the strip would sit on garbage (review F9). */
    if (!copied) {
        static const float black[4] = {0, 0, 0, 1};
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
    }
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_back_rtv, NULL);
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)s_back_w;
    vp.Height = (float)s_back_h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs_sc[0][0]);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_ovl_bs, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, s_ds_off, 0);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_ovl_il);
    ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_ovl_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_ovl_cb);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_ovl_ps, NULL, 0);
    ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_blit_smp[1]);
    for (i = 0; i < n; i++) {
        const struct nv2a_ovl_list *l = ls[i];
        float sx = l->out_w ? (float)r.w / (float)l->out_w : 1.0f;
        float sy = l->out_h ? (float)r.h / (float)l->out_h : 1.0f;
        float xf[4] = { sx * 2.0f / (float)s_back_w, -sy * 2.0f / (float)s_back_h,
                        (float)r.x * 2.0f / (float)s_back_w - 1.0f,
                        1.0f - (float)r.y * 2.0f / (float)s_back_h };
#ifdef XBOXRECOMP_ENHANCE
        /* The first present of a hold has the menu's list composed for the
         * frame-sized surface (4:3) on the output's (16:10 on the Deck), and
         * the present that ends it the other way round: skipped rather than
         * stretched for that one present. Its writer rebuilds it for the
         * new placement by the next one. */
        if ((s_held || s_held_end) && l->out_w && l->out_h
            && (sx > sy ? sx - sy > 0.01f * sx : sy - sx > 0.01f * sy))
            continue;
#endif
        if (!ovl_fill(&s_ovl_vb, &s_ovl_vb_cap, D3D11_BIND_VERTEX_BUFFER, l->vtx,
                      l->nvtx * (UINT)sizeof *l->vtx)
            || !ovl_fill(&s_ovl_ib, &s_ovl_ib_cap, D3D11_BIND_INDEX_BUFFER, l->idx,
                         l->nidx * (UINT)sizeof *l->idx)
            || !ovl_fill(&s_ovl_cb, &cb_cap, D3D11_BIND_CONSTANT_BUFFER, xf, sizeof xf))
            continue;
        ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_ovl_vb, &stride, &off);
        ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_ovl_ib, DXGI_FORMAT_R16_UINT, 0);
        for (c = 0; c < l->ncmd; c++) {
            const struct nv2a_ovl_cmd *k = &l->cmd[c];
            ID3D11ShaderResourceView *t = ovl_srv(k->tex);
            D3D11_RECT sc;
            if (!t || !k->count)
                continue;
            sc.left = r.x + (LONG)(k->clip[0] * sx);
            sc.top = r.y + (LONG)(k->clip[1] * sy);
            sc.right = r.x + (LONG)(k->clip[0] * sx + k->clip[2] * sx + 0.999f);
            sc.bottom = r.y + (LONG)(k->clip[1] * sy + k->clip[3] * sy + 0.999f);
            ID3D11DeviceContext_RSSetScissorRects(s_ctx, 1, &sc);
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &t);
            ID3D11DeviceContext_DrawIndexed(s_ctx, k->count, k->first, 0);
        }
    }
    ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &none);
    s_sc_init = 0;
}

/* ── The mods' 3D debug draw (nv2a_dbg_draw.h, mod API version 8) ─────────
 *
 * At the flip, into the target about to be presented and before the copy
 * and the dumps, so a capture shows what the player sees. The vertices
 * are clip space already (the mod's view and projection, applied on the
 * CPU); the shader only narrows x to the guest's columns of a hor+
 * target. Depth is the target's own depth buffer: the DepthTarget of the
 * same guest size used last, which holds the frame's normalised z, the
 * clip z / w the game's projection gives for its [0, zmax] viewport. */
static const char s_dbg_vs_src[] =
    "cbuffer X : register(b0) { float4 xs; };\n"
    "struct VI { float4 p : POSITION; float4 c : COLOR0; };\n"
    "struct VO { float4 p : SV_Position; float4 c : COLOR0; };\n"
    "VO main(VI i) {\n"
    "    VO o;\n"
    "    o.p = float4(i.p.x * xs.x, i.p.yzw);\n"
    "    o.c = i.c;\n"
    "    return o;\n"
    "}\n";
static const char s_dbg_ps_src[] =
    "struct VO { float4 p : SV_Position; float4 c : COLOR0; };\n"
    "float4 main(VO i) : SV_Target { return i.c; }\n";

static ID3D11VertexShader *s_dbg_vs;
static ID3D11PixelShader  *s_dbg_ps;
static ID3D11InputLayout  *s_dbg_il;
static ID3D11BlendState   *s_dbg_bs;
static ID3D11DepthStencilState *s_dbg_ds[2];    /* test and write, test only */
static ID3D11Buffer       *s_dbg_vb, *s_dbg_cb;
static UINT                s_dbg_vb_cap;
static int                 s_dbg_failed;

static int dbg_init(void)
{
    static const D3D11_INPUT_ELEMENT_DESC il[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3DBlob *code = NULL;
    D3D11_BLEND_DESC bd;
    D3D11_DEPTH_STENCIL_DESC dd;
    int k;

    /* A partial failure leaves some objects made: s_dbg_failed, not
     * s_dbg_ps, says whether the whole pipeline is there. */
    if (s_dbg_ps || s_dbg_failed)
        return !s_dbg_failed;
    s_dbg_failed = 1;
    if (!compile("nv2a_dbg_vs", s_dbg_vs_src, "vs_5_0", &code))
        return 0;
    ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                    ID3D10Blob_GetBufferSize(code), NULL, &s_dbg_vs);
    ID3D11Device_CreateInputLayout(s_dev, il, 2, ID3D10Blob_GetBufferPointer(code),
                                   ID3D10Blob_GetBufferSize(code), &s_dbg_il);
    ID3D10Blob_Release(code);
    if (!s_dbg_vs || !s_dbg_il || !compile("nv2a_dbg_ps", s_dbg_ps_src, "ps_5_0", &code))
        return 0;
    ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(code),
                                   ID3D10Blob_GetBufferSize(code), NULL, &s_dbg_ps);
    ID3D10Blob_Release(code);
    /* Straight alpha: the mods' colours are 0xAARRGGBB as written. */
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11Device_CreateBlendState(s_dev, &bd, &s_dbg_bs);
    for (k = 0; k < 2; k++) {
        memset(&dd, 0, sizeof dd);
        dd.DepthEnable = TRUE;
        dd.DepthWriteMask = k == 0 ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        ID3D11Device_CreateDepthStencilState(s_dev, &dd, &s_dbg_ds[k]);
    }
    s_dbg_cb = make_buffer(16, D3D11_BIND_CONSTANT_BUFFER);
    if (!s_dbg_ps || !s_dbg_bs || !s_dbg_ds[0] || !s_dbg_ds[1] || !s_dbg_cb) {
        fprintf(stderr, LOGP "debug draw pipeline failed; no 3D debug drawing\n");
        return 0;
    }
    s_dbg_failed = 0;
    return 1;
}

/* The depth buffer rt's own last depth draw used (its zeta, as Metal's
 * rt->dt), or NULL when it had none or that buffer was evicted since: the
 * x-ray segments still draw, the others are skipped. Not the newest buffer of
 * rt's size, which with many views a frame can be another view's. */
static ID3D11DepthStencilView *dbg_depth(const RenderTarget *rt)
{
    int i;

    if (!rt->has_zeta)
        return NULL;
    for (i = 0; i < DT_MAX; i++) {
        const DepthTarget *d = &s_dt[i];
        if (d->tex && d->zeta == rt->zeta && d->w == rt->w && d->h == rt->h
            && d->hw == rt->hw && d->hh == rt->hh)
            return d->dsv;
    }
    return NULL;
}

static void dbg_present(RenderTarget *rt)
{
    const struct nv2a_dbg_list *l = nv2a_dbg_take();
    ID3D11DepthStencilView *dsv;
    D3D11_VIEWPORT vp;
    UINT stride = sizeof(struct nv2a_dbg_vtx), off = 0, cb_cap = 16;
    float xs[4];
    int s;
    uint32_t first[NV2A_DBG_SEGS], at = 0;

    if (!l || !l->total || !rt || !rt->rtv || !dbg_init())
        return;
    for (s = 0; s < NV2A_DBG_SEGS; s++) {
        first[s] = at;
        at += l->n[s];
    }
    /* One upload: the segments back to back, in draw order. */
    if (at * stride > s_dbg_vb_cap) {
        UINT c = s_dbg_vb_cap ? s_dbg_vb_cap : 65536;
        while (c < at * stride)
            c *= 2;
        if (s_dbg_vb)
            ID3D11Buffer_Release(s_dbg_vb);
        s_dbg_vb = make_buffer(c, D3D11_BIND_VERTEX_BUFFER);
        s_dbg_vb_cap = s_dbg_vb ? c : 0;
        if (!s_dbg_vb)
            return;
    }
    {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_dbg_vb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        for (s = 0; s < NV2A_DBG_SEGS; s++)
            if (l->n[s])
                memcpy((uint8_t *)m.pData + (size_t)first[s] * stride, l->v[s],
                       (size_t)l->n[s] * stride);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_dbg_vb, 0);
    }
    xs[0] = nv2a_dbg_xscale(rt->w, rt->pad);
    xs[1] = xs[2] = xs[3] = 0.0f;
    if (!ovl_fill(&s_dbg_cb, &cb_cap, D3D11_BIND_CONSTANT_BUFFER, xs, sizeof xs))
        return;
    dsv = dbg_depth(rt);
    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &rt->rtv, dsv);
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)rt->hw;
    vp.Height = (float)rt->hh;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs[0][0]);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, s_dbg_bs, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_IASetInputLayout(s_ctx, s_dbg_il);
    ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_dbg_vb, &stride, &off);
    ID3D11DeviceContext_VSSetShader(s_ctx, s_dbg_vs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_dbg_cb);
    ID3D11DeviceContext_GSSetShader(s_ctx, NULL, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s_ctx, s_dbg_ps, NULL, 0);
    for (s = 0; s < NV2A_DBG_SEGS; s++) {
        int xray = s == NV2A_DBG_TRI_XRAY || s == NV2A_DBG_LINE_XRAY;
        int line = s == NV2A_DBG_LINE || s == NV2A_DBG_LINE_XRAY;
        if (!l->n[s] || (!xray && !dsv))
            continue;
        ID3D11DeviceContext_OMSetDepthStencilState(
            s_ctx, xray ? s_ds_off : s_dbg_ds[s == NV2A_DBG_TRI_OPAQUE ? 0 : 1], 0);
        ID3D11DeviceContext_IASetPrimitiveTopology(
            s_ctx, line ? D3D11_PRIMITIVE_TOPOLOGY_LINELIST : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_Draw(s_ctx, l->n[s], first[s]);
    }
    s_sc_init = 0;
}
#endif /* XBOXRECOMP_ENHANCE */
/* nv2a_pb_d3d11_back_pixel: a back-buffer pixel read at each flip before
 * Present, since FLIP_DISCARD leaves nothing to read after it. */
static int s_probe_x = -1, s_probe_y;
static uint32_t s_probe_px = 0xDEADBEEFu;

/* The [MEM] exit line's GPU figures: this process's video memory in the
 * adapter's local and non-local segments (DXGI 1.4; Windows 10 and DXVK).
 * An adapter without IDXGIAdapter3 leaves them n/a. Called every 60
 * presents on the render thread. The adapter is held per device: a new
 * s_dev drops it and asks again, so it never outlives the device. */
static void gpu_mem_note(void)
{
    static IDXGIAdapter3 *a3;
    static ID3D11Device *a3_dev;
    static int said;
    DXGI_QUERY_VIDEO_MEMORY_INFO loc, nl;

    if (a3_dev != s_dev) {
        IDXGIDevice *dd = NULL;
        IDXGIAdapter *ad = NULL;
        if (a3)
            IDXGIAdapter3_Release(a3);
        a3 = NULL;
        a3_dev = s_dev;
        if (s_dev && SUCCEEDED(ID3D11Device_QueryInterface(s_dev, &IID_IDXGIDevice,
                                                           (void **)&dd)) && dd) {
            if (SUCCEEDED(IDXGIDevice_GetAdapter(dd, &ad)) && ad) {
                if (FAILED(IDXGIAdapter_QueryInterface(ad, &IID_IDXGIAdapter3,
                                                       (void **)&a3)))
                    a3 = NULL;
                IDXGIAdapter_Release(ad);
            }
            IDXGIDevice_Release(dd);
        }
        if (!a3 && s_dev && !said) {
            said = 1;
            fprintf(stderr, LOGP "no IDXGIAdapter3: the [MEM] line has no GPU figures\n");
        }
    }
    if (!a3)
        return;
    if (FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &loc)))
        loc.CurrentUsage = MEM_STATS_NA;
    if (FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL,
                                                  &nl)))
        nl.CurrentUsage = MEM_STATS_NA;
    mem_stats_gpu_note("d3d11", loc.CurrentUsage, nl.CurrentUsage);
}

/* RECOMP_TRACE=d3d11_prof: the GPU side of a frame, which the CPU sampler
 * cannot see. A timestamp pair brackets everything submitted from one
 * Present to the next; its result is read a few flips later without a
 * flush, so the run's pacing is untouched. The span runs from the frame's
 * first command reaching the GPU to its last finishing: with the GPU idle
 * between submissions (a CPU-bound frame) it reads high, so a GPU-bound
 * frame shows a span near the flip interval AND a busy GPU (the Deck's
 * gpu_busy_percent). Present's own call time is the CPU's wait on the
 * swap chain (vsync, frame latency). Not metal_prof's gpu figure, which
 * sums each command buffer's GPU start-to-end and so leaves the gaps out:
 * the two backends' gpu ms are not comparable. */
#define D11P_RING 8
static int s_d11p = -1;   /* 0 off, 1 summary every 300 flips, 2 also per flip */
static struct {
    ID3D11Query *dj, *t0, *t1;
    uint64_t flip;
    double present_ms;
    int busy;
} s_d11p_q[D11P_RING];
static int s_d11p_open = -1;  /* the slot bracketing the frame being built */
static unsigned s_d11p_next;
static struct {
    uint64_t n, ngpu, lost, disjoint;
    double gpu, gpu_max, pres, pres_max;
} s_d11p_acc;

static int d11p_on(void)
{
    if (s_d11p < 0) {
        const char *v = recomp_env(RENV_D3D11_PROF);
        s_d11p = !recomp_env_on(RENV_D3D11_PROF) ? 0 : !strcmp(v, "all") ? 2 : 1;
    }
    return s_d11p;
}

static void d11p_collect(void)
{
    /* Oldest slot first, so the per-flip lines come out in flip order. */
    for (unsigned j = 0; j < D11P_RING; j++) {
        unsigned i = (s_d11p_next + j) % D11P_RING;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 t0, t1;
        if (!s_d11p_q[i].busy)
            continue;
        if (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_d11p_q[i].dj, &dj,
                                        sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK
                || ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_d11p_q[i].t0,
                                               &t0, sizeof t0,
                                               D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK
                || ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)s_d11p_q[i].t1,
                                               &t1, sizeof t1,
                                               D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        s_d11p_q[i].busy = 0;
        if (dj.Disjoint || !dj.Frequency || t1 < t0) {
            s_d11p_acc.disjoint++;
            continue;
        }
        {
            double ms = (double)(t1 - t0) * 1e3 / (double)dj.Frequency;
            s_d11p_acc.ngpu++;
            s_d11p_acc.gpu += ms;
            if (ms > s_d11p_acc.gpu_max)
                s_d11p_acc.gpu_max = ms;
            if (s_d11p == 2)
                fprintf(stderr, "[D3D11-PROF] flip %llu gpu %.3f ms present %.3f ms\n",
                        (unsigned long long)s_d11p_q[i].flip, ms, s_d11p_q[i].present_ms);
        }
    }
}

/* Before Present: close the open frame's bracket. */
static void d11p_end(void)
{
    if (s_d11p_open < 0)
        return;
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_d11p_q[s_d11p_open].t1);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_d11p_q[s_d11p_open].dj);
    s_d11p_q[s_d11p_open].flip = s_presents;
    s_d11p_q[s_d11p_open].busy = 1;
}

/* After Present: account the call, read finished brackets, open the next. */
static void d11p_after_present(double present_ms)
{
    int k;
    if (s_d11p_open >= 0)
        s_d11p_q[s_d11p_open].present_ms = present_ms;
    s_d11p_acc.n++;
    s_d11p_acc.pres += present_ms;
    if (present_ms > s_d11p_acc.pres_max)
        s_d11p_acc.pres_max = present_ms;
    d11p_collect();
    k = (int)(s_d11p_next++ % D11P_RING);
    if (!s_d11p_q[k].dj) {
        D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        ID3D11Device_CreateQuery(s_dev, &qd, &s_d11p_q[k].dj);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        ID3D11Device_CreateQuery(s_dev, &qd, &s_d11p_q[k].t0);
        ID3D11Device_CreateQuery(s_dev, &qd, &s_d11p_q[k].t1);
    }
    if (!s_d11p_q[k].dj || !s_d11p_q[k].t0 || !s_d11p_q[k].t1) {
        s_d11p_open = -1;
        return;
    }
    /* Never read back in D11P_RING flips: the GPU is that far behind, or
     * the result was lost; the slot is reused and the frame not counted. */
    if (s_d11p_q[k].busy) {
        s_d11p_q[k].busy = 0;
        s_d11p_acc.lost++;
    }
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)s_d11p_q[k].dj);
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)s_d11p_q[k].t0);
    s_d11p_open = k;
    if (s_d11p_acc.n == 300) {
        double g = s_d11p_acc.ngpu ? s_d11p_acc.gpu / (double)s_d11p_acc.ngpu : 0.0;
        fprintf(stderr, LOGP "prof %llu flips: gpu %.3f ms/flip (max %.3f, %llu read,"
                " %llu disjoint, %llu lost); present call %.3f ms/flip (max %.3f)\n",
                (unsigned long long)s_presents, g, s_d11p_acc.gpu_max,
                (unsigned long long)s_d11p_acc.ngpu,
                (unsigned long long)s_d11p_acc.disjoint,
                (unsigned long long)s_d11p_acc.lost,
                s_d11p_acc.pres / (double)s_d11p_acc.n, s_d11p_acc.pres_max);
        memset(&s_d11p_acc, 0, sizeof s_d11p_acc);
    }
}

#ifdef XBOXRECOMP_ENHANCE
/* Only under the det ring with the overlay armed (a netplay session's
 * case): one back-buffer-sized GPU copy per flip, none in stock play. */
static void idle_frame_keep(void)
{
    D3D11_TEXTURE2D_DESC d;
    if (!s_back || !xbox_GuestDetOn() || !nv2a_overlay_armed())
        return;
    if (!s_idle_frame) {
        ID3D11Texture2D_GetDesc(s_back, &d);
        d.BindFlags = 0;
        d.CPUAccessFlags = 0;
        d.MiscFlags = 0;
        d.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &d, NULL, &s_idle_frame))) {
            s_idle_frame = NULL;
            return;
        }
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_idle_frame,
                                     (ID3D11Resource *)s_back);
    s_idle_place = s_ovl_place;
}
#endif

/* Own view (nv2a_view.h): armed, every target is twice as tall, which no
 * present path expects; the frame goes to them through s_vshow, a target of
 * the frame's own size holding the band below the frame when the local
 * view was drawn there, else the frame. One copy a flip, armed only. */
static RenderTarget *view_shown(RenderTarget *rt)
{
    D3D11_BOX b;
    UINT cw, ch;
    int i;

    nv2a_view_flip(rt ? rt->w : 0u, rt ? rt->h : 0u);
    /* &s_vshow: present_target kept the frame on screen (no target at the
     * pick); it already holds what was shown. */
    if (!rt || rt->band <= 1u || is_zonly(rt) || rt == &s_vshow)
        return rt;
    /* The display mode's grow (present_extent) on the target itself, before
     * the copy: the copy then has its size, and present_extent never grows
     * s_vshow. */
    present_extent(rt, &cw, &ch);
    if (s_vshow.tex && (s_vshow.hw != rt->hw || s_vshow.hh != rt->hh)) {
        if (s_vshow.srv) ID3D11ShaderResourceView_Release(s_vshow.srv);
        if (s_vshow.rtv) ID3D11RenderTargetView_Release(s_vshow.rtv);
        ID3D11Texture2D_Release(s_vshow.tex);
        memset(&s_vshow, 0, sizeof s_vshow);
    }
    if (!s_vshow.tex) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(rt->tex, &td);
        td.Height = rt->hh;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_vshow.tex)))
            return rt;
        if (FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_vshow.tex,
                                                       NULL, &s_vshow.rtv))) {
            ID3D11Texture2D_Release(s_vshow.tex);
            s_vshow.tex = NULL;
            return rt;
        }
    }
    b.left = 0;
    b.top = rt->view_drawn ? rt->hh : 0;
    b.right = rt->hw;
    b.bottom = b.top + rt->hh;
    b.front = 0;
    b.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)s_vshow.tex, 0, 0, 0, 0,
                                              (ID3D11Resource *)rt->tex, 0, &b);
    s_vshow.offset = rt->offset;
    s_vshow.addr = rt->addr;
    s_vshow.w = rt->w;
    s_vshow.h = rt->h;
    s_vshow.hw = rt->hw;
    s_vshow.hh = rt->hh;
    s_vshow.pad = rt->pad;
    s_vshow.n = rt->n;
    s_vshow.pitch = rt->pitch;
    s_vshow.fmt = rt->fmt;
    s_vshow.squeeze = rt->squeeze;
    s_vshow.last_draw = rt->last_draw;
    s_vshow.last_clear = rt->last_clear;
    for (i = 0; i < RT_MAX; i++)
        s_rt[i].view_drawn = 0;
    return &s_vshow;
}

static void d3d11_flip(uint32_t surface_offset, uint32_t pitch)
{
    HRESULT hr;
    UINT sync;

    if (!init())
        return;
    d3d11_host_pump();
    d3d11_host_title();
    if (s_occ.ops)
        nv2a_occ_poll(&s_occ, 0);
    present_resize();
    s_drawn = present_target(surface_offset);
    /* The frame's target size, for a HUD canvas on "frame". */
    if (s_drawn)
        nv2a_aspect_frame_publish(s_drawn->w, s_drawn->h);
    /* AO first: the debug overlay draws on the frame and is not scene. */
    ao_flip(s_drawn);
#ifdef XBOXRECOMP_ENHANCE
    dbg_present(s_drawn);
#endif
    s_drawn = view_shown(s_drawn);
    s_dump_rt = 0;
#ifdef XBOXRECOMP_ENHANCE
    s_ovl_place.w = s_ovl_place.h = 0;     /* no frame: the whole back buffer */
#endif
    if (s_drawn) {
        static int said;
        const struct nv2a_host_opts *eo = nv2a_host_opts();
        /* Stock: the frame as the guest drew it, a copy into the unresized
         * windowed back buffer (whole or, for another size, its overlap).
         * Not for a hor+ target: its overlap is the left pad and 4:3 of the
         * rest, the right pad cut off; it goes whole or through the blit. */
        int stock = nv2a_host_render_scale() == 1
                 && eo->present_filter == NV2A_PRESENT_NEAREST
                 && !eo->fullscreen && !s_drawn->pad && !eo->overscan
                 && s_back_w == s_made_w && s_back_h == s_made_h;
        UINT cw, ch;
        int same;
        int internal = eo->present_surface == NV2A_PRESENT_SURFACE_INTERNAL;
        int filter = eo->present_filter;
        present_extent(s_drawn, &cw, &ch);
        s_shown_w = cw;
        s_shown_h = ch;
#ifdef XBOXRECOMP_ENHANCE
        /* A shader or the open menu draws at the output: everything below
         * is as under present.surface=window. Gated on a built chain, as
         * Metal: a missing library or preset must not flash the hold's
         * popup for the one flip its build takes to fail.
         * The menu alone blits the frame where the compositor showed it
         * (nv2a_present_held_filter); a chain has its own rule. */
        {
            static double s_menu_until;
            int menu = nv2a_overlay_hold_output(nv2a_overlay_visible(), d3d11_host_now_ms(),
                                                &s_menu_until);
            int chain = nv2a_present_chain_wanted() && lrs_chain();
            if (output_surface(chain || menu, internal)) {
                if (!chain)
                    filter = nv2a_present_held_filter(filter,
                                                      recomp_env_on(RENV_HOST_GAMESCOPE),
                                                      held_down(s_drawn, cw, ch));
                internal = 0;
                s_held = 1;
                s_held_end = 0;
            } else {
                s_held_end = s_held;
                s_held = 0;
            }
        }
#endif
        if (internal)
            internal_resize(s_drawn, cw, ch);
        same = cw == s_drawn->w && ch == s_drawn->h
            && s_drawn->hw == s_back_w && s_drawn->hh == s_back_h;
        /* Under present.surface=internal nothing is scaled here, so no
         * filter has anything to do: the frame is copied as it is, at
         * scale > 1 too (the compositor gets the scaled frame whole). */
        /* A display.overscan crop always blits: a copy shows the edges. */
        int blit = !stock && (eo->overscan
                || !(same && (filter != NV2A_PRESENT_LINEAR || internal)));
#ifdef XBOXRECOMP_ENHANCE
        /* present.shader: the chain reads the whole frame, so a display.overscan
         * crop has no place in it. */
        s_chained = 0;
        if (s_back && (nv2a_present_chain_wanted() || s_lrs_chain)) {
            s_chained = present_chain(s_drawn, eo->present_filter, internal,
                                      eo->present_surface == NV2A_PRESENT_SURFACE_INTERNAL);
            if (s_chained && eo->overscan && !s_lrs_ov_said++)
                fprintf(stderr, "[SHADER] display.overscan=%u ignored while"
                        " present.shader runs\n", eo->overscan);
        }
        if (s_chained) {
            /* d3d11_dump keeps reading the frame (the goldens'); the back
             * buffer goes to present_NNNNN.png beside it. */
            s_dump_rt = 1;
        } else
#endif
        if (!s_back) {
            /* A failed ResizeBuffers/GetBuffer left no back buffer. */
            static int said_nb;
            if (!said_nb++)
                fprintf(stderr, LOGP "no back buffer (resize failed): frame not shown\n");
        } else if (blit) {
            present_blit(s_drawn, filter, eo->overscan, internal);
            s_dump_rt = 1;
        } else if (same) {
            ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_back,
                                             (ID3D11Resource *)s_drawn->tex);
#ifdef XBOXRECOMP_ENHANCE
            s_ovl_place.x = s_ovl_place.y = 0;
            s_ovl_place.w = (int32_t)s_back_w;
            s_ovl_place.h = (int32_t)s_back_h;
#endif
        } else {
            static const float black[4] = {0, 0, 0, 1};
            D3D11_BOX b;
            b.left = 0;
            b.top = 0;
            b.front = 0;
            b.right = cw < s_back_w ? cw : s_back_w;
            b.bottom = ch < s_back_h ? ch : s_back_h;
            b.back = 1;
            /* FLIP_DISCARD hands back a buffer whose contents are undefined
             * (DXVK keeps an old frame), so the band the copy leaves -- a
             * frame cropped smaller than its grown target, or than the
             * window -- is black, as present_blit leaves it. */
            if ((b.right < s_back_w || b.bottom < s_back_h)
                    && (s_back_rtv || SUCCEEDED(ID3D11Device_CreateRenderTargetView(
                            s_dev, (ID3D11Resource *)s_back, NULL, &s_back_rtv))))
                ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
            ID3D11DeviceContext_CopySubresourceRegion(
                s_ctx, (ID3D11Resource *)s_back, 0, 0, 0, 0,
                (ID3D11Resource *)s_drawn->tex, 0, &b);
#ifdef XBOXRECOMP_ENHANCE
            s_ovl_place.x = s_ovl_place.y = 0;
            s_ovl_place.w = (int32_t)b.right;
            s_ovl_place.h = (int32_t)b.bottom;
#endif
        }
        if (s_back && !said++)
            fprintf(stderr, LOGP "first present: back buffer %ux%u, frame %ux%u"
                    " (%ux%u host), %s%s\n", s_back_w, s_back_h, s_drawn->w, s_drawn->h,
                    s_drawn->hw, s_drawn->hh,
#ifdef XBOXRECOMP_ENHANCE
                    s_chained ? "present.shader" :
#endif
                    blit ? "scaling blit" : same ? "copy" : "overlap copy",
                    internal ? " (surface internal)" : "");
    }
    if (s_back && s_probe_x >= 0)
        s_probe_px = (UINT)s_probe_x < s_back_w && (UINT)s_probe_y < s_back_h
                   ? read_tex_pixel(s_back, (UINT)s_probe_x, (UINT)s_probe_y)
                   : 0xDEADBEEFu;
    s_presents++;
    dump_frame();
#ifdef XBOXRECOMP_ENHANCE
    idle_frame_keep();
    ovl_present();
    nv2a_stats_add(NV2A_STAT_PRESENTS, 1);
#endif
    sync = (UINT)nv2a_host_vsync((int)s_sync_interval);
    if ((int)sync != s_sync_said) {
        /* Said at a change only: a stock run logs what it logged before. */
        if (s_sync_said >= 0 || sync != s_sync_interval)
            fprintf(stderr, LOGP "present.vsync: sync interval %u%s\n", sync,
                    s_sync_said >= 0 ? " (live)" : "");
        s_sync_said = (int)sync;
    }
    d3d11_host_present_begin();
    if (d11p_on()) {
        double t0;
        d11p_end();
        t0 = d3d11_host_now_ms();
        hr = IDXGISwapChain_Present(s_swap, sync, 0);
        d11p_after_present(d3d11_host_now_ms() - t0);
    } else {
        hr = IDXGISwapChain_Present(s_swap, sync, 0);
    }
    d3d11_host_present_end();
    if (FAILED(hr) && s_presents < 4)
        fprintf(stderr, LOGP "Present hr=0x%08lX\n", (unsigned long)hr);
    /* FLIP_DISCARD unbinds the back buffer; the next frame rebinds its own
     * render target anyway. */
    /* The title may read this frame's visibility tests from here on: settle
     * what is still pending. After Present, which submitted the frame's
     * queries; a flushing GetData before it would be the first submission. */
    if (s_occ.ops)
        nv2a_occ_flip(&s_occ);
    flip_log(surface_offset);
    if (s_presents == 1 || s_presents % 60 == 0)
        gpu_mem_note();
    if (s_presents == 1 || (s_presents % 300) == 0)
        fprintf(stderr, LOGP "present #%llu: surface 0x%08X (walker said 0x%08X),"
                " %llu clears, %llu draws, %llu skipped, %llu culled, %llu texture uploads,"
                " %llu rehashes, %llu combiner shaders, %llu zclears,"
                " %llu depth-tested draws, %llu render-target textures,"
                " %llu stale drops, %llu evictions lost, %llu target grows,"
                " %llu partial clears\n",
                (unsigned long long)s_presents,
                s_drawn ? s_drawn->offset : 0, surface_offset,
                (unsigned long long)s_clears, (unsigned long long)s_draws,
                (unsigned long long)s_draws_skipped,
                (unsigned long long)s_draws_culled,
                (unsigned long long)s_tex_uploads,
                (unsigned long long)s_tex_rehash,
                (unsigned long long)s_rc_compiles,
                (unsigned long long)s_zclears, (unsigned long long)s_draws_z,
                (unsigned long long)s_rtt_binds, (unsigned long long)s_stale_drops,
                (unsigned long long)s_evict_lost, (unsigned long long)s_grows,
                (unsigned long long)s_partial_clears);
    if (s_presents == 1 || (s_presents % 300) == 0)
        fprintf(stderr, LOGP "shaders: %u compiled (%.1f ms), %u from the cache (%.1f ms),"
                " %u cache misses, %u damaged entries, %u failed stores\n",
                s_sh_compiled, s_sh_compile_ms, s_sh_cached, s_sh_cached_ms,
                s_shc.misses, s_shc.corrupt, s_shc.store_fails);
    if (s_presents == 1 || (s_presents % 300) == 0)
        fprintf(stderr, LOGP "blend: %llu draws with a constant factor,"
                " %u SET_BLEND_COLOR writes (last 0x%08X)\n",
                (unsigned long long)s_draws_bconst,
                nv2a_pb_gpu_state()->blend_color_writes,
                nv2a_pb_gpu_state()->blend_color);
    if ((s_presents == 1 || (s_presents % 300) == 0) && (s_blits_gpu || s_blits_guest))
        fprintf(stderr, LOGP "present #%llu: 2D blits %llu target copies, %llu in guest"
                " memory\n", (unsigned long long)s_presents, (unsigned long long)s_blits_gpu,
                (unsigned long long)s_blits_guest);
}

/* The ring granted no pass for 100 ms (nv2a_pb_backend.on_idle): a
 * netplay session waits for the partner, so no flip comes, and this
 * window shows only what flips present. The last frame again, copied
 * (no draw), with the overlay over it: the "waiting for your partner"
 * note shows as on Metal, whose window redraws the overlay itself.
 * Mid-frame, so the overlay's draws count into no open visibility test
 * (paused, as the AO passes do) and the next draw rebinds everything. */
static void d3d11_on_idle(void)
{
#ifdef XBOXRECOMP_ENHANCE
    static const float black[4] = {0, 0, 0, 1};
    if (!s_dev || !s_swap)
        return;
    /* The window's messages first, whatever the overlay: this thread owns
     * the window, and a guest held for seconds (a netplay wait, the copy
     * back's hold) must not leave it "Not Responding". */
    d3d11_host_pump();
    if (!s_back || !nv2a_overlay_armed())
        return;
    nv2a_overlay_poll(d3d11_host_ticks_ms());
    if (!nv2a_overlay_visible())
        return;
    nv2a_occ_pause(&s_occ);
    if (s_idle_frame) {
        /* The frame the player last saw, as it was presented (filters,
         * chain and all), without its overlay. */
        ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_back,
                                         (ID3D11Resource *)s_idle_frame);
        s_ovl_place = s_idle_place;
    } else {
        if (s_back_rtv || SUCCEEDED(ID3D11Device_CreateRenderTargetView(
                s_dev, (ID3D11Resource *)s_back, NULL, &s_back_rtv)))
            ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_back_rtv, black);
        s_ovl_place.w = s_ovl_place.h = 0;
    }
    ovl_present();
    d3d11_host_present_begin();
    IDXGISwapChain_Present(s_swap, 1, 0);
    d3d11_host_present_end();
    s_state_gen++;              /* the next draw rebinds everything */
    nv2a_occ_resume(&s_occ);
#endif
}

/* render.scale changed at this flip: every target and depth buffer was made
 * at the old factor. Targets are released, their pixels lost as on any
 * eviction here (the title redraws its post chain every frame). After the
 * present, so the frame being shown keeps the targets it was drawn in.
 *
 * The texture cache stays, as on Metal. Its entries are guest texels at
 * guest size (or a pack's), which no scale changes; a render-to-texture
 * input binds the target itself (rt_texture, s_self resized by its own
 * check), never a cache entry; and tex_bind rehashes each entry once a flip,
 * so one under a released target's memory reads what a fresh decode would.
 * Dropping it made the next flip decode and upload every texture again:
 * 151-712 ms on Jet Set Radio Future under Proton, the freeze seen at each
 * change. */
static void scale_drop(void)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex)
            rt_release(&s_rt[i]);
    for (i = 0; i < ZONLY_MAX; i++)
        if (s_zonly[i].tex)
            rt_release(&s_zonly[i]);
    /* The own view's shown copy (view_shown) is of the old scale too. */
    if (s_vshow.tex)
        rt_release(&s_vshow);
    for (i = 0; i < DT_MAX; i++) {
        DepthTarget *d = &s_dt[i];
        if (!d->tex)
            continue;
        if (d->srv)
            ID3D11ShaderResourceView_Release(d->srv);
        ID3D11DepthStencilView_Release(d->dsv);
        ID3D11Texture2D_Release(d->tex);
        memset(d, 0, sizeof *d);
    }
    /* Both point into s_rt, now zeroed; the stage list is only rebuilt by
     * the next textured batch, and the white-draw log reads it. */
    s_cur = NULL;
    s_draw_n = 0;
    memset(s_stage_rt, 0, sizeof s_stage_rt);
    /* Queries issued at the old scale are read at it: a count taken at 2x
     * divided by 1 would report four times the samples. Retired results go
     * unread (nv2a_occ_set_scale). */
    if (s_occ.ops) {
        nv2a_occ_settle(&s_occ);
        nv2a_occ_set_scale(&s_occ, nv2a_host_render_scale());
    }
    fprintf(stderr, LOGP "render.scale=%u from this flip: targets dropped\n",
            nv2a_host_render_scale());
}

/* present.fullscreen changed live: the host swaps the window's style and
 * size (d3d11_host_fullscreen). Under present.surface=internal the client
 * size stays the frame's (the compositor scales it), only the border
 * changes. */
static void fullscreen_switch(int full)
{
    UINT fw = 0, fh = 0;
    int internal = nv2a_host_opts()->present_surface == NV2A_PRESENT_SURFACE_INTERNAL;

#ifdef XBOXRECOMP_ENHANCE
    /* With a chain or the open menu the back buffer is the output's size
     * (output_surface), not the frame's: the switch goes as under
     * present.surface=window, or leaving fullscreen would keep a
     * monitor-sized window. */
    if (s_held) {
        internal = 0;
        s_hold_win = 0;         /* output_release sizes the window for the new mode */
    }
#endif
    if (internal)
        internal_client(s_back_w, s_back_h, &fw, &fh);
    d3d11_host_fullscreen(full, internal, fw, fh, nv2a_host_window_w(640, 480, 1), 480);
}

/* Live options (nv2a_host_opts_request) are applied after the present:
 * the one point where no target is bound and no upload is in flight, and
 * the frame shown was drawn at the old render.scale, which the present
 * sizes its source by (applied first, a 2x frame lowered to 1x would show
 * its top-left quarter for one flip). Filter, aniso, movie and overscan
 * are read where they are used (present_blit, the sampler key, the movie
 * draw), so storing them is the change. */
static void d3d11_on_flip(uint32_t surface_offset, uint32_t pitch)
{
    unsigned changed;
    d3d11_flip(surface_offset, pitch);
    changed = nv2a_host_opts_apply();
    if ((changed & NV2A_OPT_SCALE) && s_dev)
        scale_drop();
    if (changed & NV2A_OPT_FULLSCREEN)
        fullscreen_switch(nv2a_host_opts()->fullscreen);
}

/* ---- registration ---------------------------------------------------------- */

/* ---- Visibility tests: D3D11 occlusion queries ----------------------
 *
 * BeginVisibilityTest is CLEAR_REPORT_VALUE + SET_ZPASS_PIXEL_COUNT_ENABLE(1),
 * EndVisibilityTest is ENABLE(0) + GET_REPORT. Each stretch with counting on
 * is one D3D11_QUERY_OCCLUSION (begun at enable, or at a clear while
 * enabled; ended at disable or the report), and a report sums the stretches
 * since the last clear. The count is samples passing depth and stencil with
 * the pixel shader's alpha-test discard applied, the GPU's version of the
 * CPU path's put_pixel count.
 *
 * Latency: a report is not completed at GET_REPORT. Its queries go on a
 * pending list, polled (GetData without a flush) at every batch. Until then
 * the status keeps D3D's 0xFFFFFFFF, which GetVisibilityTestResult reads as
 * D3DERR_TESTINCOMPLETE. When done, count then status 0 are written. At the
 * end of each walk, before a semaphore release that follows a report (both
 * on_poll) and at the flip after Present, nv2a_occ_settle waits for the
 * results while the frame's RECOMP_DEBUG=occ_settle_us budget lasts (8000
 * by default; read off an ID3D11Fence, occ_wait), then settles whatever is still pending with the report
 * address's last count (visible the first time), so the title never reads a
 * test as incomplete (nv2a_backend_common.h). occ_delay_us holds
 * every result back (a test hook for a slow GPU). RECOMP_D3D11_OCC=sync
 * waits for the result at GET_REPORT instead (the stall the flip log's
 * "occ" shows), =fixed leaves reports to the walker (RECOMP_ZPASS_FIXED,
 * every test visible). A report still pending after 250 ms, or one with too
 * many stretches, completes as visible (0x10000); the flip log's "visible"
 * (s_occ_vis) counts those fallbacks too.
 *
 * Reused reports: the XDK recycles its report slots, so a GET_REPORT can name
 * a va that still has a report pending. The new one supersedes it, before
 * anything is polled: the old queries go back to the pool unread and nothing
 * is written for the old test, so its late completion cannot land over the
 * title's reset status or the new count. */
/* Pending and retired reports, a query each at least, and the open ones.
 * A query is handed out with the number of query ends before its own, so
 * the settle's wait knows whether a fence signal covers it. */
#define OCC_POOL    (NV2A_OCC_PENDING * 3 + NV2A_OCC_SEG)
typedef struct OccQ {
    ID3D11Query *q;
    uint64_t     end;            /* s_occ_ends at its End */
} OccQ;
static OccQ         s_occ_q[OCC_POOL];
static OccQ        *s_occ_pool[OCC_POOL];
static int          s_occ_pool_n, s_occ_made;
static int          s_occ_mode = -1;         /* 0 defer, 1 sync, 2 fixed */
/* The settle's wait (occ_wait): a fence signalled after the queries it
 * waits on. -1: no ID3D11Fence (below D3D 11.4), the settle polls. */
static ID3D11Fence          *s_occ_fence;
static ID3D11DeviceContext4 *s_occ_ctx4;
static int                   s_occ_fence_on;
static UINT64                s_occ_fval;     /* last value signalled */
static uint64_t              s_occ_ends, s_occ_fends;    /* ends; covered */

static int occ_mode(void)
{
    if (s_occ_mode < 0) {
        const char *e = recomp_env(RENV_D3D11_OCC);
        s_occ_mode = !e ? 0 : !_stricmp(e, "sync") ? 1 : !_stricmp(e, "fixed") ? 2 : 0;
    }
    return s_occ_mode;
}

static uint64_t occ_now_us(void *ctx)
{
    (void)ctx;
    return d3d11_host_now_us();
}

static void *occ_get(void *ctx)
{
    ID3D11Query *q = NULL;
    D3D11_QUERY_DESC qd;
    (void)ctx;
    if (s_occ_pool_n)
        return s_occ_pool[--s_occ_pool_n];
    if (s_occ_made >= OCC_POOL)
        return NULL;
    qd.Query = D3D11_QUERY_OCCLUSION;
    qd.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateQuery(s_dev, &qd, &q)))
        return NULL;
    s_occ_q[s_occ_made].q = q;
    return &s_occ_q[s_occ_made++];
}

/* Every query handed out came from s_occ_q, so the pool never overflows. */
static void occ_put(void *ctx, void *q)
{
    (void)ctx;
    if (q)
        s_occ_pool[s_occ_pool_n++] = (OccQ *)q;
}

static void occ_begin(void *ctx, void *q)
{
    (void)ctx;
    ID3D11DeviceContext_Begin(s_ctx, (ID3D11Asynchronous *)((OccQ *)q)->q);
}

static void occ_end(void *ctx, void *q)
{
    (void)ctx;
    ID3D11DeviceContext_End(s_ctx, (ID3D11Asynchronous *)((OccQ *)q)->q);
    ((OccQ *)q)->end = ++s_occ_ends;
}

/* GetData without a flush polls; with one, it pushes the GPU along. */
static int occ_result(void *ctx, void *q, int flush, uint64_t *count)
{
    UINT64 v = 0;
    (void)ctx;
    if (ID3D11DeviceContext_GetData(s_ctx, (ID3D11Asynchronous *)((OccQ *)q)->q,
                                    &v, sizeof v,
                                    flush ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return 0;
    *count = v;
    return 1;
}

/* Local copies: the mingw import libraries need not carry the 11.4 IIDs. */
static const GUID s_iid_dev5 = { 0x8ffde202, 0xa0e7, 0x45df,
                                 { 0x9e, 0x01, 0xe8, 0x37, 0x80, 0x1b, 0x5e, 0xa0 } };
static const GUID s_iid_ctx4 = { 0x917600da, 0xf58c, 0x4c33,
                                 { 0x98, 0xd8, 0x3e, 0x15, 0xb3, 0x90, 0xfa, 0x24 } };
static const GUID s_iid_fence = { 0xaffde9d1, 0x1df7, 0x4bb7,
                                  { 0x8a, 0x34, 0x0f, 0x46, 0x25, 0x1d, 0xab, 0x80 } };

/* The fence and the 11.4 context, made on the first wait. */
static int occ_fence_on(void)
{
    ID3D11Device5 *d5 = NULL;
    if (s_occ_fence_on)
        return s_occ_fence_on > 0;
    s_occ_fence_on = -1;
    if (FAILED(ID3D11Device_QueryInterface(s_dev, &s_iid_dev5, (void **)&d5)))
        d5 = NULL;
    /* Flags 0, not D3D11_FENCE_FLAG_NONE: the SDK's d3d11_3.h (10.0.16299)
     * and mingw's both give NONE as 0x1, Microsoft's reference page as 0,
     * and DXVK logs any flag but SHARED as unsupported. 0 is no option on
     * every reading. */
    if (d5 && SUCCEEDED(ID3D11Device5_CreateFence(d5, 0, (D3D11_FENCE_FLAG)0,
                                                  &s_iid_fence, (void **)&s_occ_fence))) {
        if (SUCCEEDED(ID3D11DeviceContext_QueryInterface(s_ctx, &s_iid_ctx4,
                                                         (void **)&s_occ_ctx4)))
            s_occ_fence_on = 1;
        else {
            ID3D11Fence_Release(s_occ_fence);
            s_occ_fence = NULL;
        }
    }
    if (d5)
        ID3D11Device5_Release(d5);
    fprintf(stderr, LOGP "occlusion settle: %s\n", s_occ_fence_on > 0
            ? "reads an ID3D11Fence"
            : "no ID3D11Fence (D3D 11.4), polls");
    return s_occ_fence_on > 0;
}

/* The settle's wait for q (nv2a_occ_ops.wait). The fence is signalled only
 * here, when the last signal came before q ended: one signal and flush a
 * settle, as the polls' GetData flushes did. A query's result is in once
 * the GPU has passed its End, so it is in at most when the fence's value
 * is reached. The wait reads the fence's value in a loop, a cheap read,
 * where the old settle called a flushing GetData on every pending query
 * (65k calls a frame in BLiNX 1 at 2x on the Deck). It does not block on
 * SetEventOnCompletion: on the Deck under Proton a blocked walker ran the
 * rest of the frame about 9 ms slower (draws 14 -> 19 ms) in 5 runs of 6
 * at 2x, below 30 fps, likely the CPU clocking down while it slept. */
static int occ_wait(void *ctx, void *qv, uint64_t us)
{
    const OccQ *q = (const OccQ *)qv;
    uint64_t t0;
    (void)ctx;
    if (!occ_fence_on())
        return -1;
    if (q->end > s_occ_fends) {
        ID3D11DeviceContext4_Signal(s_occ_ctx4, s_occ_fence, ++s_occ_fval);
        ID3D11DeviceContext_Flush(s_ctx);
        s_occ_fends = s_occ_ends;
    }
    if (ID3D11Fence_GetCompletedValue(s_occ_fence) >= s_occ_fval) {
        /* Passed, yet the poll before missed the result: the runtime
         * (DXVK's query tracking) lags its fence by a little. */
        d3d11_host_yield();
        return 1;
    }
    t0 = occ_now_us(NULL);
    while (ID3D11Fence_GetCompletedValue(s_occ_fence) < s_occ_fval) {
        if (occ_now_us(NULL) - t0 >= us)
            return 0;
        d3d11_host_cpu_relax();
    }
    return 1;
}

static const struct nv2a_occ_ops s_occ_ops = {
    occ_get, occ_put, occ_begin, occ_end, occ_result, occ_now_us, NULL, occ_wait
};

static uint64_t occ_env_us(recomp_env_id id, uint64_t def)
{
    long v = recomp_env_int(id, (long)def);
    return v > 0 ? (uint64_t)v : 0;
}

/* The tracker, set up on first use (init() has made the device). */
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

static void d3d11_on_zpass(int enable)
{
    if (occ_ready_on())
        nv2a_occ_zpass(&s_occ, enable);
}

static void d3d11_on_zpass_clear(void)
{
    if (occ_ready_on())
        nv2a_occ_zpass_clear(&s_occ);
}

static int d3d11_on_report(uint32_t va)
{
    if (!occ_ready_on())
        return 0;
    nv2a_occ_report(&s_occ, va, occ_mode() == 1);
    return 1;
}

/* At the end of a walk, before a semaphore release after a report, and
 * every ack pass (retired queries only, unflushed, when nothing is
 * pending). */
static void d3d11_on_poll(void)
{
    if ((s_occ.npend || s_occ.nret) && s_dev)
        nv2a_occ_settle(&s_occ);
}

/* At a run-ahead checkpoint under occ_ckpt_defer: the queries ended so far
 * go to the GPU once, behind the fence occ_wait waits on, and the poll
 * takes what is in without a flush each. */
static int d3d11_on_report_pending(void)
{
    if (!s_occ.npend || !s_dev)
        return 0;
    if (!occ_fence_on()) {
        nv2a_occ_poll(&s_occ, 1);
        return s_occ.npend;
    }
    if (s_occ_ends > s_occ_fends) {
        ID3D11DeviceContext4_Signal(s_occ_ctx4, s_occ_fence, ++s_occ_fval);
        ID3D11DeviceContext_Flush(s_ctx);
        s_occ_fends = s_occ_ends;
    }
    nv2a_occ_poll(&s_occ, 0);
    return s_occ.npend;
}

/* Under Hor+ or render.snap_2d, at a batch's END: whether the walker may
 * hold it for a merged list (nv2a_merge_placed), as metal_merge_placed.
 * The program and stages are the ones its draw would look up (both
 * memoised); a stage counts as reading a target when its offset is one,
 * whatever rt_texture would then make of the format. */
static int d3d11_merge_placed(int program)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    const VsEntry *vs;
    int n, i, rt = 0;

    if (!program || !v->depth_enable || !init())
        return 0;
    vs = vertex_shader(program);
    if (!vs)
        return 0;
    build_stages();
    for (n = 0; n < 4 && !rt; n++) {
        const Stage *t = &s_stage[n];
        if (!t->mode || t->mode == 4 || !t->offset)
            continue;
        for (i = 0; i < RT_MAX && !rt; i++)
            rt = s_rt[i].tex && !((s_rt[i].addr ^ t->offset) & 0x07FFFFFFu);
    }
    return nv2a_merge_placed(program, v->depth_enable, &vs->hp, rt);
}

/* ---- the 2D engine ---------------------------------------------------------- */

/* nv2a_pb_backend.on_blit, as metal_on_blit. A blit out of a render target
 * copies the target's texture, pads and render scale included, into a
 * target at the destination (the "twin": the source's geometry, made on
 * first use, kept while each blit refills it), which a later draw samples
 * like any target (rt_texture). Quantum Redshift copies its 640x480 R5G6B5
 * back buffer each frame and refracts the copy through its lens raindrops,
 * which drew as black discs. Anything else (a guest-memory
 * source, a partial copy with no twin to land in, another destination
 * pitch for a partial copy, BLEND_AND) runs in guest memory. This backend
 * writes nothing back anywhere else, so the guest bytes under a target are
 * whatever was there before it was drawn. Here the source rectangle is
 * written back first, so the guest copy holds the frame, and a target over
 * the destination is written back before it is retired when it is full:
 * a clear covered it, or a blit from a full target made it. Targets start
 * black, never seeded from guest memory, so a target drawn only in part
 * (a sprite atlas's corner) would write that black over the rest of the
 * guest surface; such a target is dropped as surface() drops one, its
 * pixels lost and the guest's kept (blit_write_back: one synchronous
 * staging readback each, on this path only). The texture cache rehashes
 * the destination. */
static void blit_tex_stale(uint32_t addr, uint32_t bytes)
{
    uint32_t n = tex_cache_n(), lo = addr & 0x07FFFFFFu, hi = lo + bytes, i;
    for (i = 0; i < n; i++) {
        TexEntry *c = &s_tc[i];
        uint32_t clo = c->offset & 0x07FFFFFFu;
        /* No extent is kept: the largest the entry could span, a 32-bit
         * texture with its mips, rehashes a few too many at worst. */
        uint64_t cb = c->pitch ? (uint64_t)c->pitch * c->height
                               : (uint64_t)c->width * c->height * 4u * (c->levels > 1 ? 2u : 1u);
        if (c->cube)
            cb *= 6u;
        if (c->live && clo < hi && lo < clo + cb)
            c->gen = nv2a_pb_gpu_state()->flips - 1u;
    }
    s_tc_gen++;   /* setup_pixel's stage memo goes through tex_bind again */
}

static uint64_t s_blit_writebacks;   /* blit_write_back */

/* The x, y, w x h guest pixels of rt into its guest surface at rt->pitch,
 * as Metal's write_back and write_back_scaled: each n x n host block
 * averaged under render.scale, the Hor+ pads left out, packed to the
 * target's format with its constant bits (nv2a_surf_pack_row). 0 when the
 * format has no encoding there or the rectangle is not inside rt (rt is
 * left as it is). Maps a staging copy: the GPU is waited on. */
static int blit_write_back(RenderTarget *rt, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    static uint32_t *row;
    static uint32_t row_cap;
    D3D11_TEXTURE2D_DESC td;
    D3D11_BOX bx;
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11Texture2D *st = NULL;
    uint32_t n = rt->n ? rt->n : 1, r;
    uint32_t bpp = nv2a_surf_color_bytes(rt->fmt);
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + rt->addr;
    /* occ_grid moved the target: each guest pixel reaches half a host
     * pixel further (nv2a_downscale_box32_grid), so one more column and
     * row where the target has them */
    float sh = nv2a_occ_grid_read_shift(occ_grid_on(), rt->w, rt->h, rt->pad, rt->hw, rt->hh);
    uint32_t ex = 0, ey = 0;
    int ok = 0;

    if (!rt->tex || !w || !h || x + w > rt->w || y + h > rt->h
            || !nv2a_surf_pack_row(rt->fmt, NULL, 0, NULL)
            || rt->pitch < rt->w * bpp || (rt->pad + rt->w) * n > rt->hw || rt->h * n > rt->hh)
        return 0;
    /* det_pipe: the guest bytes change only with every guest thread parked. */
    if (!nv2a_pb_pipe_guest_write(rt->addr + y * rt->pitch + x * bpp, rt->pitch, w * bpp, h))
        return 0;
    if (row_cap < w) {
        uint32_t *nr = (uint32_t *)realloc(row, (size_t)w * 4u);
        if (!nr)
            return 0;
        row = nr;
        row_cap = w;
    }
    if (sh != 0.0f) {
        ex = (rt->pad + x + w) * n < rt->hw;
        ey = (y + h) * n < rt->hh;
    }
    ID3D11Texture2D_GetDesc(rt->tex, &td);
    td.Width = w * n + ex;
    td.Height = h * n + ey;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &st)))
        return 0;
    bx.left = (rt->pad + x) * n;   /* hor+: the guest columns, centred */
    bx.top = y * n;
    bx.front = 0;
    bx.right = bx.left + w * n + ex;
    bx.bottom = bx.top + h * n + ey;
    bx.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)st, 0, 0, 0, 0,
                                              (ID3D11Resource *)rt->tex, 0, &bx);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0,
                                          &m))) {
        for (r = 0; r < h; r++) {
            const uint8_t *in = (const uint8_t *)m.pData + (size_t)r * n * m.RowPitch;
            if (n > 1) {
                nv2a_downscale_box32_grid(in, m.RowPitch, w, 1, n, sh, w * n + ex,
                                          (h - r) * n + ey, (uint8_t *)row, w * 4u);
                in = (const uint8_t *)row;
            }
            nv2a_surf_pack_row(rt->fmt, in, w,
                               dst + (size_t)(y + r) * rt->pitch + (size_t)x * bpp);
        }
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)st, 0);
        ok = 1;
    }
    ID3D11Texture2D_Release(st);
    if (!ok)
        return 0;
    blit_tex_stale(rt->addr + y * rt->pitch, rt->pitch * h);
    if (alias_check_on())
        nv2a_rt_own_reset(&rt->own, (const uint8_t *)xbox_GetMemoryOffset(), rt->addr,
                          rt->pitch, rt->h, (uint32_t)s_presents);
    s_blit_writebacks++;
    return 1;
}

static uint64_t s_blit_dropped;   /* blit_retire: not full, nothing written back */

/* A target in the way of a blit, released: its pixels written to guest
 * memory first when it is full, unless the title rewrote them (then its
 * bytes win). One drawn only in part is dropped with nothing written: its
 * undrawn pixels are black, not the guest's (blit_write_back's comment).
 * Not gated by rt_alias_check as surface()'s overlap rule is: nothing more
 * is lost here than there, and a target left over the destination would
 * hide the blit's result from every later sample and flip. */
static void blit_retire(RenderTarget *rt, const char *why)
{
    if (rt_drop_if_stale(rt, why))
        return;
    if (rt->full)
        blit_write_back(rt, 0, 0, rt->w, rt->h);
    else if (rt->last_draw && s_blit_dropped++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target drawn in part, its pixels"
                " lost (%s): a 2D blit writes over it\n", rt->offset, rt->w, rt->h, why);
    if (s_retired++ < 20)
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target retired (%s): a 2D blit"
                " writes over it\n", rt->offset, rt->w, rt->h, why);
    rt_release(rt);
    s_sc_init = 0;   /* the state shadow may name the released view */
}

static int blit_gpu(const struct nv2a_pb_blit *b, RenderTarget *src)
{
    RenderTarget *dst = NULL, *free_rt = NULL, *lru = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_BOX box3;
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
        if (rt != dst && rt != src && rt->tex
                && nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, b->dst, b->dst_pitch * src->h))
            blit_retire(rt, "overlap");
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
            blit_retire(free_rt, "evict");
        }
        ID3D11Texture2D_GetDesc(src->tex, &td);
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &free_rt->tex)))
            return 0;
        if (FAILED(ID3D11Device_CreateRenderTargetView(
                    s_dev, (ID3D11Resource *)free_rt->tex, NULL, &free_rt->rtv))) {
            ID3D11Texture2D_Release(free_rt->tex);
            free_rt->tex = NULL;
            return 0;
        }
        s_rt_gen++;
        dst = free_rt;
        dst->offset = b->dst_offset;
        dst->addr = b->dst;
        dst->w = src->w;
        dst->h = src->h;
        dst->hw = src->hw;
        dst->hh = src->hh;
        dst->pad = src->pad;
        dst->n = src->n;
        dst->band = src->band;   /* GetDesc made it as tall as the source */
        dst->pitch = b->dst_pitch;
        dst->fmt = src->fmt;
        dst->full = src->full;   /* a whole copy: as covered as its source */
        fprintf(stderr, LOGP "surface 0x%08X: %ux%u render target (%ux%u host), the 2D"
                " blit copy of 0x%08X\n", dst->offset, dst->w, dst->h, dst->hw, dst->hh,
                src->offset);
    }
    box3.left = box[0];
    box3.top = box[1];
    box3.right = box[0] + box[4];
    box3.bottom = box[1] + box[5];
    box3.front = 0;
    box3.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(s_ctx, (ID3D11Resource *)dst->tex, 0, box[2],
                                              box[3], 0, (ID3D11Resource *)src->tex, 0, &box3);
    s_tick++;
    dst->last_use = s_tick;
    dst->last_draw = ++s_seq;
    dst->copy = 1;
    dst->copy_flip = (uint32_t)s_presents;
    /* Hor+: a whole copy holds the source's squeezed frame, as it holds its
     * pads (Metal's blit_gpu); a partial one lands in what the twin held,
     * which keeps its own. */
    if (whole)
        dst->squeeze = src->squeeze;
    /* Not marked drawn: the twin owns its guest bytes as of now, and a title
     * write after the blit, in this flip or later, makes it stale, so a
     * write-back never lands over that write (as Metal's rt_own_reset). */
    if (alias_check_on() && dst->pitch)
        nv2a_rt_own_reset(&dst->own, (const uint8_t *)xbox_GetMemoryOffset(), dst->addr,
                          dst->pitch, dst->h, (uint32_t)s_presents);
    return 1;
}

static void d3d11_on_blit(const struct nv2a_pb_blit *b)
{
    RenderTarget *src = NULL;
    uint64_t span = (uint64_t)(b->out_y + b->h) * b->dst_pitch;
    int i;

    if (!init()) {
        nv2a_pb_blit_guest(b);
        return;
    }
    for (i = 0; i < RT_MAX && !src; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && !((rt->addr ^ b->src) & 0x07FFFFFFu) && !rt_drop_if_stale(rt, "blit"))
            src = rt;
    }
    if (src && blit_gpu(b, src)) {
        s_blits_gpu++;
        return;
    }
    /* The rectangle the blit reads, not the whole target: the rest of a
     * target drawn in part is black, not the guest's. Read at another pitch,
     * the blit's bytes are not one rectangle of the target: the whole of a
     * full one, else nothing. */
    if (src && !(b->src_pitch == src->pitch
                     ? blit_write_back(src, b->in_x, b->in_y, b->w, b->h)
                     : src->full && blit_write_back(src, 0, 0, src->w, src->h)))
        src = NULL;   /* the guest bytes are all there is (the log says so) */
    for (i = 0; i < RT_MAX; i++) {
        RenderTarget *rt = &s_rt[i];
        if (rt->tex && rt != src
                && nv2a_rt_overlap(rt->addr, rt->pitch * rt->h, b->dst, (uint32_t)span))
            blit_retire(rt, "overlap");   /* a partial blit keeps the rest */
    }
    nv2a_pb_blit_guest(b);
    blit_tex_stale(b->dst, (uint32_t)span);
    s_blits_guest++;
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "2D blit 0x%08X -> 0x%08X %ux%u in guest memory%s\n",
                    b->src_offset, b->dst_offset, b->w, b->h,
                    src ? " (the source target written back)" : "");
    }
}

/* Every entry the executor makes runs inside the host's work bracket: on
 * Linux the presenter's close parks the ack thread at the next entry, so
 * exit() never tears DXVK down under an upload, a draw, a Map or the
 * occlusion settle on a long load frame. No-ops on
 * Windows. */
#define WORK_VOID(name, params, args)                                         \
    static void name##_w params                                               \
    {                                                                         \
        d3d11_host_work_begin();                                              \
        name args;                                                            \
        d3d11_host_work_end();                                                \
    }
#define WORK_INT(name, params, args)                                          \
    static int name##_w params                                                \
    {                                                                         \
        int r;                                                                \
        d3d11_host_work_begin();                                              \
        r = name args;                                                        \
        d3d11_host_work_end();                                                \
        return r;                                                             \
    }
WORK_VOID(d3d11_on_clear, (uint32_t param), (param))
WORK_VOID(d3d11_on_zclear, (uint32_t param), (param))
WORK_VOID(d3d11_on_draw, (const struct nv2a_pb_draw *d), (d))
WORK_VOID(d3d11_on_flip, (uint32_t surface, uint32_t pitch), (surface, pitch))
WORK_VOID(d3d11_on_zpass, (int enable), (enable))
WORK_VOID(d3d11_on_zpass_clear, (void), ())
WORK_INT(d3d11_on_report, (uint32_t va), (va))
WORK_VOID(d3d11_on_poll, (void), ())
WORK_INT(d3d11_on_report_pending, (void), ())
WORK_INT(d3d11_merge_placed, (int program), (program))
WORK_VOID(d3d11_on_blit, (const struct nv2a_pb_blit *b), (b))
WORK_VOID(d3d11_on_idle, (void), ())
#undef WORK_VOID
#undef WORK_INT

static const struct nv2a_pb_backend s_d3d11_backend = {
    d3d11_on_clear_w,
    d3d11_on_zclear_w,
    d3d11_on_draw_w,
    d3d11_on_flip_w,
    d3d11_on_zpass_w,
    d3d11_on_zpass_clear_w,
    d3d11_on_report_w,
    d3d11_on_poll_w,
    0,                  /* writes_back: presents and dumps from its swap chain */
    NULL,               /* sync_guest */
    1,                  /* merge_draws */
    d3d11_merge_placed_w,
    d3d11_on_blit_w,
    d3d11_on_report_pending_w,
    d3d11_on_idle_w,
};

/* For tests/d3d11_backend_smoke: the size of the target at a colour offset
 * and the part of it the last flip showed, 0 when there is none. */
int nv2a_pb_d3d11_shown(uint32_t offset, uint32_t *tw, uint32_t *th,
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

/* For tests/d3d11_backend_smoke: the host size of the target at a colour
 * offset (render.scale times its guest size), 0 when there is none. */
int nv2a_pb_d3d11_host_size(uint32_t offset, uint32_t *hw, uint32_t *hh)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset) {
            *hw = s_rt[i].hw;
            *hh = s_rt[i].hh;
            return 1;
        }
    return 0;
}

/* For tests/d3d11_backend_smoke: the swap chain's back-buffer size. */
void nv2a_pb_d3d11_back_size(uint32_t *w, uint32_t *h)
{
    *w = s_back_w;
    *h = s_back_h;
}

/* For tests/d3d11_backend_smoke: textures uploaded so far (a scale change
 * keeps the cache, so it uploads none). */
uint64_t nv2a_pb_d3d11_tex_uploads(void)
{
    return s_tex_uploads;
}

/* For tests/d3d11_backend_smoke: the back-buffer pixel the last flip read,
 * 0xAARRGGBB, at the point the previous call set (0xDEADBEEF before a flip
 * has read one there); then (x, y) is the point the next flips read, and
 * (-1, -1) stops the reads (each is a copy and a Map stall per flip). */
uint32_t nv2a_pb_d3d11_back_pixel(int x, int y)
{
    uint32_t px = s_probe_px;
    if (x != s_probe_x || y != s_probe_y)
        s_probe_px = 0xDEADBEEFu;
    s_probe_x = x;
    s_probe_y = y;
    return px;
}

/* For tests/d3d11_backend_smoke: the pixel at guest (x, y) of the target
 * at a colour offset, 0xAARRGGBB, or 0xDEADBEEF when there is none. */
uint32_t nv2a_pb_d3d11_pixel(uint32_t offset, int x, int y)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset)
            return read_pixel(&s_rt[i], x, y);
    return 0xDEADBEEFu;
}

/* For tests/d3d11_backend_smoke: the host texel (hx, hy) of the target at a
 * colour offset, pads included, or 0xDEADBEEF when there is none. */
uint32_t nv2a_pb_d3d11_host_pixel(uint32_t offset, uint32_t hx, uint32_t hy)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset)
            return hx < s_rt[i].hw && hy < s_rt[i].hh ? read_tex_pixel(s_rt[i].tex, hx, hy)
                                                       : 0xDEADBEEFu;
    return 0xDEADBEEFu;
}

/* For tests/d3d11_backend_smoke: blits copied on the GPU and in guest
 * memory, targets written back by a blit, and the live targets. */
void nv2a_pb_d3d11_blit_stats(uint64_t *gpu, uint64_t *guest, uint64_t *writebacks,
                              unsigned *targets)
{
    int i;
    *gpu = s_blits_gpu;
    *guest = s_blits_guest;
    *writebacks = s_blit_writebacks;
    *targets = 0;
    for (i = 0; i < RT_MAX; i++)
        *targets += s_rt[i].tex != NULL;
}

/* For tests/d3d11_backend_smoke: the target at a colour offset as the Hor+
 * copy rule sees it: -1 none, 0 not a blit copy (or drawn into since), 1
 * a copy a blit filled this flip, 2 one from an earlier flip. */
int nv2a_pb_d3d11_copy_state(uint32_t offset)
{
    int i;
    for (i = 0; i < RT_MAX; i++)
        if (s_rt[i].tex && s_rt[i].offset == offset)
            return !s_rt[i].copy ? 0 : s_rt[i].copy_flip == (uint32_t)s_presents ? 1 : 2;
    return -1;
}

const struct nv2a_pb_backend *nv2a_pb_d3d11_backend(void)
{
    return &s_d3d11_backend;
}

/* RECOMP_PB_BACKEND=d3d11 routes the executor here. Called once from the
 * executor's first method, on the ack thread. */
void nv2a_pb_d3d11_register_from_env(void)
{
    if (pb_backend_is("d3d11")) {
        const char *b = recomp_env(RENV_PB_BACKEND);
        nv2a_pb_set_backend(&s_d3d11_backend);
        fprintf(stderr, LOGP "RECOMP_PB_BACKEND=d3d11%s: executor draws through D3D11\n",
                (b && *b) ? "" : " (this build's default)");
    }
}

#endif /* _WIN32 || XBOXRECOMP_DXVK_NATIVE */
