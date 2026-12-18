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
#define S HID_PROFILE_STEAM2026

static void parse_cases(void)
{
    static const struct { const char *env; unsigned want; } c[] = {
        { NULL, 0 }, { "", 0 }, { "0", 0 }, { "off", 0 }, { "OFF,0", 0 },
        { "1", G }, { "generic", G }, { "GENERIC", G },
        { "steam2026", S }, { "Steam2026", S },
        { "1,steam2026", G | S }, { " steam2026 , generic ", G | S },
        { "all", G | S },
        { "bogus", 0 }, { "bogus,steam2026", S }, { ",,", 0 },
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
        if (strcmp(p->name, "steam2026") == 0) {
            int pids = 0;
            found = 1;
            CHECK(p->vid == 0x28DE, "steam2026 vid 0x%04X", p->vid);
            for (k = 0; k < p->npids; k++)
                pids |= p->pids[k] == 0x1302 ? 1 : p->pids[k] == 0x1303 ? 2
                      : p->pids[k] == 0x1304 ? 4 : 0;
            CHECK(pids == 7, "steam2026 must list PIDs 1302/1303/1304");
            CHECK(p->frame == 54, "steam2026 frame %u", p->frame);
        }
    }
    CHECK(found, "steam2026 profile missing");
}

static void put16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)(v >> 8);
}

static void steam2026_decode(void)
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
    CHECK(hid_decode_steam2026(r, sizeof r, &st) == 1, "0x42 not decoded");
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
    CHECK(hid_decode_steam2026(r, sizeof r, &st) == 1, "0x42 not decoded");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_WHITE] == 255, "right bumper = White");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_BLACK] == 0, "Black should be up");
    CHECK(g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 128, "RT half %u",
          (unsigned)g->bAnalogButtons[XBOX_BUTTON_RTRIGGER]);

    r[0] = 0x45;
    memset(&st, 0, sizeof st);
    CHECK(hid_decode_steam2026(r, sizeof r, &st) == 1, "0x45 shares the layout");
    r[0] = 0x43;
    CHECK(hid_decode_steam2026(r, sizeof r, &st) == 0, "0x43 is not a pad report");
    r[0] = 0x42;
    CHECK(hid_decode_steam2026(r, 17, &st) == 0, "short report accepted");
}

int main(void)
{
    parse_cases();
    table();
    steam2026_decode();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
