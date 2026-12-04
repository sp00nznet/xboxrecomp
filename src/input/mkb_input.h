/**
 * mkb_input.h -- mouse + keyboard as a virtual Xbox gamepad.
 *
 * The goal: let a recompiled title be played like a native PC FPS --
 * raw mouse deltas drive the aim stick, WASD drives movement, mouse
 * buttons drive the triggers -- regardless of which path the title
 * takes to read its pad (the emulated USB device or the kernel's
 * XInput ordinals), because the merge happens in xbox_InputGetState,
 * which both go through.
 *
 * All knobs are env vars (and an optional mkb.ini), so no rebuild is
 * needed to tune the feel:
 *
 *   RECOMP_MKB=0|1        master switch            (default off, opt-in)
 *   RECOMP_MKB_SENS=f     mouse sensitivity        (default 1.0)
 *   RECOMP_MKB_FULL=n     mouse counts for a full  (default 8)
 *                         stick throw, per poll
 *   RECOMP_MKB_DZ=f       assumed game deadzone    (default 0.18)
 *   RECOMP_MKB_ACC=f      aim acceleration         (default 1.0 = off)
 *   RECOMP_MKB_INVERT_Y=1 invert vertical aim      (default off)
 *   RECOMP_MKB_KEYS=0     mouse movement only: no keys, no mouse
 *                         buttons (default 1). For a title whose keys
 *                         and buttons come from RECOMP_KEYBOARD's
 *                         bindings instead of this layer's fixed set.
 *   RECOMP_MKB_LOOK_HOLD=k aim only while key or button k is held
 *                         ("mouse3", "v"; default: always). Movement
 *                         made without it is dropped. For a title whose
 *                         aim stick switches the view, where a mouse
 *                         nudged in passing must not.
 *   RECOMP_MKB_SMOOTH=ms  average the aim over the last ms (default 0,
 *                         off). A mouse at slow speed reports less often
 *                         than the pad is read, so the stick flickers
 *                         between a push and rest; averaged, it shows the
 *                         mouse's speed. RECOMP_MKB_FULL is then counts
 *                         per 60 Hz frame rather than per poll.
 *   RECOMP_MKB_INI=path   config file (same keys, one per line)
 *
 * F9 toggles mouse/keyboard capture at runtime. Capture is only
 * applied while the recompiled game's process has the foreground
 * window, so the mouse keeps working normally in other apps.
 */

#ifndef XBOXRECOMP_MKB_INPUT_H
#define XBOXRECOMP_MKB_INPUT_H

#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* True when the layer is enabled (RECOMP_MKB not "0"). Cheap; cached. */
int mkb_enabled(void);

/*
 * Merge the mouse+keyboard virtual pad on top of *pState, in place.
 * Buttons OR in, analog buttons take the larger value, and the aim
 * stick is taken over by the mouse whenever the mouse moved since the
 * last poll. Bumps dwPacketNumber when the virtual pad contributed
 * anything, so a title watching for edges sees the presses.
 *
 * Returns 1 when the virtual pad is active and produced a usable
 * state (so a caller treating "no host pad" as an error can still
 * report a connected controller), 0 otherwise.
 */
int mkb_merge(DWORD dwPort, XBOX_INPUT_STATE *pState);

/* The pieces mkb_merge is made of, for tests: the raw-input thread's
 * events (dx/dy in counts, flags the RAWMOUSE usButtonFlags, wheel the
 * signed usButtonData), one option as an mkb.ini line would set it, and
 * the poll without the window, focus and capture checks. */
void mkb_note_mouse(long dx, long dy, unsigned short flags, short wheel);
void mkb_note_key(unsigned vk, int down);
void mkb_set_option(const char *key, const char *value);
int  mkb_poll(XBOX_INPUT_STATE *pState);
int  mkb_poll_at(XBOX_INPUT_STATE *pState, double now_ms);   /* with a given clock */

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_MKB_INPUT_H */
