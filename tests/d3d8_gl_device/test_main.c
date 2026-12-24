/* The OpenGL D3D8 device, driven the way a title drives it: every call has a
 * body, a picture lands on the pixels it was meant for, and what the device
 * hands out can be used and let go of. */
#include "d3d8_xbox.h"

#include <SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 16, H = 12 };
#define BLACK 0x000000u
#define RED   0xFF0000u
#define GREEN 0x00FF00u
#define BLUE  0x0000FFu
#define WHITE 0xFFFFFFu
#define OPAQUE 0xFF000000u

static IDirect3DDevice8 *dev;
static int failures;

#define CHECK(cond, ...) do { \
        if (!(cond)) { failures++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); puts(""); } \
    } while (0)
#define D(call, ...) dev->lpVtbl->call(dev, ##__VA_ARGS__)

typedef struct { float x, y, z, rhw; DWORD color; } Vtx;            /* XYZRHW | DIFFUSE */
typedef struct { float x, y, z, rhw; DWORD color; float u, v; } TVtx; /* ... | TEX1 */

static uint32_t shot[H][W];

/* The window as the title reads it: 0xRRGGBB, top row first. */
static void take_shot(void)
{
    IDirect3DSurface8 *s = NULL;
    D3DLOCKED_RECT lr;
    memset(shot, 0xAA, sizeof(shot));
    if (FAILED(D(GetBackBuffer, 0, 0, &s)) || !s) return;
    if (SUCCEEDED(s->lpVtbl->LockRect(s, &lr, NULL, D3DLOCK_READONLY))) {
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                shot[y][x] = *(uint32_t *)((BYTE *)lr.pBits + y * lr.Pitch + x * 4) & 0xFFFFFFu;
        s->lpVtbl->UnlockRect(s);
    }
    s->lpVtbl->Release(s);
}

/* The rectangle x1..x2, y1..y2 has one colour and the rest another. */
static int is_box(int x1, int y1, int x2, int y2, uint32_t in, uint32_t out)
{
    take_shot();
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint32_t want = x >= x1 && x < x2 && y >= y1 && y < y2 ? in : out;
            if (shot[y][x] != want) {
                printf("  pixel %d,%d is %06X, not %06X\n", x, y, shot[y][x], want);
                return 0;
            }
        }
    return 1;
}

static void clear(uint32_t rgb)
{
    D(Clear, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, OPAQUE | rgb, 1.0f, 0);
}

/* Pixel x is centred on x, so pixels x1 up to x2 lie between x1-0.5 and x2-0.5. */
static void box(Vtx v[4], float x1, float y1, float x2, float y2, float z, uint32_t rgb)
{
    const Vtx q[4] = {
        { x1 - 0.5f, y1 - 0.5f, z, 1.0f, OPAQUE | rgb }, { x2 - 0.5f, y1 - 0.5f, z, 1.0f, OPAQUE | rgb },
        { x2 - 0.5f, y2 - 0.5f, z, 1.0f, OPAQUE | rgb }, { x1 - 0.5f, y2 - 0.5f, z, 1.0f, OPAQUE | rgb },
    };
    memcpy(v, q, sizeof(q));
}

static void test_slots(void)
{
    void *const *slot = (void *const *)(const void *)dev->lpVtbl;
    for (size_t i = 0; i < sizeof(IDirect3DDevice8Vtbl) / sizeof(void *); i++)
        CHECK(slot[i] != NULL, "device call %zu leads nowhere", i);
    if (failures) exit(1);      /* the rest would jump to address 0 */

    IDirect3DCubeTexture8 *cube = (IDirect3DCubeTexture8 *)&cube;
    IDirect3DVolumeTexture8 *vol = (IDirect3DVolumeTexture8 *)&vol;
    DWORD *push = (DWORD *)&push;
    IDirect3D8 *d3d = NULL;
    CHECK(FAILED(D(CreateCubeTexture, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &cube)) && !cube, "cube texture");
    CHECK(FAILED(D(CreateVolumeTexture, 4, 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &vol)) && !vol, "volume texture");
    CHECK(FAILED(D(BeginPush, 16, &push)) && !push, "BeginPush says yes and gives no buffer");
    CHECK(SUCCEEDED(D(GetDirect3D, &d3d)) && d3d, "GetDirect3D");
}

static void test_window_surfaces(void)
{
    IDirect3DSurface8 *rt = NULL, *z = NULL, *other = NULL;
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT lr;
    D3DVIEWPORT8 vp;

    D(GetRenderTarget, &rt);
    D(GetDepthStencilSurface, &z);
    CHECK(rt && z, "no surface for the window");
    if (!rt || !z) return;
    rt->lpVtbl->GetDesc(rt, &desc);
    CHECK(desc.Width == W && desc.Height == H, "the window is %ux%u", desc.Width, desc.Height);

    /* The usual round: draw elsewhere for a while, then come back. */
    CHECK(SUCCEEDED(D(CreateRenderTarget, 8, 8, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, TRUE, &other)), "CreateRenderTarget");
    CHECK(FAILED(D(SetRenderTarget, other, NULL)), "drawing to a texture is not there yet, but no error");
    CHECK(SUCCEEDED(D(SetRenderTarget, rt, z)), "going back to the window");
    if (other) other->lpVtbl->Release(other);

    /* What the title writes into the window is seen there. */
    clear(BLUE);
    if (SUCCEEDED(rt->lpVtbl->LockRect(rt, &lr, NULL, 0))) {
        *(uint32_t *)((BYTE *)lr.pBits + 3 * lr.Pitch + 5 * 4) = OPAQUE | RED;
        rt->lpVtbl->UnlockRect(rt);
    }
    CHECK(is_box(5, 3, 6, 4, RED, BLUE), "a pixel written into the window");

    /* The same picture through GL itself, whose rows count from the bottom. */
    void (*read_pixels)(int, int, int, int, unsigned, unsigned, void *) =
        (void (*)(int, int, int, int, unsigned, unsigned, void *))SDL_GL_GetProcAddress("glReadPixels");
    BYTE px[4] = { 0 };
    read_pixels(5, H - 1 - 3, 1, 1, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, px);
    CHECK(px[0] == 255 && px[2] == 0, "the picture is upside down");

    CHECK(z->lpVtbl->Release(z) == 1 && rt->lpVtbl->Release(rt) == 1, "the device lost its own surfaces");

    memset(&vp, 0xAA, sizeof(vp));
    D(GetViewport, &vp);
    CHECK(vp.X == 0 && vp.Y == 0 && vp.Width == W && vp.Height == H && vp.MaxZ == 1.0f, "viewport before it is set");
}

static void test_clear(void)
{
    const D3DRECT r[2] = { { 1, 1, 3, 2 }, { 2, 1, 5, 2 } };
    const D3DVIEWPORT8 right = { 10, 0, 6, H, 0.0f, 1.0f }, all = { 0, 0, W, H, 0.0f, 1.0f };
    clear(BLACK);
    D(Clear, 2, r, D3DCLEAR_TARGET, GREEN, 1.0f, 0);
    CHECK(is_box(1, 1, 5, 2, GREEN, BLACK), "Clear with rectangles");
    clear(BLACK);
    D(SetViewport, &right);
    clear(RED);
    D(SetViewport, &all);
    CHECK(is_box(10, 0, 16, H, RED, BLACK), "Clear leaves the viewport");
}

static void test_draw(void)
{
    static const D3DVIEWPORT8 part = { 4, 2, 8, 8, 0.0f, 1.0f }, all = { 0, 0, W, H, 0.0f, 1.0f };
    static const uint16_t quad[4] = { 100, 101, 102, 103 }, tri[6] = { 100, 101, 102, 100, 102, 103 };
    IDirect3DVertexBuffer8 *vb = NULL;
    IDirect3DIndexBuffer8 *ib = NULL;
    Vtx v[104], fan[4];
    BYTE *p;

    D(SetTexture, 0, NULL);
    D(SetRenderState, D3DRS_CULLMODE, D3DCULL_NONE);
    D(SetVertexShader, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

    clear(BLACK);
    box(fan, 2, 1, 5, 3, 0.5f, RED);
    CHECK(D(DrawPrimitiveUP, D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vtx)) == 0, "draw");
    CHECK(is_box(2, 1, 5, 3, RED, BLACK), "2D vertices are pixels");

    clear(BLACK);
    D(SetViewport, &part);
    D(DrawPrimitiveUP, D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vtx));
    D(SetViewport, &all);
    CHECK(is_box(4, 2, 5, 3, RED, BLACK), "a viewport cuts 2D vertices off, it does not move them");

    clear(BLACK);
    D(DrawPrimitiveUP, D3DPT_QUADLIST, 1, fan, sizeof(Vtx));
    CHECK(is_box(2, 1, 5, 3, RED, BLACK), "a quad");

    /* Two draws, each one nearer than the last, and one behind both; z may be
     * anything from 0 to 1. */
    clear(BLACK);
    box(fan, 0, 0, 9, 9, 1.0f, BLUE);  D(DrawPrimitiveUP, D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vtx));
    box(fan, 0, 0, 9, 9, 0.0f, GREEN); D(DrawPrimitiveUP, D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vtx));
    box(fan, 0, 0, 9, 9, 0.5f, RED);   D(DrawPrimitiveUP, D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vtx));
    CHECK(is_box(0, 0, 9, 9, GREEN, BLACK), "depth of 2D vertices");

    clear(WHITE);
    D(SetRenderState, D3DRS_ALPHABLENDENABLE, TRUE);
    D(SetRenderState, D3DRS_SRCBLEND, D3DBLEND_ONE);
    D(SetRenderState, D3DRS_DESTBLEND, D3DBLEND_ONE);
    D(SetRenderState, D3DRS_BLENDOP, 3);        /* what is there, less what is drawn */
    box(fan, 2, 1, 5, 3, 0.5f, RED);
    D(DrawPrimitiveUP, D3DPT_TRIANGLEFAN, 2, fan, sizeof(Vtx));
    D(SetRenderState, D3DRS_BLENDOP, 1);
    D(SetRenderState, D3DRS_ALPHABLENDENABLE, FALSE);
    CHECK(is_box(2, 1, 5, 3, WHITE & ~RED, WHITE), "blend operation");

    /* Transformed vertices: D3D sees z from 0 to w, nothing in front of it. */
    static const struct { float x, y, z; DWORD c; } near_cut[6] = {
        { -1, 1, -0.5f, OPAQUE | RED }, { 1, 1, -0.5f, OPAQUE | RED }, { 1, -1, -0.5f, OPAQUE | RED },
        { -1, 1, 0.5f, OPAQUE | GREEN }, { 1, 1, 0.5f, OPAQUE | GREEN }, { 1, -1, 0.5f, OPAQUE | GREEN },
    };
    clear(BLACK);
    D(SetVertexShader, D3DFVF_XYZ | D3DFVF_DIFFUSE);
    D(DrawPrimitiveUP, D3DPT_TRIANGLELIST, 2, near_cut, sizeof(near_cut[0]));
    D(SetVertexShader, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    take_shot();
    CHECK(shot[1][W - 2] == GREEN, "drawn in front of the near plane (%06X)", shot[1][W - 2]);

    /* Indices count from the base vertex, and only reach vertices 100 to 103. */
    memset(v, 0, sizeof(v));
    box(v + 100, 6, 4, 9, 9, 0.5f, RED);
    clear(BLACK);
    D(DrawIndexedPrimitiveUP, D3DPT_TRIANGLELIST, 100, 4, 2, tri, D3DFMT_INDEX16, v, sizeof(Vtx));
    CHECK(is_box(6, 4, 9, 9, RED, BLACK), "indexed draw whose first vertex is 100");
    clear(BLACK);
    D(DrawIndexedPrimitiveUP, D3DPT_QUADLIST, 100, 4, 1, quad, D3DFMT_INDEX16, v, sizeof(Vtx));
    CHECK(is_box(6, 4, 9, 9, RED, BLACK), "indexed quad");

    D(CreateVertexBuffer, 104 * sizeof(Vtx), 0, 0, D3DPOOL_DEFAULT, &vb);
    D(CreateIndexBuffer, sizeof(tri), 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib);
    vb->lpVtbl->Lock(vb, 0, 0, &p, 0); memcpy(p, v, sizeof(v)); vb->lpVtbl->Unlock(vb);
    ib->lpVtbl->Lock(ib, 0, 0, &p, 0);
    for (int i = 0; i < 6; i++) ((uint16_t *)p)[i] = (uint16_t)(tri[i] - 60);
    ib->lpVtbl->Unlock(ib);
    D(SetStreamSource, 0, vb, sizeof(Vtx));
    D(SetIndices, ib, 60);
    clear(BLACK);
    CHECK(D(DrawIndexedPrimitive, D3DPT_TRIANGLELIST, 0, 0, 0, 2) == 0, "indexed draw");
    CHECK(is_box(6, 4, 9, 9, RED, BLACK), "base vertex index");
    clear(BLACK);
    D(DrawPrimitive, D3DPT_QUADLIST, 100, 1);
    CHECK(is_box(6, 4, 9, 9, RED, BLACK), "quad from a vertex buffer");
    CHECK(FAILED(D(DrawPrimitive, D3DPT_TRIANGLELIST, 102, 1)), "draw past the end of the vertices");
    CHECK(FAILED(D(DrawIndexedPrimitive, D3DPT_TRIANGLELIST, 0, 0, 3, 2)), "draw past the end of the indices");
    D(SetIndices, ib, 64);
    CHECK(FAILED(D(DrawIndexedPrimitive, D3DPT_TRIANGLELIST, 0, 0, 0, 2)), "indices past the end of the vertices");

    /* Bound resources may be let go of, and Get returns a reference. */
    IDirect3DVertexBuffer8 *vb2 = NULL;
    IDirect3DIndexBuffer8 *ib2 = NULL;
    UINT stride = 0, base = 0;
    CHECK(vb->lpVtbl->Release(vb) == 1 && ib->lpVtbl->Release(ib) == 1, "the device does not hold what is bound");
    D(GetStreamSource, 0, &vb2, &stride);
    D(GetIndices, &ib2, &base);
    CHECK(vb2 == vb && stride == sizeof(Vtx) && ib2 == ib && base == 64, "what is bound");
    CHECK(vb2->lpVtbl->Release(vb2) == 1 && ib2->lpVtbl->Release(ib2) == 1, "Get without a reference");
    D(SetStreamSource, 0, NULL, 0);
    D(SetIndices, NULL, 0);
    CHECK(FAILED(D(DrawPrimitive, D3DPT_TRIANGLELIST, 0, 1)), "draw without vertices");
}

/* Draw the texture over x1..x2, y1..y2, black behind it. */
static void draw_tex(IDirect3DTexture8 *t, float x2, float y2)
{
    const TVtx q[4] = {
        { -0.5f, -0.5f, 0, 1, OPAQUE | WHITE, 0, 0 },           { x2 - 0.5f, -0.5f, 0, 1, OPAQUE | WHITE, 1, 0 },
        { x2 - 0.5f, y2 - 0.5f, 0, 1, OPAQUE | WHITE, 1, 1 },   { -0.5f, y2 - 0.5f, 0, 1, OPAQUE | WHITE, 0, 1 },
    };
    clear(BLACK);
    D(SetVertexShader, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    D(SetTexture, 0, (IDirect3DBaseTexture8 *)t);
    D(DrawPrimitiveUP, D3DPT_QUADLIST, 1, q, sizeof(TVtx));
    take_shot();
}

static void test_formats(void)
{
    /* One texel of each format, and what it looks like blended over black:
     * red with half the green, alpha 0xCC where the format has any. */
    static const struct { const char *name; BYTE fmt, lin, bytes; uint32_t texel, rgb; } f[] = {
        { "A8R8G8B8", D3DFMT_A8R8G8B8, D3DFMT_LIN_A8R8G8B8, 4, 0xCCFF8000u, 0xCC6600 },
        { "X8R8G8B8", D3DFMT_X8R8G8B8, D3DFMT_LIN_X8R8G8B8, 4, 0x00FF8000u, 0xFF8000 },
        { "A8B8G8R8", D3DFMT_A8B8G8R8, D3DFMT_LIN_A8B8G8R8, 4, 0xCC0080FFu, 0xCC6600 },
        { "B8G8R8A8", D3DFMT_B8G8R8A8, D3DFMT_LIN_B8G8R8A8, 4, 0x0080FFCCu, 0xCC6600 },
        { "R8G8B8A8", D3DFMT_R8G8B8A8, D3DFMT_LIN_R8G8B8A8, 4, 0xFF8000CCu, 0xCC6600 },
        { "R5G6B5",   D3DFMT_R5G6B5,   D3DFMT_LIN_R5G6B5,   2, 0xFC00u,     0xFF8200 },
        { "A1R5G5B5", D3DFMT_A1R5G5B5, D3DFMT_LIN_A1R5G5B5, 2, 0xFE00u,     0xFF8400 },
        { "A1 = 0",   D3DFMT_A1R5G5B5, D3DFMT_LIN_A1R5G5B5, 2, 0x7E00u,     0x000000 },
        { "X1R5G5B5", D3DFMT_X1R5G5B5, D3DFMT_LIN_X1R5G5B5, 2, 0x7E00u,     0xFF8400 },
        { "A4R4G4B4", D3DFMT_A4R4G4B4, D3DFMT_LIN_A4R4G4B4, 2, 0xCF80u,     0xCC6D00 },
        { "A8L8",     D3DFMT_A8L8,     D3DFMT_LIN_A8L8,     2, 0xCC80u,     0x666666 },
        { "L8",       D3DFMT_L8,       D3DFMT_LIN_L8,       1, 0x80u,       0x808080 },
        { "AL8",      D3DFMT_AL8,      D3DFMT_LIN_AL8,      1, 0x80u,       0x404040 },
        { "A8",       D3DFMT_A8,       D3DFMT_LIN_A8,       1, 0x80u,       0x808080 },
    };
    D(SetRenderState, D3DRS_ALPHABLENDENABLE, TRUE);
    D(SetRenderState, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    D(SetRenderState, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++)
        for (int lin = 0; lin < 2; lin++) {
            IDirect3DTexture8 *t = NULL;
            D3DLOCKED_RECT lr;
            /* The texel sits at x = 2, y = 1 of a 4x4 texture: the sixth in
             * rows, the seventh when x and y are interleaved. */
            D(CreateTexture, 4, 4, 1, 0, (D3DFORMAT)(lin ? f[i].lin : f[i].fmt), D3DPOOL_DEFAULT, &t);
            t->lpVtbl->LockRect(t, 0, &lr, NULL, 0);
            CHECK(lr.Pitch == 4 * f[i].bytes, "%s: a row is %d bytes", f[i].name, (int)lr.Pitch);
            memcpy((BYTE *)lr.pBits + 6 * f[i].bytes, &f[i].texel, f[i].bytes);
            t->lpVtbl->UnlockRect(t, 0);
            draw_tex(t, 4, 4);
            for (int c = 0; c < 24; c += 8) {
                int got = (shot[1][2] >> c) & 0xFF, want = (f[i].rgb >> c) & 0xFF;
                CHECK(abs(got - want) <= 1, "%s%s: %06X, not %06X", lin ? "LIN_" : "", f[i].name, shot[1][2], f[i].rgb);
            }
            CHECK(shot[1][1] == BLACK && shot[2][1] == BLACK, "%s: it is in the wrong place", f[i].name);
            D(SetTexture, 0, NULL);
            CHECK(t->lpVtbl->Release(t) == 0, "%s: a reference is left", f[i].name);
        }

    /* DXT1: one block, red above and blue below; and a 1x1 level is a block too. */
    static const BYTE dxt1[8] = { 0x00, 0xF8, 0x1F, 0x00, 0x00, 0x00, 0x55, 0x55 };
    IDirect3DTexture8 *t = NULL;
    D3DLOCKED_RECT lr, last;
    D(CreateTexture, 4, 4, 0, 0, D3DFMT_DXT1, D3DPOOL_DEFAULT, &t);
    CHECK(t->lpVtbl->GetLevelCount(t) == 3, "a full chain of 4x4 has %u levels", (unsigned)t->lpVtbl->GetLevelCount(t));
    t->lpVtbl->LockRect(t, 0, &lr, NULL, 0);
    t->lpVtbl->LockRect(t, 2, &last, NULL, 0);
    CHECK(lr.Pitch == 8 && last.Pitch == 8 && (BYTE *)last.pBits == (BYTE *)lr.pBits + 16, "DXT1 levels");
    memcpy(lr.pBits, dxt1, sizeof(dxt1));
    t->lpVtbl->UnlockRect(t, 0);
    draw_tex(t, 4, 4);
    CHECK(shot[0][0] == RED && shot[1][3] == RED && shot[2][0] == BLUE && shot[3][3] == BLUE,
          "DXT1: %06X above, %06X below", shot[0][0], shot[3][3]);
    D(SetTexture, 0, NULL);
    t->lpVtbl->Release(t);
    D(SetRenderState, D3DRS_ALPHABLENDENABLE, FALSE);
}

static void fill(IDirect3DTexture8 *t, UINT level, int texels, uint32_t rgb)
{
    D3DLOCKED_RECT lr;
    t->lpVtbl->LockRect(t, level, &lr, NULL, 0);
    for (int i = 0; i < texels; i++) ((uint32_t *)lr.pBits)[i] = OPAQUE | rgb;
    t->lpVtbl->UnlockRect(t, level);
}

static void test_texture(void)
{
    IDirect3DTexture8 *t = NULL;
    IDirect3DBaseTexture8 *bound = NULL;
    IDirect3DSurface8 *s = NULL;
    D3DLOCKED_RECT lr, sub;
    const RECT r = { 3, 2, 5, 4 };

    /* Every level has memory of its own, and is used when it is asked for. */
    D(CreateTexture, 8, 8, 2, 0, D3DFMT_LIN_A8R8G8B8, D3DPOOL_DEFAULT, &t);
    fill(t, 0, 64, RED);
    fill(t, 1, 16, GREEN);
    D(SetTextureStageState, 0, D3DTSS_MIPFILTER, D3DTEXF_POINT);
    draw_tex(t, 8, 8);
    CHECK(shot[7][7] == RED, "level 0: %06X", shot[7][7]);
    draw_tex(t, 4, 4);
    CHECK(shot[3][3] == GREEN, "level 1: %06X", shot[3][3]);
    D(SetTextureStageState, 0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    CHECK(FAILED(t->lpVtbl->LockRect(t, 2, &lr, NULL, 0)), "locked a level that is not there");

    /* Part of a level, and a level as a surface, are that level's memory. */
    t->lpVtbl->LockRect(t, 0, &lr, NULL, 0);
    t->lpVtbl->LockRect(t, 0, &sub, &r, 0);
    CHECK((BYTE *)sub.pBits == (BYTE *)lr.pBits + 2 * lr.Pitch + 3 * 4, "a locked rectangle");
    t->lpVtbl->LockRect(t, 1, &lr, NULL, 0);
    t->lpVtbl->GetSurfaceLevel(t, 1, &s);
    CHECK(s && SUCCEEDED(s->lpVtbl->LockRect(s, &sub, NULL, 0)) && sub.pBits == lr.pBits, "a level as a surface");
    if (s) s->lpVtbl->Release(s);

    /* Clamped, the edge texel goes on; wrapped, the picture starts again. */
    const TVtx far_right[4] = {
        { -0.5f, -0.5f, 0, 1, OPAQUE | WHITE, 1.0f, 0 }, { 7.5f, -0.5f, 0, 1, OPAQUE | WHITE, 2.0f, 0 },
        { 7.5f, 7.5f, 0, 1, OPAQUE | WHITE, 2.0f, 1 },   { -0.5f, 7.5f, 0, 1, OPAQUE | WHITE, 1.0f, 1 },
    };
    t->lpVtbl->LockRect(t, 0, &lr, NULL, 0);
    for (int y = 0; y < 8; y++) ((uint32_t *)((BYTE *)lr.pBits + y * lr.Pitch))[7] = OPAQUE | BLUE;
    t->lpVtbl->UnlockRect(t, 0);
    D(DrawPrimitiveUP, D3DPT_QUADLIST, 1, far_right, sizeof(TVtx));
    take_shot();
    CHECK(shot[0][0] == RED && shot[0][7] == BLUE, "wrap: %06X %06X", shot[0][0], shot[0][7]);
    D(SetTextureStageState, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
    D(DrawPrimitiveUP, D3DPT_QUADLIST, 1, far_right, sizeof(TVtx));
    take_shot();
    CHECK(shot[0][0] == BLUE && shot[0][7] == BLUE, "clamp: %06X %06X", shot[0][0], shot[0][7]);
    D(SetTextureStageState, 0, D3DTSS_ADDRESSU, D3DTADDRESS_WRAP);

    /* The title lets go of a texture it still draws with. */
    CHECK(t->lpVtbl->Release(t) == 1, "the device does not hold the texture");
    D(GetTexture, 0, &bound);
    CHECK(bound == (IDirect3DBaseTexture8 *)t && bound->lpVtbl->Release(bound) == 1, "GetTexture");
    draw_tex(t, 8, 8);
    CHECK(shot[0][0] == RED, "drawing with it");
    D(SetTexture, 0, NULL);

    /* A format it cannot show is left out, with room for whatever is written. */
    D(CreateTexture, 4, 4, 1, 0, D3DFMT_A32B32G32R32F, D3DPOOL_DEFAULT, &t);
    t->lpVtbl->LockRect(t, 0, &lr, NULL, 0);
    CHECK(lr.Pitch >= 4 * 16, "too little room for the widest texels");
    memset(lr.pBits, 0xFF, 4 * 4 * 16);
    t->lpVtbl->UnlockRect(t, 0);
    draw_tex(t, 4, 4);
    CHECK(shot[0][0] == WHITE, "a texture that cannot be shown: %06X", shot[0][0]);
    D(SetTexture, 0, NULL);
    t->lpVtbl->Release(t);

    /* An image surface keeps what is written into it. */
    D(CreateImageSurface, 8, 8, D3DFMT_X8R8G8B8, &s);
    CHECK(s != NULL, "CreateImageSurface");
    if (!s) return;
    s->lpVtbl->LockRect(s, &lr, NULL, 0);
    ((uint32_t *)lr.pBits)[63] = 0x12345678u;
    s->lpVtbl->UnlockRect(s);
    s->lpVtbl->LockRect(s, &sub, NULL, D3DLOCK_READONLY);
    CHECK(((uint32_t *)sub.pBits)[63] == 0x12345678u, "an image surface");
    s->lpVtbl->UnlockRect(s);
    CHECK(s->lpVtbl->Release(s) == 0, "image surface: a reference is left");
}

static void test_gamma(void)
{
    D3DGAMMARAMP r, back;
    memset(&r, 0xAA, sizeof(r));
    D(GetGammaRamp, &r);
    CHECK(r.red[0] == 0 && r.green[128] == 128 * 257 && r.blue[255] == 0xFFFF, "the ramp before one is set");
    r.red[7] = 1234;
    D(SetGammaRamp, 0, &r);
    D(GetGammaRamp, &back);
    CHECK(memcmp(&r, &back, sizeof(r)) == 0, "the ramp that was set");
}

int main(void)
{
    D3DPRESENT_PARAMETERS pp;
    IDirect3D8 *d3d = xbox_Direct3DCreate8(0);

    CHECK(xbox_GetD3DDevice() == NULL, "a device before there is one");
    memset(&pp, 0, sizeof(pp));
    pp.BackBufferWidth = W;
    pp.BackBufferHeight = H;

    /* No window needed where SDL can draw without one; else the host's own. */
    setenv("SDL_VIDEODRIVER", "offscreen", 0);
    if (FAILED(d3d->lpVtbl->CreateDevice(d3d, 0, 0, NULL, 0, &pp, &dev))) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        unsetenv("SDL_VIDEODRIVER");
        if (FAILED(d3d->lpVtbl->CreateDevice(d3d, 0, 0, NULL, 0, &pp, &dev))) {
            puts("SKIP: no OpenGL 3.3 on this host");
            return failures ? 1 : 77;
        }
    }
    CHECK(xbox_GetD3DDevice() == dev, "xbox_GetD3DDevice");

    test_slots();
    test_window_surfaces();
    test_clear();
    test_draw();
    test_formats();
    test_texture();
    test_gamma();
    puts(failures ? "FAILED" : "OK");
    return failures != 0;
}
