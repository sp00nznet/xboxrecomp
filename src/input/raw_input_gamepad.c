/*
 * raw_input_gamepad.c -- generic HID gamepad fallback on Windows.
 *
 * A hidden window registers for Raw Input on Generic Desktop joystick,
 * gamepad and multi-axis controller usages. Each HID report is decoded
 * through the HID parser (hid.dll) and mapped to the Xbox pad layout.
 * This covers controllers that XInput does not enumerate (RECOMP_HID=generic).
 *
 * Controllers that send vendor-defined reports instead are read through
 * their profile in hid_profiles.c (RECOMP_HID=triton, ...): the device
 * is opened by USB VID/PID and its reports go through the profile's
 * decoder. Each profile is opt-in; see hid_profiles.h.
 *
 * RECOMP_HID=auto opens every vendor profile's controller, also one plugged
 * in or switched on later (a rescan every VENDOR_RESCAN_MS), and lets
 * xinput_device.c give port 0 to whichever pad was used last.
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif
#define _CRT_SECURE_NO_WARNINGS

#include "raw_input_gamepad.h"
#include "hid_profiles.h"

#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <hidusage.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef _MSC_VER
#pragma comment(lib, "hid.lib")
#endif

#ifndef RIDEV_DEVNOTIFY
#define RIDEV_DEVNOTIFY 0x00002000
#endif

/* ---- shared state ------------------------------------------------------ */

static CRITICAL_SECTION s_lock;
static INIT_ONCE s_lock_once = INIT_ONCE_STATIC_INIT;
static volatile LONG s_started;
static volatile LONG s_connected;
static XBOX_INPUT_STATE s_state;
static volatile LONG s_packet;
static const char *volatile s_source = "generic";   /* who published last */

static BOOL CALLBACK lock_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&s_lock);
    return TRUE;
}

static void lock_init(void)
{
    InitOnceExecuteOnce(&s_lock_once, lock_init_once, NULL, NULL);
}

/* RECOMP_HID as a HID_PROFILE_* mask, parsed once. */
static unsigned hid_profile_mask(void)
{
    static volatile LONG parsed;
    static unsigned mask;
    if (!InterlockedCompareExchange(&parsed, 0, 0)) {
        mask = hid_profiles_parse(getenv("RECOMP_HID"));
        if (mask) {
            int i;
            fprintf(stderr, "  [HID] RECOMP_HID profiles:%s",
                    (mask & HID_PROFILE_GENERIC) ? " generic" : "");
            for (i = 0; i < hid_vendor_profile_count; i++)
                if (mask & hid_vendor_profiles[i].bit)
                    fprintf(stderr, " %s", hid_vendor_profiles[i].name);
            fprintf(stderr, "%s\n", (mask & HID_PROFILE_AUTO)
                    ? " (auto: found when plugged in, last-used pad on port 0)" : "");
            fflush(stderr);
        }
        InterlockedExchange(&parsed, 1);
    }
    return mask;
}

int raw_input_gamepad_enabled(void)
{
    return hid_profile_mask() != 0;
}

int raw_input_gamepad_auto(void)
{
    return (hid_profile_mask() & HID_PROFILE_AUTO) != 0;
}

const char *raw_input_gamepad_source(void)
{
    return s_source;
}

/* ---- HID parsing ------------------------------------------------------- */

typedef struct {
    HANDLE hDevice;
    PHIDP_PREPARSED_DATA prep;      /* packed preparsed data, malloc'd */
    HIDP_CAPS caps;
} HidDevice;

static HidDevice s_dev;
static int s_have_dev;

/* Raw report logging: the first reports show the layout even when a pad
 * sends no input, then only changes and a periodic sample are logged. */
static unsigned long s_report_count;
static unsigned long s_report_changes;
static DWORD s_last_len;
static BYTE s_last_report[64];

static void device_name(HANDLE hDevice, char *out, size_t cap)
{
    UINT size = 0;
    WCHAR *w;

    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!hDevice)
        return;
    if (GetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, NULL, &size)
            == (UINT)-1 || size == 0)
        return;
    w = (WCHAR *)malloc((size_t)size * sizeof(WCHAR));
    if (!w)
        return;
    if (GetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, w, &size)
            != (UINT)-1) {
        w[size < 1 ? 0 : size - 1] = 0;
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
    }
    free(w);
}

static void hid_device_close(void)
{
    if (s_dev.prep)
        free(s_dev.prep);
    memset(&s_dev, 0, sizeof s_dev);
    s_have_dev = 0;
    s_report_count = 0;
    s_report_changes = 0;
    s_last_len = 0;
    memset(s_last_report, 0, sizeof s_last_report);
}

static int hid_device_open(HANDLE hDevice)
{
    UINT size = 0;
    PHIDP_PREPARSED_DATA prep;
    HIDP_CAPS caps;
    char name[192];

    if (s_have_dev && s_dev.hDevice == hDevice)
        return 1;

    hid_device_close();
    if (!hDevice)
        return 0;

    if (GetRawInputDeviceInfoW(hDevice, RIDI_PREPARSEDDATA, NULL, &size)
            == (UINT)-1 || size == 0)
        return 0;
    prep = (PHIDP_PREPARSED_DATA)malloc(size);
    if (!prep)
        return 0;
    if (GetRawInputDeviceInfoW(hDevice, RIDI_PREPARSEDDATA, prep, &size)
            == (UINT)-1) {
        free(prep);
        return 0;
    }
    memset(&caps, 0, sizeof caps);
    if (HidP_GetCaps(prep, &caps) != HIDP_STATUS_SUCCESS) {
        free(prep);
        return 0;
    }
    s_dev.hDevice = hDevice;
    s_dev.prep = prep;
    s_dev.caps = caps;
    s_have_dev = 1;
    device_name(hDevice, name, sizeof name);
    fprintf(stderr, "  [HID] gamepad attached (page 0x%04X usage 0x%04X,"
            " report %u bytes, %u button caps, %u value caps, name=%s)\n",
            (unsigned)caps.UsagePage, (unsigned)caps.Usage,
            (unsigned)caps.InputReportByteLength,
            (unsigned)caps.NumberInputButtonCaps,
            (unsigned)caps.NumberInputValueCaps, name);
    fflush(stderr);
    return 1;
}

static int find_value_cap(USAGE usage, HIDP_VALUE_CAPS *out)
{
    HIDP_VALUE_CAPS *arr;
    USHORT count;
    int found = 0;

    if (!s_have_dev || !out)
        return 0;
    count = s_dev.caps.NumberInputValueCaps;
    if (!count)
        return 0;
    arr = (HIDP_VALUE_CAPS *)calloc(count, sizeof *arr);
    if (!arr)
        return 0;
    if (HidP_GetValueCaps(HidP_Input, arr, &count, s_dev.prep)
            == HIDP_STATUS_SUCCESS) {
        USHORT i;
        for (i = 0; i < count; i++) {
            int match;
            if (arr[i].UsagePage != HID_USAGE_PAGE_GENERIC)
                continue;
            match = arr[i].IsRange
                ? (usage >= arr[i].Range.UsageMin
                   && usage <= arr[i].Range.UsageMax)
                : (usage == arr[i].NotRange.Usage);
            if (match) {
                *out = arr[i];
                found = 1;
                break;
            }
        }
    }
    free(arr);
    return found;
}

/* HidP_GetUsageValue hands out the field's bits without the sign, so a stick
 * that counts from below zero needs it put back. And some descriptors give an
 * unsigned maximum in too few bytes (0xFFFF in two reads as -1): the range is
 * then what the field can hold. */
static LONG axis_fix(HIDP_VALUE_CAPS *vc, ULONG value)
{
    unsigned bits = vc->BitSize;

    if (!bits || bits > 31)
        return (LONG)value;
    if (vc->LogicalMin >= 0 && vc->LogicalMax <= vc->LogicalMin) {
        vc->LogicalMin = 0;
        vc->LogicalMax = (LONG)((1ul << bits) - 1);
    }
    if (vc->LogicalMin < 0 && (value & (1ul << (bits - 1))))
        return (LONG)value - (LONG)(1ul << bits);
    return (LONG)value;
}

static int get_axis(USAGE usage, const BYTE *report, DWORD report_len,
                    LONG *raw, HIDP_VALUE_CAPS *vc)
{
    ULONG value = 0;

    if (!report || !raw || !vc || !s_have_dev)
        return 0;
    if (!find_value_cap(usage, vc))
        return 0;
    if (HidP_GetUsageValue(HidP_Input, vc->UsagePage, vc->LinkCollection,
                           usage, &value, s_dev.prep, (PCHAR)report,
                           report_len) != HIDP_STATUS_SUCCESS)
        return 0;
    *raw = axis_fix(vc, value);
    return 1;
}

static SHORT axis_signed(const HIDP_VALUE_CAPS *vc, LONG raw)
{
    double lo = (double)vc->LogicalMin;
    double hi = (double)vc->LogicalMax;
    double x;

    if (hi <= lo)
        return 0;
    if (lo < 0.0)
        x = ((double)raw - lo) / (hi - lo) * 65535.0 - 32768.0;
    else
        x = ((double)raw - (lo + hi) / 2.0)
            / ((hi - lo) / 2.0) * 32767.0;
    if (x < -32768.0) x = -32768.0;
    if (x > 32767.0) x = 32767.0;
    return (SHORT)(x < 0.0 ? x - 0.5 : x + 0.5);
}

/* HID Y axes commonly run minimum at the top, maximum at the bottom.
 * Xbox LY/RY are positive up, so flip them. */
static SHORT axis_up(SHORT v)
{
    return v == -32768 ? 32767 : (SHORT)(-v);
}

static BYTE axis_trigger(const HIDP_VALUE_CAPS *vc, LONG raw)
{
    double lo = (double)vc->LogicalMin;
    double hi = (double)vc->LogicalMax;
    double x;

    if (hi <= lo)
        return 0;
    if (lo < 0.0)
        x = (double)raw < 0.0 ? 0.0 : (double)raw / hi * 255.0;
    else
        x = ((double)raw - lo) / (hi - lo) * 255.0;
    if (x < 0.0) x = 0.0;
    if (x > 255.0) x = 255.0;
    return (BYTE)(x + 0.5);
}

static void decode_buttons(const BYTE *report, DWORD report_len,
                           XBOX_INPUT_STATE *st)
{
    USAGE usages[128];
    ULONG count, i;

    if (!s_have_dev || !report || !st)
        return;
    count = HidP_MaxUsageListLength(HidP_Input, HID_USAGE_PAGE_BUTTON,
                                    s_dev.prep);
    if (!count)
        return;
    if (count > 128)
        count = 128;
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, usages, &count,
                       s_dev.prep, (PCHAR)report, report_len)
            != HIDP_STATUS_SUCCESS)
        return;

    for (i = 0; i < count; i++) {
        switch (usages[i]) {
        case 1: st->Gamepad.bAnalogButtons[XBOX_BUTTON_A] = 255; break;
        case 2: st->Gamepad.bAnalogButtons[XBOX_BUTTON_B] = 255; break;
        case 3: st->Gamepad.bAnalogButtons[XBOX_BUTTON_X] = 255; break;
        case 4: st->Gamepad.bAnalogButtons[XBOX_BUTTON_Y] = 255; break;
        case 5: st->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] = 255; break;
        case 6: st->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] = 255; break;
        case 7: st->Gamepad.wButtons |= XBOX_GAMEPAD_BACK; break;
        case 8: st->Gamepad.wButtons |= XBOX_GAMEPAD_START; break;
        case 9: st->Gamepad.wButtons |= XBOX_GAMEPAD_LEFT_THUMB; break;
        case 10: st->Gamepad.wButtons |= XBOX_GAMEPAD_RIGHT_THUMB; break;
        default: break;
        }
    }
}

static void publish_state(const XBOX_INPUT_STATE *next)
{
    EnterCriticalSection(&s_lock);
    if (memcmp(&next->Gamepad, &s_state.Gamepad, sizeof next->Gamepad) != 0) {
        LONG pkt = InterlockedIncrement(&s_packet);
        s_state.Gamepad = next->Gamepad;
        s_state.dwPacketNumber = (DWORD)pkt;
    }
    InterlockedExchange(&s_connected, 1);
    LeaveCriticalSection(&s_lock);
}

static void decode_report(const BYTE *report, DWORD report_len)
{
    XBOX_INPUT_STATE next;
    HIDP_VALUE_CAPS vc;
    LONG raw;
    int has_rx, has_ry, has_z, has_rz;

    memset(&next, 0, sizeof next);
    if (!s_have_dev || !report || report_len < 2)
        return;

    /* Sticks. HID generic desktop: X/Y = left stick, Rx/Ry = right stick
     * when present; otherwise Z/Rz is the right stick. Z/Rz are triggers
     * when Rx/Ry exist and their range is unsigned (0..max). */
    if (get_axis(0x30, report, report_len, &raw, &vc))
        next.Gamepad.sThumbLX = axis_signed(&vc, raw);
    if (get_axis(0x31, report, report_len, &raw, &vc))
        next.Gamepad.sThumbLY = axis_up(axis_signed(&vc, raw));
    has_rx = get_axis(0x33, report, report_len, &raw, &vc);
    if (has_rx)
        next.Gamepad.sThumbRX = axis_signed(&vc, raw);
    has_ry = get_axis(0x34, report, report_len, &raw, &vc);
    if (has_ry)
        next.Gamepad.sThumbRY = axis_up(axis_signed(&vc, raw));
    has_z = get_axis(0x32, report, report_len, &raw, &vc);
    if (has_z) {
        if (has_rx || has_ry) {
            if (vc.LogicalMin >= 0)
                next.Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] =
                    axis_trigger(&vc, raw);
        } else {
            next.Gamepad.sThumbRX = axis_signed(&vc, raw);
        }
    }
    has_rz = get_axis(0x35, report, report_len, &raw, &vc);
    if (has_rz) {
        if (has_rx || has_ry) {
            if (vc.LogicalMin >= 0)
                next.Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] =
                    axis_trigger(&vc, raw);
        } else {
            next.Gamepad.sThumbRY = axis_up(axis_signed(&vc, raw));
        }
    }

    /* Hat switch (usage 0x39): 0=N, 1=NE, ... 7=NW, 8=null. Some
     * descriptors number 1..8 with 0 as null. */
    if (get_axis(0x39, report, report_len, &raw, &vc)) {
        LONG hat = raw - vc.LogicalMin;
        if (hat < 0 || hat > 8)
            hat = 8;
        switch (hat) {
        case 0: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_UP; break;
        case 1: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_UP
                                       | XBOX_GAMEPAD_DPAD_RIGHT; break;
        case 2: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_RIGHT; break;
        case 3: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_DOWN
                                       | XBOX_GAMEPAD_DPAD_RIGHT; break;
        case 4: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_DOWN; break;
        case 5: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_DOWN
                                       | XBOX_GAMEPAD_DPAD_LEFT; break;
        case 6: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_LEFT; break;
        case 7: next.Gamepad.wButtons |= XBOX_GAMEPAD_DPAD_UP
                                       | XBOX_GAMEPAD_DPAD_LEFT; break;
        default: break;
        }
    }

    decode_buttons(report, report_len, &next);

    s_source = "generic";
    publish_state(&next);
}

/* ---- raw report logging ----------------------------------------------- */

static void log_report(const BYTE *report, DWORD len)
{
    char hex[3 * 64 + 4];
    size_t pos = 0;
    DWORD shown = len > 64 ? 64 : len;
    DWORD i;
    int changed;

    if (!report || !len)
        return;
    changed = (len != s_last_len)
        || memcmp(report, s_last_report, shown < sizeof s_last_report
                                          ? shown : sizeof s_last_report) != 0;

    if (s_report_count < 8
            || (changed && s_report_changes < 64)
            || (s_report_count > 0 && s_report_count % 600 == 0)) {
        for (i = 0; i < shown; i++)
            pos += (size_t)snprintf(hex + pos, sizeof hex - pos, "%s%02X",
                                    i ? " " : "", report[i]);
        if (len > shown)
            snprintf(hex + pos, sizeof hex - pos, " ...");
        fprintf(stderr, "  [HID] report #%lu len=%lu%s %s\n",
                s_report_count, (unsigned long)len,
                len > shown ? " (truncated)" : "", hex);
        fflush(stderr);
    }
    if (changed) {
        s_report_changes++;
        s_last_len = len;
        memset(s_last_report, 0, sizeof s_last_report);
        memcpy(s_last_report, report,
               len < sizeof s_last_report ? len : sizeof s_last_report);
    }
    s_report_count++;
}

/* ---- raw input window -------------------------------------------------- */

static void process_raw_hid(RAWINPUT *ri)
{
    DWORD i;

    if (!ri || ri->header.dwType != RIM_TYPEHID)
        return;
    if (!hid_device_open(ri->header.hDevice))
        return;
    if (!ri->data.hid.dwSizeHid)
        return;
    for (i = 0; i < ri->data.hid.dwCount; i++) {
        const BYTE *rep = ri->data.hid.bRawData
                        + (size_t)i * ri->data.hid.dwSizeHid;
        log_report(rep, ri->data.hid.dwSizeHid);
        decode_report(rep, ri->data.hid.dwSizeHid);
    }
}

static void handle_raw(HRAWINPUT h)
{
    UINT size = 0;
    BYTE stack_buf[sizeof(RAWINPUT) + 256];
    RAWINPUT *ri = (RAWINPUT *)stack_buf;

    if (GetRawInputData(h, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER))
            == (UINT)-1 || size == 0)
        return;
    if (size > sizeof stack_buf) {
        BYTE *heap = (BYTE *)malloc(size);
        if (!heap)
            return;
        if (GetRawInputData(h, RID_INPUT, heap, &size,
                            sizeof(RAWINPUTHEADER)) != (UINT)-1)
            ri = (RAWINPUT *)heap;
        else
            ri = NULL;
        if (ri)
            process_raw_hid(ri);
        free(heap);
        return;
    }
    if (GetRawInputData(h, RID_INPUT, stack_buf, &size,
                        sizeof(RAWINPUTHEADER)) == (UINT)-1)
        return;
    process_raw_hid(ri);
}

static void log_hid_devices(void);

static LRESULT CALLBACK hid_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_INPUT) {
        handle_raw((HRAWINPUT)l);
        return 0;
    }
    if (m == WM_INPUT_DEVICE_CHANGE) {
        if (w == GIDC_REMOVAL) {
            if (s_have_dev && s_dev.hDevice == (HANDLE)(ULONG_PTR)l) {
                fprintf(stderr, "  [HID] device removed\n");
                fflush(stderr);
                hid_device_close();
                EnterCriticalSection(&s_lock);
                memset(&s_state, 0, sizeof s_state);
                InterlockedExchange(&s_connected, 0);
                LeaveCriticalSection(&s_lock);
            }
        } else if (w == GIDC_ARRIVAL) {
            log_hid_devices();
        }
        return 0;
    }
    if (m == WM_CLOSE || m == WM_DESTROY)
        return 0;
    return DefWindowProcA(h, m, w, l);
}

/* Lists what is plugged in. Being listed does not make a pad connected: its
 * first report does (publish_state), since one that never sent any could not
 * be told apart when it is unplugged and would hold port 0 for good. */
static void log_hid_devices(void)
{
    UINT n = 0, i, size;
    RAWINPUTDEVICELIST *list;

    if (GetRawInputDeviceList(NULL, &n, sizeof(RAWINPUTDEVICELIST)) == (UINT)-1
            || !n)
        return;
    list = (RAWINPUTDEVICELIST *)calloc(n, sizeof *list);
    if (!list)
        return;
    if (GetRawInputDeviceList(list, &n, sizeof(RAWINPUTDEVICELIST))
            == (UINT)-1) {
        free(list);
        return;
    }
    for (i = 0; i < n; i++) {
        RID_DEVICE_INFO info;
        char name[192];
        if (list[i].dwType != RIM_TYPEHID)
            continue;
        size = sizeof info;
        memset(&info, 0, sizeof info);
        info.cbSize = sizeof info;
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO,
                                   &info, &size) == (UINT)-1)
            continue;
        device_name(list[i].hDevice, name, sizeof name);
        fprintf(stderr, "  [HID] raw device: page=0x%04X usage=0x%04X"
                " vid=0x%04lX pid=0x%04lX name=%s\n",
                (unsigned)info.hid.usUsagePage,
                (unsigned)info.hid.usUsage,
                (unsigned long)info.hid.dwVendorId,
                (unsigned long)info.hid.dwProductId, name);
        fflush(stderr);
    }
    free(list);
}

/* ---- vendor-report controllers (profiles in hid_profiles.c) ------------ */

typedef struct {
    HANDLE h;
    const HidVendorProfile *prof;
    char path[512];
} VendorReader;

/* Vendor interfaces seen, so a rescan (RECOMP_HID=auto) opens each one once
 * and logs a failure to open it once. A reader whose device went away takes
 * its path out, so the device is opened again when it comes back. */
#define VENDOR_PATHS_MAX 16
#define VENDOR_RESCAN_MS 2000
enum { PATH_FREE, PATH_OPEN, PATH_FAILED };
static struct { int state; char path[512]; } s_paths[VENDOR_PATHS_MAX];
static volatile LONG s_readers;

static int path_state(const char *path)
{
    int i, st = PATH_FREE;
    EnterCriticalSection(&s_lock);
    for (i = 0; i < VENDOR_PATHS_MAX; i++)
        if (s_paths[i].state != PATH_FREE && strcmp(s_paths[i].path, path) == 0)
            st = s_paths[i].state;
    LeaveCriticalSection(&s_lock);
    return st;
}

/* Returns 0 when the table is full and the path was not recorded. */
static int path_set(const char *path, int state)
{
    int i, slot = -1;
    EnterCriticalSection(&s_lock);
    for (i = 0; i < VENDOR_PATHS_MAX; i++) {
        if (s_paths[i].state != PATH_FREE && strcmp(s_paths[i].path, path) == 0) {
            slot = i;
            break;
        }
        if (s_paths[i].state == PATH_FREE && slot < 0)
            slot = i;
    }
    if (slot >= 0) {
        s_paths[slot].state = state;
        if (state != PATH_FREE)
            snprintf(s_paths[slot].path, sizeof s_paths[slot].path, "%s", path);
    }
    LeaveCriticalSection(&s_lock);
    return slot >= 0;
}

static void path_to_utf8(const WCHAR *w, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!w)
        return;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
    out[cap - 1] = 0;
}

/* Device paths carry "vid_xxxx&pid_xxxx" in either case. */
static int path_matches(const char *path, const HidVendorProfile *prof)
{
    char low[512], want[16];
    size_t i;
    int k;

    for (i = 0; path[i] && i + 1 < sizeof low; i++)
        low[i] = (path[i] >= 'A' && path[i] <= 'Z')
            ? (char)(path[i] - 'A' + 'a') : path[i];
    low[i] = 0;
    snprintf(want, sizeof want, "vid_%04x", (unsigned)prof->vid);
    if (!strstr(low, want))
        return 0;
    for (k = 0; k < prof->npids; k++) {
        snprintf(want, sizeof want, "pid_%04x", (unsigned)prof->pids[k]);
        if (strstr(low, want))
            return 1;
    }
    return 0;
}

static void log_vendor_state(const VendorReader *r, const XBOX_INPUT_STATE *st)
{
    static int ready;
    static XBOX_GAMEPAD last;
    const XBOX_GAMEPAD *g = &st->Gamepad;

    /* Sticks move all the time: log buttons and triggers only. */
    if (ready && g->wButtons == last.wButtons
            && memcmp(g->bAnalogButtons, last.bAnalogButtons,
                      sizeof last.bAnalogButtons) == 0)
        return;
    ready = 1;
    last = *g;
    fprintf(stderr, "  [HID] vendor state (%s) buttons=0x%04X"
            " a=%u b=%u x=%u y=%u black=%u white=%u lt=%u rt=%u"
            " lx=%d ly=%d rx=%d ry=%d\n", r->prof->name,
            (unsigned)g->wButtons,
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_A],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_B],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_X],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_Y],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_BLACK],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_WHITE],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_LTRIGGER],
            (unsigned)g->bAnalogButtons[XBOX_BUTTON_RTRIGGER],
            (int)g->sThumbLX, (int)g->sThumbLY,
            (int)g->sThumbRX, (int)g->sThumbRY);
    fflush(stderr);
}

static DWORD WINAPI vendor_reader_thread(LPVOID arg)
{
    VendorReader *r = (VendorReader *)arg;
    BYTE buf[256];
    DWORD got = 0;
    unsigned long count = 0;
    unsigned long changes = 0;
    DWORD last_len = 0;
    BYTE last[64];

    memset(last, 0, sizeof last);
    for (;;) {
        DWORD i, off;
        char hex[3 * 64 + 4];
        size_t pos = 0;
        DWORD shown;
        int changed;

        if (!ReadFile(r->h, buf, sizeof buf, &got, NULL) || got == 0) {
            DWORD err = GetLastError();
            fprintf(stderr, "  [HID] vendor read ended: %s (err=%lu)\n",
                    r->path, (unsigned long)err);
            fflush(stderr);
            break;
        }
        shown = got > 64 ? 64 : got;
        changed = (got != last_len)
            || memcmp(buf, last, shown < sizeof last ? shown : sizeof last) != 0;
        if (count < 8 || (changed && changes < 64)
                || (count > 0 && count % 600 == 0)) {
            for (i = 0; i < shown; i++)
                pos += (size_t)snprintf(hex + pos, sizeof hex - pos,
                                        "%s%02X", i ? " " : "", buf[i]);
            if (got > shown)
                snprintf(hex + pos, sizeof hex - pos, " ...");
            fprintf(stderr, "  [HID] vendor report #%lu len=%lu%s %s path=%s\n",
                    count, (unsigned long)got,
                    got > shown ? " (truncated)" : "", hex, r->path);
            fflush(stderr);
        }
        /* Some reads return several reports packed back to back. */
        for (off = 0; off < got;
                off += r->prof->frame ? r->prof->frame : got) {
            XBOX_INPUT_STATE next;
            memset(&next, 0, sizeof next);
            if (r->prof->decode(buf + off, (unsigned)(got - off), &next)) {
                log_vendor_state(r, &next);
                s_source = r->prof->name;
                publish_state(&next);
            }
        }
        if (changed) {
            changes++;
            last_len = got;
            memset(last, 0, sizeof last);
            memcpy(last, buf, got < sizeof last ? got : sizeof last);
        }
        count++;
    }
    CloseHandle(r->h);
    /* The device went away (unplugged or switched off). Forget its path so
     * it is opened again when it comes back, and once no vendor reader and
     * no Raw Input device is left, stop reporting a pad: the last state
     * would otherwise hold its buttons down for good. */
    path_set(r->path, PATH_FREE);
    if (InterlockedDecrement(&s_readers) == 0 && !s_have_dev) {
        EnterCriticalSection(&s_lock);
        memset(&s_state, 0, sizeof s_state);
        InterlockedExchange(&s_connected, 0);
        LeaveCriticalSection(&s_lock);
        fprintf(stderr, "  [HID] vendor controller gone: no HID pad on port 0\n");
        fflush(stderr);
    }
    free(r);
    return 0;
}

/* Opens every HID interface whose VID/PID belongs to an enabled vendor
 * profile and starts a reader thread on it. */
static void open_vendor_collections(unsigned mask)
{
    GUID guid;
    HDEVINFO devs;
    DWORD index;

    HidD_GetHidGuid(&guid);
    devs = SetupDiGetClassDevsW(&guid, NULL, NULL,
                                DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "  [HID] SetupDiGetClassDevs failed (%lu)\n",
                (unsigned long)GetLastError());
        fflush(stderr);
        return;
    }
    for (index = 0; ; index++) {
        SP_DEVICE_INTERFACE_DATA iface;
        DWORD required = 0;
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail;
        const HidVendorProfile *prof = NULL;
        char path[512];
        int seen = PATH_FREE;
        HANDLE h;
        VendorReader *r;
        HANDLE th;
        int k;

        memset(&iface, 0, sizeof iface);
        iface.cbSize = sizeof iface;
        if (!SetupDiEnumDeviceInterfaces(devs, NULL, &guid, index, &iface))
            break;
        SetupDiGetDeviceInterfaceDetailW(devs, &iface, NULL, 0,
                                         &required, NULL);
        if (!required)
            continue;
        detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(required);
        if (!detail)
            continue;
        memset(detail, 0, required);
        detail->cbSize = (DWORD)sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devs, &iface, detail,
                                              required, NULL, NULL)) {
            free(detail);
            continue;
        }
        path_to_utf8(detail->DevicePath, path, sizeof path);
        for (k = 0; k < hid_vendor_profile_count && !prof; k++) {
            if ((mask & hid_vendor_profiles[k].bit)
                    && path_matches(path, &hid_vendor_profiles[k]))
                prof = &hid_vendor_profiles[k];
        }
        /* Recorded before it is opened: with no slot left it is skipped, or
         * every rescan would open it again and start one more reader. */
        if (!prof || (seen = path_state(path)) == PATH_OPEN
                || !path_set(path, PATH_OPEN)) {
            free(detail);
            continue;
        }
        if (seen == PATH_FREE) {
            fprintf(stderr, "  [HID] vendor path (%s): %s\n", prof->name, path);
            fflush(stderr);
        }

        h = CreateFileW(detail->DevicePath, GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, 0, NULL);
        free(detail);
        if (h == INVALID_HANDLE_VALUE) {
            if (seen == PATH_FREE) {
                fprintf(stderr, "  [HID] vendor open failed: %s (err=%lu)\n",
                        path, (unsigned long)GetLastError());
                fflush(stderr);
            }
            path_set(path, PATH_FAILED);
            continue;
        }
        fprintf(stderr, "  [HID] vendor opened: %s\n", path);
        if (mask & HID_PROFILE_AUTO)
            fprintf(stderr, "  [HID] auto: %s controller found\n", prof->name);
        fflush(stderr);
        r = (VendorReader *)calloc(1, sizeof *r);
        if (!r) {
            path_set(path, PATH_FREE);
            CloseHandle(h);
            continue;
        }
        r->h = h;
        r->prof = prof;
        snprintf(r->path, sizeof r->path, "%s", path);
        InterlockedIncrement(&s_readers);
        th = CreateThread(NULL, 0, vendor_reader_thread, r, 0, NULL);
        if (!th) {
            fprintf(stderr, "  [HID] vendor reader thread failed (%lu)\n",
                    (unsigned long)GetLastError());
            fflush(stderr);
            path_set(path, PATH_FREE);
            InterlockedDecrement(&s_readers);
            CloseHandle(h);
            free(r);
            continue;
        }
        CloseHandle(th);
    }
    SetupDiDestroyDeviceInfoList(devs);
}

/* RECOMP_HID=auto: look for vendor controllers again every
 * VENDOR_RESCAN_MS, so one plugged in or switched on mid-game is read. */
static DWORD WINAPI vendor_rescan_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        Sleep(VENDOR_RESCAN_MS);
        open_vendor_collections(hid_profile_mask());
    }
    return 0;
}

static DWORD WINAPI hid_thread(LPVOID unused)
{
    WNDCLASSA wc;
    HWND hwnd;
    RAWINPUTDEVICE rid[3];
    MSG msg;

    (void)unused;
    lock_init();
    /* Vendor readers run on their own threads; the window below is only
     * for the generic Raw Input profile. */
    open_vendor_collections(hid_profile_mask());
    if (hid_profile_mask() & HID_PROFILE_AUTO) {
        HANDLE th = CreateThread(NULL, 0, vendor_rescan_thread, NULL, 0, NULL);
        if (th)
            CloseHandle(th);
    }
    if (!(hid_profile_mask() & HID_PROFILE_GENERIC))
        return 0;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc   = hid_wndproc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = "XboxRecompHIDGamepad";
    RegisterClassA(&wc);
    hwnd = CreateWindowExA(0, "XboxRecompHIDGamepad", "hid", WS_OVERLAPPED,
                           0, 0, 0, 0, NULL, NULL,
                           GetModuleHandleA(NULL), NULL);
    if (!hwnd) {
        fprintf(stderr, "  [HID] window creation failed (%lu)\n",
                (unsigned long)GetLastError());
        fflush(stderr);
        return 0;
    }

    memset(rid, 0, sizeof rid);
    rid[0].usUsagePage = HID_USAGE_PAGE_GENERIC; rid[0].usUsage = 0x04;
    rid[1].usUsagePage = HID_USAGE_PAGE_GENERIC; rid[1].usUsage = 0x05;
    rid[2].usUsagePage = HID_USAGE_PAGE_GENERIC; rid[2].usUsage = 0x08;
    rid[0].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
    rid[1].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
    rid[2].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
    rid[0].hwndTarget = hwnd;
    rid[1].hwndTarget = hwnd;
    rid[2].hwndTarget = hwnd;
    if (!RegisterRawInputDevices(rid, 3, sizeof(RAWINPUTDEVICE))) {
        fprintf(stderr, "  [HID] RegisterRawInputDevices failed (%lu)\n",
                (unsigned long)GetLastError());
        fflush(stderr);
        return 0;
    }

    log_hid_devices();
    fprintf(stderr, "  [HID] Raw Input gamepad fallback on\n");
    fflush(stderr);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

void raw_input_gamepad_init(void)
{
    HANDLE th;

    if (!raw_input_gamepad_enabled())
        return;
    lock_init();
    if (InterlockedCompareExchange(&s_started, 1, 0) != 0)
        return;
    th = CreateThread(NULL, 0, hid_thread, NULL, 0, NULL);
    if (!th) {
        fprintf(stderr, "  [HID] CreateThread failed (%lu)\n",
                (unsigned long)GetLastError());
        fflush(stderr);
        InterlockedExchange(&s_started, 0);
        return;
    }
    CloseHandle(th);
}

int raw_input_gamepad_poll(XBOX_INPUT_STATE *pState)
{
    int connected;

    if (!pState)
        return 0;
    lock_init();
    EnterCriticalSection(&s_lock);
    connected = InterlockedCompareExchange(&s_connected, 0, 0) != 0;
    if (connected)
        *pState = s_state;
    LeaveCriticalSection(&s_lock);
    return connected;
}
