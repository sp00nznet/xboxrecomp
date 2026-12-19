/**
 * hid_profiles.h -- controller profiles for RECOMP_HID.
 *
 * RECOMP_HID is a comma-separated list of controller profiles. Each profile
 * is opt-in, so naming one never changes how another is read:
 *
 *   (unset), 0, off  off
 *   1, generic       Raw Input HID joystick/gamepad fallback
 *   triton           Steam Controller 2026 vendor reports (codename
 *                    Triton, VID 0x28DE)
 *   all              every profile
 *   auto             every vendor profile, found by its USB IDs whenever
 *                    it is plugged in or switched on, and port 0 goes to
 *                    the pad used last (hid_auto_owner). Not generic: name
 *                    it too (auto,generic) to add Raw Input joysticks.
 *
 * A new controller is one row in hid_vendor_profiles[] (hid_profiles.c):
 * its RECOMP_HID name, USB VID/PIDs and a report decoder. No Windows
 * headers here, so the parser and decoders are tested on every host.
 */

#ifndef XBOXRECOMP_HID_PROFILES_H
#define XBOXRECOMP_HID_PROFILES_H

#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HID_PROFILE_GENERIC   0x1u
#define HID_PROFILE_TRITON 0x2u
#define HID_PROFILE_AUTO   0x100u   /* not a reader: how port 0 is chosen */

typedef struct HidVendorProfile {
    const char *name;               /* RECOMP_HID token */
    unsigned bit;                   /* HID_PROFILE_* */
    unsigned short vid;
    const unsigned short *pids;
    int npids;
    unsigned frame;                 /* bytes per report; reads may pack several */
    /* Decodes one report into *out (zeroed by the caller). Returns 1 when
     * the report is one this profile reads, 0 to skip it. */
    int (*decode)(const unsigned char *report, unsigned len,
                  XBOX_INPUT_STATE *out);
} HidVendorProfile;

extern const HidVendorProfile hid_vendor_profiles[];
extern const int hid_vendor_profile_count;

/* RECOMP_HID text to a HID_PROFILE_* mask. Unknown names are reported on
 * stderr and ignored. NULL, "", "0" and "off" give 0. */
unsigned hid_profiles_parse(const char *env);

int hid_decode_triton(const unsigned char *report, unsigned len,
                         XBOX_INPUT_STATE *out);

/* ---- RECOMP_HID=auto ---------------------------------------------------- */

/* Port 0's two sources: XInput's pad 0, and the RECOMP_HID reader. */
#define HID_SOURCE_NONE   (-1)
#define HID_SOURCE_XINPUT 0
#define HID_SOURCE_READER 1

/* Past these a control counts as used: XInput's own stick deadzone
 * (XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE) and its trigger threshold, so a
 * resting or drifting pad never takes port 0. */
#define HID_ACTIVE_STICK  8689
#define HID_ACTIVE_ANALOG 30

/* Nonzero when someone is using the pad in *s: a digital button, an analog
 * button or trigger past HID_ACTIVE_ANALOG, or a stick past
 * HID_ACTIVE_STICK. */
int hid_state_active(const XBOX_INPUT_STATE *s);

/* Port 0's source after one poll, from the one before (`owner`) and each
 * source's connected / in-use state. The pad used last wins. When both are
 * in use in the same poll the reader wins: with Steam running, Steam's
 * virtual XInput pad mirrors the controller the reader reads, and taking
 * the reader then keeps port 0 from flickering between the two. With
 * neither in use the owner keeps port 0 while it is connected; a new one is
 * the reader if it is connected (the controller auto found), else XInput. */
int hid_auto_owner(int owner, int xinput_connected, int xinput_active,
                   int reader_connected, int reader_active);

/* Port 0 under RECOMP_HID=auto, one poll after another. */
typedef struct HidAuto {
    int   owner;    /* HID_SOURCE_*: the source port 0 read last */
    DWORD offset;   /* added to the owner's packet numbers */
    DWORD last;     /* the packet number port 0 returned last */
} HidAuto;
#define HID_AUTO_INIT { HID_SOURCE_NONE, 0, 0 }

/* One poll of port 0: picks the source with hid_auto_owner (a NULL source
 * is not connected), copies its state into *out and returns it. The two
 * sources count packets apart, and the input layer reads an unchanged
 * packet number as an unchanged pad, so on a switch the new source's
 * numbers are moved to start one past the last number returned. With
 * neither source connected returns HID_SOURCE_NONE and leaves *out alone. */
int hid_auto_pick(HidAuto *a, const XBOX_INPUT_STATE *xinput,
                  const XBOX_INPUT_STATE *reader, XBOX_INPUT_STATE *out);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_HID_PROFILES_H */
