/*
 * enhance_tilt.h - tilt steering's keys (openspec tilt-steering D7,
 * D9): [tilt] into src/input's tilt model, the touch controls' tilt_centre
 * button wired to the re-centre, and the menu's rows.
 *
 * Opt-in twice over: a game offers tilt by setting tilt.axis in its
 * config.default.toml, and the player turns it on (tilt.enabled, off by
 * default). Only Android and iOS builds ever turn it on. The model and its
 * SDL feed live in src/input (tilt.h, tilt_sdl.c). docs/runtime/config.md,
 * "Tilt steering", has the keys.
 */
#ifndef ENHANCE_TILT_H
#define ENHANCE_TILT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read the tilt.* keys (out-of-range values held, with a "[TILT]" line),
 * publish the config and install the touch button's re-centre.
 * xbox_enhance_init calls it after enhance_touch_start. Silent when the
 * game set no tilt.axis, so a stock start's log is unchanged. */
void enhance_tilt_start(void);

/* The menu's rows ("tilt.enabled", "tilt.range", "tilt.dead_zone",
 * "tilt.smoothing", "tilt.invert"): the value applied live and the config
 * published again; and the value in force as text. "tilt.recentre" (an
 * action row) re-centres. */
void enhance_tilt_set(const char *key, const char *value);
const char *enhance_tilt_get(const char *key, char *buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_TILT_H */
