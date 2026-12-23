/*
 * apu_speakers.h -- every mix bin on its own speaker (RECOMP_AUDIO_SPEAKERS).
 *
 * A title names the mix bins each voice goes to. Bins 0 to 5 are the six
 * speakers, 6 to 9 the front and back pair of the 3D sounds, 10 is
 * DirectSound's reverb and 11 to 31 are the title's own effects. On the
 * console the two DSPs make the output from them. They are stubs here, and
 * mcpx_apu_dsp_frame stands in for them: even bins left, odd bins right. All
 * of it is heard that way, but not where it belongs: the centre speaker is on
 * the left and the bass on the right, a pair of effects that starts at an odd
 * bin comes out swapped, and a mono sound with a single effect plays on one
 * side only.
 *
 *   RECOMP_AUDIO_SPEAKERS=stereo   the six speakers folded into two
 *   RECOMP_AUDIO_SPEAKERS=5.1      six channels to the device
 *   RECOMP_AUDIO_SPEAKERS=auto     six when the device has more than two
 *
 * Unset, all of this is off and the output is what it was.
 */
#ifndef APU_SPEAKERS_H
#define APU_SPEAKERS_H

#include <stdint.h>
#include "apu_regs.h"

#define APU_SPEAKERS_MAX 6   /* front left, right, centre, bass, back left, right */

/* The channels to open a device with that has device_channels of its own:
 * 2 or 6, or 0 with the switch off. */
int  apu_speakers_for(int device_channels);

/* The channels the device takes (2 until a backend says 6). A backend sets
 * them once, before the first frame. */
void apu_speakers_use(int channels);
int  apu_speakers_channels(void);

/* Before a voice is mixed: where its eight sends go. from_bin is the bin a
 * multipass voice reads, -1 for any other. */
void apu_speakers_route(int stereo, int from_bin, int bin[8], uint16_t vol[8],
                        const uint8_t headroom[NUM_MIXBINS]);

/* The bins of one frame to the speakers, at sample off of the period: the
 * front pair into front, the other four kept for apu_speakers_join. */
void apu_speakers_fold(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                       int16_t front[][2], int off);

/* The period for the device, apu_speakers_channels() wide: front, which by
 * now holds the test tone and the software mixer too, and the other four. */
void apu_speakers_join(int16_t *out, const int16_t front[][2], int samples, int muted);

#endif /* APU_SPEAKERS_H */
