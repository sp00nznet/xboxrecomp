/* The sequencer's sample counter runs free while the SSL tick fires.
 *
 * DirectSound programs SSL to 2048 samples and serves the periodic tick it
 * raises; XACT reads XGSCNT as a free-running 48 kHz clock and counts a
 * value below its last read as no time passed (only a 32-bit wrap is taken
 * as one). Each frame of the frame thread is one mcpx_apu_seq_tick: the
 * counter must advance by every frame's samples, the tick must fire once per
 * SSL samples, and neither may pull the other back. A write of XGSCNT
 * restarts both. */
#include "apu_state.h"
#include "apu.h"
#include "apu_regs.h"

#include <stdio.h>
#include <stdlib.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

static int failures;
#define CHECK(name, cond) \
    do { if (!(cond)) { printf("FAIL: %s\n", name); failures++; } } while (0)

static uint32_t xgscnt(MCPXAPUState *d)
{
    return (uint32_t)mcpx_apu_mmio_read(d, NV_PAPU_XGSCNT, 4);
}

/* Run n frames; return how many raised the SSL interrupt. */
static int run(MCPXAPUState *d, int n)
{
    int ticks = 0, i;
    for (i = 0; i < n; i++) {
        mcpx_apu_seq_tick(d);
        if (d->regs[NV_PAPU_ISTS] & NV_PAPU_ISTS_SSLINTSTS) {
            ticks++;
            d->regs[NV_PAPU_ISTS] &= ~(uint32_t)NV_PAPU_ISTS_SSLINTSTS;
        }
    }
    return ticks;
}

int main(void)
{
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    uint32_t last, now;
    int i, back = 0, ticks;

    if (!d) return 2;
    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);
    printf("apu_seq: running\n");

    /* DirectSound's order: the counter reset, SSL, then the sequencer on.
     * SECTL is set directly so no frame thread starts beside the test. */
    mcpx_apu_mmio_write(d, NV_PAPU_XGSCNT, 0, 4);
    d->regs[NV_PAPU_SSL] = 0x800;
    d->regs[NV_PAPU_SECTL] = 0x0F;

    /* 1. 200 frames of 32 samples: 6400 samples, three ticks. */
    ticks = run(d, 200);
    CHECK("XGSCNT counts every sample", xgscnt(d) == 200u * NUM_SAMPLES_PER_FRAME);
    CHECK("one SSL tick per 2048 samples", ticks == 3);

    /* 2. It never reads back smaller while it runs. */
    last = xgscnt(d);
    for (i = 0; i < 2000; i++) {
        mcpx_apu_seq_tick(d);
        now = xgscnt(d);
        if (now < last) back++;
        last = now;
    }
    CHECK("XGSCNT never goes back between reads", back == 0);
    d->regs[NV_PAPU_ISTS] = 0;                 /* the ticks of that loop */

    /* 3. A title write restarts the counter and the tick's phase. */
    mcpx_apu_mmio_write(d, NV_PAPU_XGSCNT, 0, 4);
    CHECK("XGSCNT write resets the counter", xgscnt(d) == 0);
    ticks = run(d, 0x800 / NUM_SAMPLES_PER_FRAME - 1);
    CHECK("no tick before SSL samples after the reset", ticks == 0);
    ticks = run(d, 1);
    CHECK("the tick at SSL samples after the reset", ticks == 1);

    /* 4. The sequencer off: no tick. */
    d->regs[NV_PAPU_SECTL] = 0;
    ticks = run(d, 200);
    CHECK("no SSL tick with the sequencer off", ticks == 0);

    printf(failures ? "apu_seq: %d failure(s)\n" : "apu_seq: all passed\n", failures);
    free(d);
    return failures ? 1 : 0;
}
