/*
 * apu_stretch.h - the host audio's time stretch in a netplay session
 * (openspec coop-audio, in the BLiNX 2 repo).
 *
 * In det mode the APU makes its samples per vblank step, and a session's
 * vblank steps follow the slower of the two machines: a Steam Deck at
 * render scale 2 holds 66-90% of the game's speed in a split-screen race,
 * and the time sync slows its partner to match (up to 25%). The sound is
 * then made at 66-90% of real time. The playback rate control could only
 * pitch it down by 5% (apu_drc), so the device ran dry several times a
 * second on both peers, each a fade out and back in: the stutter.
 *
 * This plays the sound slower or faster without changing its pitch:
 * WSOLA (waveform-similarity overlap-add), the method of SoundTouch's
 * TDStretch, which Dolphin and PCSX2 use for the same job. The input is
 * cut into sequences of APU_STRETCH_SEQ frames; each starts where, within
 * APU_STRETCH_SEEK of its nominal position, it best matches the end of
 * the last one, and the two are crossfaded over APU_STRETCH_OVL. The
 * nominal position advances by tempo x (SEQ - OVL) per sequence, the
 * output by SEQ - OVL. A sequence that can continue the last one exactly
 * does: at tempo 1 the output is the input, a delay later, sample for
 * sample, and near it a splice is rare.
 *
 * Pure, 48 kHz interleaved stereo s16 in and out; the caller serializes.
 */
#ifndef APU_STRETCH_H
#define APU_STRETCH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APU_STRETCH_SEQ    1440     /* 30 ms a sequence */
#define APU_STRETCH_OVL    288      /* 6 ms crossfade */
#define APU_STRETCH_SEEK   576      /* 12 ms of search */
#define APU_STRETCH_CAP    8192     /* input frames held at most */
#define APU_STRETCH_MIN    0.5      /* tempo range: input frames per output frame */
#define APU_STRETCH_MAX    1.5

struct apu_stretch {
    float in[APU_STRETCH_CAP][2];
    int n;                          /* frames held in in[] */
    double pos;                     /* the next sequence's nominal start in in[] */
    int next;                       /* where the last sequence ended in in[] (its continuation) */
    float mid[APU_STRETCH_OVL][2];  /* the last sequence's end, still to crossfade */
    int primed;
    double tempo;
    int16_t out[APU_STRETCH_SEQ][2];
    int out_n, out_at;
    unsigned splices;               /* sequences that did not continue the last */
};

void apu_stretch_reset(struct apu_stretch *s);
/* Clamped to [APU_STRETCH_MIN, APU_STRETCH_MAX]. */
void apu_stretch_set_tempo(struct apu_stretch *s, double tempo);
/* Takes up to `frames` frames; returns how many it took (fewer only when
 * APU_STRETCH_CAP would overflow, which a caller that drains with
 * apu_stretch_get after each put never reaches). */
int  apu_stretch_put(struct apu_stretch *s, const int16_t *in, int frames);
/* Up to `max` output frames; 0 when more input is needed. */
int  apu_stretch_get(struct apu_stretch *s, int16_t *out, int max);
/* Input frames taken and not yet played out: the stretch's latency. */
int  apu_stretch_pending(const struct apu_stretch *s);
/* The session ends: what the stretch still holds, unstretched (the held
 * crossfade, then the input after it), up to `max` frames; then it is
 * empty. Played after the last sequence, it carries on from it. */
int  apu_stretch_flush(struct apu_stretch *s, int16_t *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* APU_STRETCH_H */
