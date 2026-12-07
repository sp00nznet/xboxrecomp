/**
 * xbox_input joy -- wheels, pedals, shifters and flight sticks (joysticks
 * that are not gamepads) as an extra source for a port's Duke pad (cat
 * openspec change input-wheel).
 *
 * This half is pure: no SDL, no Win32 and no clock (callers pass the time),
 * so tests/input_joy runs it on every host. It holds
 *   - the binding model: a source (axisN, buttonN, hatN_dir) has one target
 *     (a Duke control, a stick axis or a stick half), a mode and its tuning
 *     (D5);
 *   - the axis maths and the per-axis merge onto the pad (D3, D5);
 *   - the config in force ([input.joy.<key>], enhance_joy.c) and what the
 *     backend asks of it: whether a device is wanted open, which player it
 *     feeds, a gamepad moved across with as = "joystick" (D1, D2, D6);
 *   - the hook input_core.c's probe calls while any device has a binding;
 *   - the menu's capture detector (D7);
 *   - the pure helpers of the Windows DirectInput backend (phase 2, D9).
 *
 * The host side (xinput_device.c's SDL branch) lists and opens the devices
 * and reads them for the hook through the backend's joy_read.
 */
#ifndef XBOX_INPUT_JOY_H
#define XBOX_INPUT_JOY_H

#include <stddef.h>
#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Devices listed at once, and what a device reads past these is ignored
 * (one [INPUT] line when it opens). */
#define XBOX_JOY_MAX       8
#define XBOX_JOY_AXES      16
#define XBOX_JOY_BUTTONS   64
#define XBOX_JOY_HATS      4
/* "guid_" + 32 hex digits + NUL fits; "046d_c24f" is the usual key. */
#define XBOX_JOY_KEY_LEN   40
#define XBOX_JOY_NAME_LEN  64
/* Devices the config holds tables for. */
#define XBOX_JOY_CFG_MAX   8

/* SDL's hat bits (SDL_HAT_UP ...), which the DirectInput side produces too. */
#define XBOX_JOY_HAT_UP    0x01
#define XBOX_JOY_HAT_RIGHT 0x02
#define XBOX_JOY_HAT_DOWN  0x04
#define XBOX_JOY_HAT_LEFT  0x08

/* One read of a device (the backend's joy_read and joy_peek). */
struct xbox_joy_raw {
    int16_t  axis[XBOX_JOY_AXES];
    uint64_t buttons;                   /* bit i: button i */
    uint8_t  hat[XBOX_JOY_HATS];        /* XBOX_JOY_HAT_* bits */
    uint8_t  naxes, nbuttons, nhats;
    char     key[XBOX_JOY_KEY_LEN];
};

/* What the device is, as SDL (or DirectInput) names it: the menu's Type. */
enum {
    XBOX_JOY_TYPE_OTHER, XBOX_JOY_TYPE_WHEEL, XBOX_JOY_TYPE_FLIGHT_STICK,
    XBOX_JOY_TYPE_THROTTLE, XBOX_JOY_TYPE_ARCADE_STICK, XBOX_JOY_TYPE_GAMEPAD,
    XBOX_JOY_TYPE_COUNT
};
const char *xbox_JoyTypeName(int type);

/* A listed device (the backend's joy_list, for the menu). Counts and rest
 * values are known only while it is open. */
struct xbox_joy_info {
    int     dev;                        /* the index joy_read and joy_peek take */
    char    key[XBOX_JOY_KEY_LEN];
    char    name[XBOX_JOY_NAME_LEN];
    int     type;                       /* XBOX_JOY_TYPE_* */
    int     naxes, nbuttons, nhats;
    int     open;
    int16_t rest[XBOX_JOY_AXES];
};

/* ── sources and targets (D5) ────────────────────────────────────────── */

/* A source index: the axes, then the buttons, then four directions per
 * hat (up, down, left, right). */
#define XBOX_JOY_SRC_AXIS(i)     (i)
#define XBOX_JOY_SRC_BUTTON(i)   (XBOX_JOY_AXES + (i))
#define XBOX_JOY_SRC_HAT(h, d)   (XBOX_JOY_AXES + XBOX_JOY_BUTTONS + (h) * 4 + (d))
#define XBOX_JOY_SRC_COUNT       (XBOX_JOY_AXES + XBOX_JOY_BUTTONS + XBOX_JOY_HATS * 4)
enum { XBOX_JOY_DIR_UP, XBOX_JOY_DIR_DOWN, XBOX_JOY_DIR_LEFT, XBOX_JOY_DIR_RIGHT };

static inline int xbox_JoySrcIsAxis(int src) { return src >= 0 && src < XBOX_JOY_AXES; }
/* The config key of a source ("axis2", "button12", "hat0_up") into buf,
 * or NULL for an index out of range; and back (-1 for an unknown name). */
const char *xbox_JoySourceName(int src, char *buf, size_t n);
int xbox_JoySourceFromName(const char *name);
/* The menu's words: "Axis 2", "Button 12", "Hat up" ("Hat 1 up" past the
 * first hat). */
const char *xbox_JoySourceLabel(int src, char *buf, size_t n);

/* A target: none, a Duke control (InputControl + 1: the D-pad, Start, Back,
 * the thumbs, A to White, the triggers), a stick axis, or a stick half
 * (one direction, 0 to full). */
enum {
    XBOX_JOY_T_NONE = 0,
    XBOX_JOY_T_CONTROL = 1,             /* + INPUT_DPAD_UP .. INPUT_RIGHT_TRIGGER */
    XBOX_JOY_T_LEFT_X = 17, XBOX_JOY_T_LEFT_Y, XBOX_JOY_T_RIGHT_X, XBOX_JOY_T_RIGHT_Y,
    XBOX_JOY_T_LEFT_X_POS, XBOX_JOY_T_LEFT_X_NEG, XBOX_JOY_T_LEFT_Y_POS, XBOX_JOY_T_LEFT_Y_NEG,
    XBOX_JOY_T_RIGHT_X_POS, XBOX_JOY_T_RIGHT_X_NEG, XBOX_JOY_T_RIGHT_Y_POS,
    XBOX_JOY_T_RIGHT_Y_NEG,
    XBOX_JOY_T_COUNT
};
/* "none", "a", "right_trigger", "left_x", "left_y+" ...; and back (-1). */
const char *xbox_JoyTargetName(int target);
int xbox_JoyTargetFromName(const char *name);
static inline int xbox_JoyTargetIsStick(int t) { return t >= XBOX_JOY_T_LEFT_X && t <= XBOX_JOY_T_RIGHT_Y; }
static inline int xbox_JoyTargetIsHalf(int t) { return t >= XBOX_JOY_T_LEFT_X_POS && t < XBOX_JOY_T_COUNT; }
/* The stick axis of a half, or of an axis itself; 0 otherwise. */
int xbox_JoyTargetAxisOf(int target);
/* A Duke control target with a pressure value (A to White, the triggers). */
int xbox_JoyTargetIsAnalog(int target);

/* ── the binding and the axis maths (D5) ─────────────────────────────── */

enum { XBOX_JOY_MODE_FULL, XBOX_JOY_MODE_PEDAL, XBOX_JOY_MODE_UPPER, XBOX_JOY_MODE_LOWER,
       XBOX_JOY_MODE_COUNT };
const char *xbox_JoyModeName(int mode);
int xbox_JoyModeFromName(const char *name);

struct xbox_joy_bind {
    uint8_t target;                     /* XBOX_JOY_T_* */
    uint8_t mode;                       /* XBOX_JOY_MODE_* (axes only) */
    uint8_t invert;
    uint8_t pad_;
    float   range;                      /* travel for full output, dead + 0.05 .. 1 */
    float   dead_zone;                  /* 0 .. 0.5 */
    float   min;                        /* output just past the dead zone, 0 .. 0.5 */
};

#define XBOX_JOY_DEAD_MAX      0.5f
#define XBOX_JOY_DEAD_PEDAL    0.02f
#define XBOX_JOY_RANGE_GAP     0.05f
#define XBOX_JOY_MIN_MAX       0.5f
/* The dead zone a bind with a minimum gets at least: 0.5% of the travel,
 * about 2.5 steps of a 10-bit axis. */
#define XBOX_JOY_MIN_DEAD      0.005f

/* An unbound source with mode's defaults (range 1, minimum 0, the dead
 * zone 0 for full and 0.02 for the pedal modes). */
void xbox_JoyBindDefaults(struct xbox_joy_bind *b, int mode);
float xbox_JoyDeadDefault(int mode);
/* Each held to its range; *clamped set when v was outside it or not a
 * number. The range also stays XBOX_JOY_RANGE_GAP over the dead zone. */
float xbox_JoyClampDead(double v, int *clamped);
float xbox_JoyClampRange(double v, float dead, int *clamped);
float xbox_JoyClampMin(double v, int *clamped);

/* An axis reading through b: invert, the mode, the dead zone (at least
 * XBOX_JOY_MIN_DEAD when min > 0), the range and the minimum. -1..1 for full (sign kept), 0..1 otherwise. *in, when
 * not NULL, receives the unit input before the shaping (the menu's Now). */
float xbox_JoyAxisOut(int16_t v, const struct xbox_joy_bind *b, float *in);
/* out (-1..1) written to target on g, the larger magnitude winning against
 * what g holds there (a target may have several sources): a stick axis
 * round(out * 32767), a half its sign, an analog control round(|out| *
 * 255), a digital one pressed at |out| >= threshold_pct / 100. */
void xbox_JoyWrite(XBOX_GAMEPAD *g, int target, float out, int threshold_pct);

/* src on top of dst (D3): buttons ORed, analog values the larger, and each
 * stick axis on its own the larger magnitude (the destination wins ties).
 * Not xbox_InputMap_PadMerge's whole-stick rule: a wheel writes only X,
 * and a pad stick resting at (0, 1200) must not outvote the steering. */
void xbox_JoyMerge(XBOX_GAMEPAD *dst, const XBOX_GAMEPAD *src);

/* ── the config ([input.joy.<key>], enhance_joy.c) ───────────────────── */

struct xbox_joy_dev_cfg {
    char key[XBOX_JOY_KEY_LEN];
    int  player;                        /* 1..4: slot player - 1 */
    int  as_joystick;                   /* a gamepad SDL maps, moved here (D1) */
    struct xbox_joy_bind src[XBOX_JOY_SRC_COUNT];
};

struct xbox_joy_config {
    int enabled;                        /* input.joysticks: the kill switch */
    int threshold;                      /* input.pad_threshold, percent */
    int ndev;
    struct xbox_joy_dev_cfg dev[XBOX_JOY_CFG_MAX];
};

void xbox_JoyConfigDefaults(struct xbox_joy_config *c);
/* The table for key, or NULL. */
struct xbox_joy_dev_cfg *xbox_JoyConfigFind(struct xbox_joy_config *c, const char *key);
const struct xbox_joy_dev_cfg *xbox_JoyConfigFindConst(const struct xbox_joy_config *c,
                                                       const char *key);
/* The table for key, added with player 1 and no binding when absent; NULL
 * when the config is full. */
struct xbox_joy_dev_cfg *xbox_JoyConfigAdd(struct xbox_joy_config *c, const char *key);
/* How many sources of d have a target. */
int xbox_JoyDevBound(const struct xbox_joy_dev_cfg *d);
/* d's partial pad from one read (zeroed first). */
void xbox_JoyMapDevice(const struct xbox_joy_dev_cfg *d, const struct xbox_joy_raw *raw,
                       int threshold_pct, XBOX_GAMEPAD *out);

/* The config in force: copied, published, never freed (a poll on another
 * thread may still read the old one, as xbox_InputSetPadSetup's). Installs
 * the core's hook while any device has a binding and the switch is on,
 * and removes it otherwise, so a stock probe pays one load. The writers
 * are the init and the menu, never at once. */
void xbox_JoySetConfig(const struct xbox_joy_config *c);
/* NULL before the first set: off, nothing wanted. */
const struct xbox_joy_config *xbox_JoyConfig(void);
/* input.joysticks (on before the first set, so a backend that lists before
 * the config is read lists; it opens nothing until a binding says so). */
int xbox_JoyEnabled(void);
/* Whether the backend should hold key's device open: the switch on, and a
 * binding for it, or the menu listening. Any thread. */
int xbox_JoyWanted(const char *key);
/* Whether a gamepad with this key was moved to the joystick side (D1). */
int xbox_JoyAsJoystick(const char *key);
/* The menu's device page is shown (1) or left (0): every listed device is
 * wanted open while it is, so the readout and capture see it. */
void xbox_JoyListen(int on);
int xbox_JoyListening(void);
/* Moves on every config set and listen change: the backend rescans when
 * it differs from the one it last saw. */
unsigned xbox_JoyGeneration(void);

/* The device key (D4): "<vvvv>_<pppp>" in lower-case hex, or "guid_" and
 * the 16 GUID bytes in hex when vendor and product are both 0. */
void xbox_JoyKey(uint16_t vendor, uint16_t product, const uint8_t guid[16],
                 char out[XBOX_JOY_KEY_LEN]);
/* A key's shape is one of the two above. */
int xbox_JoyKeyValid(const char *key);

/* ── the hook (D3, D8) ───────────────────────────────────────────────── */

/* The backend's read of device index dev (0..XBOX_JOY_MAX-1):
 * ERROR_SUCCESS with *raw filled, or ERROR_DEVICE_NOT_CONNECTED. */
typedef DWORD (*xbox_joy_read_fn)(int dev, struct xbox_joy_raw *raw);

/* Every open, bound device that feeds port, read through rd and merged
 * onto g (the mapped pad, or zeros when the slot has none). *fed is set
 * when at least one device feeds the port, connected or idle: a wheel
 * alone makes the slot connected. Returns the count of changes to the
 * joysticks' part of the port so far, which the core adds to the packet
 * so a title that reads edges by it sees a wheel-only change. */
DWORD xbox_JoyFeed(DWORD port, XBOX_GAMEPAD *g, int *fed, xbox_joy_read_fn rd);

/* Back to the start: no config, not listening, no counts (tests). */
void xbox_JoyReset(void);

/* input_core.c's side (implemented there). */
typedef DWORD (*xbox_input_joy_fn)(DWORD port, XBOX_GAMEPAD *g, int *fed, xbox_joy_read_fn rd);
void xbox_InputSetJoyHook(xbox_input_joy_fn fn);
/* A joystick came or went: every slot's cached connection is asked again
 * at the next read (as xbox_InputTouchChanged does for slot 0). */
void xbox_InputJoyChanged(void);
/* The backend's list and its try-lock read, for the menu (0 and
 * ERROR_DEVICE_NOT_CONNECTED on a backend without joysticks). */
int xbox_InputJoyList(struct xbox_joy_info *out, int max);
DWORD xbox_InputJoyPeek(int dev, struct xbox_joy_raw *raw);

/* ── capture (D7) ────────────────────────────────────────────────────── */

/* An axis is a candidate once it is this far from its rest (a quarter of
 * the travel), binds once held XBOX_JOY_CAP_HOLD_MS or back under half the
 * bar; the first XBOX_JOY_CAP_SETTLE_MS of a device re-take its rest (a
 * wheel still self-centring); past XBOX_JOY_CAP_TIMEOUT_MS it gives up. */
#define XBOX_JOY_CAP_BAR        16384
#define XBOX_JOY_CAP_HOLD_MS    400
#define XBOX_JOY_CAP_SETTLE_MS  300
#define XBOX_JOY_CAP_TIMEOUT_MS 10000

struct xbox_joy_pick {
    int dev;                            /* device index */
    int src;                            /* XBOX_JOY_SRC_* */
    int target;                         /* the row's, or its half for a pedal on a stick */
    int mode, invert;
};

struct xbox_joy_capture {
    int target;
    uint64_t t0;
    int seen[XBOX_JOY_MAX];
    uint64_t first[XBOX_JOY_MAX];
    int16_t rest[XBOX_JOY_MAX][XBOX_JOY_AXES];
    uint64_t held_btn[XBOX_JOY_MAX];    /* held at arm: waits for a release */
    uint8_t held_hat[XBOX_JOY_MAX][XBOX_JOY_HATS];
    int32_t peak[XBOX_JOY_MAX][XBOX_JOY_AXES];
    uint64_t over[XBOX_JOY_MAX][XBOX_JOY_AXES];   /* past the bar since; 0 not */
};

void xbox_JoyCaptureStart(struct xbox_joy_capture *c, int target, uint64_t now);
/* One frame: raw[dev] for each device whose ok[dev] is set (n of them).
 * 1 with *pick filled when a source bound, 0 while waiting, -1 once timed
 * out. */
int xbox_JoyCaptureStep(struct xbox_joy_capture *c, const struct xbox_joy_raw *raw,
                        const int *ok, int n, uint64_t now, struct xbox_joy_pick *pick);
/* The mode, invert and target an axis bound to target gets from its rest
 * and the direction it moved (D7's inference). */
void xbox_JoyInferAxis(int target, int16_t rest, int32_t delta, struct xbox_joy_pick *p);

/* ── DirectInput's pure helpers (phase 2, D9) ────────────────────────── */

/* A POV reading (hundredths of a degree clockwise from up; 0xFFFF or any
 * value past 35999 is centred) as XBOX_JOY_HAT_* bits, 45 degrees a
 * direction. */
uint8_t xbox_JoyPovToHat(uint32_t pov);
/* A RawInput device name is an XInput device ("IG_", SDL's own test). */
int xbox_JoyNameIsXInput(const char *name);
/* VID_xxxx and PID_xxxx from a device name or path; 1 when both found. */
int xbox_JoyNameVidPid(const char *name, uint16_t *vid, uint16_t *pid);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_JOY_H */
