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

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_TOUCH_H */
