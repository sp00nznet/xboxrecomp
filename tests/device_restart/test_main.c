/*
 * A title that makes a second graphics device (RECOMP_DEVICE_RESTART=1).
 *
 * The real poll thread and pushbuffer executor run against the real memory
 * layout, on the synthetic XBE from tools/conformance. This thread plays XDK
 * D3D: it starts a ring as D3D does, with a JUMP at physical 0, a kick to the
 * ring's first word, a wait for DMA_GET to arrive and 0xDEADBEEF over the
 * JUMP, and then submits semaphore releases, which show in guest memory what
 * the executor ran. No title and no game files.
 *
 * usage: device_restart_test scan|dma on|off test.xbe
 *
 *   on   Each new ring runs only its own commands, whether it lies above the
 *        last one, below it or in the same place.
 *   off  The poll thread goes on from the last PUT, so what the first ring
 *        still held past it runs again. This is what the switch is for.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

void nv2a_pb_set_semaphore_target(uint32_t guest_va);

#define USER_DMA_PUT      0x800040u
#define USER_DMA_GET      0x800044u
#define SEMAPHORE_RELEASE 0x1D70u

/* Physical addresses; the contiguous window at 0x80000000 shows them. */
#define SEMAPHORE 0x00100000u
#define RING_LOW  0x00200000u
#define RING_MID  0x00300000u
#define RING_HIGH 0x00400000u

#define STALE 0x5A1Eu       /* released only by commands that ran already */

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

static volatile uint32_t *mem(uint32_t phys)
{
    return (volatile uint32_t *)((char *)xbox_GetMemoryOffset() + (0x80000000u | phys));
}

/* Kick PUT and wait for the GPU to arrive, as D3D does. */
static int kick(uint32_t put)
{
    int ms;

    *xbox_Nv2aRegPtr(USER_DMA_PUT) = put;
    for (ms = 0; ms < 10000; ms++) {
        if (*xbox_Nv2aRegPtr(USER_DMA_GET) == put)
            return 1;
        Sleep(1);
    }
    return 0;
}

/* One semaphore release at `at`; returns the address after it. */
static uint32_t release(uint32_t at, uint32_t value)
{
    *mem(at) = (1u << 18) | SEMAPHORE_RELEASE;
    *mem(at + 4) = value;
    return at + 8;
}

static int start_ring(uint32_t ring)
{
    int ok;

    *mem(0) = ring | 1u;
    ok = kick(ring);
    *mem(0) = 0xDEADBEEFu;
    return ok;
}

/* Run one release from a ring that has started, and leave past PUT what an
 * earlier lap would have, up to the JUMP back to the ring's start. */
static void use_ring(uint32_t ring, uint32_t value)
{
    uint32_t put = release(ring, value);

    *mem(release(put, STALE)) = ring | 1u;
    check(kick(put) && *mem(SEMAPHORE) == value, "  its own first command runs");
}

/* The segment scan falls back on the lowest PUT it has seen when a ring wraps
 * without leaving a JUMP. That has to be this ring's, not the first one's. */
static void wrap_without_jump(uint32_t ring)
{
    uint32_t put = release(release(ring, 0x11), 0x12);

    *mem(put) = 0;
    check(kick(put) && *mem(SEMAPHORE) == 0x12, "  it goes on past its first command");
    release(ring, 0x13);
    check(kick(ring + 8) && *mem(SEMAPHORE) == 0x13,
          "  it wraps to its own start, not to the first ring's");
}

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

int main(int argc, char **argv)
{
    static const struct { uint32_t ring; const char *what; } next[] = {
        { RING_HIGH, "a new ring above the last one starts" },
        { RING_LOW,  "a new ring below the last one starts" },
        { RING_LOW,  "a new ring in the same place starts" },
    };
    int on, dma;
    size_t i, len;
    FILE *f;
    static unsigned char xbe[1u << 20];

    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 4) {
        puts("usage: device_restart_test scan|dma on|off test.xbe");
        return 2;
    }
    dma = !strcmp(argv[1], "dma");
    on = !strcmp(argv[2], "on");
    set_env("RECOMP_PB_EXEC", "1");
    set_env("RECOMP_PB_WALK", dma ? "dma" : "scan");
    set_env("RECOMP_DEVICE_RESTART", on ? "1" : "0");

    f = fopen(argv[3], "rb");
    if (!f) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", argv[3]);
        return 2;
    }
    len = fread(xbe, 1, sizeof xbe, f);
    fclose(f);
    if (!xbox_MemoryLayoutInit(xbe, len) || !xbox_Nv2aRegPtr(USER_DMA_PUT)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
    nv2a_pb_set_semaphore_target(0x80000000u | SEMAPHORE);

    check(start_ring(RING_MID), "the first ring starts");
    use_ring(RING_MID, 1);
    for (i = 0; i < sizeof next / sizeof next[0]; i++) {
        *mem(SEMAPHORE) = 0;
        check(start_ring(next[i].ring), next[i].what);
        if (!on) {                      /* once is enough to show it */
            check(*mem(SEMAPHORE) != 0, "  the last ring's commands run again");
            break;
        }
        check(*mem(SEMAPHORE) == 0, "  the last ring's commands do not run again");
        use_ring(next[i].ring, 2 + (uint32_t)i);
        if (!dma && next[i].ring == RING_HIGH)
            wrap_without_jump(RING_HIGH);
    }

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
