/* The program a title gives a DSP is in program memory once the DSP runs.
 *
 * On the console the chip's boot ROM copies it there from the DSP's scratch
 * space when the title releases the DSP from reset. DirectSound (XDK 5849)
 * reads a word of its encoder program back in every DoWork, and restarts the
 * whole chip, with a 10 ms stall, when it does not find it.
 *
 * The title's side goes through the guest window (0xFE800000), as a title
 * does it. The frame thread idles after init, so the rules are checked by
 * calling the poll; the last case wakes the thread and lets it do the work. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "apu_state.h"
#include "apu.h"
#include "apu_xaudio2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* ---- fake device: every xa2_* symbol, so apu_xaudio2.o is not linked ---- */
int  xa2_init(void)            { return 1; }
void xa2_shutdown(void)        {}
int  xa2_is_active(void)       { return 1; }
int  xa2_get_buffer_size(void) { return 512; }
int  xa2_get_buffer_count(void) { return 4; }
unsigned xa2_underruns(void)   { return 0; }
int  xa2_queued_samples(void)  { return 0; }
uint64_t xa2_samples_played(void) { return 0; }
void xa2_expect_drain(void)    {}
int  xa2_submit_samples(const int16_t *s, int n) { (void)s; (void)n; return 1; }

#define GP     0xFE830000u          /* the DSPs' windows, as the title sees them */
#define EP     0xFE850000u
#define P_MEM  0x0000A000u
#define RESET  0x0000FFFCu
#define WORDS  0x800u
#define PAGE   0x1000u
#define MARK   0x00CCCCCCu          /* word 6 of the XDK's encoder program */

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static volatile uint32_t *guest(uint32_t va)
{
    return (volatile uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

/* A page of contiguous memory: its guest address. */
static uint32_t new_page(void)
{
    uint32_t va = xbox_ContiguousAlloc(PAGE, PAGE);
    if (!va) { puts("no contiguous memory"); exit(2); }
    return va;
}

static uint32_t phys(uint32_t va) { return va & 0x0FFFFFFFu; }

/* One DSP's scratch space: two pages that are not neighbours, and a table. */
typedef struct { uint32_t table, page[2]; } Scratch;

static Scratch new_scratch(uint32_t seed)
{
    Scratch s;
    uint32_t i, k;

    s.page[1] = new_page();
    new_page();
    s.page[0] = new_page();
    s.table = new_page();
    for (k = 0; k < 2; k++) {
        *guest(s.table + k * 8) = phys(s.page[k]);
        *guest(s.table + k * 8 + 4) = 0xFFFFFFFFu;     /* not an address */
        for (i = 0; i < PAGE / 4; i++)
            *guest(s.page[k] + i * 4) = seed + k * (PAGE / 4) + i;
    }
    *guest(s.table + 2 * 8) = phys(s.page[0]);         /* the space goes on */
    return s;
}

/* The words of program memory that hold the program made from seed. */
static uint32_t loaded(uint32_t dsp, uint32_t seed)
{
    uint32_t i, n = 0;
    for (i = 0; i < WORDS; i++)
        n += *guest(dsp + P_MEM + i * 4) == ((seed + i) & 0xFFFFFF);
    return n;
}

static void wipe(uint32_t dsp)
{
    uint32_t i;
    for (i = 0; i < WORDS + 8; i++)
        *guest(dsp + P_MEM + i * 4) = 0x5A5A5A;
}

static void reset(uint32_t dsp, uint32_t val) { *guest(dsp + RESET) = val; }

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf = NULL;
    long n;

    if (!f) return NULL;
    if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0) {
        rewind(f);
        buf = malloc((size_t)n);
        if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        }
        *len = (size_t)n;
    }
    fclose(f);
    return buf;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t xbe_len = 0;
    unsigned char *xbe = load_file(path, &xbe_len);
    MCPXAPUState *d;
    Scratch gp, ep, next;
    uint32_t *zero, was;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }

    /* No guest memory yet: there is no window to look at. */
    d = (MCPXAPUState *)calloc(1, sizeof *d);
    if (!d) return 2;
    mcpx_apu_dsp_boot_poll(d);
    check(1, "no guest window: the poll does nothing");
    free(d);

    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
    d = mcpx_apu_init_standalone((uint8_t *)(uintptr_t)xbox_GetMemoryOffset());
    if (!d) return 2;

    /* The upper byte of a scratch word is not part of the DSP's 24 bits. */
    gp = new_scratch(0x11000000u);
    ep = new_scratch(0x22100000u);
    *guest(ep.page[0] + 6 * 4) = 0xFF000000u | MARK;
    wipe(GP);
    wipe(EP);

    zero = (uint32_t *)mcpx_apu_phys(0);
    was = *zero;
    *zero = phys(ep.page[0]);                          /* no table is at 0 */
    reset(EP, 3);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x22100000u) == 0, "released with no scratch table: nothing is loaded");
    *zero = was;
    reset(EP, 0);
    mcpx_apu_dsp_boot_poll(d);

    d->regs[NV_PAPU_GPSADDR] = phys(gp.table);
    d->regs[NV_PAPU_GPSMAXSGE] = 1;
    d->regs[NV_PAPU_EPSADDR] = phys(ep.table);
    d->regs[NV_PAPU_EPSMAXSGE] = 2;
    mcpx_apu_dsp_boot_poll(d);
    reset(EP, 1);
    mcpx_apu_dsp_boot_poll(d);
    reset(EP, 2);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x22100000u) == 0, "held in reset by either bit: nothing is loaded");

    reset(EP, 3);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x22100000u) == WORDS - 1, "EP released: its program, from both pages, 24 bits a word");
    check(*guest(EP + P_MEM + 6 * 4) == MARK, "the word DirectSound looks for is there");
    check(*guest(EP + P_MEM + WORDS * 4) == 0x5A5A5A, "no more than 0x800 words");
    check(loaded(GP, 0x11000000u) == 0, "the GP is still held: its memory is left alone");

    reset(GP, 3);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(GP, 0x11000000u) == WORDS, "GP released: the program of its own table");

    /* Once per release: what the title changes afterwards stays. */
    *guest(EP + P_MEM + 40 * 4) = 0x123456;
    mcpx_apu_dsp_boot_poll(d);
    check(*guest(EP + P_MEM + 40 * 4) == 0x123456, "a running DSP's program memory is the title's");

    next = new_scratch(0x00300000u);
    d->regs[NV_PAPU_EPSADDR] = phys(next.table);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x00300000u) == 0, "a new program waits for the next release");
    reset(EP, 1);
    mcpx_apu_dsp_boot_poll(d);
    reset(EP, 3);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x00300000u) == WORDS, "held and released again: the new program");

    /* What the table does not name is not read. */
    wipe(EP);
    d->regs[NV_PAPU_EPSMAXSGE] = 0;
    reset(EP, 1);
    mcpx_apu_dsp_boot_poll(d);
    reset(EP, 3);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x00300000u) == WORDS / 2, "a table of one page: half the words");
    d->regs[NV_PAPU_EPSMAXSGE] = 1;
    wipe(EP);
    *guest(next.table) = phys(next.page[0]) + 4;
    reset(EP, 1);
    mcpx_apu_dsp_boot_poll(d);
    reset(EP, 3);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x00300000u) == 0, "an entry that is no page address: nothing is loaded");
    *guest(next.table) = phys(next.page[0]);

    /* A new instance starts from what a fresh process has. */
    mcpx_apu_shutdown(d);
    d = mcpx_apu_init_standalone((uint8_t *)(uintptr_t)xbox_GetMemoryOffset());
    if (!d) return 2;
    d->regs[NV_PAPU_EPSADDR] = phys(next.table);
    d->regs[NV_PAPU_EPSMAXSGE] = 1;
    wipe(EP);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x00300000u) == WORDS, "a new instance loads a DSP it finds running");

    /* Switched off, program memory stays as it was. Read at init. */
    mcpx_apu_shutdown(d);
    set_env("RECOMP_APU_DSP_BOOT", "0");
    d = mcpx_apu_init_standalone((uint8_t *)(uintptr_t)xbox_GetMemoryOffset());
    if (!d) return 2;
    d->regs[NV_PAPU_EPSADDR] = phys(next.table);
    d->regs[NV_PAPU_EPSMAXSGE] = 1;
    wipe(EP);
    mcpx_apu_dsp_boot_poll(d);
    check(loaded(EP, 0x00300000u) == 0, "RECOMP_APU_DSP_BOOT=0: nothing is loaded");
    mcpx_apu_shutdown(d);
    set_env("RECOMP_APU_DSP_BOOT", "1");
    d = mcpx_apu_init_standalone((uint8_t *)(uintptr_t)xbox_GetMemoryOffset());
    if (!d) return 2;
    d->regs[NV_PAPU_EPSADDR] = phys(next.table);
    d->regs[NV_PAPU_EPSMAXSGE] = 1;
    mcpx_apu_dsp_boot_poll(d);

    /* The frame thread does it by itself. The tone keeps the thread awake. */
    wipe(EP);
    reset(EP, 1);
    mcpx_apu_dsp_boot_poll(d);
    mcpx_apu_play_test_tone(d);
    reset(EP, 3);
    for (i = 0; i < 500 && loaded(EP, 0x00300000u) != WORDS; i++)
        Sleep(10);
    check(loaded(EP, 0x00300000u) == WORDS, "the frame thread loads it on a release");
    mcpx_apu_play_test_tone(d);             /* off again, or the thread never idles */
    mcpx_apu_shutdown(d);

    printf("apu_dsp_program: %s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
