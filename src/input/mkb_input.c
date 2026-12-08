/*
 * mkb_input.c -- mouse + keyboard as a virtual Xbox gamepad.
 *
 * A hidden window on its own thread registers for Raw Input with
 * RIDEV_INPUTSINK, so mouse deltas and key presses arrive whether or
 * not the game's own window is the one with focus, and no matter which
 * window the runtime happens to present through (the GDI debug window,
 * the FMV window, a D3D11 swap chain -- the input layer should not
 * have to care).
 *
 * The poll side drains the accumulated deltas and turns them into a
 * stick deflection that is proportional to the movement since the last
 * poll: the title integrates deflection over its own frame, so the
 * total rotation comes out proportional to total mouse travel at any
 * frame rate, which is the property mouse aim has to keep.
 *
 * Small movements get a floor of RECOMP_MKB_DZ of full throw, because
 * every console title applies its own dead zone to the stick, and a
 * mouse correction smaller than it would be silently eaten.
 */

/* Raw input needs a modern _WIN32_WINNT; the toolkit's platform header
 * includes windows.h first, so these have to land before anything else. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif
#define _CRT_SECURE_NO_WARNINGS

#include "mkb_input.h"
#include "input_map.h"      /* key names for look_hold */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ---- configuration ----------------------------------------------------- */

typedef struct {
    double sens;        /* multiplier on the aim deflection          */
    double dz;          /* assumed game deadzone, 0..1               */
    double acc;         /* aim acceleration exponent, 1 = linear     */
    long   full;        /* mouse counts for full throw, per poll     */
    int    invert_y;    /* invert the vertical aim axis              */
    int    swap_sticks; /* mouse aims with the left stick instead    */
    int    keys;        /* 0: mouse movement only, no keys/buttons   */
    int    look_vk;     /* aim only while this VK is held; 0: always */
    int    smooth_ms;   /* average the aim over this window; 0: off  */
} MkbConfig;

static MkbConfig s_cfg = { 1.0, 0.18, 1.0, 8, 0, 0, 1, 0, 0 };

/* One "key=value" line; returns 1 when the key was recognised. */
static int mkb_apply_kv(const char *key, const char *val)
{
    double d;
    long   l;

    if (!strcmp(key, "sens")) {
        d = strtod(val, NULL); if (d > 0.0 && d < 100.0) s_cfg.sens = d;
    } else if (!strcmp(key, "dz")) {
        d = strtod(val, NULL); if (d >= 0.0 && d < 0.9) s_cfg.dz = d;
    } else if (!strcmp(key, "acc")) {
        d = strtod(val, NULL); if (d > 0.0 && d < 10.0) s_cfg.acc = d;
    } else if (!strcmp(key, "full")) {
        l = strtol(val, NULL, 0); if (l > 0 && l < 1000) s_cfg.full = l;
    } else if (!strcmp(key, "invert_y")) {
        s_cfg.invert_y = atoi(val) != 0;
    } else if (!strcmp(key, "swap_sticks")) {
        s_cfg.swap_sticks = atoi(val) != 0;
    } else if (!strcmp(key, "keys")) {
        s_cfg.keys = atoi(val) != 0;
    } else if (!strcmp(key, "smooth")) {
        l = strtol(val, NULL, 0); if (l >= 0 && l <= 500) s_cfg.smooth_ms = (int)l;
    } else if (!strcmp(key, "look_hold")) {
        /* A key or mouse button by name ("mouse3", "v"); empty or "none"
         * aims all the time, as before. */
        int vk = xbox_InputMap_KeyFromName(val);
        if (vk > 0)
            s_cfg.look_vk = vk;
        else if (!*val || !strcmp(val, "none"))
            s_cfg.look_vk = 0;
        else
            fprintf(stderr, "  [MKB] look_hold: no key called %s\n", val);
    } else {
        return 0;
    }
    return 1;
}

static void mkb_load_config(void)
{
    static const char *kv[] = {
        "RECOMP_MKB_SENS", "sens",
        "RECOMP_MKB_DZ",   "dz",
        "RECOMP_MKB_ACC",  "acc",
        "RECOMP_MKB_FULL", "full",
        "RECOMP_MKB_INVERT_Y",  "invert_y",
        "RECOMP_MKB_SWAP_STICKS", "swap_sticks",
        "RECOMP_MKB_KEYS", "keys",
        "RECOMP_MKB_LOOK_HOLD", "look_hold",
        "RECOMP_MKB_SMOOTH", "smooth",
        NULL
    };
    char path[MAX_PATH];
    const char *ini;
    DWORD n;
    FILE *f;
    int i;

    for (i = 0; kv[i]; i += 2) {
        const char *v = getenv(kv[i]);
        if (v && *v)
            mkb_apply_kv(kv[i + 1], v);
    }

    ini = getenv("RECOMP_MKB_INI");
    if (ini && *ini) {
        snprintf(path, sizeof path, "%s", ini);
    } else {
        n = GetModuleFileNameA(NULL, path, sizeof path - 12);
        if (!n || n >= sizeof path - 12)
            return;
        snprintf(path + n, 12, "\\..\\mkb.ini");   /* beside the .exe */
    }
    f = fopen(path, "r");
    if (!f)
        return;
    {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            char *eq = strchr(line, '=');
            char *k, *v;
            if (!eq) continue;
            *eq = 0;
            k = line; v = eq + 1;
            while (*k == ' ' || *k == '\t') k++;
            while (*v == ' ' || *v == '\t') v++;
            k[strcspn(k, " \t\r\n")] = 0;
            v[strcspn(v, " \t\r\n")] = 0;
            if (*k && *v)
                mkb_apply_kv(k, v);
        }
    }
    fclose(f);
}

/* ---- raw input thread -------------------------------------------------- */

/* Accumulators, written by the input thread and drained by the poll.
 * InterlockedExchange is the whole protocol: the input thread adds
 * with InterlockedAdd, the poll takes everything with Exchange(0). */
static volatile LONG s_dx, s_dy;
static volatile LONG s_wheel;        /* wheel steps since last poll   */
/* Mouse buttons, 1 L, 2 R, 4 M, 8 X1, 16 X2: held now, and pressed since
 * the last poll. The poll reads both, so a button held across polls stays
 * down and a click shorter than a poll is still seen once. */
static volatile LONG s_mouse_held;
static volatile LONG s_mouse_btn;
static volatile unsigned char s_vk_down[256];
#define MK_VK(k)  ((unsigned)(k) < 256 && s_vk_down[(k)])

static volatile LONG s_active = 1;   /* F9 toggles this               */
static volatile LONG s_thread_up;

/* F9 is read on the input thread, so the toggle works even while the
 * game is stalled on the poll side. */
#define MKB_TOGGLE_VK  VK_F9

/* The held state of a VK as this layer sees it: raw keys, or a mouse
 * button's bit for VK_LBUTTON..VK_XBUTTON2. */
static int mkb_vk_held(int vk, LONG btn)
{
    switch (vk) {
    case VK_LBUTTON:  return (btn & 1) != 0;
    case VK_RBUTTON:  return (btn & 2) != 0;
    case VK_MBUTTON:  return (btn & 4) != 0;
    case VK_XBUTTON1: return (btn & 8) != 0;
    case VK_XBUTTON2: return (btn & 16) != 0;
    }
    return MK_VK(vk);
}

void mkb_note_mouse(long dx, long dy, unsigned short flags, short wheel)
{
    static const struct { USHORT down, up; LONG bit; } k[] = {
        { RI_MOUSE_LEFT_BUTTON_DOWN,   RI_MOUSE_LEFT_BUTTON_UP,   1 },
        { RI_MOUSE_RIGHT_BUTTON_DOWN,  RI_MOUSE_RIGHT_BUTTON_UP,  2 },
        { RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, 4 },
        { RI_MOUSE_BUTTON_4_DOWN,      RI_MOUSE_BUTTON_4_UP,      8 },
        { RI_MOUSE_BUTTON_5_DOWN,      RI_MOUSE_BUTTON_5_UP,      16 },
    };
    int i;

    for (i = 0; i < 5; i++) {
        if (flags & k[i].down) {
            InterlockedOr(&s_mouse_held, k[i].bit);
            InterlockedOr(&s_mouse_btn, k[i].bit);
        }
        if (flags & k[i].up)
            InterlockedAnd(&s_mouse_held, ~k[i].bit);
    }
    /* look_hold: movement made while its key is up is dropped as it
     * arrives, not kept for later, or pressing the key would jerk the
     * view by everything moved since the last poll. */
    if (s_cfg.look_vk && !mkb_vk_held(s_cfg.look_vk, s_mouse_held))
        dx = dy = 0;
    if (dx) InterlockedAdd(&s_dx, dx);
    if (dy) InterlockedAdd(&s_dy, dy);
    if (wheel)
        InterlockedAdd(&s_wheel, wheel / WHEEL_DELTA);
}

void mkb_note_key(unsigned vk, int down)
{
    if (vk && vk < 256)
        s_vk_down[vk] = down ? 1 : 0;
}

void mkb_set_option(const char *key, const char *value)
{
    mkb_apply_kv(key, value);
}

static void mkb_handle_raw(HRAWINPUT h)
{
    BYTE buf[sizeof(RAWINPUT) + 64];
    UINT size = sizeof buf;
    RAWINPUT *ri = (RAWINPUT *)buf;

    if (GetRawInputData(h, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER))
            == (UINT)-1)
        return;

    if (ri->header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE *m = &ri->data.mouse;

        if (!(m->usFlags & MOUSE_MOVE_ABSOLUTE))
            mkb_note_mouse(m->lLastX, m->lLastY, m->usButtonFlags,
                           (m->usButtonFlags & RI_MOUSE_WHEEL)
                               ? (SHORT)m->usButtonData : 0);
        else
            mkb_note_mouse(0, 0, m->usButtonFlags,
                           (m->usButtonFlags & RI_MOUSE_WHEEL)
                               ? (SHORT)m->usButtonData : 0);
    } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD *k = &ri->data.keyboard;
        UINT vk = k->VKey;

        if (vk == MKB_TOGGLE_VK) {
            if (k->Message == WM_KEYDOWN && !s_vk_down[vk & 0xFF]) {
                LONG now = !s_active;
                InterlockedExchange(&s_active, now);
                fprintf(stderr, "  [MKB] %s\n", now ? "captured"
                                                    : "released (F9)");
                fflush(stderr);
            }
        }
        mkb_note_key(vk, k->Message == WM_KEYDOWN || k->Message == WM_SYSKEYDOWN);
    }
}

static LRESULT CALLBACK mkb_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_INPUT) {
        mkb_handle_raw((HRAWINPUT)l);
        return 0;
    }
    if (m == WM_CLOSE || m == WM_DESTROY)
        return 0;
    return DefWindowProcA(h, m, w, l);
}

static DWORD WINAPI mkb_thread(LPVOID unused)
{
    WNDCLASSA wc;
    HWND hwnd;
    RAWINPUTDEVICE rid[2];
    MSG msg;

    (void)unused;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc   = mkb_wndproc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = "XboxRecompMKB";
    RegisterClassA(&wc);
    /* Not visible: it exists to own the WM_INPUT delivery, nothing else. */
    hwnd = CreateWindowExA(0, "XboxRecompMKB", "mkb", WS_OVERLAPPED,
                           0, 0, 0, 0, NULL, NULL,
                           GetModuleHandleA(NULL), NULL);
    if (!hwnd) {
        fprintf(stderr, "  [MKB] window creation failed (%lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }

    memset(rid, 0, sizeof rid);
    rid[0].usUsagePage = 0x01;  rid[0].usUsage = 0x02;  /* mouse     */
    rid[1].usUsagePage = 0x01;  rid[1].usUsage = 0x06;  /* keyboard  */
    rid[0].dwFlags = RIDEV_INPUTSINK;   /* deliver without focus */
    rid[1].dwFlags = RIDEV_INPUTSINK;
    rid[0].hwndTarget = hwnd;
    rid[1].hwndTarget = hwnd;
    if (!RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE))) {
        fprintf(stderr, "  [MKB] RegisterRawInputDevices failed (%lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }

    InterlockedExchange(&s_thread_up, 1);
    fprintf(stderr, "  [MKB] mouse+keyboard captured (F9 releases; "
            "sens=%.2f dz=%.2f full=%ld)\n",
            s_cfg.sens, s_cfg.dz, s_cfg.full);
    fflush(stderr);

    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    InterlockedExchange(&s_thread_up, 0);
    return 0;
}

/* ---- poll side --------------------------------------------------------- */

int mkb_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        /* Opt-in, like RECOMP_KEYBOARD: a keyboard silently acting as
         * player 1 is surprising when a real pad is what you meant to use.
         * RECOMP_MKB=1 turns the layer on. */
        const char *v = getenv("RECOMP_MKB");
        on = v && *v && *v != '0';
        if (on) {
            mkb_load_config();
            if (InterlockedCompareExchange(&s_thread_up, 0, 0) == 0) {
                static LONG started = 0;
                if (InterlockedCompareExchange(&started, 1, 0) == 0)
                    CloseHandle(CreateThread(NULL, 0, mkb_thread,
                                             NULL, 0, NULL));
            }
        }
    }
    return on;
}

/* The recompiled game's process is the foreground one. Raw input with
 * INPUTSINK keeps arriving while the user is in another app, and the
 * mouse must go on behaving normally there. */
static int game_is_foreground(void)
{
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg)
        return 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

/* Hide and confine the pointer while captured. Aiming with raw deltas
 * does not move the pointer by itself, but Windows still moves it from
 * the same physical movement, so it would wander across the screen and
 * end up clicking other apps' title bars. */
static void mkb_manage_cursor(int capture)
{
    static int captured;        /* hidden and clipped by us           */
    static unsigned long last;

    unsigned long now = GetTickCount();

    if (capture) {
        /* On the change at once; then the clip again now and then, as
         * the window can move or resize under it. */
        if (!captured || now - last >= 500) {
            RECT r;
            HWND fg = GetForegroundWindow();
            if (fg && GetWindowRect(fg, &r))
                ClipCursor(&r);
            last = now;
        }
        if (!captured) {
            ShowCursor(FALSE);
            captured = 1;
        }
    } else if (captured) {
        ShowCursor(TRUE);
        ClipCursor(NULL);
        captured = 0;
    }
}

/* Radial deadzone compensation: an input radius in [0..1] comes out as
 * [dz..1], so the smallest mouse correction still clears the title's
 * own deadzone, and the response stays linear above it. */
static void mkb_aim_vector(double ax, double ay, SHORT *out_x, SHORT *out_y)
{
    double r = sqrt(ax * ax + ay * ay);
    double len, fx, fy;
    long v;

    if (r <= 0.0) { *out_x = 0; *out_y = 0; return; }
    if (r > 1.0) r = 1.0;
    len = s_cfg.dz + (1.0 - s_cfg.dz) * pow(r, s_cfg.acc);
    len *= s_cfg.sens;
    if (len > 1.0) len = 1.0;
    fx = ax * len / sqrt(ax * ax + ay * ay);
    fy = ay * len / sqrt(ax * ax + ay * ay);
    v = (long)(fx * 32767.0);
    *out_x = (SHORT)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    v = (long)(fy * 32767.0);
    *out_y = (SHORT)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}


int mkb_merge(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (!pState || dwPort != 0 || !mkb_enabled())
        return 0;
    if (!s_thread_up)
        return 0;

    if (!s_active) {
        mkb_manage_cursor(0);
        return 0;
    }

    /* Foreground gate: while the user is elsewhere the mouse belongs to
     * whoever has it, and the game should read a pad at rest. */
    if (!game_is_foreground()) {
        mkb_manage_cursor(0);
        InterlockedExchange(&s_dx, 0);
        InterlockedExchange(&s_dy, 0);
        return 0;
    }
    /* With look_hold the pointer is the player's until they hold the key:
     * hidden and kept in the window only while looking. */
    mkb_manage_cursor(!s_cfg.look_vk || mkb_vk_held(s_cfg.look_vk, s_mouse_held));
    return mkb_poll(pState);
}

/* smooth: the movement of the last smooth_ms, newest last. The title's pad
 * is read more often than a mouse reports at slow speeds, so polls without
 * movement fall between those with it, and the stick flickered between a
 * push and rest several times a frame; a title that needs the stick held
 * (JSRF enters its look mode on a steady push) never saw one. Averaged over
 * a window the stick shows the mouse's speed instead. */
#define MKB_RING 256                       /* a power of two */
static struct { double t; long dx, dy; } s_ring[MKB_RING];
static unsigned s_ring_head, s_ring_n;

static double mkb_now_ms(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* The movement to aim with: this poll's, or with smooth_ms the window's, as
 * counts per 60 Hz frame (what RECOMP_MKB_FULL measures then). */
static int mkb_aim_counts(long dx, long dy, double now, double *cx, double *cy)
{
    double frames;
    long sx = 0, sy = 0;
    unsigned i;

    if (s_cfg.smooth_ms <= 0) {
        *cx = (double)dx;
        *cy = (double)dy;
        return dx || dy;
    }
    if (dx || dy) {
        unsigned k = s_ring_head++ & (MKB_RING - 1);
        s_ring[k].t = now;
        s_ring[k].dx = dx;
        s_ring[k].dy = dy;
        if (s_ring_n < MKB_RING)
            s_ring_n++;
    }
    for (i = 0; i < s_ring_n; i++) {
        unsigned k = (s_ring_head - 1 - i) & (MKB_RING - 1);
        if (now - s_ring[k].t >= s_cfg.smooth_ms)
            break;
        sx += s_ring[k].dx;
        sy += s_ring[k].dy;
    }
    s_ring_n = i;                          /* the rest are too old */
    frames = s_cfg.smooth_ms / (1000.0 / 60.0);
    *cx = (double)sx / frames;
    *cy = (double)sy / frames;
    return sx || sy;
}

int mkb_poll(XBOX_INPUT_STATE *pState)
{
    return mkb_poll_at(pState, mkb_now_ms());
}

int mkb_poll_at(XBOX_INPUT_STATE *pState, double now_ms)
{
    SHORT aim_x = 0, aim_y = 0, mov_x = 0, mov_y = 0;
    WORD b = 0;
    BYTE analog[8];
    LONG dx, dy, wheel, btn;
    int any = 0, i;
    static DWORD packet;

    dx    = InterlockedExchange(&s_dx, 0);
    dy    = InterlockedExchange(&s_dy, 0);
    wheel = InterlockedExchange(&s_wheel, 0);
    btn   = InterlockedExchange(&s_mouse_btn, 0) | s_mouse_held;

    /* RECOMP_MKB_TRACE: what each poll drained, while anything moved or
     * was held (first 200 such polls). */
    {
        static int trace = -1, n;
        if (trace < 0) trace = getenv("RECOMP_MKB_TRACE") != NULL;
        if (trace && (dx || dy || btn) && n++ < 200)
            fprintf(stderr, "  [MKB] poll dx=%ld dy=%ld btn=%ld look_vk=%d keys=%d\n",
                    (long)dx, (long)dy, (long)btn, s_cfg.look_vk, s_cfg.keys);
    }

    memset(analog, 0, sizeof analog);

    /* ---- mouse: aim ---- */
    {
        double cx, cy;
        if (mkb_aim_counts(dx, dy, now_ms, &cx, &cy)) {
            double ax =  cx / (double)s_cfg.full;
            double ay = -cy / (double)s_cfg.full;
            if (s_cfg.invert_y) ay = -ay;
            mkb_aim_vector(ax, ay, &aim_x, &aim_y);
        }
    }

    /* keys=0: keys and mouse buttons belong to another layer (keyboard.c's
     * bindings); this one only aims. */
    if (!s_cfg.keys)
        goto merge;

    /* ---- mouse buttons, as the Xbox pad sees them ---- */
    if (btn & 0x01) analog[XBOX_BUTTON_RTRIGGER] = 255;  /* fire      */
    if (btn & 0x02) analog[XBOX_BUTTON_LTRIGGER] = 255;  /* ADS/aim   */
    if (btn & 0x04) b |= 0;                              /* M: below  */

    /* ---- keyboard: WASD movement ---- */
    {
        int mx = 0, my = 0;
        if (MK_VK('W')) my += 1;
        if (MK_VK('S')) my -= 1;
        if (MK_VK('A')) mx -= 1;
        if (MK_VK('D')) mx += 1;
        if (mx && my) { mx = (int)(mx * 70.71); my = (int)(my * 70.71); }
        if (mx || my) mkb_aim_vector(mx / 100.0, my / 100.0, &mov_x, &mov_y);
    }

    /* ---- wheel / middle button: cycle weapon ---- */
    if (wheel || (btn & 0x04))
        analog[XBOX_BUTTON_Y] = 255;

    /* ---- keyboard: buttons (Black's layout) ---- */
    if (MK_VK(VK_SPACE))  analog[XBOX_BUTTON_A]     = 255; /* use/jump */
    if (MK_VK('R'))       analog[XBOX_BUTTON_X]     = 255; /* reload    */
    if (MK_VK('E'))       analog[XBOX_BUTTON_B]     = 255; /* alt use   */
    if (MK_VK('Q'))       analog[XBOX_BUTTON_WHITE] = 255; /* grenade   */
    if (MK_VK('F'))       analog[XBOX_BUTTON_BLACK] = 255; /* alt gren. */
    if (btn & 0x08)       analog[XBOX_BUTTON_WHITE] = 255; /* X1        */
    if (btn & 0x10)       analog[XBOX_BUTTON_BLACK] = 255; /* X2        */
    if (MK_VK(VK_RETURN) || MK_VK(VK_ESCAPE)) b |= XBOX_GAMEPAD_START;
    if (MK_VK(VK_TAB))                         b |= XBOX_GAMEPAD_BACK;
    if (MK_VK(VK_LSHIFT))                      b |= XBOX_GAMEPAD_LEFT_THUMB;
    if (MK_VK(VK_LCONTROL))                    b |= XBOX_GAMEPAD_RIGHT_THUMB;
    if (MK_VK(VK_UP))    b |= XBOX_GAMEPAD_DPAD_UP;
    if (MK_VK(VK_DOWN))  b |= XBOX_GAMEPAD_DPAD_DOWN;
    if (MK_VK(VK_LEFT))  b |= XBOX_GAMEPAD_DPAD_LEFT;
    if (MK_VK(VK_RIGHT)) b |= XBOX_GAMEPAD_DPAD_RIGHT;

merge:
    /* ---- merge on top of whatever the host pad produced ---- */
    if (b)        { pState->Gamepad.wButtons |= b; any = 1; }
    for (i = 0; i < 8; i++) {
        if (analog[i]) {
            if (analog[i] > pState->Gamepad.bAnalogButtons[i])
                pState->Gamepad.bAnalogButtons[i] = analog[i];
            any = 1;
        }
    }
    if (aim_x || aim_y) {
        if (s_cfg.swap_sticks) {
            pState->Gamepad.sThumbLX = aim_x;
            pState->Gamepad.sThumbLY = aim_y;
        } else {
            pState->Gamepad.sThumbRX = aim_x;
            pState->Gamepad.sThumbRY = aim_y;
        }
        any = 1;
    }
    if (mov_x || mov_y) {
        if (s_cfg.swap_sticks) {
            pState->Gamepad.sThumbRX = mov_x;
            pState->Gamepad.sThumbRY = mov_y;
        } else {
            pState->Gamepad.sThumbLX = mov_x;
            pState->Gamepad.sThumbLY = mov_y;
        }
        any = 1;
    }

    /* Edge detection: a title polling for changes ignores a state whose
     * packet number did not move. */
    if (any)
        pState->dwPacketNumber = ++packet;
    return any;
}
