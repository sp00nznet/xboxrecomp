/*
 * apu_guard.h - what the host audio output plays when the APU stops
 * feeding it in a netplay session (openspec coop-pacing D7, in the BLiNX 2
 * repo): a wait for the partner, a hitch.
 *
 * A device that runs dry pads with silence (SDL) or stops on the last
 * sample (XAudio2): a step from the signal to zero, heard as a click,
 * every wait. Instead, as Dolphin's gap fill does, the device side asks
 * for a tail the moment it starves: the last stretch of what was played,
 * replayed from the point that best continues the last sample (value and
 * slope), crossfaded in over 2 ms and faded to zero over its length. The
 * next real samples fade in over 8 ms. A short wait sounds like the sound
 * carrying on and dying away; nothing clicks or loops.
 *
 * Pure, one guard per output, 48 kHz interleaved stereo s16. The caller
 * serializes feed and tail (the stream's lock).
 */
#ifndef APU_GUARD_H
#define APU_GUARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APU_GUARD_HIST    3072      /* frames kept: 64 ms */
#define APU_GUARD_TAIL    1536      /* the tail's frames at most: 32 ms */
#define APU_GUARD_XFADE   96        /* 2 ms into the replay */
#define APU_GUARD_FADEIN  384       /* 8 ms back in */

struct apu_guard {
    int16_t hist[APU_GUARD_HIST][2];
    int pos;                        /* the next frame's slot */
    int n;                          /* frames held, up to APU_GUARD_HIST */
    int dry;                        /* a tail went out: the next feed fades in */
    int fade;                       /* frames of the fade-in done */
};

/* Real samples on their way to the device: a fade-in after a tail (s is
 * changed in place), then kept as history. */
void apu_guard_feed(struct apu_guard *g, int16_t *s, int frames);
/* The device starves: writes the tail (at most max frames) and returns
 * its length; 0 when there is no history or a tail is already out. */
int apu_guard_tail(struct apu_guard *g, int16_t *out, int max);

/* Whether a pass that asks for `frames` frames is a starvation, given the
 * buffers the backend counts on the voice (`inflight`, the playing one
 * included, each `buf_frames` long). The device's own figure is not
 * enough: Wine's XAudio2 (FAudio) asks at passes where the voice still
 * holds about 20 buffers, and a tail queued there lands after
 * them, a fade out and in mid-sound. It starves when what is queued behind
 * the playing buffer does not cover the request; counting frames, not
 * buffers, keeps buffers shorter than a pass (native XAudio2 rightly asks
 * with two or three of them queued) a starvation. Pure. */
int apu_guard_starving(int inflight, int buf_frames, int frames);

/* A period faded out on purpose (apu_drc_ceiling): frames [at, at + n) of
 * a total-frame period are scaled down a linear ramp that reaches zero at
 * its end. Pure; call before apu_guard_feed on the same samples. */
void apu_guard_ramp_out(int16_t *s, int n, int at, int total);
/* The other way: up a linear ramp from zero over a total-frame period (the
 * first period after a session that ended while the ceiling was
 * dropping, when no guard runs any more). */
void apu_guard_ramp_in(int16_t *s, int n, int at, int total);
/* The output went to zero on purpose: no tail (there is nothing to fade),
 * and the next real samples fade in. */
void apu_guard_faded(struct apu_guard *g);

#ifdef __cplusplus
}
#endif

#endif /* APU_GUARD_H */
