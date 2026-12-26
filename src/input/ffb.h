/**
 * xbox_input ffb -- force feedback to a steering wheel (openspec change
 * wheel-page-ffb D6 to D8, D10, D11.3).
 *
 * This half is pure: no SDL, no Win32 and no clock of its own (callers pass
 * the time, or install one with xbox_FfbSetClock), so tests/input_ffb runs
 * it on every host. It holds
 *   - the model: per device, the sources (a game mod's frame and jolts,
 *     the title's pad rumble, the menu's test pulse, the base centring
 *     spring), the mute reasons, and the mapping of the wanted output onto
 *     what the device has, emulating a spring, a damper or a vibration in
 *     the constant force where the hardware lacks them (D6, D7);
 *   - the diffing that keeps one effect per kind, created once at open and
 *     only updated when it moves past a step (D8);
 *   - the scope ring the menu and the overlay draw (D11.3).
 *
 * A device is a struct xbox_ffb_ops: SDL haptics (ffb_sdl.c) or the
 * recording device (ffb_rec.c). The force thread (ffb_host.c) calls
 * xbox_FfbTick every 10 ms while any device is open.
 *
 * Locks: the inputs (mod frames, pad rumble, mutes, tests, claims) are
 * written by any thread under an input lock held for a copy only; the
 * device table is under its own lock, which a tick holds across the ops.
 * Opening and closing take the device lock; nothing here takes the input
 * backend's slot lock.
 */
#ifndef XBOX_INPUT_FFB_H
#define XBOX_INPUT_FFB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The player's settings per device ([input.joy.<key>] ffb*, D3). */
struct xbox_ffb_cfg {
    int on;                             /* ffb: this device's forces */
    int strength;                       /* 0..100: master gain */
    int centring;                       /* 0..100: the base spring */
    int spring, damper, rumble;         /* 0..100: scale a mod's (and the pad's) */
    int invert;                         /* the force's direction reversed */
};
#define XBOX_FFB_STRENGTH_DEF 75
#define XBOX_FFB_CENTRING_DEF 30
#define XBOX_FFB_SPRING_DEF   100
#define XBOX_FFB_DAMPER_DEF   100
#define XBOX_FFB_RUMBLE_DEF   60
/* Inline, so joy.c's config defaults need no link to the model. */
static inline void xbox_FfbCfgDefaults(struct xbox_ffb_cfg *c)
{
    c->on = 1;
    c->strength = XBOX_FFB_STRENGTH_DEF;
    c->centring = XBOX_FFB_CENTRING_DEF;
    c->spring = XBOX_FFB_SPRING_DEF;
    c->damper = XBOX_FFB_DAMPER_DEF;
    c->rumble = XBOX_FFB_RUMBLE_DEF;
    c->invert = 0;
}

/* A game mod's frame (mod API v17, D10). mod.h declares the same struct
 * for the mods, under the same guard, so mod.c passes it through. */
#ifndef XBOX_FFB_FRAME_DEFINED
#define XBOX_FFB_FRAME_DEFINED
struct xbox_ffb_frame {
    uint32_t size;
    float    force;                     /* -1..1, + turns the rim clockwise */
    float    spring;                    /* 0..1 */
    float    spring_centre;             /* -1..1 in steer units */
    float    damper;                    /* 0..1 */
    float    vibrate;                   /* 0..1 */
    float    vibrate_hz;                /* 0: 12 Hz */
    uint32_t flags;                     /* XBOX_FFB_PASS_PAD_RUMBLE */
};
#define XBOX_FFB_PASS_PAD_RUMBLE 0x1u
#define XBOX_FFB_CAN_FORCE   0x1u
#define XBOX_FFB_CAN_SPRING  0x2u
#define XBOX_FFB_CAN_DAMPER  0x4u
#define XBOX_FFB_CAN_VIBRATE 0x8u
#endif

/* What a device has (its ops' caps). */
#define XBOX_FFB_HW_CONSTANT   0x01u
#define XBOX_FFB_HW_SPRING     0x02u
#define XBOX_FFB_HW_DAMPER     0x04u
#define XBOX_FFB_HW_SINE       0x08u
#define XBOX_FFB_HW_LEFTRIGHT  0x10u
#define XBOX_FFB_HW_RUMBLE     0x20u   /* SDL_RumbleJoystick */
#define XBOX_FFB_HW_AUTOCENTRE 0x40u
#define XBOX_FFB_HW_GAIN       0x80u

/* The mute reasons (D7): while any is set the mod, pad and base sources
 * give 0; test survives MENU only. */
#define XBOX_FFB_MUTE_MENU    0x01u
#define XBOX_FFB_MUTE_FOCUS   0x02u
#define XBOX_FFB_MUTE_SUSPEND 0x04u
#define XBOX_FFB_MUTE_STALE   0x08u    /* per device: the claiming mod went quiet */
#define XBOX_FFB_MUTE_OFF     0x10u    /* per device: input.ffb or ffb off */

/* The sources, as the recording device spells them (src column). */
#define XBOX_FFB_SRC_MOD  0x1u          /* 'm' */
#define XBOX_FFB_SRC_PAD  0x2u          /* 'p' */
#define XBOX_FFB_SRC_BASE 0x4u          /* 'b' */
#define XBOX_FFB_SRC_TEST 0x8u          /* 't' */

/* The model's timing (D7, D8, D10). */
#define XBOX_FFB_TICK_MS      10
#define XBOX_FFB_STALE_MS     200
#define XBOX_FFB_FADE_MS      250
#define XBOX_FFB_TEST_MS      1000
#define XBOX_FFB_JOLTS        4
#define XBOX_FFB_JOLT_MIN_MS  20
#define XBOX_FFB_JOLT_MAX_MS  1000
/* Emulated coefficients' caps: at 100 Hz over USB a stiffer emulated
 * spring oscillates (D6). Constants, not keys: the tester may lower them. */
#define XBOX_FFB_EMU_SPRING_MAX 0.6f
#define XBOX_FFB_EMU_DAMPER_MAX 0.5f
/* An emulated square vibration in the constant force is held to this: the
 * 100 Hz tick can draw no faster wave. */
#define XBOX_FFB_EMU_VIB_HZ_MAX 25.0f
/* The runaway guard (D6): the force's sign on a constant-only wheel is
 * the player's Invert force, unverified until someone feels it, and with
 * it wrong the emulated spring and damper push the rim away from centre.
 * A rim that speeds away from the spring's centre against the commanded
 * force for this many ticks and reaches this share of the lock ran away:
 * no hand cranks a rim for 150 ms without a deceleration in between, and
 * a motor driving the wrong way never decelerates before the stop. */
#define XBOX_FFB_RUNAWAY_TICKS 15
#define XBOX_FFB_RUNAWAY_STEER 0.95f
/* Pad rumble's motors as periods (D8): the low motor a heavy slow shake,
 * the high one a light buzz. */
#define XBOX_FFB_LOW_HZ  12.0f
#define XBOX_FFB_HIGH_HZ 40.0f
/* The menu's test pulses (D4). */
enum { XBOX_FFB_TEST_LEFT = 1, XBOX_FFB_TEST_RIGHT, XBOX_FFB_TEST_RUMBLE };

/* The effect kinds, one of each at most per device. */
enum {
    XBOX_FFB_FX_CONSTANT, XBOX_FFB_FX_SPRING, XBOX_FFB_FX_DAMPER, XBOX_FFB_FX_SINE,
    XBOX_FFB_FX_LEFTRIGHT, XBOX_FFB_FX_COUNT
};
const char *xbox_FfbKindName(int kind);

/* One effect's parameters, the fields its kind reads: constant level
 * (-1..1, right +); spring coeff (0..1) and centre (-1..1); damper coeff;
 * sine magnitude (0..1) and period_ms; left/right large and small (0..1). */
struct xbox_ffb_effect {
    float    level;
    float    coeff;
    float    centre;
    float    magnitude;
    uint32_t period_ms;
    float    large, small;
};

struct xbox_ffb_tick_info;

/* A device. caps once at open; create each kind the model uses at open;
 * update and run by kind; rumble for SDL_RumbleJoystick (ms the duration,
 * renewed by the model while held); autocentre 0..100; close releases it
 * (the haptic, or the file). Any op may be NULL where the caps say it is
 * never called. */
struct xbox_ffb_ops {
    uint32_t (*caps)(void *dev);
    int  (*create)(void *dev, int kind);
    int  (*update)(void *dev, int kind, const struct xbox_ffb_effect *e);
    int  (*run)(void *dev, int kind);
    int  (*stop_all)(void *dev);
    int  (*rumble)(void *dev, float low, float high, uint32_t ms);
    int  (*autocentre)(void *dev, int percent);
    void (*close)(void *dev);
    /* Optional: the tick's record (ffb_rec.c writes its CSV row here). */
    void (*record)(void *dev, const struct xbox_ffb_tick_info *t);
};

/* Where the wheel is, read at each tick by the attacher (the steering
 * axis through joy.c's D2 maths): 1 with the outputs set, 0 when unknown
 * (the emulated terms then hold at 0). */
typedef int (*xbox_ffb_pos_fn)(void *ud, float *angle_deg, float *steer);

/* The wanted output, device-neutral (D6). */
struct xbox_ffb_out {
    float constant;                     /* -1..1, right + */
    float spring_k, spring_c;           /* 0..1, -1..1 */
    float damper_b;                     /* 0..1 */
    float vib_mag, vib_hz;              /* 0..1, Hz */
    float lr_low, lr_high;              /* 0..1 */
    float rumble_low, rumble_high;      /* 0..1 */
};

/* One tick of one device, for the recording device's row. */
struct xbox_ffb_tick_info {
    uint64_t t_ms;
    int      player;
    unsigned src, mute;
    struct xbox_ffb_frame req;          /* the mod's frame in force (zeros when none) */
    float    jolt, pad_low, pad_high;
    struct xbox_ffb_out out;            /* after the mapping, strength and invert */
    float    angle_deg, steer, rate_dps;
    const char *ops;                    /* "create:constant;run:constant;update:spring" */
};

/* ── the clock ───────────────────────────────────────────────────────── */

/* Monotonic ms for the inputs' stamps (mod frames, jolts, tests); the
 * force thread installs the host's, tests a fake. 0 before one is set. */
void xbox_FfbSetClock(uint64_t (*now_ms)(void));
uint64_t xbox_FfbNow(void);

/* ── devices ─────────────────────────────────────────────────────────── */

#define XBOX_FFB_MAX_DEV 9              /* the joysticks, and the phantom */

/* A device with a force output for player (0..3), its config key's
 * settings (xbox_FfbSetConfig) applied. Creates one effect per kind it
 * has and the model uses, runs each at 0, sets autocentre 0. Returns a
 * handle (>= 0), or -1 (no caps, the table full). */
int  xbox_FfbOpen(const struct xbox_ffb_ops *ops, void *dev, int player, const char *key,
                  xbox_ffb_pos_fn pos, void *pos_ud);
/* Detach h: its effects stopped, the device closed through its ops.
 * restore hands the wheel its own autocentre back at the device's
 * centring, as at exit (D7): every close but an unplug, where the device
 * is gone, so a wheel the player turned off, left the Wheel page's listen
 * on or unbound is never left limp. */
void xbox_FfbClose(int h, int restore);
/* Every device: effects stopped, autocentre back to its centring, closed
 * (exit, D7). */
void xbox_FfbShutdown(void);
/* The same where the force thread may have died holding a lock (a Windows
 * exit that killed it mid-tick): the locks are only tried, and a device
 * table that stays locked is left to the OS. 0 when it ran. */
int  xbox_FfbShutdownTry(void);
/* Open devices, and the handle feeding player (-1). */
int  xbox_FfbCount(void);
int  xbox_FfbHandleOf(int player);
/* Back to the start, devices dropped without their ops (tests). */
void xbox_FfbReset(void);

/* ── inputs, any thread ──────────────────────────────────────────────── */

/* Per device key; an unknown key gets the defaults. Applied at the next
 * tick; a device whose on turns 0 is muted OFF. */
void xbox_FfbSetConfig(const char *key, const struct xbox_ffb_cfg *c);
/* input.ffb: 0 mutes every device OFF. */
void xbox_FfbSetEnabled(int on);
int  xbox_FfbEnabled(void);
/* The claiming mod's frame for player and its stamp; 0, or -1 for a
 * player out of range. */
int  xbox_FfbModFrame(uint32_t player, const struct xbox_ffb_frame *f, uint64_t now);
/* A one-shot pull (force -1..1, ms 20..1000, linear decay; 4 slots, the
 * oldest dropped). */
int  xbox_FfbJolt(uint32_t player, float force, uint32_t ms, uint64_t now);
/* The title's motors for port (0..65535 each): 1 when a device on that
 * player takes them (its pad source is live), else 0. They hold until the
 * title's next SetState, as a pad's motors do: a title rumbles for as long
 * as it likes without repeating itself, so no timeout here can tell a hung
 * guest from a long rumble (the pad itself would keep shaking too). */
int  xbox_FfbPadRumble(uint32_t port, uint16_t low, uint16_t high);
/* The menu's test pulse (XBOX_FFB_TEST_*) for 1 s on the device with
 * config key key (the Wheel page's wheel), or on every device for NULL. */
void xbox_FfbTest(int kind, const char *key, uint64_t now);
/* A global mute reason on or off (MENU, FOCUS, SUSPEND). */
void xbox_FfbMute(unsigned bit, int on);
unsigned xbox_FfbMutes(void);
/* One force driver per game (D10): 0 for the first claim, -1 after. */
int  xbox_FfbClaim(void);
void xbox_FfbUnclaim(void);
int  xbox_FfbClaimed(void);

/* ── the tick (the force thread) ─────────────────────────────────────── */

void xbox_FfbTick(uint64_t now);

/* ── readers ─────────────────────────────────────────────────────────── */

/* What reaches the hands on player's device now (XBOX_FFB_CAN_*); 0 when
 * muted, off or none. */
uint32_t xbox_FfbCanMask(uint32_t player);
/* The caps of player's device (XBOX_FFB_HW_*), 0 without one. */
uint32_t xbox_FfbCaps(uint32_t player);
/* 1 when the runaway guard (XBOX_FFB_RUNAWAY_TICKS) holds player's
 * emulated spring and damper off; Invert force changing re-arms them. */
int xbox_FfbEmuHeld(uint32_t player);
/* "constant force, spring (emulated), damper (emulated), rumble" or
 * "rumble only" for player's device; "" without one. */
void xbox_FfbDescribe(uint32_t player, char *buf, size_t n);
/* The scope (D11.3): the last max ticks of player's device, oldest
 * first; returns the count. Lock-free (a sequence counter). */
#define XBOX_FFB_SCOPE 400
struct xbox_ffb_scope_pt {
    float force;                        /* out constant after the strength */
    float angle;                        /* steer, -1..1 */
    float vib;                          /* the vibration's magnitude */
    uint8_t mute;                       /* a mute bit was set */
};
int xbox_FfbScope(uint32_t player, struct xbox_ffb_scope_pt *out, int max);
/* The ticks the scope has seen (moves while it runs). */
uint32_t xbox_FfbScopeSeq(uint32_t player);

/* The D6 mapping by itself (tests): want onto a device with caps, the
 * emulated terms from steer and vel_norm, the clamp, the strength and
 * invert; t_ms times the emulated square vibration. The spring's centre
 * leaves in steer units, never inverted: a firmware spring pulls to a
 * place on the axis whichever way the constant force's sign runs, and the
 * SDL device turns steer units into the axis' own (xbox_JoySteerToAxis). */
void xbox_FfbMap(uint32_t caps, const struct xbox_ffb_cfg *cfg, const struct xbox_ffb_out *want,
                 float steer, float vel_norm, uint64_t t_ms, struct xbox_ffb_out *out);


/* ── the recording device (ffb_rec.c, D11.2) ─────────────────────────── */

/* RECOMP_FFB_FAKE's value: "<path.csv>[;caps=a+b+...][;phantom]". The
 * caps' names: constant, spring, damper, sine, leftright, rumble,
 * autocentre, gain; none given means all. 0 for an empty spec. */
int xbox_FfbFakeSpec(const char *spec, char *path, size_t n, uint32_t *caps, int *phantom);
uint32_t xbox_FfbCapsFromNames(const char *names);

struct xbox_ffb_rec;
/* A recording device with caps, writing to path (shared by every
 * recording device of the run: one header, one row per device per tick;
 * NULL or "" records nothing and only keeps the counts). */
struct xbox_ffb_rec *xbox_FfbRecOpen(const char *path, uint32_t caps);
extern const struct xbox_ffb_ops xbox_ffb_rec_ops;
/* The torque the hardware would make now (-1..1 of its maximum): the
 * constant, plus the device-side spring and damper when its caps have
 * them, as a wheel's firmware runs the condition effects. steer -1..1,
 * vel_norm steer a second over 10. For the virtual wheel's physics. */
float xbox_FfbRecTorque(const struct xbox_ffb_rec *r, float steer, float vel_norm);
/* Counts since open (tests): creates, updates, runs, rumbles, rows. */
struct xbox_ffb_rec_counts {
    unsigned create, update, run, rumble, rows, stop_all, autocentre;
    int last_autocentre;
    float rumble_low, rumble_high;
};
void xbox_FfbRecCounts(const struct xbox_ffb_rec *r, struct xbox_ffb_rec_counts *out);
/* The counts of the last recording device closed (tests: the autocentre a
 * detach left the wheel at). */
void xbox_FfbRecLastClosed(struct xbox_ffb_rec_counts *out);
/* The shared file flushed (tests read it back). */
void xbox_FfbRecFlush(void);

/* ── the host side (ffb_host.c, every host) ───────────────────────────── */

/* Once, from enhance_joy_start (the config is published): the clock, the
 * pad rumble hook, the exit stop and, with RECOMP_FFB_FAKE's phantom, the
 * phantom wheel on player 1. Idempotent. */
void xbox_FfbHostStart(void);
/* A joystick with a force output for player: xbox_FfbOpen, and the force
 * thread started. -1 when it would not open; a recording device is then
 * released here, any other device stays the caller's. The device is the recording one when RECOMP_FFB_FAKE is
 * set (the SDL attacher asks xbox_FfbHostFake first). */
int  xbox_FfbHostAttach(const struct xbox_ffb_ops *ops, void *dev, int player, const char *key,
                        xbox_ffb_pos_fn pos, void *pos_ud);
/* restore as xbox_FfbClose's. */
void xbox_FfbHostDetach(int h, int restore);
/* RECOMP_FFB_FAKE parsed once: 1 with its path and caps when set. */
int  xbox_FfbHostFake(char *path, size_t n, uint32_t *caps);
/* A recording device for key, opened through the fake spec and kept by
 * key, so the virtual wheel's physics finds the torque it makes. NULL
 * without RECOMP_FFB_FAKE. */
struct xbox_ffb_rec *xbox_FfbHostRecFor(const char *key);
struct xbox_ffb_rec *xbox_FfbHostRecOf(const char *key);
/* Called by the force thread before each tick (the virtual wheel's
 * physics); one hook. */
void xbox_FfbHostSetTickHook(void (*fn)(uint64_t now_ms));
/* The force thread stopped and every device released (exit, tests). */
void xbox_FfbHostStop(void);
/* 1 while the force thread runs (tests: a run with forces off has none). */
int  xbox_FfbHostRunning(void);
/* The host's monotonic ms (the force clock). */
uint64_t xbox_FfbHostNowMs(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_FFB_H */
