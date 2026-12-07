/**
 * xbox_input tilt -- steering by tilting a phone or a tablet: the device's
 * accelerometer (with its gyroscope when it has one) drives one stick
 * axis of port 0 (openspec change tilt-steering).
 *
 * This half is pure: no SDL and no clock (samples carry their time), so
 * tests/input_tilt runs it on every host. It holds
 *   - the config ([tilt], enhance_tilt.c) and its clamps;
 *   - a complementary filter on the gravity vector (D2) and the steering
 *     angle, the rotation about the screen normal (D1);
 *   - the centre: the pose held at a re-centre, moved to the opposite
 *     landscape when the phone turns round (D3);
 *   - the angle to axis maths (D4);
 *   - the last-input-wins arbiter between tilt and the pad or the touch
 *     stick on that axis (D6), run from input_core.c's probe of port 0
 *     through the hook below (D5).
 *
 * The window's thread feeds the samples (tilt_sdl.c, Android and iOS);
 * the guest's poll thread runs the arbiter and reads the published steer
 * under a spin lock. xbox_TiltRecentre may be called from any thread.
 */
#ifndef XBOX_INPUT_TILT_H
#define XBOX_INPUT_TILT_H

#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* tilt.axis: the stick axis tilt drives. NONE is the default and means
 * the game did not opt in: nothing is offered. */
enum xbox_tilt_axis {
    XBOX_TILT_AXIS_NONE, XBOX_TILT_AXIS_LEFT_X, XBOX_TILT_AXIS_LEFT_Y,
    XBOX_TILT_AXIS_RIGHT_X, XBOX_TILT_AXIS_RIGHT_Y,
    XBOX_TILT_AXIS_COUNT
};

struct xbox_tilt_config {
    int axis;                   /* XBOX_TILT_AXIS_* */
    int enabled;                /* tilt.enabled, and offered on this host */
    float range;                /* degrees of tilt for full lock */
    float dead_zone;            /* degrees around the centre that read 0 */
    float smoothing;            /* 0..1: the filter's time constant (D2) */
    int invert;                 /* the axis's sign flipped */
};

#define XBOX_TILT_RANGE_DEF     30.0f
#define XBOX_TILT_RANGE_MIN     10.0f
#define XBOX_TILT_RANGE_MAX     90.0f
#define XBOX_TILT_DEAD_DEF      2.0f
#define XBOX_TILT_DEAD_MAX      10.0f
#define XBOX_TILT_SMOOTH_DEF    0.5f

/* "none", "left_x", "left_y", "right_x", "right_y"; and back (-1 for an
 * unknown name). */
const char *xbox_TiltAxisName(int axis);
int xbox_TiltAxisFromName(const char *name);

void xbox_TiltConfigDefaults(struct xbox_tilt_config *c);
/* Each held to its range (D4); *clamped set when v was outside it or not
 * a number (the default then). The dead zone also stays 5 degrees under
 * the range. */
float xbox_TiltClampRange(double v, int *clamped);
float xbox_TiltClampDeadZone(double v, float range, int *clamped);
float xbox_TiltClampSmoothing(double v, int *clamped);

/* The config in force: copied, published, never freed (as the touch
 * controls'). Turning tilt on asks for a re-centre and gives tilt the
 * axis (D6); off, the core's hook is removed, so a probe pays one load.
 * The config's one writer (init, then the menu). */
void xbox_TiltSetConfig(const struct xbox_tilt_config *c);
/* NULL before the first set: off. */
const struct xbox_tilt_config *xbox_TiltConfig(void);
/* 1 while a config with tilt on is in force. Any thread. */
int xbox_TiltOn(void);

/* The host's sensors, noted by the window's thread once it asked
 * (tilt_sdl.c, Android and iOS only, and only for a game that set
 * tilt.axis): accel 1 when an accelerometer answered. Any thread. */
void xbox_TiltNoteSensors(int accel, int gyro);
/* Whether tilt is offered (D7): a game that set tilt.axis, on a host
 * whose accelerometer answered. The menu's group shows only then. */
int xbox_TiltOffered(void);
/* Whether a gyroscope was listed (the menu says which sensors steer). */
int xbox_TiltHasGyro(void);
/* The listed accelerometer would not open: tilt stays offered (its switch
 * in sight) and steers nothing; the menu says why. */
void xbox_TiltNoteOpenFailed(void);
int xbox_TiltSensorsFailed(void);

/* ── the pure maths ──────────────────────────────────────────────────── */

/* The in-plane angle of gravity in degrees (D1): atan2(g.x, g.y), 0
 * upright in portrait, +90 with the device's right edge up. *valid is 0
 * when the phone is near flat (the in-plane part under 0.30 of |g|) or
 * g is too short to be gravity. The filter adds a band: once flat, it
 * steers again only past 0.40, and a moment flat (under 0.1 s) keeps
 * the last steer. */
float xbox_TiltTheta(const float g[3], int *valid);
/* d wrapped to (-180, 180]. */
float xbox_TiltWrap(float d);
/* The axis value of a steer angle (degrees, right positive) under c: the
 * dead zone, the rest rescaled to full at c->range, invert (D4). */
int16_t xbox_TiltAxisValue(float steer, const struct xbox_tilt_config *c);
/* The centre a re-centre takes at theta (D3): theta itself, the pose the
 * player holds; *offset receives its angle from the nearer landscape. */
float xbox_TiltCentreAt(float theta, float *offset);

/* ── the filter (the window's thread) ────────────────────────────────── */

/* A sample: m/s^2 with gravity reading +g away from the earth, or rad/s
 * counter-clockwise positive, SDL's device axes (X right, Y up, Z out of
 * the screen, in the natural orientation). t_ns is the sample's time on
 * any monotonic clock; 0 when unknown (the caller's own time then). */
void xbox_TiltAccel(const float a[3], uint64_t t_ns);
void xbox_TiltGyro(const float w[3], uint64_t t_ns);
/* The display's orientation changed: nothing steers until the phone has
 * held the opposite landscape half a second, which becomes the centre
 * (D3); given up once the old pose was held a second. */
void xbox_TiltOrientationChanged(void);
/* No samples for a while (the sensors stopped): no steer is published
 * until the next accelerometer sample. */
void xbox_TiltStale(void);
/* Ask for a re-centre at the next valid sample (D3). Any thread; nothing
 * while tilt is off. */
void xbox_TiltRecentre(void);

/* A game's gate (mod API v15 tilt_gate): shut (0), tilt does not steer
 * and the pad passes as it is; open (1, the start) as usual. Any
 * thread. */
void xbox_TiltGate(int open);

/* The published steer (degrees, right positive): 1 with *deg when there
 * is a centre and the last sample was valid, else 0. Any thread. */
int xbox_TiltSteer(float *deg);
/* Whether the device has sent a gyroscope sample since the last reset. */
int xbox_TiltGyroSeen(void);

/* ── the arbiter (D6) ────────────────────────────────────────────────── */

enum { XBOX_TILT_OWNER_TILT, XBOX_TILT_OWNER_PAD };
/* The pad's axis is active past this (0.2 of full travel). */
#define XBOX_TILT_PAD_ACTIVE 6554
/* The pad rests this long before tilt may take the axis back: a stick
 * swung through its centre passes under the bar for a probe or two. */
#define XBOX_TILT_REST_MS 200

struct xbox_tilt_arb {
    int owner;                  /* XBOX_TILT_OWNER_* */
    float kept;                 /* the steer at the pad's last active probe */
    int kept_valid;
    int resting;                /* the pad went quiet at rest_ms */
    uint64_t rest_ms;
};

/* One step, pure: the axis's value from the pad's value on it, whether a
 * finger holds the touch stick of that axis (active at any value), the
 * steer (have: whether there is one) and a millisecond clock. */
int16_t xbox_tilt_arbitrate(struct xbox_tilt_arb *a, int16_t pad, int held, int have,
                            float steer, const struct xbox_tilt_config *c, uint64_t now_ms);
/* The arbiter's owner now, for a test or the trace. */
int xbox_TiltOwner(void);

/* Where port 0's state came from (input_core.c's probe): a real pad, or
 * the touch controls with a bit for each stick a finger holds (the same
 * bits as touch.h's XBOX_TOUCH_SRC_*). */
#define XBOX_TILT_SRC_PAD         0u
#define XBOX_TILT_SRC_TOUCH       1u
#define XBOX_TILT_SRC_TOUCH_LEFT  2u
#define XBOX_TILT_SRC_TOUCH_RIGHT 4u

/* The hook input_core.c calls (installed while tilt is on): port 0's
 * mapped pad, changed in place on the configured axis. A real pad always
 * has the axis (a phone clipped into a controller must not steer); tilt
 * weighs only against the touch stick. Returns the count of changes tilt
 * made to the state so far, which the core adds to the packet so a title
 * that reads edges by it sees each. */
DWORD xbox_TiltFilter(DWORD port, XBOX_GAMEPAD *g, unsigned src, uint64_t now_ms);

/* Back to the start: no config, no samples, no centre (tests). */
void xbox_TiltReset(void);

/* input_core.c's side (implemented there). */
typedef DWORD (*xbox_input_tilt_fn)(DWORD port, XBOX_GAMEPAD *g, unsigned src,
                                    uint64_t now_ms);
void xbox_InputSetTiltFilter(xbox_input_tilt_fn fn);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_TILT_H */
