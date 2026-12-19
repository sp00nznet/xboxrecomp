/**
 * raw_input_gamepad.h -- generic HID gamepad fallback for Windows.
 *
 * XInput only sees XInput-compatible pads (and Steam Input's virtual pad
 * while Steam is running in the same session). A controller that appears
 * as a plain HID joystick/gamepad is read through Raw Input and mapped to
 * the Xbox pad layout, so titles using either the USB pad or XInput
 * ordinals get a working controller without a vendor driver.
 *
 * RECOMP_HID picks the controller profiles (default: off); see
 * hid_profiles.h. RECOMP_HID=1 is the generic profile alone.
 */

#ifndef XBOXRECOMP_RAW_INPUT_GAMEPAD_H
#define XBOXRECOMP_RAW_INPUT_GAMEPAD_H

#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the Raw Input listener once. Safe to call repeatedly. */
void raw_input_gamepad_init(void);

/*
 * Read the first HID gamepad into *pState. Returns 1 while a HID pad is
 * present and has sent a report, 0 otherwise. Port 0 only.
 */
int raw_input_gamepad_poll(XBOX_INPUT_STATE *pState);

/* Nonzero when RECOMP_HID names at least one known profile. */
int raw_input_gamepad_enabled(void);

/* Nonzero with RECOMP_HID=auto: port 0 goes to the pad used last
 * (hid_auto_owner in hid_profiles.h). */
int raw_input_gamepad_auto(void);

/* The profile whose reader sent the last state ("generic" for Raw Input),
 * for log lines. */
const char *raw_input_gamepad_source(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_RAW_INPUT_GAMEPAD_H */
