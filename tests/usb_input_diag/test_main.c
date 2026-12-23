/*
 * RECOMP_INPUT_DIAG prints pad 0's state when it changes: every analog button
 * on its own, the sticks once past jitter, and only one read of the host pad
 * per report (a second one would swallow RECOMP_MKB's mouse movement).
 */
#include "usb_gamepad.h"
#include "xinput_xbox.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static XBOX_INPUT_STATE s_host;
static DWORD s_rc;
static int s_reads;

DWORD xbox_InputGetState(DWORD port, XBOX_INPUT_STATE *st)
{
    (void)port;
    s_reads++;
    *st = s_host;
    return s_rc;
}
int xbox_FramebufferKeyDown(int vk) { (void)vk; return 0; }
uint32_t nv2a_pb_exec_flip_count(void) { return 0; }

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static const char *LOG = "usb_input_diag_test.log";

/* One report of `pad`; what it added to the log, without the once-a-second
 * repeat (each step here takes far less than that). */
static const char *report(int pad)
{
    static char text[4096];
    static long at;
    uint8_t out[32];
    FILE *f;
    size_t n;

    s_reads = 0;
    CHECK(usb_gamepad_report(pad, out, sizeof out) == 20);
    CHECK(s_reads == 1);
    fflush(stderr);
    f = fopen(LOG, "rb");
    if (!f)
        return "";
    fseek(f, at, SEEK_SET);
    n = fread(text, 1, sizeof text - 1, f);
    text[n] = 0;
    at += (long)n;
    fclose(f);
    return text;
}

int main(int argc, char **argv)
{
    static const char *const name[8] = {
        " a=200 ", " b=200 ", " x=200 ", " y=200 ",
        " black=200 ", " white=200 ", " lt=200 ", " rt=200 " };
    const char *t;
    int i;

    if (argc > 1 && !strcmp(argv[1], "off")) {       /* RECOMP_INPUT_DIAG=0 */
        LOG = "usb_input_diag_off.log";
        CHECK(freopen(LOG, "w", stderr) != NULL);
        CHECK(strstr(report(0), "[INPUT]") == NULL);
        fclose(stderr);
        remove(LOG);
        return failures != 0;
    }

#ifdef _WIN32
    _putenv_s("RECOMP_INPUT_DIAG", "1");
#else
    setenv("RECOMP_INPUT_DIAG", "1", 1);
#endif
    if (!freopen(LOG, "w", stderr))
        return 2;

    CHECK(strstr(report(0), "[INPUT]") != NULL);     /* the first report */
    CHECK(strstr(report(0), "[INPUT]") == NULL);     /* nothing changed */

    /* Each analog button prints a line, and only its own value is set. */
    for (i = 0; i < 8; i++) {
        int j;

        memset(&s_host, 0, sizeof s_host);
        s_host.Gamepad.bAnalogButtons[i] = 200;
        t = report(0);
        for (j = 0; j < 8; j++)
            CHECK((strstr(t, name[j]) != NULL) == (i == j));
    }

    /* Two analog buttons whose values swap are a change. */
    memset(&s_host, 0, sizeof s_host);
    s_host.Gamepad.bAnalogButtons[XBOX_BUTTON_A] = 1;
    report(0);
    memset(&s_host, 0, sizeof s_host);
    s_host.Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] = 1;
    CHECK(strstr(report(0), " a=0 b=0 x=0 y=0 black=1 ") != NULL);

    memset(&s_host, 0, sizeof s_host);
    s_host.Gamepad.wButtons = 0x10;
    CHECK(strstr(report(0), "buttons=0x0010") != NULL);

    /* A stick at rest jitters; a push prints. */
    s_host.Gamepad.sThumbRY = 900;
    CHECK(strstr(report(0), "[INPUT]") == NULL);
    s_host.Gamepad.sThumbRY = -32768;
    CHECK(strstr(report(0), " ry=-32768") != NULL);
    s_host.Gamepad.sThumbRY = 32767;                 /* end to end */
    CHECK(strstr(report(0), " ry=32767") != NULL);
    s_host.Gamepad.sThumbLX = 20000;
    CHECK(strstr(report(0), " lx=20000 ") != NULL);

    /* Unplugged: the error, and no stale state. */
    s_rc = 1167;                                     /* ERROR_DEVICE_NOT_CONNECTED */
    t = report(0);
    CHECK(strstr(t, "InputGetState=1167 buttons=0x0000 ") != NULL);
    CHECK(strstr(t, " lx=0 ") != NULL);

    /* The other pads are not in it. */
    s_rc = 0;
    CHECK(strstr(report(1), "[INPUT]") == NULL);

    fclose(stderr);
    remove(LOG);
    if (failures)
        return 1;
    puts("usb_input_diag_test: ok");
    return 0;
}
