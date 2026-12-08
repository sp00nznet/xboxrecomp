/*
 * input_mkb test: see CMakeLists.txt.
 *
 * Checks the poll's rules with events handed in as the raw-input thread
 * would: a mouse button held across polls stays pressed (it used to read
 * as released from the second poll on), a click shorter than a poll is
 * seen once, look_hold drops movement made without its key, and keys=0
 * leaves keys and buttons alone.
 */
#include <windows.h>
#include "mkb_input.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

static XBOX_GAMEPAD poll(void)
{
    XBOX_INPUT_STATE st;
    memset(&st, 0, sizeof st);
    mkb_poll(&st);
    return st.Gamepad;
}

static void test_held_buttons(void)
{
    XBOX_GAMEPAD g;

    mkb_note_mouse(0, 0, RI_MOUSE_LEFT_BUTTON_DOWN, 0);
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255, "left held, poll 1: RT %d",
          g.bAnalogButtons[XBOX_BUTTON_RTRIGGER]);
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255, "left held, poll 2: RT %d",
          g.bAnalogButtons[XBOX_BUTTON_RTRIGGER]);
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255, "left held, poll 3: RT %d",
          g.bAnalogButtons[XBOX_BUTTON_RTRIGGER]);
    mkb_note_mouse(0, 0, RI_MOUSE_LEFT_BUTTON_UP, 0);
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0, "left released: RT %d",
          g.bAnalogButtons[XBOX_BUTTON_RTRIGGER]);

    /* Down and up between two polls: one poll sees it, the next does not. */
    mkb_note_mouse(0, 0, RI_MOUSE_RIGHT_BUTTON_DOWN, 0);
    mkb_note_mouse(0, 0, RI_MOUSE_RIGHT_BUTTON_UP, 0);
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_LTRIGGER] == 255, "quick right click lost");
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_LTRIGGER] == 0, "quick right click stuck: LT %d",
          g.bAnalogButtons[XBOX_BUTTON_LTRIGGER]);
}

static void test_look_hold(void)
{
    XBOX_GAMEPAD g;

    mkb_set_option("look_hold", "mouse3");

    /* Moving without the middle button: no aim, and nothing saved up. */
    mkb_note_mouse(40, 0, 0, 0);
    g = poll();
    CHECK(g.sThumbRX == 0 && g.sThumbRY == 0, "aimed without look_hold: (%d, %d)",
          g.sThumbRX, g.sThumbRY);
    mkb_note_mouse(40, 0, 0, 0);
    mkb_note_mouse(0, 0, RI_MOUSE_MIDDLE_BUTTON_DOWN, 0);
    g = poll();
    CHECK(g.sThumbRX == 0, "movement from before the press was kept: RX %d", g.sThumbRX);

    /* Held: right moves the stick right, down moves it down. */
    mkb_note_mouse(4, 0, 0, 0);
    g = poll();
    CHECK(g.sThumbRX > 0 && g.sThumbRY == 0, "look right: (%d, %d)", g.sThumbRX, g.sThumbRY);
    mkb_note_mouse(0, 4, 0, 0);
    g = poll();
    CHECK(g.sThumbRY < 0 && g.sThumbRX == 0, "look down: (%d, %d)", g.sThumbRX, g.sThumbRY);

    /* Released: back to nothing. */
    mkb_note_mouse(0, 0, RI_MOUSE_MIDDLE_BUTTON_UP, 0);
    mkb_note_mouse(40, 0, 0, 0);
    g = poll();
    CHECK(g.sThumbRX == 0, "aimed after look_hold released: RX %d", g.sThumbRX);

    /* A keyboard key works too. */
    mkb_set_option("look_hold", "v");
    mkb_note_key('V', 1);
    mkb_note_mouse(4, 0, 0, 0);
    g = poll();
    CHECK(g.sThumbRX > 0, "look_hold=v held: RX %d", g.sThumbRX);
    mkb_note_key('V', 0);

    mkb_set_option("look_hold", "none");
    mkb_note_mouse(4, 0, 0, 0);
    g = poll();
    CHECK(g.sThumbRX > 0, "look_hold=none: RX %d", g.sThumbRX);
}

static void test_keys_off(void)
{
    XBOX_GAMEPAD g;

    mkb_set_option("keys", "0");
    mkb_note_key(VK_SPACE, 1);
    mkb_note_key('W', 1);
    mkb_note_mouse(0, 0, RI_MOUSE_LEFT_BUTTON_DOWN, 0);
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 0 && g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0
          && g.sThumbLY == 0 && g.wButtons == 0,
          "keys=0: A %d RT %d LY %d buttons 0x%04X", g.bAnalogButtons[XBOX_BUTTON_A],
          g.bAnalogButtons[XBOX_BUTTON_RTRIGGER], g.sThumbLY, g.wButtons);
    mkb_note_mouse(4, 0, 0, 0);
    g = poll();
    CHECK(g.sThumbRX > 0, "keys=0 still aims: RX %d", g.sThumbRX);

    mkb_set_option("keys", "1");
    g = poll();
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 255 && g.sThumbLY > 0,
          "keys=1: A %d LY %d", g.bAnalogButtons[XBOX_BUTTON_A], g.sThumbLY);
    mkb_note_key(VK_SPACE, 0);
    mkb_note_key('W', 0);
    mkb_note_mouse(0, 0, RI_MOUSE_LEFT_BUTTON_UP, 0);
}

static XBOX_GAMEPAD poll_at(double ms)
{
    XBOX_INPUT_STATE st;
    memset(&st, 0, sizeof st);
    mkb_poll_at(&st, ms);
    return st.Gamepad;
}

static void test_smooth(void)
{
    XBOX_GAMEPAD g;
    int first;

    mkb_set_option("look_hold", "none");
    mkb_set_option("smooth", "50");

    /* One report, then polls without one: the stick stays pushed for the
     * window instead of dropping to rest on the next poll. */
    mkb_note_mouse(8, 0, 0, 0);
    g = poll_at(1000.0);
    first = g.sThumbRX;
    CHECK(first > 0, "smooth: first poll RX %d", first);
    g = poll_at(1004.0);
    CHECK(g.sThumbRX == first, "smooth: poll with no report RX %d, want %d", g.sThumbRX, first);
    g = poll_at(1040.0);
    CHECK(g.sThumbRX == first, "smooth: inside the window RX %d, want %d", g.sThumbRX, first);
    g = poll_at(1051.0);
    CHECK(g.sThumbRX == 0, "smooth: after the window RX %d", g.sThumbRX);

    /* Two reports in the window add up: twice the speed pushes further. */
    mkb_note_mouse(8, 0, 0, 0);
    poll_at(2000.0);
    mkb_note_mouse(8, 0, 0, 0);
    g = poll_at(2010.0);
    CHECK(g.sThumbRX > first, "smooth: two reports RX %d, one gave %d", g.sThumbRX, first);

    mkb_set_option("smooth", "0");
    poll_at(3000.0);
}

int main(void)
{
    test_held_buttons();
    test_look_hold();
    test_keys_off();
    test_smooth();
    printf("input_mkb: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
