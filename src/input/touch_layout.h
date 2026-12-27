/**
 * xbox_input touch layout -- the on-screen controls as a list (openspec
 * touch-layout-editor D2).
 *
 * A layout is up to XBOX_TOUCH_CTL_MAX controls. Each plays one input (a
 * stick, the D-pad, the face cluster, one face button, ..., the menu
 * button, a host action by name), sits at a centre in 0..1 of the safe
 * area and has a size in points before touch.scale. Copies are allowed:
 * two right triggers, a second menu button. The built-in list is the fixed
 * table the controls had before this change, so a config with no layout
 * of its own resolves to exactly the same places and sizes.
 *
 * Pure, as touch.c is: no SDL, no overlay, no clock. Every operation clamps
 * and quantises (x and y to 1/1000, the size to a whole point), so what the
 * editor stores is what the file writes and a save then a load compares
 * equal.
 */
#ifndef XBOX_INPUT_TOUCH_LAYOUT_H
#define XBOX_INPUT_TOUCH_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What a control plays. The names are [input.bindings]' and the old
 * touch.layout.<control> keys' ("left_stick" .. "tilt_centre"), plus
 * "a", "b", "x", "y" alone and "action". */
enum xbox_touch_input {
    XBOX_TOUCH_IN_LEFT_STICK, XBOX_TOUCH_IN_RIGHT_STICK, XBOX_TOUCH_IN_DPAD,
    XBOX_TOUCH_IN_FACE,         /* the A B X Y diamond */
    XBOX_TOUCH_IN_A, XBOX_TOUCH_IN_B, XBOX_TOUCH_IN_X, XBOX_TOUCH_IN_Y,
    XBOX_TOUCH_IN_BLACK, XBOX_TOUCH_IN_WHITE,
    XBOX_TOUCH_IN_LEFT_TRIGGER, XBOX_TOUCH_IN_RIGHT_TRIGGER,
    XBOX_TOUCH_IN_BACK, XBOX_TOUCH_IN_START,
    XBOX_TOUCH_IN_LEFT_THUMB, XBOX_TOUCH_IN_RIGHT_THUMB,
    XBOX_TOUCH_IN_MENU, XBOX_TOUCH_IN_TILT_CENTRE,
    XBOX_TOUCH_IN_ACTION,       /* a host action, by name */
    XBOX_TOUCH_IN_COUNT
};

#define XBOX_TOUCH_CTL_MAX    32   /* controls in a layout */
#define XBOX_TOUCH_ITEMS_MAX  48   /* drawn items: a FACE counts its shown buttons */
#define XBOX_TOUCH_ACTION_LEN 48   /* ENHANCE_ACTION_TEXT */
#define XBOX_TOUCH_LABEL_LEN  16
#define XBOX_TOUCH_SIZE_MIN   24.0f
#define XBOX_TOUCH_SIZE_MAX   400.0f
#define XBOX_TOUCH_SIZE_AREA  0.45f   /* of the safe area's shorter side, at most */
/* A face button alone: 0.38 of the default cluster's 170 points. */
#define XBOX_TOUCH_FACE_SIZE  65.0f
#define XBOX_TOUCH_ACTION_SIZE 56.0f

struct xbox_touch_ctl {
    uint8_t input;              /* XBOX_TOUCH_IN_* */
    uint8_t face;               /* FACE: bit 0 A, 1 B, 2 X, 3 Y shown; else 0 */
    float x, y;                 /* centre, 0..1 of the safe area */
    float size;                 /* points, before touch.scale; 24..400 */
    char action[XBOX_TOUCH_ACTION_LEN];  /* ACTION: "<owner>.<verb>" */
    /* ACTION: the drawn word, filled at load from the action's label. Empty
     * means this run has no such action: the control is kept (a save writes
     * it back) but not shown. Never in the file, never compared. */
    char label[XBOX_TOUCH_LABEL_LEN];
};

struct xbox_touch_layout_def {
    int n;
    struct xbox_touch_ctl c[XBOX_TOUCH_CTL_MAX];   /* draw order: later on top */
};

/* The input's name, NULL past the end; and back, -1 for none. */
const char *xbox_TouchInputName(int input);
int xbox_TouchInputFromName(const char *name);
/* XBOX_TOUCH_KIND_* (touch.h) of an input. */
int xbox_TouchInputKind(int input);
/* The size Add gives it: the built-in table's, 65 for a face button alone,
 * 56 for an action. */
float xbox_TouchInputDefaultSize(int input);

/* The built-in list: the controls before this change, in their order, with
 * every face button shown. */
void xbox_TouchLayoutDefault(struct xbox_touch_layout_def *d);

/* The items a control draws: a FACE its shown buttons, any other one. */
int xbox_TouchCtlItems(const struct xbox_touch_ctl *c);
int xbox_TouchLayoutItems(const struct xbox_touch_layout_def *d);

/* The safe area an operation clamps against, and the scale in force. */
struct xbox_touch_area {
    float sx, sy, sw, sh;       /* points */
    float scale;                /* touch.scale; 0 means 1 */
};

/* Appends a control at (x, y) in 0..1 of the area (clamped inside it), at
 * the input's default size (clamped as Resize does). -1 when the def
 * holds XBOX_TOUCH_CTL_MAX controls or the drawn items would pass
 * XBOX_TOUCH_ITEMS_MAX. The action is copied for an ACTION, label too
 * (either may be NULL). Returns the new index. */
int xbox_TouchLayoutAdd(struct xbox_touch_layout_def *d, int input, const char *action,
                        const char *label, float x, float y, const struct xbox_touch_area *a);
/* 1 unless i is the last control whose input is menu (D8): with no pad
 * and no keyboard it is the touch player's only way into the menu. */
int xbox_TouchLayoutCanRemove(const struct xbox_touch_layout_def *d, int i);
/* Removes control i; -1 when CanRemove refuses or i is out of range. */
int xbox_TouchLayoutRemove(struct xbox_touch_layout_def *d, int i);
/* Moves control i's centre to (x, y), in 0..1 of the area, held so the
 * whole resolved control stays inside. Returns i, or -1. */
int xbox_TouchLayoutMove(struct xbox_touch_layout_def *d, int i, float x, float y,
                         const struct xbox_touch_area *a);
/* Resizes control i to size points (before scale): 24..400, and at most
 * 0.45 of the area's shorter side over the scale, so the resolved size
 * never clamps again; then its centre is held inside as Move does. */
int xbox_TouchLayoutResize(struct xbox_touch_layout_def *d, int i, float size,
                           const struct xbox_touch_area *a);
/* The largest size Resize keeps at this area and scale. */
float xbox_TouchLayoutSizeMax(const struct xbox_touch_area *a);
/* A FACE's shown buttons (bit 0 A .. bit 3 Y). Clearing the last one
 * removes the cluster. Returns i, -1 when i is no FACE, or -2 when the
 * cluster went. */
int xbox_TouchLayoutSetFace(struct xbox_touch_layout_def *d, int i, unsigned mask);
/* Field by field, labels ignored: "unsaved" is !Equal(work, base). */
int xbox_TouchLayoutEqual(const struct xbox_touch_layout_def *a,
                          const struct xbox_touch_layout_def *b);
/* x and y to 1/1000, the size to a whole point, the face mask to 4 bits. */
void xbox_TouchLayoutQuantise(struct xbox_touch_layout_def *d);
float xbox_TouchQuantPos(float v);
float xbox_TouchQuantSize(float v);

/* The first control playing input, -1 for none. */
int xbox_TouchLayoutFind(const struct xbox_touch_layout_def *d, int input);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_TOUCH_LAYOUT_H */
