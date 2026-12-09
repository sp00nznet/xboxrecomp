/* With RECOMP_APU_MIXDOWN_SENDS=0, mcpx_apu_dsp_frame must leave the effect
 * sends (mixbin 10 and up) out of the dry mixdown. See README.md.
 *
 * Run with: ctest --test-dir <build>   (two arms; see CMakeLists.txt) */
#include "apu_state.h"

#include <stdio.h>
#include <stdlib.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

/* One frame shaped like JSRF's effects, as measured: the same signal in the
 * 3D pair (bins 6 and 7) and at -6 dB in the I3DL2 reverb send (bin 10). */
#define XTLK_FL 6
#define XTLK_FR 7
#define I3DL2   10

int main(void)
{
    const char *expect_env = getenv("RECOMP_TEST_SENDS_EXPECT_BALANCED");
    const int expect_balanced = expect_env ? atoi(expect_env) : 1;

    /* Zeroed is enough, as in test_main.c: ram_ptr NULL keeps dsp_ack_frame
     * out of guest memory and monitor.point 0 is not MON_VP. */
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int i, unequal = 0, left_louder = 0;

    if (!d) { fprintf(stderr, "out of memory\n"); return 2; }

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
        mixbins[XTLK_FL][i] = 0.4f;
        mixbins[XTLK_FR][i] = 0.4f;
        mixbins[I3DL2][i]   = 0.2f;
    }

    mcpx_apu_dsp_frame(d, mixbins);

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
        int l = d->monitor.frame_buf[i][0], r = d->monitor.frame_buf[i][1];
        if (l != r) unequal = 1;
        if (l > r) left_louder = 1;
    }

    if (expect_balanced) {
        if (unequal) {
            fprintf(stderr,
                    "FAIL: with RECOMP_APU_MIXDOWN_SENDS=0 a voice at equal "
                    "level in bins 6 and 7 came out unbalanced (L=%d R=%d): "
                    "the reverb send in bin 10 was played dry.\n",
                    d->monitor.frame_buf[0][0], d->monitor.frame_buf[0][1]);
            free(d);
            return 1;
        }
        puts("PASS: sends left out; a centred 3D voice stays centred.");
    } else {
        /* The control: with sends mixed (the default) the same frame must
         * show the left-heavy result this switch exists to remove, or the
         * arm above proves nothing. */
        if (!left_louder) {
            fprintf(stderr,
                    "FAIL: with sends mixed, bin 10 did not reach the left "
                    "channel (L=%d R=%d), so the other arm proves nothing.\n",
                    d->monitor.frame_buf[0][0], d->monitor.frame_buf[0][1]);
            free(d);
            return 1;
        }
        puts("PASS: with sends mixed the reverb send lands on the left, "
             "which is the behaviour the switch removes.");
    }

    free(d);
    return 0;
}
