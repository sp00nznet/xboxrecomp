/*
 * hid_profiles.c -- RECOMP_HID profile list and vendor report decoders.
 * See hid_profiles.h.
 */

#include "hid_profiles.h"

#include <stdio.h>
#include <string.h>

/* ---- Steam Controller 2026 (Triton family) ----------------------------- */

/* 0x1302 wired, 0x1303 Bluetooth LE, 0x1304 wireless puck. */
static const unsigned short triton_pids[] = { 0x1302, 0x1303, 0x1304 };

static unsigned le16(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static BYTE triton_trigger(unsigned raw)
{
    if (raw > 32767u)
        raw = 32767u;
    return (BYTE)((raw * 255u + 16383u) / 32767u);
}

/* Report 0x42 (0x45 and 0x47 share its prefix), little-endian: buttons at
 * 2..5, triggers 6..7 and 8..9 (0..32767), sticks 10..17 (signed, Y
 * positive up, as on the Xbox pad). Paddles, touchpads, grip and the
 * Steam/QAM buttons are not mapped. */
int hid_decode_triton(const unsigned char *r, unsigned len,
                         XBOX_INPUT_STATE *out)
{
    unsigned long btn;
    XBOX_GAMEPAD *g;

    if (!r || !out || len < 18)
        return 0;
    if (r[0] != 0x42 && r[0] != 0x45 && r[0] != 0x47)
        return 0;

    g = &out->Gamepad;
    btn = (unsigned long)le16(r + 2) | ((unsigned long)le16(r + 4) << 16);
    g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = triton_trigger(le16(r + 6));
    g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = triton_trigger(le16(r + 8));
    g->sThumbLX = (SHORT)le16(r + 10);
    g->sThumbLY = (SHORT)le16(r + 12);
    g->sThumbRX = (SHORT)le16(r + 14);
    g->sThumbRY = (SHORT)le16(r + 16);

    if (btn & 0x00000001ul) g->bAnalogButtons[XBOX_BUTTON_A] = 255;
    if (btn & 0x00000002ul) g->bAnalogButtons[XBOX_BUTTON_B] = 255;
    if (btn & 0x00000004ul) g->bAnalogButtons[XBOX_BUTTON_X] = 255;
    if (btn & 0x00000008ul) g->bAnalogButtons[XBOX_BUTTON_Y] = 255;
    /* Bumpers follow the XInput path: left = Black, right = White. */
    if (btn & 0x00080000ul) g->bAnalogButtons[XBOX_BUTTON_BLACK] = 255;
    if (btn & 0x00000200ul) g->bAnalogButtons[XBOX_BUTTON_WHITE] = 255;
    if (btn & 0x00000040ul) g->wButtons |= XBOX_GAMEPAD_START;
    if (btn & 0x00004000ul) g->wButtons |= XBOX_GAMEPAD_BACK;
    if (btn & 0x00000020ul) g->wButtons |= XBOX_GAMEPAD_RIGHT_THUMB;
    if (btn & 0x00008000ul) g->wButtons |= XBOX_GAMEPAD_LEFT_THUMB;
    if (btn & 0x00000400ul) g->wButtons |= XBOX_GAMEPAD_DPAD_DOWN;
    if (btn & 0x00000800ul) g->wButtons |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (btn & 0x00001000ul) g->wButtons |= XBOX_GAMEPAD_DPAD_LEFT;
    if (btn & 0x00002000ul) g->wButtons |= XBOX_GAMEPAD_DPAD_UP;
    return 1;
}

/* ---- the profile table: add a controller here --------------------------- */

const HidVendorProfile hid_vendor_profiles[] = {
    { "triton", HID_PROFILE_TRITON, 0x28DE, triton_pids,
      (int)(sizeof triton_pids / sizeof triton_pids[0]), 54,
      hid_decode_triton },
};
const int hid_vendor_profile_count =
    (int)(sizeof hid_vendor_profiles / sizeof hid_vendor_profiles[0]);

/* ---- RECOMP_HID parsing ------------------------------------------------- */

static int token_is(const char *t, size_t n, const char *name)
{
    size_t i;
    for (i = 0; i < n; i++) {
        char c = t[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (!name[i] || c != name[i])
            return 0;
    }
    return name[n] == 0;
}

unsigned hid_profiles_parse(const char *env)
{
    unsigned mask = 0;
    const char *p = env;

    if (!env)
        return 0;
    while (*p) {
        const char *t;
        size_t n;
        int i, known = 0;

        while (*p == ',' || *p == ' ' || *p == '\t')
            p++;
        t = p;
        while (*p && *p != ',')
            p++;
        n = (size_t)(p - t);
        while (n && (t[n - 1] == ' ' || t[n - 1] == '\t'))
            n--;
        if (!n || token_is(t, n, "0") || token_is(t, n, "off"))
            continue;

        if (token_is(t, n, "1") || token_is(t, n, "generic")) {
            mask |= HID_PROFILE_GENERIC;
            known = 1;
        } else if (token_is(t, n, "all")) {
            mask |= HID_PROFILE_GENERIC;
            for (i = 0; i < hid_vendor_profile_count; i++)
                mask |= hid_vendor_profiles[i].bit;
            known = 1;
        } else if (token_is(t, n, "auto")) {
            mask |= HID_PROFILE_AUTO;
            for (i = 0; i < hid_vendor_profile_count; i++)
                mask |= hid_vendor_profiles[i].bit;
            known = 1;
        }
        for (i = 0; !known && i < hid_vendor_profile_count; i++) {
            if (token_is(t, n, hid_vendor_profiles[i].name)) {
                mask |= hid_vendor_profiles[i].bit;
                known = 1;
            }
        }
        if (!known) {
            fprintf(stderr, "  [HID] RECOMP_HID: unknown profile '%.*s'"
                    " ignored (known: generic, all, auto", (int)n, t);
            for (i = 0; i < hid_vendor_profile_count; i++)
                fprintf(stderr, ", %s", hid_vendor_profiles[i].name);
            fprintf(stderr, ")\n");
            fflush(stderr);
        }
    }
    return mask;
}

/* ---- RECOMP_HID=auto: which pad port 0 reads ---------------------------- */

static int stick_active(SHORT v)
{
    return v > HID_ACTIVE_STICK || v < -HID_ACTIVE_STICK;
}

int hid_state_active(const XBOX_INPUT_STATE *s)
{
    const XBOX_GAMEPAD *g;
    int i;

    if (!s)
        return 0;
    g = &s->Gamepad;
    if (g->wButtons)
        return 1;
    for (i = 0; i < 8; i++)
        if (g->bAnalogButtons[i] > HID_ACTIVE_ANALOG)
            return 1;
    return stick_active(g->sThumbLX) || stick_active(g->sThumbLY)
        || stick_active(g->sThumbRX) || stick_active(g->sThumbRY);
}

int hid_auto_owner(int owner, int xinput_connected, int xinput_active,
                   int reader_connected, int reader_active)
{
    if (reader_connected && reader_active)
        return HID_SOURCE_READER;
    if (xinput_connected && xinput_active)
        return HID_SOURCE_XINPUT;
    /* Neither in use: XInput keeps a port it owns; otherwise the reader
     * (which also keeps a port it owns) comes first. */
    if (owner == HID_SOURCE_XINPUT && xinput_connected)
        return owner;
    if (reader_connected)
        return HID_SOURCE_READER;
    return xinput_connected ? HID_SOURCE_XINPUT : HID_SOURCE_NONE;
}

int hid_auto_pick(HidAuto *a, const XBOX_INPUT_STATE *xinput,
                  const XBOX_INPUT_STATE *reader, XBOX_INPUT_STATE *out)
{
    const XBOX_INPUT_STATE *src;
    int owner = hid_auto_owner(a->owner,
                               xinput != NULL, hid_state_active(xinput),
                               reader != NULL, hid_state_active(reader));

    src = owner == HID_SOURCE_READER ? reader
        : owner == HID_SOURCE_XINPUT ? xinput : NULL;
    if (owner != a->owner && src)
        a->offset = a->last + 1 - src->dwPacketNumber;
    a->owner = owner;
    if (!src)
        return owner;
    *out = *src;
    out->dwPacketNumber = src->dwPacketNumber + a->offset;
    a->last = out->dwPacketNumber;
    return owner;
}
