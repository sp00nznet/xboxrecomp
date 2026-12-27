/*
 * enhance_joy.h - [input.joy.<device>] and input.joysticks into the
 * wheels-and-joysticks source (src/input/joy.h; openspec change
 * input-wheel D6), and the menu's edits and Save.
 *
 * Layering as [input.pad]: a source (axisN, buttonN, hatN_dir) is decided
 * whole, its target and its _mode, _range, _dead_zone, _min and _invert,
 * by the highest file that names the source; player and as are single
 * keys, the highest file wins, and so are the Wheel page's wheel_degrees,
 * steer_mode and ffb* (wheel-page-ffb D3; axisN_centre is a setting of its
 * source). Errors are [INPUT] config error lines and
 * leave the rest applied. Docs: docs/runtime/config.md, "Input: wheels
 * and joysticks".
 */
#ifndef ENHANCE_JOY_H
#define ENHANCE_JOY_H

#include "joy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* At init (xbox_enhance_init): read the files, publish to joy.c. */
void enhance_joy_start(void);

/* The config the menu shows and edits (the files' layers plus its
 * changes), and the one the defaults file alone gives. */
const struct xbox_joy_config *enhance_joy_config(void);
const struct xbox_joy_dev_cfg *enhance_joy_default_dev(const char *key);

/* Edits, each published at once (xbox_JoySetConfig). key's table is
 * added when it has none; 0 when the config is full. */
int enhance_joy_set_player(const char *key, int player);
/* src bound as b (b->target NONE unbinds). */
int enhance_joy_set_bind(const char *key, int src, const struct xbox_joy_bind *b);
/* The Wheel page's device keys (wheel-page-ffb D3): degrees (90..2520, 0
 * the table's; -1 leaves it) and steer_mode (XBOX_JOY_STEER_*; -1 leaves
 * it); the force settings, each held to 0..100. */
int enhance_joy_set_wheel(const char *key, int degrees, int steer_mode);
int enhance_joy_set_ffb(const char *key, const struct xbox_ffb_cfg *f);
/* overlay.ffb_scope: the in-game force scope (D11.3), saved with the
 * tables. */
int enhance_joy_ffb_scope(void);
void enhance_joy_set_ffb_scope(int on);
/* Unbind every source of key bound to target, or to one of its halves
 * when target is a stick axis. Returns how many. */
int enhance_joy_clear_target(const char *key, int target);
/* The device's name, written beside its bindings on Save (for the
 * player reading the file; the log names it too). */
void enhance_joy_set_name(const char *key, const char *name);
/* key's table back to what the defaults file gives; Save then deletes its
 * keys from the user file. */
void enhance_joy_reset_device(const char *key);

/* Every table back to the last load or Save (the menu's Discard), or to
 * what the defaults file gives (its Reset all). */
void enhance_joy_revert(void);
void enhance_joy_reset_all(void);

/* Whether key's table (NULL: any) differs from the last load or Save. */
int enhance_joy_dirty(const char *key);
/* The keys a Save writes for every changed table: each one whose value
 * differs from the defaults file's, as TOML (value) or NULL (delete). */
typedef void (*enhance_joy_emit_fn)(const char *key, const char *value, void *ud);
int enhance_joy_pending(enhance_joy_emit_fn emit, void *ud);
/* The Save went through: the edits are the new base. */
void enhance_joy_saved(void);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_JOY_H */
