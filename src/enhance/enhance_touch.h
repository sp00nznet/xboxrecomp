/*
 * enhance_touch.h - the touch controls' keys (the touch-controls design,
 * D7, D9): [touch] into src/input's touch model, the TOUCH overlay layer
 * armed, the menu button wired to menu.open, and the menu's three rows.
 *
 * Opt-in like the rest of the layer; the model and its SDL feed live in
 * src/input (touch.h), the drawing in the kernel (nv2a_overlay_touch.c).
 * docs/runtime/config.md, "Touch controls", has the keys.
 */
#ifndef ENHANCE_TOUCH_H
#define ENHANCE_TOUCH_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read the touch.* keys (refusals logged as "[TOUCH] config error:" with
 * the file and line), publish the config, arm NV2A_OVL_TOUCH when the
 * controls resolve on, install the menu button. xbox_enhance_init calls
 * it after the overlay's arms and before the window loop starts. Logs one
 * line when the controls are on or a key is set, nothing in a stock run
 * on a desktop. */
void enhance_touch_start(void);

/* The menu's rows ("touch.controls", "touch.opacity", "touch.scale"):
 * the value applied live, the config published again (the controls show
 * with it when the menu closes), and the value in force as text. */
void enhance_touch_set(const char *key, const char *value);
/* Tilt steering went on or off (enhance_tilt.c): the tilt_centre button
 * is drawn only while it is on. */
void enhance_touch_set_tilt(int on);
const char *enhance_touch_get(const char *key, char *buf, size_t n);

/* ---- the layouts (openspec touch-layout-editor D3, D11) ----
 *
 * The menu's thread only. Every file action happens at once, never at the
 * menu's Save; touch.active_layout is written through enhance_cfg_patch,
 * and is no menu slot. msg gets a line for a toast or the status line. */
enum {
    ENHANCE_TOUCH_LAY_DEFAULT,  /* the game's: read-only */
    ENHANCE_TOUCH_LAY_CUSTOM,   /* touch.layout and touch.hide keys in a user file */
    ENHANCE_TOUCH_LAY_SAVED,    /* a file under <config>/touch-layouts */
};
struct enhance_touch_layout_row {
    int kind;                   /* ENHANCE_TOUCH_LAY_* */
    int state;                  /* a saved one: TOUCH_LAYOUT_OK, _NEWER, _BROKEN */
    int active;
    char name[49];
    char slug[49];
};
/* Default, Custom when its keys are set, then up to 64 saved layouts by
 * name. The count. */
int enhance_touch_layouts(struct enhance_touch_layout_row *out, int cap);
const char *enhance_touch_active_name(void);
/* 0 under RECOMP_CONFIG=none: no folder, so nothing is listed or saved. */
int enhance_touch_layouts_ok(void);
/* RECOMP_TOUCH_LAYOUT forces the active layout: Load is greyed. */
int enhance_touch_layout_forced(void);
/* Make r active and in force; inside the editor (its Layouts view) the
 * editor edits it instead. */
int enhance_touch_load(const struct enhance_touch_layout_row *r, char *msg, size_t n);
int enhance_touch_duplicate(const struct enhance_touch_layout_row *r, char *msg, size_t n);
int enhance_touch_rename(const struct enhance_touch_layout_row *r, const char *name, char *msg,
                         size_t n);
int enhance_touch_delete(const struct enhance_touch_layout_row *r, char *msg, size_t n);

/* ---- the editor (D6) ---- */

/* 1 when the editor can open; else *why says what to do (the row's
 * reason). */
int enhance_touch_editable(const char **why);
/* Open the editor on the layout in force. 0, or -1 when it cannot. */
int enhance_touch_edit_begin(void);
int enhance_touch_editing(void);
/* Each step of ST_TOUCH_EDIT and of the Add and Layouts views: a Done is
 * saved here (the file, the active key, the migration, a toast). */
enum {
    ENHANCE_TOUCH_EDIT_NONE,
    ENHANCE_TOUCH_EDIT_END,     /* the edit is over: the menu closes */
    ENHANCE_TOUCH_EDIT_ADD,     /* open the Add view; enhance_touch_edit_add or _resume next */
    ENHANCE_TOUCH_EDIT_LAYOUTS, /* open the Layouts view; _load, _save_as_new or _resume next */
};
int enhance_touch_edit_poll(void);
/* A key's or the pad's command (XBOX_TOUCH_EC_*, touch_edit.h). */
void enhance_touch_edit_command(int cmd, int dx, int dy);
void enhance_touch_edit_cancel(void);
/* The Add view's pick: an input (XBOX_TOUCH_IN_*), and for an action its
 * name. */
int enhance_touch_edit_add(int input, const char *action);
void enhance_touch_edit_resume(void);
/* The work handed to the Layouts view differs from what was loaded: Load
 * asks first. */
int enhance_touch_edit_unsaved(void);
const char *enhance_touch_edit_name(void);
/* The Layouts view's "Save as new" inside the editor: the work under
 * name, made active; the editor goes on with it. */
int enhance_touch_save_as_new(const char *name, char *msg, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_TOUCH_H */
