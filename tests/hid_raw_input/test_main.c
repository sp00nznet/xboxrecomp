/*
 * A HID pad owns port 0 from its first report until it is unplugged. One that
 * is only listed does not: it may never send a report, and nothing would then
 * tell the reader that it has gone.
 */
#define _CRT_SECURE_NO_WARNINGS
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <stdio.h>
#include <string.h>

/* One gamepad (Generic Desktop, usage 5) on the list. */
#define PAD ((HANDLE)(ULONG_PTR)0x1234)
static int s_plugged;

static UINT fake_list(PRAWINPUTDEVICELIST list, PUINT n, UINT size)
{
    (void)size;
    if (!list) {
        *n = (UINT)s_plugged;
        return 0;
    }
    if (s_plugged) {
        list[0].hDevice = PAD;
        list[0].dwType = RIM_TYPEHID;
    }
    return (UINT)s_plugged;
}

static UINT fake_info(HANDLE dev, UINT what, LPVOID data, PUINT size)
{
    RID_DEVICE_INFO *info = (RID_DEVICE_INFO *)data;

    (void)size;
    if (dev != PAD || what != RIDI_DEVICEINFO || !data)
        return (UINT)-1;
    info->dwType = RIM_TYPEHID;
    info->hid.usUsagePage = 1;
    info->hid.usUsage = 5;
    return sizeof *info;
}

#define GetRawInputDeviceList  fake_list
#define GetRawInputDeviceInfoW fake_info
#include "../../src/input/raw_input_gamepad.c"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

int main(void)
{
    XBOX_INPUT_STATE st, got;

    lock_init();
    s_plugged = 1;
    log_hid_devices();
    CHECK(raw_input_gamepad_poll(&got) == 0);        /* listed, no report yet */
    hid_wndproc(NULL, WM_INPUT_DEVICE_CHANGE, GIDC_ARRIVAL, (LPARAM)PAD);
    CHECK(raw_input_gamepad_poll(&got) == 0);

    /* Unplugged before it sent anything: still none. */
    s_plugged = 0;
    hid_wndproc(NULL, WM_INPUT_DEVICE_CHANGE, GIDC_REMOVAL, (LPARAM)PAD);
    CHECK(raw_input_gamepad_poll(&got) == 0);

    /* A report connects it, unplugging it ends that. */
    s_plugged = 1;
    s_dev.hDevice = PAD;
    s_have_dev = 1;
    memset(&st, 0, sizeof st);
    st.Gamepad.wButtons = XBOX_GAMEPAD_START;
    publish_state(&st);
    CHECK(raw_input_gamepad_poll(&got) == 1);
    CHECK(got.Gamepad.wButtons == XBOX_GAMEPAD_START);
    s_plugged = 0;
    hid_wndproc(NULL, WM_INPUT_DEVICE_CHANGE, GIDC_REMOVAL, (LPARAM)PAD);
    CHECK(raw_input_gamepad_poll(&got) == 0);

    /* Stick ranges: the value arrives as plain bits, whatever the sign. */
    {
        HIDP_VALUE_CAPS vc;
        memset(&vc, 0, sizeof vc);
        vc.BitSize = 16;
        vc.LogicalMin = -32768;
        vc.LogicalMax = 32767;
        CHECK(axis_signed(&vc, axis_fix(&vc, 0x8000)) == -32768);
        CHECK(axis_signed(&vc, axis_fix(&vc, 0xFFFF)) < 0);      /* a hair left */
        CHECK(axis_signed(&vc, axis_fix(&vc, 0x7FFF)) == 32767);
        vc.BitSize = 8;
        vc.LogicalMin = -127;
        vc.LogicalMax = 127;
        CHECK(axis_signed(&vc, axis_fix(&vc, 0x81)) == -32768);  /* -127 */
        vc.BitSize = 8;
        vc.LogicalMin = 0;
        vc.LogicalMax = 255;
        CHECK(axis_signed(&vc, axis_fix(&vc, 0)) == -32767);
        CHECK(axis_signed(&vc, axis_fix(&vc, 255)) == 32767);
        CHECK(axis_trigger(&vc, axis_fix(&vc, 255)) == 255);
        vc.BitSize = 16;                      /* maximum 0xFFFF in two bytes */
        vc.LogicalMin = 0;
        vc.LogicalMax = -1;
        CHECK(axis_signed(&vc, axis_fix(&vc, 0)) == -32767);
        CHECK(axis_signed(&vc, axis_fix(&vc, 0xFFFF)) == 32767);
    }

    /* A full path table says so, and a freed slot is usable again. */
    {
        char path[32];
        int i;
        for (i = 0; i < VENDOR_PATHS_MAX; i++) {
            snprintf(path, sizeof path, "path%d", i);
            CHECK(path_set(path, PATH_OPEN));
        }
        CHECK(!path_set("one more", PATH_OPEN));
        CHECK(path_state("one more") == PATH_FREE);
        CHECK(path_set("path3", PATH_FREE));
        CHECK(path_set("one more", PATH_OPEN));
        CHECK(path_state("one more") == PATH_OPEN);
    }

    if (failures)
        return 1;
    puts("hid_raw_input_test: ok");
    return 0;
}
