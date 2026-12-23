/*
 * One frame of the push buffer test, through the 2D translator.
 *
 * pgraph_d3d11_method() had method numbers of its own, eight of them wrong:
 * it waited for a clear at 0x01D0, which the NV2A has at 0x1D94, so the screen
 * was never cleared. The push buffer test read its addresses from one title.
 *
 * The device here only notes what it is asked for, and there is no guest
 * memory: the test must not need any.
 */
#include "nv2a/nv2a_state.h"
#include "nv2a/nv2a_regs.h"
#include "nv2a/nv2a_pgraph_d3d11.h"
#include "d3d/d3d8_xbox.h"

#include <stdio.h>
#include <string.h>

void nv2a_pb_test_set_active(int active);
void nv2a_pb_test_frame(void);
IDirect3DDevice8 *xbox_GetD3DDevice(void);

ptrdiff_t g_xbox_mem_offset;    /* nv2a_mmio_hook.c wants one; none here */

static int failures;
static int clears, draws;
static DWORD clear_flags, clear_color;
static D3DPRIMITIVETYPE draw_type;
static UINT draw_count, draw_stride;
static uint32_t drawn[64];

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static HRESULT __stdcall dev_clear(IDirect3DDevice8 *d, DWORD n, const D3DRECT *r,
                                   DWORD flags, D3DCOLOR color, float z, DWORD s)
{
    (void)d; (void)n; (void)r; (void)z; (void)s;
    clears++; clear_flags = flags; clear_color = color;
    return 0;
}

static HRESULT __stdcall dev_draw(IDirect3DDevice8 *d, D3DPRIMITIVETYPE type,
                                  UINT count, const void *data, UINT stride)
{
    (void)d;
    draws++; draw_type = type; draw_count = count; draw_stride = stride;
    memcpy(drawn, data, 3 * stride);
    return 0;
}

static HRESULT __stdcall dev_scene(IDirect3DDevice8 *d) { (void)d; return 0; }
static HRESULT __stdcall dev_shader(IDirect3DDevice8 *d, DWORD h)
{ (void)d; (void)h; return 0; }
static HRESULT __stdcall dev_state(IDirect3DDevice8 *d, D3DRENDERSTATETYPE s, DWORD v)
{ (void)d; (void)s; (void)v; return 0; }
static HRESULT __stdcall dev_texture(IDirect3DDevice8 *d, DWORD s, IDirect3DBaseTexture8 *t)
{ (void)d; (void)s; (void)t; return 0; }
static HRESULT __stdcall dev_stage(IDirect3DDevice8 *d, DWORD s,
                                   D3DTEXTURESTAGESTATETYPE t, DWORD v)
{ (void)d; (void)s; (void)t; (void)v; return 0; }

static const IDirect3DDevice8Vtbl vtbl = {
    .Clear = dev_clear, .DrawPrimitiveUP = dev_draw, .BeginScene = dev_scene,
    .SetVertexShader = dev_shader, .SetRenderState = dev_state,
    .SetTexture = dev_texture, .SetTextureStageState = dev_stage,
};
static IDirect3DDevice8 device = { &vtbl };

IDirect3DDevice8 *xbox_GetD3DDevice(void) { return &device; }

int main(void)
{
    static uint8_t vram[4096], ramin[4096];
    NV2AState *nv2a = nv2a_init_standalone(vram, sizeof vram, ramin, sizeof ramin);
    int i;

    pgraph_d3d11_init();
    nv2a_pb_test_set_active(1);
    nv2a_pb_test_frame();
    pgraph_d3d11_flush();

    check(clears == 1, "the frame is cleared, once");
    check(clear_flags == (D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL),
          "color, depth and stencil");
    check((clear_color >> 24) == 0xFF && (clear_color & 0xFFFFFF) != 0,
          "in the color the frame set, not the default black");
    check(draws == 1 && draw_type == D3DPT_TRIANGLELIST && draw_count == 1,
          "one triangle is drawn");
    check(draw_stride == 28 && drawn[4] == 0xFFFF0000u &&
          drawn[7 + 4] == 0xFF00FF00u && drawn[14 + 4] == 0xFF0000FFu,
          "with a red, a green and a blue corner");

    /* A strip of quads has the vertex order of a triangle strip. */
    pgraph_method(nv2a, 0, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_QUAD_STRIP);
    for (i = 0; i < 4 * 5; i++)
        pgraph_method(nv2a, 0, NV097_INLINE_ARRAY, 0);
    pgraph_method(nv2a, 0, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
    check(draws == 2 && draw_type == D3DPT_TRIANGLESTRIP && draw_count == 2,
          "a quad strip is drawn as a triangle strip");

    pgraph_method(nv2a, 0, NV097_CLEAR_SURFACE, NV097_CLEAR_SURFACE_Z);
    check(clears == 2 && clear_flags == D3DCLEAR_ZBUFFER,
          "a clear of the depth alone leaves the color");

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
