/*
 * NV2A Push Buffer Test
 *
 * Generates the NV2A commands of a frame, then parses and dispatches them, to
 * validate the command parser → PGRAPH method dispatch pipeline. It uses a
 * buffer of its own, so it works with any title and changes nothing in guest
 * memory.
 *
 * Phase 1: Basic commands (NOP, surface setup, clear)
 * Phase 2: Full frame sequence (viewport, transforms, clear color,
 *          begin/end draw, inline vertex data)
 */

#include "nv2a_state.h"
#include <stdio.h>
#include <math.h>

#include "nv2a_regs.h"

/* Push buffer command encoding */
#define PB_METHOD_INC(subchannel, method, count) \
    (((count) << 18) | ((subchannel) << 13) | (method))
#define PB_METHOD_NON_INC(subchannel, method, count) \
    (0x40000000 | ((count) << 18) | ((subchannel) << 13) | (method))

/* Float-as-uint32 helper */
static uint32_t f2u(float f) {
    union { float f; uint32_t u; } x;
    x.f = f;
    return x.u;
}

static int g_pb_test_frame = 0;
static int g_pb_test_active = 0;

/*
 * Generate a complete frame of NV2A commands.
 * This mimics what the Xbox D3D8 runtime would generate for:
 *   1. Set viewport (640x480)
 *   2. Set clear color (cycling hue)
 *   3. Clear framebuffer
 *   4. Set render state (no depth test, no blending)
 *   5. Set combiner for passthrough (vertex color only)
 *   6. Draw a triangle with inline vertex data
 *   7. Flip
 *
 * Returns number of dwords written.
 */
static uint32_t nv2a_generate_frame_commands(uint32_t *buf, int frame)
{
    uint32_t *p = buf;

    /* ── Surface setup ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_SURFACE_FORMAT, 3);
    *p++ = 0x00000121;                          /* X8R8G8B8, Z24S8 */
    *p++ = (640 * 4) | ((640 * 4) << 16);       /* color | zeta pitch */
    *p++ = 0;                                   /* color offset */

    *p++ = PB_METHOD_INC(0, NV097_SET_SURFACE_ZETA_OFFSET, 1);
    *p++ = 640 * 480 * 4;                       /* zeta after color */

    /* ── Viewport clip ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_SURFACE_CLIP_HORIZONTAL, 2);
    *p++ = (640 << 16) | 0;                     /* width << 16 | x */
    *p++ = (480 << 16) | 0;                     /* height << 16 | y */

    /* ── Viewport transform ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_VIEWPORT_OFFSET, 4);
    *p++ = f2u(320.0f);     /* offset X */
    *p++ = f2u(240.0f);     /* offset Y */
    *p++ = f2u(0.0f);       /* offset Z */
    *p++ = f2u(0.0f);       /* offset W */

    *p++ = PB_METHOD_INC(0, NV097_SET_VIEWPORT_SCALE, 4);
    *p++ = f2u(320.0f);     /* scale X */
    *p++ = f2u(-240.0f);    /* scale Y (inverted) */
    *p++ = f2u(16777215.0f); /* scale Z (24-bit depth) */
    *p++ = f2u(0.0f);       /* scale W */

    /* ── Clear color (cycle hue over time) ── */
    {
        float t = (float)(frame % 360) / 360.0f;
        /* Simple RGB cycle: R→G→B */
        uint8_t r = (uint8_t)(sinf(t * 6.283185f) * 127.0f + 128.0f);
        uint8_t g = (uint8_t)(sinf(t * 6.283185f + 2.094395f) * 127.0f + 128.0f);
        uint8_t b = (uint8_t)(sinf(t * 6.283185f + 4.188790f) * 127.0f + 128.0f);
        uint32_t color = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;

        *p++ = PB_METHOD_INC(0, NV097_SET_COLOR_CLEAR_VALUE, 1);
        *p++ = color;
    }

    /* ── Clear rect ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_CLEAR_RECT_HORIZONTAL, 2);
    *p++ = (640 << 16) | 0;
    *p++ = (480 << 16) | 0;

    /* ── Clear surface (color + zeta) ── */
    *p++ = PB_METHOD_INC(0, NV097_CLEAR_SURFACE, 1);
    *p++ = 0x000000F3;  /* F3 = clear color R,G,B,A + Z + stencil */

    /* ── Render state setup ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_DEPTH_TEST_ENABLE, 1);
    *p++ = 0;   /* depth test off */

    *p++ = PB_METHOD_INC(0, NV097_SET_BLEND_ENABLE, 1);
    *p++ = 0;   /* blending off */

    *p++ = PB_METHOD_INC(0, NV097_SET_CULL_FACE_ENABLE, 1);
    *p++ = 0;   /* culling off */

    *p++ = PB_METHOD_INC(0, NV097_SET_ALPHA_TEST_ENABLE, 1);
    *p++ = 0;

    *p++ = PB_METHOD_INC(0, NV097_SET_COLOR_MASK, 1);
    *p++ = 0x01010101; /* write R,G,B,A */

    *p++ = PB_METHOD_INC(0, NV097_SET_SHADE_MODE, 1);
    *p++ = 2;   /* D3DSHADE_GOURAUD */

    /* ── Transform: fixed-function passthrough ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_TRANSFORM_EXECUTION_MODE, 1);
    *p++ = 0;   /* fixed function mode */

    /* ── Combiner setup: passthrough vertex color ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_COMBINER_CONTROL, 1);
    *p++ = 1;   /* 1 stage */

    *p++ = PB_METHOD_INC(0, NV097_SET_SHADER_STAGE_PROGRAM, 1);
    *p++ = 0;   /* program 0 = passthrough */

    *p++ = PB_METHOD_INC(0, NV097_SET_COMBINER_COLOR_ICW, 1);
    *p++ = 0x04200000; /* diffuse color pass-through */

    *p++ = PB_METHOD_INC(0, NV097_SET_COMBINER_ALPHA_ICW, 1);
    *p++ = 0x14200000; /* diffuse alpha pass-through */

    *p++ = PB_METHOD_INC(0, NV097_SET_COMBINER_COLOR_OCW, 1);
    *p++ = 0x00000C00; /* output AB */

    *p++ = PB_METHOD_INC(0, NV097_SET_COMBINER_ALPHA_OCW, 1);
    *p++ = 0x00000C00;

    /* ── Draw a rotating triangle ── */
    /* Begin: triangle list */
    *p++ = PB_METHOD_INC(0, NV097_SET_BEGIN_END, 1);
    *p++ = NV097_SET_BEGIN_END_OP_TRIANGLES;

    /* Inline vertex data: 3 vertices, each = {x, y, z, w, color}
     * Using NV097_INLINE_ARRAY (non-incrementing method) */
    {
        float angle = (float)(frame % 360) * 3.14159f / 180.0f;
        float cx = 320.0f, cy = 240.0f, radius = 150.0f;

        /* 3 vertices with screen-space coords and ARGB colors */
        struct { float x, y, z, w; uint32_t color; } verts[3];

        verts[0].x = cx + radius * sinf(angle);
        verts[0].y = cy - radius * cosf(angle);
        verts[0].z = 0.5f;
        verts[0].w = 1.0f;
        verts[0].color = 0xFFFF0000; /* red */

        verts[1].x = cx + radius * sinf(angle + 2.094395f);
        verts[1].y = cy - radius * cosf(angle + 2.094395f);
        verts[1].z = 0.5f;
        verts[1].w = 1.0f;
        verts[1].color = 0xFF00FF00; /* green */

        verts[2].x = cx + radius * sinf(angle + 4.188790f);
        verts[2].y = cy - radius * cosf(angle + 4.188790f);
        verts[2].z = 0.5f;
        verts[2].w = 1.0f;
        verts[2].color = 0xFF0000FF; /* blue */

        /* Each vertex is 5 dwords (pos XYZW + color) */
        *p++ = PB_METHOD_NON_INC(0, NV097_INLINE_ARRAY, 15);
        for (int v = 0; v < 3; v++) {
            *p++ = f2u(verts[v].x);
            *p++ = f2u(verts[v].y);
            *p++ = f2u(verts[v].z);
            *p++ = f2u(verts[v].w);
            *p++ = verts[v].color;
        }
    }

    /* End */
    *p++ = PB_METHOD_INC(0, NV097_SET_BEGIN_END, 1);
    *p++ = NV097_SET_BEGIN_END_OP_END;

    /* ── Flip ── */
    *p++ = PB_METHOD_INC(0, NV097_SET_FLIP_READ, 1);
    *p++ = 0;
    *p++ = PB_METHOD_INC(0, NV097_SET_FLIP_WRITE, 1);
    *p++ = 0;
    *p++ = PB_METHOD_INC(0, NV097_SET_FLIP_MODULO, 1);
    *p++ = 1;
    *p++ = PB_METHOD_INC(0, NV097_FLIP_INCREMENT_WRITE, 1);
    *p++ = 0;

    return (uint32_t)(p - buf);
}

/*
 * Called once per frame to generate, parse and dispatch the test commands.
 */
void nv2a_pb_test_frame(void)
{
    if (!g_pb_test_active) return;

    NV2AState *nv2a = nv2a_get_state();
    if (!nv2a) return;

    g_pb_test_frame++;

    uint32_t buf[256];      /* a frame takes 80 */
    uint32_t dwords = nv2a_generate_frame_commands(buf, g_pb_test_frame);

    /* Log first few frames and periodically */
    if (g_pb_test_frame <= 3 || (g_pb_test_frame % 300) == 0) {
        fprintf(stderr, "[PB-TEST] Frame %d: %u dwords\n", g_pb_test_frame, dwords);
        fflush(stderr);
    }

    /* Parse and dispatch commands through PGRAPH */
    for (uint32_t pos = 0; pos < dwords; ) {
        uint32_t word = buf[pos++];
        uint32_t count = (word >> 18) & 0x7ff;
        uint32_t method = word & 0x1ffc;
        uint32_t subchan = (word >> 13) & 7;
        uint32_t step;

        if ((word & 0xe0030003) == 0)
            step = 4;                   /* increasing methods */
        else if ((word & 0xe0030003) == 0x40000000)
            step = 0;                   /* non-increasing methods */
        else
            break;
        for (uint32_t i = 0; i < count && pos < dwords; i++)
            pgraph_method(nv2a, subchan, method + i * step, buf[pos++]);
    }
}

/*
 * Enable/disable the push buffer test.
 */
void nv2a_pb_test_set_active(int active)
{
    g_pb_test_active = active;
    g_pb_test_frame = 0;
    fprintf(stderr, "[PB-TEST] Push buffer test %s\n", active ? "ENABLED" : "disabled");
}

int nv2a_pb_test_is_active(void)
{
    return g_pb_test_active;
}
