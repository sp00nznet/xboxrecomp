/**
 * xbox_input touch -- on-screen touch controls: a Duke pad drawn over the
 * game and played with the fingers, for a phone or a tablet with no
 * controller (the touch-controls design).
 *
 * This half is pure: no SDL, no overlay and no clock (the caller passes
 * now_ms), so tests/input_touch runs it on every host. It holds
 *   - the config's parsers (the layout itself, a list of controls, is
 *     touch_layout.h's) and the resolution of a layout against the
 *     window's safe area;
 *   - the finger table: capture, the hit tests, the stick and D-pad math
 *     and the Duke state the held fingers make;
 *   - the show/hide state machine (D6), which decides between the
 *     controls, the "Connect a game controller" banner and nothing;
 *   - the published pad, which input_core.c reads as host slot 0 while the
 *     controls are shown and no real pad answers there (D4);
 *   - the menu's pointer while the in-game menu is open (D7).
 *
 * Every write happens on one thread, the window's (SDL's main thread);
 * the guest's poll thread and the flip tick only copy the published pad
 * under a spin lock and read the live flag. touch_sdl.c feeds it SDL's
 * finger events; another host (Win32's WM_POINTER, later) would feed the
 * same calls.
 *
 * Positions are in points: SDL's window coordinates, UIKit points on iOS,
 * which are about the same physical size on a phone and a tablet, so a
 * thumb-sized stick stays thumb-sized on both.
 */
#ifndef XBOX_INPUT_TOUCH_H
#define XBOX_INPUT_TOUCH_H

#include <stddef.h>
#include <stdint.h>
#include "xinput_xbox.h"
#include "input_map.h"   /* InputRaw */
#include "touch_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The controls of the fixed table the layout had before it became a list
 * (touch_layout.h), named as [input.bindings] names them where it can: the
 * old touch.layout.<control> and touch.hide keys still name them. FACE is
 * one cluster holding A, B, X and Y, so its spacing does not stretch with
 * the screen's aspect. */
enum xbox_touch_control {
    XBOX_TOUCH_LEFT_STICK, XBOX_TOUCH_RIGHT_STICK, XBOX_TOUCH_DPAD, XBOX_TOUCH_FACE,
    XBOX_TOUCH_BLACK, XBOX_TOUCH_WHITE, XBOX_TOUCH_LEFT_TRIGGER, XBOX_TOUCH_RIGHT_TRIGGER,
    XBOX_TOUCH_BACK, XBOX_TOUCH_START, XBOX_TOUCH_LEFT_THUMB, XBOX_TOUCH_RIGHT_THUMB,
    XBOX_TOUCH_MENU,
    XBOX_TOUCH_TILT_CENTRE,     /* re-centres tilt steering; shown only while it is on */
    XBOX_TOUCH_COUNT
};
/* The face buttons inside FACE: hit targets of their own, after the
 * controls (a target is a control or one of these). */
enum { XBOX_TOUCH_A = XBOX_TOUCH_COUNT, XBOX_TOUCH_B, XBOX_TOUCH_X, XBOX_TOUCH_Y,
       XBOX_TOUCH_TARGETS };

/* touch.controls */
enum { XBOX_TOUCH_MODE_AUTO, XBOX_TOUCH_MODE_ON, XBOX_TOUCH_MODE_OFF };

/* The config the controls run with (D3, D9). */
struct xbox_touch_config {
    int mode;                   /* XBOX_TOUCH_MODE_*, as the key says */
    int enabled;                /* the mode resolved for this host */
    float opacity;              /* 0.1 .. 1.0, idle controls */
    float scale;                /* 0.5 .. 2.0, every size */
    int tilt;                   /* tilt steering is on: tilt_centre is drawn */
    /* The controls (touch-layout-editor D2): the built-in list, or the old
     * keys applied over it, or a saved layout. About 2.6 KB, copied on each
     * publish. */
    struct xbox_touch_layout_def layout;
};

#define XBOX_TOUCH_OPACITY_DEF 0.5f
#define XBOX_TOUCH_SCALE_DEF   1.0f

/* The name of a target ("left_stick", ..., "a"); NULL past the end. */
const char *xbox_TouchTargetName(int target);
/* A target by name, -1 for none. */
int xbox_TouchTargetFromName(const char *name);
/* "auto", "on", "off" -> XBOX_TOUCH_MODE_*, -1 for none; and back. */
int xbox_TouchModeFromName(const char *name);
const char *xbox_TouchModeName(int mode);
/* auto is on on iOS and Android, off elsewhere. */
int xbox_TouchModeResolve(int mode);

/* The defaults, with the built-in layout. */
void xbox_TouchConfigDefaults(struct xbox_touch_config *c);
/* The old keys into a layout (touch_layout.c, D3). Each returns 0, or -1
 * with the reason in err (the caller adds the file and line) and *d
 * unchanged. Place: v holds n numbers, [x, y] or [x, y, size]; x and y
 * 0..1, size 24..400 points; the first control playing it moves. Hide: a
 * target's name; that control goes (A, B, X or Y alone: out of the first
 * cluster), and menu is refused. */
int xbox_TouchParsePlace(struct xbox_touch_layout_def *d, const char *control, const double *v,
                         int n, char *err, size_t errlen);
int xbox_TouchParseHide(struct xbox_touch_layout_def *d, const char *name, char *err,
                        size_t errlen);
/* A target's input (XBOX_TOUCH_IN_*), and an input's target (-1 for an
 * action). */
int xbox_TouchTargetInput(int target);
int xbox_TouchInputTarget(int input);
/* opacity and scale held to their range; *clamped set when v was outside
 * it (or not a number: the default). */
float xbox_TouchClampOpacity(double v, int *clamped);
float xbox_TouchClampScale(double v, int *clamped);

/* The config in force: copied, published for the other threads, never
 * freed (a reader may still hold the old one; a player changes it by
 * hand). A config whose enabled is 0 turns the controls off. Any thread
 * that is the config's one writer (init, then the menu). */
void xbox_TouchSetConfig(const struct xbox_touch_config *c);
/* NULL before the first set: off. */
const struct xbox_touch_config *xbox_TouchConfig(void);

/* ── the layout ──────────────────────────────────────────────────────── */

enum xbox_touch_kind {
    XBOX_TOUCH_KIND_BUTTON,     /* a round button */
    XBOX_TOUCH_KIND_PILL,       /* the triggers, Black and White */
    XBOX_TOUCH_KIND_STICK,
    XBOX_TOUCH_KIND_DPAD,
    XBOX_TOUCH_KIND_CLUSTER,    /* FACE: only its buttons are drawn and hit */
};

/* A drawn item resolved against a safe area, in points: one per control
 * (a FACE as its CLUSTER), then each cluster's shown buttons. */
struct xbox_touch_item {
    float x, y;                 /* centre */
    float r;                    /* drawn radius: half the size */
    int kind;                   /* XBOX_TOUCH_KIND_* */
    int shown;                  /* drawn and hit (tilt_centre with tilt, a known action) */
    int ctl;                    /* the control it came from */
    int input;                  /* XBOX_TOUCH_IN_*; a cluster's buttons A .. Y */
    int target;                 /* the old target (glyphs, the old keys); -1 an action */
    int in_cluster;             /* one of a FACE's buttons */
};
#define XBOX_TOUCH_LAYOUT_ITEMS (XBOX_TOUCH_CTL_MAX + XBOX_TOUCH_ITEMS_MAX)
struct xbox_touch_layout {
    float sx, sy, sw, sh;       /* the safe area it was resolved for */
    int n;
    struct xbox_touch_item it[XBOX_TOUCH_LAYOUT_ITEMS];
    signed char ctl_item[XBOX_TOUCH_CTL_MAX];   /* each control's own item, -1 none */
};

/* The default place of a control (x, y in 0..1, size in points). */
void xbox_TouchDefaultPlace(int control, float *x, float *y, float *size);
/* Resolve c's layout in the safe area (sx, sy, sw, sh points): sizes
 * times c->scale, held to 0.45 of the area's shorter side, then each
 * centre held so the whole control stays inside the area (D3). NULL c:
 * the built-in list at the defaults. */
void xbox_TouchLayoutResolve(const struct xbox_touch_config *c, float sx, float sy, float sw,
                             float sh, struct xbox_touch_layout *out);
/* The same for another list (the editor's), with c's scale and tilt. */
void xbox_TouchLayoutResolveDef(const struct xbox_touch_config *c,
                                const struct xbox_touch_layout_def *d, float sx, float sy,
                                float sw, float sh, struct xbox_touch_layout *out);
/* The first item drawing an old target, -1 for none. */
int xbox_TouchLayoutItemOf(const struct xbox_touch_layout *l, int target);
/* The item whose hit zone holds (x, y): the drawn circle times 1.25,
 * a stick's times 1.5, the nearest centre in units of its zone's radius
 * where zones overlap; -1 for none. A CLUSTER is never one. */
int xbox_TouchHit(const struct xbox_touch_layout *l, float x, float y);
/* An item's zone radius, and whether (x, y) is in it (with the score). */
float xbox_TouchZone(const struct xbox_touch_item *it);
int xbox_TouchInZone(const struct xbox_touch_item *it, float x, float y, float *score);

/* ── the math (D5), pure ─────────────────────────────────────────────── */

/* A stick's deflection from a finger at (dx, dy) points off its centre
 * with radius r: over 0.85 r is full travel, clamped to the unit circle,
 * a radial deadzone of 0.08 with the rest rescaled, then -32767..32767
 * with Y up. */
void xbox_TouchStick(float dx, float dy, float r, int16_t *x, int16_t *y);
/* The D-pad's buttons (XBOX_GAMEPAD_DPAD_*) for a finger at (dx, dy) off
 * the centre of a pad of radius r: eight sectors of 45 degrees, a dead
 * centre of 0.25 r, diagonals pressing two. */
uint16_t xbox_TouchDpad(float dx, float dy, float r);

/* ── fingers (the window's thread) ───────────────────────────────────── */

#define XBOX_TOUCH_FINGERS 10

/* The safe area (points) and the pixels per point; the layout is
 * resolved again when either or the config moved. */
void xbox_TouchSetSafeArea(float sx, float sy, float sw, float sh, float density);
const struct xbox_touch_layout *xbox_TouchLayout(void);

/* A finger by its host id (SDL_FingerID), at (x, y) points. While the
 * menu is open (D7) the first finger is the menu's pointer, whether the
 * controls are shown or hidden by a pad or a key; else while the layout
 * editor is open (EDIT) fingers edit; else while the controls are shown a
 * finger drives them; one on controls hidden by a key brings
 * them back and drives the control it landed on; otherwise it is ignored.
 * An eleventh finger is ignored until one lifts. */
void xbox_TouchFingerDown(uint64_t id, float x, float y);
void xbox_TouchFingerMove(uint64_t id, float x, float y);
void xbox_TouchFingerUp(uint64_t id, float x, float y);
/* A mouse wheel at (x, y) points, steps > 0 away from the player: the
 * layout editor resizes with it (touch-layout-editor D5). 1 when the
 * editor took it, 0 when it is not editing (the wheel stays the host's). */
int xbox_TouchWheel(float x, float y, int steps);
/* Every finger let go and the neutral pad published (a cancel, focus
 * lost, the background, any hide); an edit gesture ends, its work kept. */
void xbox_TouchReleaseAll(void);

/* The menu button, called on its finger's lift over it: the enhance layer
 * installs enhance_actions_request_menu (D7). NULL: nothing. */
void xbox_TouchSetMenuFn(void (*fn)(void));
/* The tilt_centre button, called on its finger's lift over it: the
 * enhance layer installs xbox_TiltRecentre. NULL: nothing. */
void xbox_TouchSetTiltFn(void (*fn)(void));
/* What the menu button does, from another source (Android's Back button):
 * calls the function above. 0 when none is set (no enhancements layer). */
int xbox_TouchMenuRequest(void);
/* An action button (D7): called with the action's name on its press
 * (down 1) and its release (down 0), the release of every finger
 * included. Two copies of one action press it once. The enhance layer
 * installs the bridge to enhance_action_touch. NULL: nothing. */
void xbox_TouchSetActionFn(void (*fn)(const char *name, int down));

/* The Duke state the held fingers make. */
void xbox_TouchGamepad(XBOX_GAMEPAD *out);

/* ── show and hide (D6) ──────────────────────────────────────────────── */

enum xbox_touch_vis {
    XBOX_TOUCH_VIS_OFF,         /* the feature is off: the banner's rule */
    XBOX_TOUCH_VIS_WAIT,        /* until the title's first pad read + 1 s */
    XBOX_TOUCH_VIS_SHOWN,       /* the controls, live on slot 0 */
    XBOX_TOUCH_VIS_HIDDEN_PAD,  /* a pad is open */
    XBOX_TOUCH_VIS_HIDDEN_KEY,  /* a keyboard key was pressed */
    XBOX_TOUCH_VIS_MENU,        /* the menu is open: fingers are its pointer */
    XBOX_TOUCH_VIS_EDIT,        /* the layout editor (touch_edit.h): fingers edit */
};
#define XBOX_TOUCH_GRACE_MS 1000

/* What the window loop knows each pass. */
struct xbox_touch_inputs {
    int enabled;                /* the config's, and the TOUCH layer armed */
    uint64_t polled_ms;         /* the title's first host pad read, 0 none */
    int pads;                   /* host pads open */
    int kbd;                    /* a keyboard listed and input.keyboard on */
    int key_down;               /* a key went down this pass */
    int finger_down;            /* a direct finger went down this pass */
    int menu_open;              /* the menu layer is visible */
    int test;                   /* RECOMP_DEBUG=touch_test: pads and keys read 0 */
    /* The layout editor is open (touch_edit.h). xbox_TouchStep fills it
     * from the editor; the pure step reads it: pads and keys never leave
     * EDIT. */
    int edit;
};

/* The machine's state: the state and whether a key has been seen since
 * the keyboard last stopped counting (the banner's key_seen). */
struct xbox_touch_machine {
    int state;                  /* enum xbox_touch_vis */
    int key_seen;
};

/* One step, pure: the next state. */
int xbox_touch_vis_step(struct xbox_touch_machine *m, const struct xbox_touch_inputs *in,
                        uint64_t now_ms);
const char *xbox_TouchVisName(int state);

/* The machine the window loop runs: steps it and acts on a change (the
 * release before a hide, the live flag, the slot's probe, the log line).
 * Returns the state. */
int xbox_TouchStep(const struct xbox_touch_inputs *in, uint64_t now_ms);
int xbox_TouchState(void);
/* 1 while the feature is on (not OFF) and the menu is open: fingers are
 * the menu's pointer, in MENU and in every hidden state. */
int xbox_TouchMenuPointer(void);

/* Whether the menu offers the touch.* rows: on a phone or a tablet, under
 * touch_test, once touch.controls was set by hand, or once a touch screen
 * answered (the host side calls xbox_TouchNoteScreen, the feature on or
 * off). Once offered, offered until xbox_TouchReset. Any thread. */
int xbox_TouchOffered(void);
void xbox_TouchNoteScreen(void);

/* The host's SDL_HINT_TOUCH_MOUSE_EVENTS = "0" for this sync: want is the
 * machine out of OFF, fingers_down whether a finger is on a touch screen.
 * Returns the hint's new state: turning it on waits for no finger down. */
int xbox_TouchHintNext(int hint, int want, int fingers_down);

/* ── what input_core.c and the presenter read ────────────────────────── */

/* 1 while the controls are shown and slot is 0. One relaxed load. */
int xbox_TouchLive(DWORD slot);
/* The published pad: the raw state and its packet, which moves on every
 * change. Returns xbox_TouchLive(0). Any thread. */
int xbox_TouchRead(InputRaw *raw, DWORD *packet);

/* What the controls look like now, for the overlay (points). */
struct xbox_touch_draw_item {
    int input;                  /* XBOX_TOUCH_IN_* drawn (a cluster's: A .. Y) */
    int kind;                   /* XBOX_TOUCH_KIND_* (never CLUSTER) */
    float x, y, r;              /* points */
    int pressed;                /* held; the D-pad: its XBOX_GAMEPAD_DPAD_* */
    float kx, ky;               /* a stick's knob, -1..1 of r, Y down */
    int mark;                   /* the editor: 1 selected, 2 overlapped, 3 both */
    char label[XBOX_TOUCH_LABEL_LEN];   /* an action's word */
};
/* The editor's own pieces (touch-layout-editor D10), drawn after the
 * controls in this order: the grid, the handle, the Remove pill and the
 * readout, the toolbar, the confirm bar. */
enum xbox_touch_chrome_kind {
    XBOX_TOUCH_CH_TOOL,         /* a rounded rect with a word; on: held or toggled on */
    XBOX_TOUCH_CH_HANDLE,       /* the corner handle: w is its radius */
    XBOX_TOUCH_CH_TEXT,         /* the readout: a word on a panel */
    XBOX_TOUCH_CH_PANEL,        /* the confirm bar's backing and its question */
    XBOX_TOUCH_CH_GRID,         /* the 1/40 lines over the safe area */
};
#define XBOX_TOUCH_CHROME_MAX 24
#define XBOX_TOUCH_CHROME_TEXT 32
struct xbox_touch_chrome {
    int kind;                   /* XBOX_TOUCH_CH_* */
    float x, y, w, h;           /* centre, half width, half height (points) */
    int on;
    char text[XBOX_TOUCH_CHROME_TEXT];
};
struct xbox_touch_snapshot {
    int shown;                  /* draw the controls */
    int n;
    float opacity;
    float density;              /* pixels per point */
    struct xbox_touch_draw_item it[XBOX_TOUCH_ITEMS_MAX];
    int edit;                   /* the editor's: the controls are its working copy */
    int nc;
    struct xbox_touch_chrome c[XBOX_TOUCH_CHROME_MAX];
};
/* Fills s; returns a value that moves whenever what it would draw moves
 * (knob positions quantised to 1/64 of the radius, so a still finger
 * does not redraw). */
uint64_t xbox_TouchSnapshot(struct xbox_touch_snapshot *s);

/* Back to the start: no fingers, state OFF, no config (tests). */
void xbox_TouchReset(void);

/* input_core.c's side: the touch pad source it consults for slot 0 and
 * the hook that forgets slot 0's probe time (implemented there). The
 * source returns 0 while the controls are off, else XBOX_TOUCH_SRC_LIVE
 * with a bit for each stick a finger holds (tilt steering yields to a
 * finger on its stick even at the stick's centre). */
#define XBOX_TOUCH_SRC_LIVE  1
#define XBOX_TOUCH_SRC_LEFT  2
#define XBOX_TOUCH_SRC_RIGHT 4
typedef int (*xbox_input_touch_fn)(DWORD slot, InputRaw *raw, DWORD *packet);
void xbox_InputSetTouchSource(xbox_input_touch_fn fn);
void xbox_InputTouchChanged(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_TOUCH_H */
