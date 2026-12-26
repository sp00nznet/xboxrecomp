/*
 * apu_drc.h - dynamic rate control of the host audio output in a netplay
 * session (openspec coop-pacing D7, in the BLiNX 2 repo).
 *
 * In det mode the APU makes its samples at the det pacer's vblank rate,
 * not the device's: the netplay time sync stretches that rate by up to 5%,
 * a wait stops it, a late step catches up. The device queue would drain
 * or fill with every move. This steers the device's playback rate instead
 * (SDL_SetAudioStreamFrequencyRatio, IXAudio2SourceVoice_SetFrequencyRatio)
 * so the queue holds near a target: above it plays a little faster, below
 * a little slower, within APU_DRC_MAX.
 *
 * Pure: the backends call it once per EP period with the queue level.
 */
#ifndef APU_DRC_H
#define APU_DRC_H

#ifdef __cplusplus
extern "C" {
#endif

/* The queue a session holds, in 48 kHz frames: 48 ms, Dolphin's 40-60 ms,
 * and well under a session's XAudio2 voice (32 x 512 = 16384) with room for
 * a catch-up and the ceiling. The XAudio2 backend measures its queue as whole buffers plus
 * the staged fill: the part of the playing buffer already heard counts,
 * and a tail buffer counts as a full one. The step's 64-period EMA rides
 * over both. */
#define APU_DRC_TARGET  2304
#define APU_DRC_MAX     0.05        /* the ratio stays within 1 +- this */

/* The target grows by a step at every starvation the device reports, up
 * to APU_DRC_EXTRA_MAX over the base, and comes back down a step for every
 * APU_DRC_CALM frames played with none: a host whose frames bunch (the
 * Steam Deck at render scale 2 makes no sound for 50-70 ms at its heavy
 * frames) gets the cushion it needs, a steady one keeps 48 ms. */
#define APU_DRC_STEP       480      /* 10 ms */
#define APU_DRC_EXTRA_MAX  3840     /* 80 ms: at most 128 ms queued */
#define APU_DRC_CALM       (48000 * 20)

struct apu_drc {
    double q;                       /* the queue level, smoothed */
    double ratio;                   /* the ratio in force */
    int init;
    int extra;                      /* frames over the base target */
    int calm;                       /* frames since the last starvation */
    unsigned starves;               /* the device's starvation count, last seen */
    int dropping;                   /* apu_drc_ceiling: dropping periods */
};

/* The frame thread owns the drc and the playback ratio; session on and off
 * come from other threads (the netplay receive or menu thread) as a flag
 * only. Each submit passes the flag here: on a change the drc starts from
 * scratch (starves is the device's count now) and this returns 1, and the
 * caller puts the ratio back to 1. A reset from the other thread could
 * land mid-step and leave solo play pitched off after a session. */
int apu_drc_follow(struct apu_drc *d, int *seen, int session, unsigned starves);

/* One step: queued frames now, the target. Returns the ratio to play at. */
double apu_drc_step(struct apu_drc *d, int queued, int target);

/* The target to hold now: base plus what starvation taught. starves is
 * the device side's running count of starvations (tails played); frames
 * is what went out since the last call. */
int apu_drc_target(struct apu_drc *d, int base, unsigned starves, int frames);

/* A session's queue ceiling. The rate steers at most 5%, so a long own
 * lateness caught up at once (the det pacer catches up to a second) would
 * leave the sound that far behind for many seconds. Over target +
 * APU_DRC_CEIL_OVER (or cap, the most a backend can hold, when lower)
 * the period in hand fades out (APU_DRC_FADE_OUT: the caller ramps it to
 * zero and marks its guard dry, apu_guard_faded) and the next ones are
 * dropped (APU_DRC_DROP) until the queue is a third of the way back down
 * to the target; the first one kept then fades in (the guard). Periods
 * dropped are the catch-up's: the game played them while the device was
 * silent. cap <= 0 is no cap. */
#define APU_DRC_CEIL_OVER  7200     /* 150 ms */
enum { APU_DRC_KEEP, APU_DRC_FADE_OUT, APU_DRC_DROP };
int apu_drc_ceiling(struct apu_drc *d, int queued, int target, int cap);

#ifdef __cplusplus
}
#endif

#endif /* APU_DRC_H */
