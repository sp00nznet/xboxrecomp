/**
 * xbox_input touch edit -- the on-screen layout editor (openspec
 * touch-layout-editor D5, D6).
 *
 * The player moves, resizes, adds and removes touch controls on the screen
 * itself: drag a control, pinch it or drag its corner handle, select it
 * for a size readout and a Remove pill, and a toolbar of Done, Cancel,
 * Reset, Add, Layouts and Grid. The mouse is a finger and its wheel
 * resizes, so a desktop under RECOMP_DEBUG=touch_test edits the same way.
 *
 * Two halves:
 *   - the machine (struct xbox_touch_editor and the xbox_touch_edit_*
 *     calls): pure, no SDL, no clock, no threads, so tests/input_touch
 *     drives it with synthetic fingers;
 *   - the glue (xbox_TouchEdit*): one editor, owned by the window's thread,
 *     which touch.c feeds while its vis state is EDIT. The menu's thread
 *     drives it through a request slot (begin), a ring of 16 commands and
 *     a result slot back, never touching the machine itself.
 *
 * Positions are points, as in touch.h. The layout being edited is a full
 * list (touch_layout.h); nothing here reads or writes a file: the result
 * goes back to the menu, which saves it (enhance_touch.c).
 */
#ifndef XBOX_INPUT_TOUCH_EDIT_H
#define XBOX_INPUT_TOUCH_EDIT_H

#include <stdint.h>
#include "touch.h"
#include "touch_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

enum xbox_touch_edit_state {
    XBOX_TOUCH_EDIT_IDLE,       /* not editing: the controls play */
    XBOX_TOUCH_EDIT_EDIT,       /* the controls, marks, toolbar and selection */
    XBOX_TOUCH_EDIT_CONFIRM,    /* "Discard your changes?" over a dimmed edit */
    XBOX_TOUCH_EDIT_AWAY,       /* the menu is open on its Add or Layouts view */
};

/* What the editor hands back to the menu (the result slot). */
enum xbox_touch_edit_result {
    XBOX_TOUCH_ER_NONE,
    XBOX_TOUCH_ER_SAVE,         /* Done with a change: the def to save */
    XBOX_TOUCH_ER_CLOSE,        /* Done or Cancel with nothing to save, or Discard */
    XBOX_TOUCH_ER_ADD,          /* Add: open the menu's Add view (the editor is AWAY) */
    XBOX_TOUCH_ER_LAYOUTS,      /* Layouts: open the menu's Layouts view, with the def */
    XBOX_TOUCH_ER_FULL,         /* an ADD found the layout full (a toast) */
};

/* What the menu sends (the ring). */
enum xbox_touch_edit_cmd {
    XBOX_TOUCH_EC_ADD,          /* input, action, label: append, select, back to EDIT */
    XBOX_TOUCH_EC_RESUME,       /* back to EDIT from AWAY, or after a failed save */
    XBOX_TOUCH_EC_REPLACE,      /* a Load: work and base from the replace slot */
    XBOX_TOUCH_EC_REBASE,       /* after a save: base = work */
    XBOX_TOUCH_EC_CANCEL,       /* as the Cancel button (Esc, B, menu.open, Back) */
    XBOX_TOUCH_EC_DONE,         /* as the Done button (Enter, Start) */
    XBOX_TOUCH_EC_REMOVE,       /* as the Remove pill (Delete, Backspace) */
    XBOX_TOUCH_EC_NUDGE,        /* dx, dy: the selection by 1/200 of the area, or a grid step */
    XBOX_TOUCH_EC_END,          /* back to IDLE */
};

struct xbox_touch_edit_cmdv {
    int cmd;                    /* XBOX_TOUCH_EC_* */
    int input;                  /* ADD */
    int dx, dy;                 /* NUDGE */
    char action[XBOX_TOUCH_ACTION_LEN];  /* ADD of an action */
    char label[XBOX_TOUCH_LABEL_LEN];
};

/* The toolbar's buttons, in order. */
enum { XBOX_TOUCH_TB_DONE, XBOX_TOUCH_TB_CANCEL, XBOX_TOUCH_TB_RESET, XBOX_TOUCH_TB_ADD,
       XBOX_TOUCH_TB_LAYOUTS, XBOX_TOUCH_TB_GRID, XBOX_TOUCH_TB_COUNT };
/* The confirm bar's: Discard, Keep editing. */
enum { XBOX_TOUCH_CB_DISCARD, XBOX_TOUCH_CB_KEEP, XBOX_TOUCH_CB_COUNT };

#define XBOX_TOUCH_EDIT_DRAG_PT   6.0f    /* a drag starts past this */
#define XBOX_TOUCH_EDIT_GRID      40      /* the snap grid: 1/40 of the area per axis */
#define XBOX_TOUCH_EDIT_GRID_SIZE 8.0f    /* and sizes in steps of 8 points */
#define XBOX_TOUCH_EDIT_NUDGE     200     /* a nudge without the grid: 1/200 of the area */
#define XBOX_TOUCH_EDIT_WHEEL_PT  4.0f    /* a wheel step (8 with the grid) */
#define XBOX_TOUCH_EDIT_HANDLE_R  10.0f   /* drawn */
#define XBOX_TOUCH_EDIT_HANDLE_HIT 22.0f  /* hit: a 44 pt target */

/* A rectangle as centre and half sizes, points. */
struct xbox_touch_rect {
    float x, y, w, h;
};

/* The machine. Every field is the window thread's (or a test's). */
struct xbox_touch_editor {
    int state;                  /* XBOX_TOUCH_EDIT_* */
    struct xbox_touch_layout_def work;  /* being edited */
    struct xbox_touch_layout_def base;  /* as loaded: "unsaved" is work != base */
    struct xbox_touch_layout_def deflt; /* the game's default, for Reset */
    int sel;                    /* the selected control, -1 none */
    int grid;                   /* snap on: session only, off at the first edit */
    int grid_seen;              /* the grid was set this session (kept across edits) */
    struct xbox_touch_area area;
    int tilt;                   /* tilt steering on: tilt_centre is shown */
    struct xbox_touch_layout lay;   /* work resolved in area */
    int band;                   /* the toolbar: 0 top, 1 middle, 2 bottom */
    /* The gesture (a private enum in touch_edit.c) and its fingers. */
    int g;
    int nf;
    uint64_t fid[2];
    float fx[2], fy[2];         /* now */
    float f0x, f0y;             /* the first finger's down */
    int part;                   /* the toolbar or confirm button under it */
    int dragged;
    float cx0, cy0;             /* the control's centre at the down, points */
    float size0, d0;            /* a pinch's start */
    /* A result waiting for the slot, and the slot's state (the glue sets
     * busy while the menu has not taken the last one): the toolbar ignores
     * presses meanwhile. */
    int result;                 /* XBOX_TOUCH_ER_* */
    struct xbox_touch_layout_def res;
    int busy;
};

/* ── the machine (pure) ──────────────────────────────────────────────── */

/* Opens on work with base and deflt; the selection cleared and the toolbar
 * placed. The grid keeps its session value. */
void xbox_touch_edit_begin(struct xbox_touch_editor *e, const struct xbox_touch_layout_def *work,
                           const struct xbox_touch_layout_def *base,
                           const struct xbox_touch_layout_def *deflt);
/* The safe area, scale and tilt: a change ends any gesture and resolves
 * again (the working copy is in 0..1, so a rotation simply follows). */
void xbox_touch_edit_set_area(struct xbox_touch_editor *e, const struct xbox_touch_area *a,
                              int tilt);
/* Fingers and the mouse (a finger with the wheel). A third finger is
 * ignored. */
void xbox_touch_edit_down(struct xbox_touch_editor *e, uint64_t id, float x, float y);
void xbox_touch_edit_move(struct xbox_touch_editor *e, uint64_t id, float x, float y);
void xbox_touch_edit_up(struct xbox_touch_editor *e, uint64_t id, float x, float y);
/* steps > 0 grows the control under (x, y) or the selected one. */
void xbox_touch_edit_wheel(struct xbox_touch_editor *e, float x, float y, int steps);
/* Every finger let go, nothing applied (a cancel, the background). */
void xbox_touch_edit_cancel_gesture(struct xbox_touch_editor *e);
/* A command from the menu; REPLACE takes work and base (NULL for others). */
void xbox_touch_edit_command(struct xbox_touch_editor *e, const struct xbox_touch_edit_cmdv *c,
                             const struct xbox_touch_layout_def *work,
                             const struct xbox_touch_layout_def *base);
/* The pending result, taken (XBOX_TOUCH_ER_NONE when there is none). */
int xbox_touch_edit_take(struct xbox_touch_editor *e, struct xbox_touch_layout_def *def);
/* 1 while work differs from base. */
int xbox_touch_edit_unsaved(const struct xbox_touch_editor *e);
/* The geometry the hit tests use, for the drawing and the tests: a
 * toolbar or confirm button, the selected control's handle centre and its
 * Remove pill (0 when there is no selection, or no pill: the last menu),
 * and the readout. */
struct xbox_touch_rect xbox_touch_edit_tool(const struct xbox_touch_editor *e, int b);
struct xbox_touch_rect xbox_touch_edit_confirm(const struct xbox_touch_editor *e, int b);
int xbox_touch_edit_handle(const struct xbox_touch_editor *e, float *x, float *y);
int xbox_touch_edit_remove_pill(const struct xbox_touch_editor *e, struct xbox_touch_rect *r);
/* 1 when control i's drawn shape overlaps another shown control's. */
int xbox_touch_edit_overlapped(const struct xbox_touch_editor *e, int i);
/* The editor's part of the snapshot: the working copy's items with their
 * marks, and the chrome (touch.h). s->opacity and s->density are the
 * caller's. Nothing when not EDIT or CONFIRM. */
void xbox_touch_edit_draw(const struct xbox_touch_editor *e, struct xbox_touch_snapshot *s);
/* A control's display name ("Left stick", an action's label). */
const char *xbox_touch_edit_input_title(const struct xbox_touch_ctl *c);

/* ── the glue (D6) ───────────────────────────────────────────────────── */

/* The menu's thread. Begin fills the request slot: refused (-1) while the
 * editor is not IDLE or a request is still waiting. */
int xbox_TouchEditBegin(const struct xbox_touch_layout_def *work,
                        const struct xbox_touch_layout_def *base,
                        const struct xbox_touch_layout_def *deflt);
/* One command into the ring; -1 when it is full (16). */
int xbox_TouchEditCommand(const struct xbox_touch_edit_cmdv *c);
/* A REPLACE: the defs into the side slot, then the command. -1 while the
 * last one is still waiting. */
int xbox_TouchEditReplace(const struct xbox_touch_layout_def *work,
                          const struct xbox_touch_layout_def *base);
/* The result, taken: XBOX_TOUCH_ER_NONE when the slot is empty; def gets
 * the SAVE or LAYOUTS def (may be NULL). */
int xbox_TouchEditResult(struct xbox_touch_layout_def *def);
/* The editor's state, any thread (one relaxed load): IDLE once END was
 * applied. A request not taken yet reads EDIT, so the menu does not
 * begin twice. */
int xbox_TouchEditState(void);

/* The window's thread: the request taken, the ring drained in order, a
 * pending result moved into an empty slot. touch.c calls it from each
 * xbox_TouchStep with the area in force. */
void xbox_TouchEditSync(const struct xbox_touch_area *a, int tilt);
/* The one editor, for touch.c (window thread). */
struct xbox_touch_editor *xbox_TouchEditor(void);
/* Back to IDLE, slots and ring empty (tests, xbox_TouchReset). */
void xbox_TouchEditReset(void);
/* ctest only: called with each command as the window applies it, and
 * with NULL just before Sync stores the state. */
void xbox_TouchEditObserveForTest(void (*fn)(const struct xbox_touch_edit_cmdv *));

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_TOUCH_EDIT_H */
