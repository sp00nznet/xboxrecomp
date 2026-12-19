/*
 * hid_profiles test: see CMakeLists.txt.
 *
 * Each controller profile is opt-in: RECOMP_HID=1 (the generic profile)
 * must not turn on a vendor profile, and a vendor profile must not turn on
 * the generic one. The Steam Controller 2026 report below is written out
 * by hand from the layout in src/input/README.md.
 */
#include "hid_profiles.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

#define G HID_PROFILE_GENERIC
#define S HID_PROFILE_TRITON
#define A HID_PROFILE_AUTO

static void parse_cases(void)
{
    static const struct { const char *env; unsigned want; } c[] = {
        { NULL, 0 }, { "", 0 }, { "0", 0 }, { "off", 0 }, { "OFF,0", 0 },
        { "1", G }, { "generic", G }, { "GENERIC", G },
        { "triton", S }, { "Triton", S },
        { "1,triton", G | S }, { " triton , generic ", G | S },
        { "all", G | S },
        /* auto: every vendor profile and the port-0 choice, never generic */
        { "auto", A | S }, { "AUTO", A | S }, { "auto,generic", A | S | G },
        { "auto,triton", A | S }, { "triton,auto", A | S }, { "all,auto", A | S | G },
        { "bogus", 0 }, { "bogus,triton", S }, { ",,", 0 },
    };
    size_t i;
    for (i = 0; i < sizeof c / sizeof c[0]; i++) {
        unsigned got = hid_profiles_parse(c[i].env);
        CHECK(got == c[i].want, "RECOMP_HID=%s: mask 0x%X, want 0x%X",
              c[i].env ? c[i].env : "(unset)", got, c[i].want);
    }
}

static void table(void)
{
    int i, k, found = 0;
    for (i = 0; i < hid_vendor_profile_count; i++) {
        const HidVendorProfile *p = &hid_vendor_profiles[i];
        CHECK(p->name && p->decode && p->frame > 0 && p->npids > 0,
              "profile %d is incomplete", i);
        CHECK(p->bit != G, "profile %s reuses the generic bit", p->name);
        if (strcmp(p->name, "triton") == 0) {
            int pids = 0;
            found = 1;
            CHECK(p->vid == 0x28DE, "triton vid 0x%04X", p->vid);
            for (k = 0; k < p->npids; k++)
                pids |= p->pids[k] == 0x1302 ? 1 : p->pids[k] == 0x1303 ? 2
                      : p->pids[k] == 0x1304 ? 4 : 0;
            CHECK(pids == 7, "triton must list PIDs 1302/1303/1304");
            CHECK(p->frame == 54, "triton frame %u", p->frame);
        }
    }
    CHECK(found, "triton profile missing");
}

static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)(v >> 8);
}

static void triton_decode(void)
{
    unsigned char r[54];
    XBOX_INPUT_STATE st;
    const XBOX_GAMEPAD *g = &st.Gamepad;
    unsigned long btn = 0x1ul | 0x40ul | 0x80000ul | 0x2000ul | 0x8000ul;

    memset(r, 0, sizeof r);
    r[0] = 0x42;
    put16(r + 2, (unsigned)(btn & 0xFFFF));
    put16(r + 4, (unsigned)(btn >> 16));
    put16(r + 6, 32767);            /* LT full */
    put16(r + 8, 0);                /* RT released */
    put16(r + 10, 1000);
    put16(r + 12, (unsigned)(unsigned short)-2000);
    put16(r + 14, 0x8000);          /* -32768 */
    put16(r + 16, 32767);

    memset(&st, 0, sizeof st);
    CHECK(hid_decode_triton(r, sizeof r, &st) == 1, "0x42 not decoded");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_A] == 255, "A");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_B] == 0, "B should be up");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_BLACK] == 255, "left bumper = Black");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_WHITE] == 0, "White should be up");
    CHECK(g->wButtons == (XBOX_GAMEPAD_START | XBOX_GAMEPAD_DPAD_UP
                          | XBOX_GAMEPAD_LEFT_THUMB),
          "wButtons 0x%04X", (unsigned)g->wButtons);
    CHECK(g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] == 255, "LT %u",
          (unsigned)g->bAnalogButtons[XBOX_BUTTON_LTRIGGER]);
    CHECK(g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0, "RT");
    CHECK(g->sThumbLX == 1000 && g->sThumbLY == -2000, "left stick %d,%d",
          g->sThumbLX, g->sThumbLY);
    CHECK(g->sThumbRX == -32768 && g->sThumbRY == 32767, "right stick %d,%d",
          g->sThumbRX, g->sThumbRY);

    /* Right bumper is White; half trigger is half scale. */
    put16(r + 2, 0x200);
    put16(r + 4, 0);
    put16(r + 8, 16384);
    memset(&st, 0, sizeof st);
    CHECK(hid_decode_triton(r, sizeof r, &st) == 1, "0x42 not decoded");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_WHITE] == 255, "right bumper = White");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_BLACK] == 0, "Black should be up");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 128, "RT half %u",
          (unsigned)g->bAnalogButtons[XBOX_BUTTON_RTRIGGER]);

    r[0] = 0x45;
    memset(&st, 0, sizeof st);
    CHECK(hid_decode_triton(r, sizeof r, &st) == 1, "0x45 shares the layout");
    r[0] = 0x43;
    CHECK(hid_decode_triton(r, sizeof r, &st) == 0, "0x43 is not a pad report");
    r[0] = 0x42;
    CHECK(hid_decode_triton(r, 17, &st) == 0, "short report accepted");
}

/* What counts as a pad in use: a resting or drifting pad must never take
 * port 0 from the one being played. */
static void active_cases(void)
{
    XBOX_INPUT_STATE st;
    int i;

    memset(&st, 0, sizeof st);
    CHECK(!hid_state_active(&st), "a pad at rest is in use");
    CHECK(!hid_state_active(NULL), "no pad is in use");
    st.dwPacketNumber = 99;
    CHECK(!hid_state_active(&st), "a new packet alone is use");
    st.Gamepad.sThumbLX = HID_ACTIVE_STICK;
    st.Gamepad.sThumbRY = -HID_ACTIVE_STICK;
    st.Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = HID_ACTIVE_ANALOG;
    CHECK(!hid_state_active(&st), "drift up to the deadzone is use");
    st.Gamepad.sThumbLX = HID_ACTIVE_STICK + 1;
    CHECK(hid_state_active(&st), "left stick past the deadzone is not use");
    st.Gamepad.sThumbLX = 0;
    st.Gamepad.sThumbRY = -HID_ACTIVE_STICK - 1;
    CHECK(hid_state_active(&st), "right stick down past the deadzone is not use");
    st.Gamepad.sThumbRY = 0;
    st.Gamepad.sThumbLY = -32768;
    CHECK(hid_state_active(&st), "left stick fully down is not use");
    st.Gamepad.sThumbLY = 0;
    st.Gamepad.sThumbRX = 20000;
    CHECK(hid_state_active(&st), "right stick right is not use");
    st.Gamepad.sThumbRX = 0;
    for (i = 0; i < 8; i++) {
        memset(&st.Gamepad.bAnalogButtons, 0, sizeof st.Gamepad.bAnalogButtons);
        st.Gamepad.bAnalogButtons[i] = HID_ACTIVE_ANALOG + 1;
        CHECK(hid_state_active(&st), "analog button %d pressed is not use", i);
    }
    memset(&st.Gamepad.bAnalogButtons, 0, sizeof st.Gamepad.bAnalogButtons);
    st.Gamepad.wButtons = XBOX_GAMEPAD_START;
    CHECK(hid_state_active(&st), "Start is not use");
}

/* Port 0 under RECOMP_HID=auto. R = the reader (the controller auto found),
 * X = XInput's pad 0, N = nobody. Arguments after the owner: XInput
 * connected, in use; reader connected, in use. */
static void owner_cases(void)
{
    enum { N = HID_SOURCE_NONE, X = HID_SOURCE_XINPUT, R = HID_SOURCE_READER };
    static const struct { int owner, xc, xa, rc, ra, want; const char *why; } c[] = {
        { N, 0, 0, 0, 0, N, "nothing connected" },
        { N, 1, 0, 0, 0, X, "only an XInput pad" },
        { N, 0, 0, 1, 0, R, "only the controller auto found" },
        { N, 1, 0, 1, 0, R, "both idle at start: the controller auto found" },
        { R, 1, 1, 1, 0, X, "the Xbox pad is used: it takes port 0" },
        { X, 1, 0, 1, 0, X, "both idle: the last used keeps it" },
        { X, 1, 0, 1, 1, R, "the Steam Controller is used: it takes port 0" },
        { R, 1, 0, 1, 0, R, "both idle: the last used keeps it" },
        { X, 1, 1, 1, 1, R, "both in use at once (Steam's mirror pad): the reader" },
        { R, 1, 1, 1, 1, R, "both in use, reader owns: no flicker" },
        { R, 1, 0, 0, 0, X, "the controller is switched off: XInput" },
        { R, 1, 1, 0, 1, X, "a stale state from a gone reader never wins" },
        { X, 0, 0, 1, 0, R, "the XInput pad is unplugged: the reader" },
        { X, 0, 1, 1, 0, R, "a stale XInput state never wins" },
        { X, 0, 0, 0, 0, N, "everything gone" },
    };
    size_t i;
    for (i = 0; i < sizeof c / sizeof c[0]; i++) {
        int got = hid_auto_owner(c[i].owner, c[i].xc, c[i].xa, c[i].rc, c[i].ra);
        CHECK(got == c[i].want, "%s: port 0 to %d, want %d", c[i].why, got, c[i].want);
    }
}

static XBOX_INPUT_STATE pad(DWORD packet, WORD buttons)
{
    XBOX_INPUT_STATE s;
    memset(&s, 0, sizeof s);
    s.dwPacketNumber = packet;
    s.Gamepad.wButtons = buttons;
    return s;
}

/* A run of port-0 polls under RECOMP_HID=auto: the right pad's state comes
 * out, and the packet number never stands still or goes back across a
 * switch, even when the two sources' own numbers collide. */
static void pick_cases(void)
{
    HidAuto a = HID_AUTO_INIT;
    XBOX_INPUT_STATE x, r, out;
    DWORD last;
    int got;

    memset(&out, 0xAB, sizeof out);
    got = hid_auto_pick(&a, NULL, NULL, &out);
    CHECK(got == HID_SOURCE_NONE && out.dwPacketNumber == 0xABABABABu,
          "nothing connected: no owner, out untouched");

    x = pad(7, 0);
    got = hid_auto_pick(&a, &x, NULL, &out);
    CHECK(got == HID_SOURCE_XINPUT, "XInput pad alone owns port 0");
    last = out.dwPacketNumber;

    /* The controller is switched on and pressed; its count happens to be
     * XInput's. */
    r = pad(7, XBOX_GAMEPAD_START);
    got = hid_auto_pick(&a, &x, &r, &out);
    CHECK(got == HID_SOURCE_READER, "the pressed controller takes port 0");
    CHECK(out.Gamepad.wButtons == XBOX_GAMEPAD_START, "its press comes through");
    CHECK(out.dwPacketNumber == last + 1, "switch: packet %lu, want %lu",
          (unsigned long)out.dwPacketNumber, (unsigned long)(last + 1));
    last = out.dwPacketNumber;

    got = hid_auto_pick(&a, &x, &r, &out);
    CHECK(got == HID_SOURCE_READER && out.dwPacketNumber == last,
          "no change: same packet");
    r = pad(8, 0);
    got = hid_auto_pick(&a, &x, &r, &out);
    CHECK(got == HID_SOURCE_READER && out.dwPacketNumber == last + 1
          && out.Gamepad.wButtons == 0, "release: next packet, button up");
    last = out.dwPacketNumber;

    /* Back to the Xbox pad, whose own count is far behind. */
    x = pad(2, XBOX_GAMEPAD_DPAD_UP);
    got = hid_auto_pick(&a, &x, &r, &out);
    CHECK(got == HID_SOURCE_XINPUT, "the pressed Xbox pad takes port 0 back");
    CHECK(out.dwPacketNumber == last + 1 && out.Gamepad.wButtons == XBOX_GAMEPAD_DPAD_UP,
          "switch back: packet %lu, want %lu",
          (unsigned long)out.dwPacketNumber, (unsigned long)(last + 1));
    last = out.dwPacketNumber;

    /* Owner unplugged: the other one carries on, still moving forward. */
    got = hid_auto_pick(&a, NULL, &r, &out);
    CHECK(got == HID_SOURCE_READER && out.dwPacketNumber == last + 1,
          "unplugged: the reader, packet moves on");
    got = hid_auto_pick(&a, NULL, NULL, &out);
    CHECK(got == HID_SOURCE_NONE && a.owner == HID_SOURCE_NONE, "all gone");
    last = out.dwPacketNumber;
    got = hid_auto_pick(&a, &x, NULL, &out);
    CHECK(got == HID_SOURCE_XINPUT && out.dwPacketNumber == last + 1,
          "plugged back in: packet moves on");
}

int main(void)
{
    parse_cases();
    table();
    triton_decode();
    active_cases();
    owner_cases();
    pick_cases();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
