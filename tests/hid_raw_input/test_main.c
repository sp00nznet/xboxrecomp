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

    if (failures)
        return 1;
    puts("hid_raw_input_test: ok");
    return 0;
}
