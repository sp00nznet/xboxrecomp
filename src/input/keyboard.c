/*
 * The keyboard as a pad on port 0. See keyboard.h.
 *
 * A title that waits on PRESS START is unreachable on a machine with no
 * controller plugged in, which is most machines someone brings this up on.
 * The whole point of a recompilation is to be able to look at the thing
 * running, and a build nobody can press a button in cannot be looked at.
 *
 * Off by default, because a keyboard silently acting as player 1 is
 * surprising when a real pad is what you meant to use. RECOMP_KEYBOARD=1
 * turns it on. It only ever answers for port 0, and is merged on top of a
 * pad connected there (xinput_device.c), so a real controller keeps working.
 *
 * Keys come from the game's window, which only receives them while it has
 * the focus, so typing in another window does not drive the game. Losing
 * the focus releases every key, or a key held across Alt-Tab or Cmd-Tab
 * would stay held for ever.
 */
#include "keyboard.h"
#include "input_map.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Reading this needs no lock. Each entry is written only by the window's
 * thread and read only by the game's poll, one byte at a time, and a press
 * seen a poll late is indistinguishable from one made a poll later. */
static volatile unsigned char s_key_down[256];
static volatile long s_key_presses[256];       /* xbox_FramebufferKeyPresses */

void xbox_InputKeySet(int vk, int down)
{
    if ((unsigned)vk < 256) {
        if (down && !s_key_down[vk])
            s_key_presses[vk]++;
        s_key_down[vk] = down ? 1 : 0;
    }
}

int xbox_FramebufferKeyPresses(int vk)
{
    long n;
    if ((unsigned)vk > 255)
        return 0;
    n = s_key_presses[vk];
    s_key_presses[vk] -= n;
    return (int)n;
}

void xbox_InputKeysClear(void)
{
    memset((void *)s_key_down, 0, sizeof s_key_down);
}

int xbox_InputWin32SideVk(int vk, uint32_t lparam)
{
    unsigned scan = (lparam >> 16) & 0xFF;
    int extended = (lparam >> 24) & 1;

    switch (vk) {
    case XBOX_VK_SHIFT:
        /* Right Shift is its own scan code, not an extended key. */
        return scan == 0x36 ? XBOX_VK_RSHIFT : XBOX_VK_LSHIFT;
    case XBOX_VK_CONTROL:
        return extended ? XBOX_VK_RCONTROL : XBOX_VK_LCONTROL;
    case XBOX_VK_MENU:
        return extended ? XBOX_VK_RMENU : XBOX_VK_LMENU;
    }
    return 0;
}

int xbox_InputWin32MouseVk(unsigned msg, uint32_t wparam, int *down)
{
    /* winuser.h's message numbers; no window header here. */
    switch (msg) {
    case 0x0201: *down = 1; return XBOX_VK_LBUTTON;   /* WM_LBUTTONDOWN */
    case 0x0202: *down = 0; return XBOX_VK_LBUTTON;   /* WM_LBUTTONUP */
    case 0x0204: *down = 1; return XBOX_VK_RBUTTON;   /* WM_RBUTTONDOWN */
    case 0x0205: *down = 0; return XBOX_VK_RBUTTON;   /* WM_RBUTTONUP */
    case 0x0207: *down = 1; return XBOX_VK_MBUTTON;   /* WM_MBUTTONDOWN */
    case 0x0208: *down = 0; return XBOX_VK_MBUTTON;   /* WM_MBUTTONUP */
    case 0x020B:                                      /* WM_XBUTTONDOWN */
    case 0x020C:                                      /* WM_XBUTTONUP */
        *down = msg == 0x020B;
        switch (wparam >> 16) {                       /* GET_XBUTTON_WPARAM */
        case 1: return XBOX_VK_XBUTTON1;
        case 2: return XBOX_VK_XBUTTON2;
        }
        return 0;
    }
    return 0;
}

int xbox_FramebufferKeyDown(int vk)
{
    if ((unsigned)vk > 255)
        return 0;
    return s_key_down[vk] != 0;
}

/* The one map, on every host. Z X C V for A B X Y is the usual emulator
 * row. The left thumb is W/S/A/D, because Mac laptops have no numeric
 * keypad and a title may walk on the stick, not the d-pad; keypad 8/2/4/6
 * drive the left stick too. Arrows stay the d-pad: as a stick
 * too they would feed the menus two sources for one press. */
const xbox_key_row xbox_key_map[] = {
    { "Up arrow",        { XBOX_VK_UP },     XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_UP,     0, "D-pad up" },
    { "Down arrow",      { XBOX_VK_DOWN },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_DOWN,   0, "D-pad down" },
    { "Left arrow",      { XBOX_VK_LEFT },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_LEFT,   0, "D-pad left" },
    { "Right arrow",     { XBOX_VK_RIGHT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_RIGHT,  0, "D-pad right" },
    { "Enter",           { XBOX_VK_RETURN }, XBOX_KEY_BUTTON, XBOX_GAMEPAD_START,       0, "START" },
    { "Backspace",       { XBOX_VK_BACK },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_BACK,        0, "BACK" },
    { "Shift",           { XBOX_VK_SHIFT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_LEFT_THUMB,  0, "Left stick click" },
    { "Ctrl",            { XBOX_VK_CONTROL },XBOX_KEY_BUTTON, XBOX_GAMEPAD_RIGHT_THUMB, 0, "Right stick click" },
    { "Z",               { 'Z' },            XBOX_KEY_ANALOG, XBOX_BUTTON_A,            0, "A" },
    { "X",               { 'X' },            XBOX_KEY_ANALOG, XBOX_BUTTON_B,            0, "B" },
    { "C",               { 'C' },            XBOX_KEY_ANALOG, XBOX_BUTTON_X,            0, "X" },
    { "V",               { 'V' },            XBOX_KEY_ANALOG, XBOX_BUTTON_Y,            0, "Y" },
    { "Q",               { 'Q' },            XBOX_KEY_ANALOG, XBOX_BUTTON_WHITE,        0, "White" },
    { "E",               { 'E' },            XBOX_KEY_ANALOG, XBOX_BUTTON_BLACK,        0, "Black" },
    { "1",               { '1' },            XBOX_KEY_ANALOG, XBOX_BUTTON_LTRIGGER,     0, "Left trigger" },
    { "3",               { '3' },            XBOX_KEY_ANALOG, XBOX_BUTTON_RTRIGGER,     0, "Right trigger" },
    { "W or keypad 8",   { 'W', XBOX_VK_NUMPAD8 }, XBOX_KEY_AXIS, XBOX_KEY_LY, +1, "Left stick up" },
    { "S or keypad 2",   { 'S', XBOX_VK_NUMPAD2 }, XBOX_KEY_AXIS, XBOX_KEY_LY, -1, "Left stick down" },
    { "A or keypad 4",   { 'A', XBOX_VK_NUMPAD4 }, XBOX_KEY_AXIS, XBOX_KEY_LX, -1, "Left stick left" },
    { "D or keypad 6",   { 'D', XBOX_VK_NUMPAD6 }, XBOX_KEY_AXIS, XBOX_KEY_LX, +1, "Left stick right" },
    { "I",               { 'I' },            XBOX_KEY_AXIS,   XBOX_KEY_RY,             +1, "Right stick up" },
    { "K",               { 'K' },            XBOX_KEY_AXIS,   XBOX_KEY_RY,             -1, "Right stick down" },
    { "J",               { 'J' },            XBOX_KEY_AXIS,   XBOX_KEY_RX,             -1, "Right stick left" },
    { "L",               { 'L' },            XBOX_KEY_AXIS,   XBOX_KEY_RX,             +1, "Right stick right" },
};
const size_t xbox_key_map_count = sizeof xbox_key_map / sizeof xbox_key_map[0];

/* The control a row of the map drives. The digital controls are the
 * wButtons bits in order and the analog ones the bAnalogButtons[] slots
 * (input_map.h), so the row's target says which. */
static int row_control(const xbox_key_row *r)
{
    static const uint8_t axis_control[4][2] = {      /* [axis][sign > 0] */
        [XBOX_KEY_LX] = { INPUT_LSTICK_LEFT, INPUT_LSTICK_RIGHT },
        [XBOX_KEY_LY] = { INPUT_LSTICK_DOWN, INPUT_LSTICK_UP },
        [XBOX_KEY_RX] = { INPUT_RSTICK_LEFT, INPUT_RSTICK_RIGHT },
        [XBOX_KEY_RY] = { INPUT_RSTICK_DOWN, INPUT_RSTICK_UP },
    };
    int bit;

    switch (r->kind) {
    case XBOX_KEY_BUTTON:
        for (bit = 0; bit < 8; bit++)
            if (r->target == 1u << bit)
                return INPUT_DPAD_UP + bit;
        break;
    case XBOX_KEY_ANALOG:
        if (r->target < 8)
            return INPUT_A + r->target;
        break;
    case XBOX_KEY_AXIS:
        if (r->target < 4)
            return axis_control[r->target][r->sign > 0];
        break;
    }
    return -1;
}

void xbox_InputKeyboardBindings(InputBindings *b)
{
    memset(b, 0, sizeof *b);
    /* Full deflection on a diagonal, as this map has always given. */
    b->diagonal = INPUT_DIAGONAL_FULL;
    for (size_t i = 0; i < xbox_key_map_count; i++) {
        const xbox_key_row *r = &xbox_key_map[i];
        int c = row_control(r);
        for (int k = 0; k < 2; k++)
            if (c >= 0 && r->vk[k] && b->count[c] < INPUT_BINDINGS_PER_CONTROL)
                b->key[c][b->count[c]++] = r->vk[k];
    }
}

/* ---- the player's bindings ------------------------------------------------
 *
 * The map above is what a port gets when it says nothing. A port can hand
 * in its own layout (xbox_InputKeyboardSetLayout), and the player can move
 * any one control with RECOMP_KEY_<CONTROL>, so a settings file or launcher
 * can rebind keys without a rebuild. A key the player names is taken off
 * whatever control the layout gave it, so RECOMP_KEY_A=E moves E to A
 * rather than making E press two buttons.
 *
 * Two settings that are not controls ride along: "walk", keys that hold the
 * keyboard's left stick at "walk_scale" of full throw (keys only ever give
 * full deflection, and some titles run at full and walk below it), and
 * "diagonal", full or round (input_map.h). */

#define WALK_SLOT INPUT_CONTROL_COUNT          /* bindings slot for walk */

static struct {
    InputBindings b;
    uint8_t walk[INPUT_BINDINGS_PER_CONTROL];
    uint8_t walk_n;
    float   walk_scale;
} s_active;
static volatile int s_active_ready;
static const char *const *s_layout;            /* "name=keys" pairs, or NULL */

static void control_env_name(const char *control, char *buf, size_t size)
{
    int n = snprintf(buf, size, "RECOMP_KEY_%s", control);
    for (int i = 11; i < n && (size_t)i < size; i++)
        if (buf[i] >= 'a' && buf[i] <= 'z')
            buf[i] = (char)(buf[i] - 'a' + 'A');
}

/* One setting: a control, "walk", "walk_scale" or "diagonal". Returns the
 * control (WALK_SLOT for walk) whose keys it set, or -1. */
static int apply_setting(const char *name, const char *value, const char *from)
{
    int c = xbox_InputMap_ControlFromName(name);
    int bad;

    if (!strcmp(name, "walk_scale")) {
        float f = (float)atof(value);
        if (f > 0.0f && f <= 1.0f)
            s_active.walk_scale = f;
        else
            fprintf(stderr, "  [KEY] %s: walk_scale %s is not in (0, 1]\n", from, value);
        return -1;
    }
    if (!strcmp(name, "diagonal")) {
        if (!strcmp(value, "round"))
            s_active.b.diagonal = INPUT_DIAGONAL_ROUND;
        else if (!strcmp(value, "full"))
            s_active.b.diagonal = INPUT_DIAGONAL_FULL;
        else
            fprintf(stderr, "  [KEY] %s: diagonal %s is not round or full\n", from, value);
        return -1;
    }
    if (!strcmp(name, "walk")) {
        InputBindings tmp;
        memset(&tmp, 0, sizeof tmp);
        bad = xbox_InputMap_BindingsParse(&tmp, 0, value);
        memcpy(s_active.walk, tmp.key[0], sizeof s_active.walk);
        s_active.walk_n = tmp.count[0];
        c = WALK_SLOT;
    } else if (c >= 0) {
        bad = xbox_InputMap_BindingsParse(&s_active.b, c, value);
    } else {
        fprintf(stderr, "  [KEY] %s: no control called %s\n", from, name);
        return -1;
    }
    if (bad > 0)
        fprintf(stderr, "  [KEY] %s: %d of the keys in \"%s\" were not used "
                "(unknown name, or more than %d)\n", from, bad, value,
                INPUT_BINDINGS_PER_CONTROL);
    return c;
}

static uint8_t *slot_keys(int c, uint8_t **count)
{
    if (c == WALK_SLOT) { *count = &s_active.walk_n; return s_active.walk; }
    *count = &s_active.b.count[c];
    return s_active.b.key[c];
}

static void build_active(void)
{
    int moved[INPUT_CONTROL_COUNT + 1] = { 0 };
    char env[64];

    memset(&s_active, 0, sizeof s_active);
    s_active.walk_scale = 0.5f;
    if (s_layout) {
        s_active.b.diagonal = INPUT_DIAGONAL_FULL;
        for (const char *const *p = s_layout; *p; p++) {
            char name[32];
            const char *eq = strchr(*p, '=');
            size_t n = eq ? (size_t)(eq - *p) : 0;
            if (!eq || n >= sizeof name)
                continue;
            memcpy(name, *p, n);
            name[n] = 0;
            apply_setting(name, eq + 1, "layout");
        }
    } else {
        xbox_InputKeyboardBindings(&s_active.b);
    }

    /* The player's, over the layout. */
    for (int c = 0; c <= WALK_SLOT; c++) {
        const char *name = c == WALK_SLOT ? "walk" : xbox_InputMap_ControlName(c);
        const char *v;
        control_env_name(name, env, sizeof env);
        v = getenv(env);
        if (v && *v)
            moved[c] = apply_setting(name, v, env) == c;
    }
    {
        const char *v = getenv("RECOMP_KEY_WALK_SCALE");
        if (v && *v) apply_setting("walk_scale", v, "RECOMP_KEY_WALK_SCALE");
        v = getenv("RECOMP_KEY_DIAGONAL");
        if (v && *v) apply_setting("diagonal", v, "RECOMP_KEY_DIAGONAL");
    }

    /* A key the player gave a control leaves the controls they did not. */
    for (int c = 0; c <= WALK_SLOT; c++) {
        uint8_t *cn, *ck;
        if (!moved[c])
            continue;
        ck = slot_keys(c, &cn);
        for (int i = 0; i < *cn; i++)
            for (int o = 0; o <= WALK_SLOT; o++) {
                uint8_t *on, *ok;
                if (moved[o])
                    continue;
                ok = slot_keys(o, &on);
                for (int j = 0; j < *on; j++)
                    if (ok[j] == ck[i]) {
                        memmove(ok + j, ok + j + 1, (size_t)(*on - j - 1));
                        ok[--(*on)] = 0;
                        j--;
                    }
            }
    }

    if (getenv("RECOMP_KEY_TRACE")) {
        char buf[96];
        for (int c = 0; c < INPUT_CONTROL_COUNT; c++)
            fprintf(stderr, "  [KEY] %s = %s\n", xbox_InputMap_ControlName(c),
                    xbox_InputMap_BindingsFormat(&s_active.b, c, buf, sizeof buf));
        fprintf(stderr, "  [KEY] walk: %d key(s) at %.2f; diagonal %s\n",
                s_active.walk_n, s_active.walk_scale,
                s_active.b.diagonal == INPUT_DIAGONAL_ROUND ? "round" : "full");
    }
    s_active_ready = 1;
}

void xbox_InputKeyboardSetLayout(const char *const *pairs)
{
    s_layout = pairs;
    build_active();
}

void xbox_InputKeyboardReload(void)
{
    build_active();
}

void xbox_InputKeyboardActiveBindings(InputBindings *b)
{
    if (!s_active_ready)
        build_active();
    *b = s_active.b;
}

void xbox_InputKeyboardState(XBOX_INPUT_STATE *out)
{
    static DWORD packet;
    uint8_t down[INPUT_KEY_COUNT];

    /* One snapshot of the table, so a poll sees one set of keys. */
    for (int vk = 0; vk < INPUT_KEY_COUNT; vk++)
        down[vk] = s_key_down[vk];
    if (!s_active_ready)
        build_active();

    memset(out, 0, sizeof *out);
    /* Buttons set their bit, analog keys read 255 (a title that reads
     * these as a pressure never sees a press if they are 1), stick keys
     * are full deflection and opposite keys cancel. */
    xbox_InputMap_KeysResolve(&s_active.b, down, &out->Gamepad);

    /* Walk: the keyboard's left stick at part throw while a walk key is
     * held. Only the keyboard's own stick; a pad merged later is not
     * touched. */
    for (int i = 0; i < s_active.walk_n; i++)
        if (down[s_active.walk[i]]) {
            out->Gamepad.sThumbLX = (SHORT)(out->Gamepad.sThumbLX * s_active.walk_scale);
            out->Gamepad.sThumbLY = (SHORT)(out->Gamepad.sThumbLY * s_active.walk_scale);
            break;
        }

    /* The title's input layer looks for button edges, so the packet number
     * has to move whenever the state does or a press is never noticed. */
    out->dwPacketNumber = ++packet;
}

int xbox_InputKeyboardPoll(XBOX_INPUT_STATE *out)
{
    const char *v = getenv("RECOMP_KEYBOARD");
    if (!v || !*v || *v == '0')
        return 0;
    xbox_InputKeyboardState(out);
    return 1;
}
