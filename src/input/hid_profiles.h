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

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_HID_PROFILES_H */
