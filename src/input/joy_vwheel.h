/**
 * xbox_input joy_vwheel -- the virtual wheel's script and physics (cat
 * openspec change wheel-page-ffb D11.1), the pure half: no SDL and no
 * clock (callers pass the time), so tests/input_ffb runs it in closed loop
 * with the force model. joy_virtual_sdl.c attaches it as an SDL virtual
 * joystick (RECOMP_JOY_VIRTUAL).
 *
 * The script, one or more steps a line:
 *
 *     # comments
 *     device 046d:c29a "Driving Force GT" degrees=900 axes=3 buttons=25 hats=1
 *     physics inertia=0.02 friction=0.05 torque=2.0
 *     0:steer=0                 degrees, right +; hands on the wheel
 *     500:steer=-90~400         a ramp to -90 over 400 ms
 *     g120:throttle=1~200       g<poll>: by the title's port-0 polls
 *     g300:button0=1  g304:button0=0
 *     g400:hat0=up
 *     3000:hands=off            let go: the forces turn the wheel
 *     9000:@end
 *
 * One clock per script: wall ms from the title's first pad read, or g<poll>.
 * Hands on, the angle follows the script's target through a stiff virtual
 * hand; hands off, it integrates J * a = T_max * torque - b * w, clamped at
 * +-degrees / 2, torque being what the force device says the wheel makes.
 */
#ifndef XBOX_INPUT_JOY_VWHEEL_H
#define XBOX_INPUT_JOY_VWHEEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_VWHEEL_STEPS   512
#define XBOX_VWHEEL_BUTTONS 32
#define XBOX_VWHEEL_HATS    2

enum {
    XBOX_VW_STEER, XBOX_VW_THROTTLE, XBOX_VW_BRAKE, XBOX_VW_BUTTON, XBOX_VW_HAT,
    XBOX_VW_HANDS, XBOX_VW_END
};

struct xbox_vwheel_step {
    uint64_t at;                        /* ms, or polls */
    int      kind;                      /* XBOX_VW_* */
    int      idx;                       /* the button or hat */
    float    value;                     /* degrees, 0..1, 0/1, hat bits, hands on 1 */
    uint32_t ramp_ms;
    int      line;
};

struct xbox_vwheel {
    /* the device */
    uint16_t vid, pid;
    char     name[64];
    int      degrees;
    int      naxes, nbuttons, nhats;
    /* the physics, SI: kg m^2, N m s, N m */
    float    inertia, friction, torque;
    /* the script */
    int      clock_g;                   /* -1 not yet set, 0 ms, 1 polls */
    int      nsteps;
    struct xbox_vwheel_step step[XBOX_VWHEEL_STEPS];
    /* the state */
    int      next;
    int      hands_on;
    float    angle, vel;                /* degrees, degrees a second */
    float    target;                    /* the hand's, degrees */
    struct { float from, to; uint64_t t0; uint32_t ms; } ramp[3]; /* steer, throttle, brake */
    float    pedal[2];                  /* throttle, brake 0..1 */
    uint32_t buttons;
    uint8_t  hat[XBOX_VWHEEL_HATS];
    int      ended;
    uint64_t last_ms;
};

/* The preset devices: "dfgt" (046d:c29a, Driving Force GT, 900 degrees, 3
 * axes, 25 buttons, 1 hat) and "g29" (046d:c24f). 0, or -1 unknown. */
int xbox_VWheelPreset(struct xbox_vwheel *vw, const char *name);
/* RECOMP_JOY_VIRTUAL's value: "dfgt", "g29" or "@<script>". 0, or -1 with
 * err filled ("<file>:<line>: ..."). */
int xbox_VWheelLoad(struct xbox_vwheel *vw, const char *spec, char *err, size_t n);
/* A script's text over the device vw holds (the preset by default). */
int xbox_VWheelParse(struct xbox_vwheel *vw, const char *text, const char *name, char *err,
                     size_t n);

/* The torque the force device would make at this angle and rate, -1..1
 * of its maximum. */
typedef float (*xbox_vwheel_torque_fn)(void *ud, float angle_deg, float rate_dps);
/* Advance to now (ms since the script's start) and polls (the title's
 * port-0 polls): the steps due, the hand or the physics. */
void xbox_VWheelStep(struct xbox_vwheel *vw, uint64_t now_ms, uint64_t polls,
                     xbox_vwheel_torque_fn torque, void *ud);
/* The axes as the device reports them (SDL's -32768..32767): axis 0 the
 * steering (14-bit like the DFGT's, scaled), 1 and 2 the throttle and the
 * brake, separate and resting at +32767 as in native mode. */
int16_t xbox_VWheelAxis(const struct xbox_vwheel *vw, int axis);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_JOY_VWHEEL_H */
