/*
 * The live pad file is read once a flip.
 *
 * A closed-loop driver (a script that reads the title's telemetry and
 * appends its next action to the live pad file, RECOMP_DEBUG=pad_live) wants that action pressed on
 * the next frame, as PCSX2's pad gives it. Read only every 50 ms, a line
 * landed 0-3 frames late, and a driver steering by taps overshot each
 * correction and wove. The file is now read at the first poll of every
 * flip, and every 50 ms while no flip comes (a loading screen).
 *
 * The clock is virtual and stepped here by hand, one vblank and one flip
 * per frame, as the walker and the timer thread do in a run.
 */
#include "guest_time.h"
#include "usb_gamepad.h"
#include "xinput_xbox.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Supplied by recompiled game code in a real build; nothing here calls one. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define LIVE_PATH "usb_pad_live.txt"
#define FRAMES 80
#define TAP_FROM 10   /* a tap of A on every even frame from here */
#define TAP_TO 40
#define FROZEN 60     /* the last flip; the frames after it get none */

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void append(const char *line)
{
    FILE *f = fopen(LIVE_PATH, "ab");
    if (!f) {
        perror(LIVE_PATH);
        exit(2);
    }
    fputs(line, f);
    fclose(f);
}

int main(void)
{
    static int a_on[FRAMES], b_on[FRAMES];
    int k, taps_ok = 1;

    FILE *f = fopen(LIVE_PATH, "wb");
    if (!f) {
        perror(LIVE_PATH);
        return 2;
    }
    fclose(f);
    /* Set before the first environment read, which caches. */
    unsetenv("RECOMP_PAD_SCRIPT");
    unsetenv("RECOMP_PAD_RECORD");
    unsetenv("RECOMP_PAD_PRESS");
    unsetenv("RECOMP_PAD_LIVE");
    setenv("RECOMP_DEBUG", "pad_live=" LIVE_PATH, 1);
    xbox_GuestTimeTestMode(1);

    printf("usb_pad_live\n");
    for (k = 0; k < FRAMES; k++) {
        XBOX_GAMEPAD g;

        if (k)
            xbox_GuestTimeVblank();
        if (k <= FROZEN)
            usb_gamepad_flip((uint32_t)k);
        /* The driver's action for this frame, written before its poll, as
         * am_drive.py writes one line a frame: "f0" is now, held 1 flip. */
        if (k >= TAP_FROM && k <= TAP_TO && !(k & 1))
            append("f0:a:1\n");
        /* Past the last flip a line still lands within 50 ms. */
        if (k == FROZEN + 1)
            append("f0:b:30\n");
        memset(&g, 0, sizeof g);
        usb_gamepad_game_press(0, &g);
        a_on[k] = g.bAnalogButtons[0] == 0xFF;
        b_on[k] = g.bAnalogButtons[1] == 0xFF;
    }

    for (k = TAP_FROM; k <= TAP_TO + 1; k++)
        if (a_on[k] != !(k & 1)) {
            printf("  frame %d: A %s\n", k, a_on[k] ? "on" : "off");
            taps_ok = 0;
        }
    check(taps_ok, "each tap pressed on the frame it was written, for 1 flip");
    check(!a_on[TAP_TO + 2], "nothing pressed after the last tap");
    check(!b_on[FROZEN + 1], "no flip: not read again within 50 ms");
    check(b_on[FROZEN + 4], "no flip: read within 50 ms all the same");
    remove(LIVE_PATH);
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
