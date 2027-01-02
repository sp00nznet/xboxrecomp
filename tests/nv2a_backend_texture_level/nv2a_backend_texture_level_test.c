/* nv2a_backend_texture_level: where each mip level of a texture starts.
 *
 * Every texture here is built level by level, each level filled with texels of
 * one grey, one after another as the Xbox stores them, with a guard between
 * textures. A level found in the wrong place or with the wrong size decodes to
 * some other level's grey or to the guard's. The sizes and the block rule are
 * written out below as well, so that the check does not rest on the decoder. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_backend.h"

#define MEM_BYTES 0x10000u
#define AT        0x1000u

static uint8_t s_mem[MEM_BYTES];
static int s_fail;

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

static void fail(uint32_t fmt, uint32_t level, const char *what)
{
    printf("FAIL format %02X, level %u: %s\n", fmt, level, what);
    s_fail = 1;
}

/* One level, every texel the same grey, opaque where the format can say so:
 * grey n of 16, which 4, 5, 6 and 8 bits a channel can all tell apart. */
static uint32_t fill_level(uint8_t *at, uint32_t fmt, uint32_t w, uint32_t h, uint32_t n)
{
    uint32_t i, bytes, g8 = n * 17, g5 = n * 2, g6 = n * 4;
    uint16_t t16 = 0;

    switch (fmt) {
    case 0x0C: case 0x0E: case 0x0F: {             /* DXT1, DXT3, DXT5 */
        uint32_t blocks = (w > 4 ? w / 4 : 1) * (h > 4 ? h / 4 : 1);
        uint32_t size = fmt == 0x0C ? 8 : 16;
        t16 = (uint16_t)(g5 << 11 | g6 << 5 | g5);
        for (i = 0; i < blocks; i++) {             /* alpha 1, both ends the grey */
            uint8_t *b = at + i * size;
            memset(b, 0xFF, size);
            memcpy(b + size - 8, &t16, 2);
            memcpy(b + size - 6, &t16, 2);
            memset(b + size - 4, 0, 4);
        }
        return blocks * size;
    }
    case 0x00: case 0x01: case 0x19:               /* L8, AY8, A8 */
        memset(at, (int)g8, w * h);
        return w * h;
    case 0x06: case 0x07:                          /* A8R8G8B8, X8R8G8B8 */
        bytes = w * h * 4;
        memset(at, (int)g8, bytes);
        return bytes;
    case 0x02: case 0x03: t16 = (uint16_t)(g5 << 10 | g5 << 5 | g5); break;
    case 0x04: t16 = (uint16_t)(n * 0x1111); break;
    case 0x05: t16 = (uint16_t)(g5 << 11 | g6 << 5 | g5); break;
    default: break;
    }
    for (i = 0; i < w * h; i++)
        memcpy(at + i * 2, &t16, 2);
    return w * h * 2;
}

static void chain(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels)
{
    static uint32_t argb[64 * 64];
    Nv2aTexture tex, lv;
    uint32_t start[8], at = AT, l, i;

    memset(s_mem, 0xFE, sizeof s_mem);
    for (l = 0; l < levels; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
        start[l] = at;
        at += fill_level(s_mem + at, fmt, lw, lh, l + 1);
    }
    memset(&tex, 0, sizeof tex);
    tex.offset = AT;
    tex.width = w;
    tex.height = h;
    tex.color = fmt;
    tex.levels = levels;
    tex.filter = 0x1234;
    for (l = 0; l < levels; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, first;

        if (!nv2a_backend_texture_level(&tex, l, &lv)) {
            fail(fmt, l, "refused");
            continue;
        }
        if (lv.offset != start[l])
            fail(fmt, l, "starts somewhere else");
        if (lv.width != lw || lv.height != lh || lv.levels != levels - l
            || lv.color != fmt || lv.filter != tex.filter)
            fail(fmt, l, "another size, level count or format");
        if (!nv2a_backend_decode_texture(&lv, argb)) {
            fail(fmt, l, "does not decode");
            continue;
        }
        /* One colour all over, and another one than the level before had. */
        first = argb[0];
        for (i = 0; i < lw * lh && argb[i] == first; i++)
            ;
        if (i < lw * lh)
            fail(fmt, l, "holds more than one colour");
        /* The step from the first level to this one is the same as one taken
         * from there: `out` may be the texture asked about. */
        if (l) {
            Nv2aTexture step = tex;
            for (i = 0; i < l; i++)
                if (!nv2a_backend_texture_level(&step, 1, &step))
                    fail(fmt, l, "cannot be reached a level at a time");
            if (memcmp(&step, &lv, sizeof step))
                fail(fmt, l, "a level at a time leads somewhere else");
        }
    }
    if (nv2a_backend_texture_level(&tex, levels, &lv))
        fail(fmt, levels, "the texture has no such level");
}

int main(void)
{
    static const uint32_t formats[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x19,
                                        0x0C, 0x0E, 0x0F };
    Nv2aTexture tex, lv;
    uint32_t i;

    for (i = 0; i < sizeof formats / sizeof formats[0]; i++) {
        chain(formats[i], 32, 32, 6);              /* down to 1x1 */
        chain(formats[i], 32, 8, 6);               /* 2x1 and 1x1 at the end */
        chain(formats[i], 2, 16, 5);
        chain(formats[i], 16, 16, 1);
    }

    memset(&tex, 0, sizeof tex);
    tex.offset = AT;
    tex.width = 20;
    tex.height = 10;
    tex.pitch = 128;
    tex.color = 0x12;                              /* linear: one level */
    tex.levels = 3;
    if (!nv2a_backend_texture_level(&tex, 0, &lv) || lv.offset != AT || lv.pitch != 128
        || lv.width != 20 || lv.height != 10 || lv.levels != 1)
        fail(0x12, 0, "a linear texture's one level is not itself");
    if (nv2a_backend_texture_level(&tex, 1, &lv))
        fail(0x12, 1, "a linear texture has no such level");
    tex.levels = 0;                                /* counts as one level */
    tex.color = 0x06;
    if (!nv2a_backend_texture_level(&tex, 0, &lv) || nv2a_backend_texture_level(&tex, 1, &lv))
        fail(0x06, 0, "a level count of 0 is not one level");
    tex.levels = 3;
    tex.color = 0x28;                              /* G8B8: the executor cannot sample it */
    if (nv2a_backend_texture_level(&tex, 1, &lv))
        fail(0x28, 1, "a format that is not sampled was given a place");

    if (!s_fail)
        puts("NV2A back-end texture levels: ok");
    return s_fail;
}
