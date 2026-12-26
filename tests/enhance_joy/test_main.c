/*
 * enhance_joy test: see CMakeLists.txt.
 */
#include "enhance_joy.h"
#include "enhance_cfg.h"
#include "input_map.h"
#include "joy.h"
#include "recomp_cfg.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

#define NEAR(a, b) (fabsf((float)(a) - (float)(b)) < 1e-4f)

/* ── the layers, faked: three parsed texts ──────────────────────────── */

static recomp_cfg *s_files[3];

const recomp_cfg *enhance_cfg_file(int i)
{
    return i >= 0 && i < 3 ? s_files[i] : NULL;
}

const recomp_cfg *enhance_cfg_lookup(const char *key)
{
    for (int f = 0; f < 3; f++)
        if (s_files[f] && recomp_cfg_find(s_files[f], key) >= 0)
            return s_files[f];
    return NULL;
}

int enhance_cfg_bool(const char *key, int def)
{
    const recomp_cfg *c = enhance_cfg_lookup(key);
    return c ? recomp_cfg_bool(c, key, def) : def;
}

long long enhance_cfg_int(const char *key, long long def)
{
    const recomp_cfg *c = enhance_cfg_lookup(key);
    return c ? recomp_cfg_int(c, key, def) : def;
}

static xbox_input_joy_fn s_hook;
void xbox_InputSetJoyHook(xbox_input_joy_fn fn) { s_hook = fn; }
uint64_t xbox_InputNowMs(void) { return 0; }
int xbox_InputPortNeutral(DWORD port) { (void)port; return 0; }
/* ffb_host.c's ties to the input core (the phantom; no RECOMP_FFB_FAKE here). */
void xbox_InputSetFfbRumbleHook(xbox_input_ffb_rumble_fn fn) { (void)fn; }
int16_t xbox_InputTitleStickX(DWORD port) { (void)port; return 0; }

static char s_log[16384];

/* Load the three texts (NULL: no file), start, and keep stderr's lines. */
static void start_with(const char *title, const char *user, const char *defaults)
{
    const char *t[3] = { title, user, defaults };
    static const char *const names[3] = { "title.toml", "config.toml", "config.default.toml" };
    FILE *f;
    size_t n;
    char err[256];

    for (int i = 0; i < 3; i++) {
        if (s_files[i])
            recomp_cfg_free(s_files[i]);
        s_files[i] = t[i] ? recomp_cfg_load_string(t[i], names[i], err, sizeof err) : NULL;
        if (t[i] && !s_files[i])
            printf("FAIL parse %s: %s\n", names[i], err), exit(1);
    }
    fflush(stderr);
    if (!freopen("enhance_joy_stderr.txt", "w", stderr))
        exit(1);
    enhance_joy_start();
    fflush(stderr);
    f = fopen("enhance_joy_stderr.txt", "r");
    n = f ? fread(s_log, 1, sizeof s_log - 1, f) : 0;
    s_log[n] = 0;
    if (f)
        fclose(f);
}

static int logged(const char *what)
{
    return strstr(s_log, what) != NULL;
}

static const struct xbox_joy_dev_cfg *dev(const char *key)
{
    return xbox_JoyConfigFindConst(xbox_JoyConfig(), key);
}

/* ── Save's pending keys ─────────────────────────────────────────────── */

static char s_pk[256][128], s_pv[256][128];
static int s_pnull[256], s_pn;

static void emit(const char *key, const char *value, void *ud)
{
    (void)ud;
    if (s_pn >= 256)
        return;
    snprintf(s_pk[s_pn], sizeof s_pk[0], "%s", key);
    snprintf(s_pv[s_pn], sizeof s_pv[0], "%s", value ? value : "");
    s_pnull[s_pn++] = !value;
}

/* The pending value of key: its TOML, "(delete)", or NULL when absent. */
static const char *pending(const char *key)
{
    for (int i = 0; i < s_pn; i++)
        if (!strcmp(s_pk[i], key))
            return s_pnull[i] ? "(delete)" : s_pv[i];
    return NULL;
}

static const char *pv(const char *key)
{
    const char *v = pending(key);
    return v ? v : "";
}

static void collect(void)
{
    s_pn = 0;
    enhance_joy_pending(emit, NULL);
}

static const char k_defaults[] =
    "[input.joy.046d_c24f]\n"
    "axis0 = \"left_x\"\n"
    "axis0_range = 0.5\n"
    "axis2 = \"right_trigger\"\n"
    "axis2_mode = \"pedal\"\n"
    "axis2_invert = true\n"
    "button0 = \"a\"\n"
    "player = 1\n";

static void test_layers(void)
{
    const struct xbox_joy_dev_cfg *d;

    start_with(
        "[input.joy.046d_c24f]\n"
        "player = 2\n"
        "axis1 = \"left_y-\"\n"
        "axis1_mode = \"lower\"\n",
        "[input.joy.046d_c24f]\n"
        "axis0 = \"none\"\n"
        "axis2_range = 0.8\n"
        "button0 = \"b\"\n"
        "hat0_up = \"dpad_up\"\n",
        k_defaults);
    d = dev("046d_c24f");
    CHECK(d != NULL, "the table is published");
    if (!d)
        return;
    CHECK(d->player == 2, "the title file's player wins: %d", d->player);
    CHECK(d->src[0].target == XBOX_JOY_T_NONE, "none in the user file unbinds the defaults'");
    CHECK(d->src[2].target == XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER
          && d->src[2].mode == XBOX_JOY_MODE_PEDAL && d->src[2].invert
          && NEAR(d->src[2].range, 1.0f), "axis2 whole from the defaults (range 1, not 0.8)");
    CHECK(logged("axis2_range without input.joy.046d_c24f.axis2 in the same file"),
          "a setting without its source is a line:\n%s", s_log);
    CHECK(d->src[XBOX_JOY_SRC_BUTTON(0)].target == XBOX_JOY_T_CONTROL + INPUT_B, "button0 is B");
    CHECK(d->src[XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_UP)].target ==
          XBOX_JOY_T_CONTROL + INPUT_DPAD_UP, "hat0_up");
    CHECK(d->src[1].target == XBOX_JOY_T_LEFT_Y_NEG && d->src[1].mode == XBOX_JOY_MODE_LOWER
          && NEAR(d->src[1].dead_zone, 0.02f), "axis1 from the title file, the pedal dead zone");
    CHECK(s_hook != NULL, "bound: the hook is in");
    CHECK(logged("[INPUT] joysticks: on: 046d_c24f player 2 4 bound"), "the line:\n%s", s_log);
    CHECK(enhance_joy_default_dev("046d_c24f")
          && NEAR(enhance_joy_default_dev("046d_c24f")->src[0].range, 0.5f),
          "the defaults file alone");
    CHECK(!enhance_joy_dirty(NULL), "nothing edited yet");
}

static void test_errors(void)
{
    const struct xbox_joy_dev_cfg *d;

    start_with(NULL,
        "[input.joy.046D_C24F]\n"
        "axis0 = \"left_x\"\n"
        "axis0_dead_zone = 0.9\n"
        "axis0_range = 0.2\n"
        "axis0_min = 0.25\n"
        "axis1 = \"steer\"\n"
        "axis3 = \"left_x\"\n"
        "axis3_mode = \"half\"\n"
        "button1 = \"start\"\n"
        "button1_invert = true\n"
        "player = 5\n"
        "as = \"wheel\"\n"
        "colour = \"red\"\n"
        "[input.joy.wheel]\n"
        "axis0 = \"left_x\"\n"
        "[input.joy.guid_00112233445566778899aabbccddeeff]\n"
        "as = \"joystick\"\n"
        "button2 = \"x\"\n",
        NULL);
    d = dev("046d_c24f");
    CHECK(d != NULL, "an upper-case key is the same device");
    if (!d)
        return;
    CHECK(NEAR(d->src[0].dead_zone, 0.5f) && logged("axis0_dead_zone=0.9 held to 0.5"),
          "dead zone clamp:\n%s", s_log);
    CHECK(NEAR(d->src[0].range, 0.55f) && logged("axis0_range=0.2 held to 0.55"),
          "range held over the dead zone");
    CHECK(NEAR(d->src[0].min, 0.25f), "minimum kept");
    CHECK(d->src[1].target == XBOX_JOY_T_NONE && logged("axis1 should name a Duke control"),
          "a bad target");
    CHECK(d->src[3].target == XBOX_JOY_T_LEFT_X && d->src[3].mode == XBOX_JOY_MODE_FULL
          && logged("axis3_mode should be"), "a bad mode keeps the binding, full");
    CHECK(d->src[XBOX_JOY_SRC_BUTTON(1)].target == XBOX_JOY_T_CONTROL + INPUT_START
          && logged("only an axis has invert"), "a setting on a button");
    CHECK(d->player == 1 && logged("player should be 1 to 4"), "a bad player");
    CHECK(!d->as_joystick && logged("as should be"), "a bad as");
    CHECK(logged("unknown key 'colour'"), "an unknown key");
    CHECK(logged("'wheel' is not a device key"), "a bad device key");
    d = dev("guid_00112233445566778899aabbccddeeff");
    CHECK(d && d->as_joystick && d->src[XBOX_JOY_SRC_BUTTON(2)].target == XBOX_JOY_T_CONTROL + INPUT_X,
          "a guid key with as = joystick");
    CHECK(xbox_JoyAsJoystick("guid_00112233445566778899aabbccddeeff"), "published as joystick");

    /* input.joysticks = false: the tables stay, nothing is wanted and the
     * hook is out. */
    start_with(NULL, "[input]\njoysticks = false\n", k_defaults);
    CHECK(!xbox_JoyEnabled() && !xbox_JoyWanted("046d_c24f") && s_hook == NULL,
          "the kill switch");
    CHECK(logged("[INPUT] joysticks: off (input.joysticks)"), "said:\n%s", s_log);

    /* No tables: no line, no hook. */
    start_with(NULL, NULL, NULL);
    CHECK(s_log[0] == 0 && s_hook == NULL, "a stock start says nothing: %s", s_log);
}

static void test_menu(void)
{
    struct xbox_joy_bind b;
    const struct xbox_joy_dev_cfg *d;

    start_with(NULL, "[input.joy.046d_c24f]\nbutton0 = \"b\"\n", k_defaults);
    /* Steering's range, then a new pedal bound by capture. */
    d = xbox_JoyConfigFindConst(enhance_joy_config(), "046d_c24f");
    b = d->src[0];
    b.range = 0.3f;
    CHECK(enhance_joy_set_bind("046d_c24f", 0, &b), "set");
    xbox_JoyBindDefaults(&b, XBOX_JOY_MODE_PEDAL);
    b.target = XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER;
    b.invert = 1;
    enhance_joy_set_bind("046d_c24f", 3, &b);
    enhance_joy_set_name("046d_c24f", "G29 \"Driving Force\"");
    CHECK(enhance_joy_dirty("046d_c24f") == 1, "dirty");
    CHECK(NEAR(dev("046d_c24f")->src[0].range, 0.3f), "published at once");
    collect();
    CHECK(pending("input.joy.046d_c24f.axis0") && !strcmp(pending("input.joy.046d_c24f.axis0"),
          "\"left_x\""), "a changed source is written whole: %s",
          pending("input.joy.046d_c24f.axis0"));
    CHECK(pending("input.joy.046d_c24f.axis0_range")
          && !strcmp(pending("input.joy.046d_c24f.axis0_range"), "0.3"), "its range: %s",
          pending("input.joy.046d_c24f.axis0_range"));
    CHECK(!strcmp(pv("input.joy.046d_c24f.axis3"), "\"left_trigger\"")
          && !strcmp(pv("input.joy.046d_c24f.axis3_mode"), "\"pedal\"")
          && !strcmp(pv("input.joy.046d_c24f.axis3_invert"), "true"),
          "the new pedal");
    CHECK(pending("input.joy.046d_c24f.axis3_dead_zone") == NULL, "a default dead zone is not"
          " written");
    CHECK(pending("input.joy.046d_c24f.axis2") == NULL, "an unchanged source is not written");
    CHECK(!strcmp(pv("input.joy.046d_c24f.button0"), "\"b\""),
          "a user binding off the defaults stays written");
    CHECK(!strcmp(pv("input.joy.046d_c24f.name"), "\"G29 \\\"Driving Force\\\"\""),
          "the name: %s", pending("input.joy.046d_c24f.name"));
    enhance_joy_saved();
    CHECK(!enhance_joy_dirty(NULL), "saved: clean");

    /* Clearing the left stick X row unbinds the source on it. */
    CHECK(enhance_joy_clear_target("046d_c24f", XBOX_JOY_T_LEFT_X) == 1, "cleared one");
    collect();
    CHECK(!strcmp(pv("input.joy.046d_c24f.axis0"), "\"none\""),
          "a defaults binding removed is written as none");

    /* Reset: back to the defaults file; the user file's keys go. */
    enhance_joy_reset_device("046d_c24f");
    collect();
    CHECK(!strcmp(pv("input.joy.046d_c24f.button0"), "(delete)"),
          "reset deletes the user's button0");
    CHECK(pending("input.joy.046d_c24f.axis0") == NULL, "nothing to delete for axis0 (not in the"
          " user file)");
    CHECK(dev("046d_c24f")->src[XBOX_JOY_SRC_BUTTON(0)].target == XBOX_JOY_T_CONTROL + INPUT_A,
          "the defaults' A again");

    /* A device the files never named: added by the menu, player 2. */
    CHECK(enhance_joy_set_player("1234_0001", 2), "a new table");
    collect();
    CHECK(!strcmp(pv("input.joy.1234_0001.player"), "2"), "its player");
    CHECK(!enhance_joy_set_player("1234_0001", 5) && !enhance_joy_set_player("nope", 1),
          "bad player or key");
}

/* ── the Wheel page's keys (wheel-page-ffb D3) ──────────────────────── */

static void test_wheel_keys(void)
{
    const struct xbox_joy_dev_cfg *d;
    struct xbox_ffb_cfg f;

    start_with(
        "[input.joy.046d_c29a]\n"
        "ffb_strength = 50\n",
        "[input]\n"
        "ffb = false\n"
        "steer_lock = 360\n"
        "[input.joy.046d_c29a]\n"
        "axis0 = \"left_x\"\n"
        "axis0_centre = 1200\n"
        "wheel_degrees = 540\n"
        "steer_mode = \"pad\"\n"
        "ffb_strength = 90\n"
        "ffb_centring = 120\n"
        "ffb_spring = 10\n"
        "ffb_damper = -5\n"
        "ffb_rumble = 40\n"
        "ffb_invert = true\n"
        "ffb = 1\n"
        "[input.joy.046d_c294]\n"
        "wheel_degrees = 50\n"
        "steer_mode = \"wheel\"\n"
        "axis0 = \"left_x\"\n"
        "axis0_centre = 99999\n"
        "button0 = \"a\"\n"
        "button0_centre = 3\n",
        "[input.joy.046d_c29a]\n"
        "ffb_rumble = 20\n"
        "ffb_damper = 70\n");
    d = dev("046d_c29a");
    CHECK(d != NULL, "published");
    if (!d)
        return;
    CHECK(d->wheel_degrees == 540 && d->steer_mode == XBOX_JOY_STEER_PAD, "degrees and mode");
    CHECK(d->src[0].centre == 1200, "axis0_centre");
    CHECK(d->ffb.strength == 50, "the title file's strength wins: %d", d->ffb.strength);
    CHECK(d->ffb.centring == 100 && logged("ffb_centring=120 held to 100"), "clamped:\n%s", s_log);
    CHECK(d->ffb.damper == 0 && logged("ffb_damper=-5 held to 0"), "clamped low");
    CHECK(d->ffb.spring == 10 && d->ffb.rumble == 40 && d->ffb.invert, "the user's");
    CHECK(d->ffb.on && logged("ffb should be true or false"), "a bad bool keeps the default");
    CHECK(!xbox_JoyConfig()->ffb, "input.ffb = false");
    CHECK(xbox_JoyConfig()->steer_lock == 360, "input.steer_lock");
    /* Unset range: the published copy takes the game's lock. */
    CHECK(NEAR(d->src[0].range, 360.0f / 540.0f), "steer_lock / degrees: %f",
          (double)d->src[0].range);
    CHECK(!enhance_joy_config()->dev[0].src[0].range_set
          && NEAR(xbox_JoyLockDeg(enhance_joy_config(), xbox_JoyConfigFindConst(
                      enhance_joy_config(), "046d_c29a")), 360.0f),
          "the menu's config keeps it unset and reads the same lock");
    d = dev("046d_c294");
    CHECK(d && d->wheel_degrees == 90 && logged("wheel_degrees=50 held to 90"),
          "degrees clamp");
    CHECK(d && d->steer_mode == XBOX_JOY_STEER_AUTO && logged("steer_mode should be"),
          "a bad steer_mode");
    CHECK(d && d->src[0].centre == 32767 && logged("axis0_centre=99999 held to 32767"),
          "centre clamp");
    CHECK(logged("button0_centre: only an axis has centre"), "a centre on a button");

    /* The menu's edits and Save. */
    CHECK(!enhance_joy_dirty(NULL), "clean");
    CHECK(enhance_joy_set_wheel("046d_c29a", 900, XBOX_JOY_STEER_DIRECT), "set wheel");
    f = dev("046d_c29a")->ffb;
    f.strength = 150;
    f.rumble = 20;
    CHECK(enhance_joy_set_ffb("046d_c29a", &f), "set ffb");
    CHECK(dev("046d_c29a")->ffb.strength == 100, "held to 100");
    enhance_joy_set_ffb_scope(1);
    CHECK(enhance_joy_dirty("046d_c29a") && enhance_joy_dirty(NULL) == 2, "dirty: %d",
          enhance_joy_dirty(NULL));
    collect();
    CHECK(!strcmp(pv("input.joy.046d_c29a.wheel_degrees"), "900")
          && !strcmp(pv("input.joy.046d_c29a.steer_mode"), "\"direct\"")
          && !strcmp(pv("input.joy.046d_c29a.ffb_strength"), "100"),
          "written: %s %s %s", pv("input.joy.046d_c29a.wheel_degrees"),
          pv("input.joy.046d_c29a.steer_mode"), pv("input.joy.046d_c29a.ffb_strength"));
    CHECK(!strcmp(pv("input.joy.046d_c29a.ffb_rumble"), "(delete)"),
          "back at the defaults file's value: the user's line goes: %s",
          pv("input.joy.046d_c29a.ffb_rumble"));
    CHECK(!strcmp(pv("input.joy.046d_c29a.ffb_invert"), "true")
          && !strcmp(pv("input.joy.046d_c29a.axis0_centre"), "1200"),
          "the rest as they are");
    CHECK(!strcmp(pv("overlay.ffb_scope"), "true"), "the scope");
    enhance_joy_saved();
    CHECK(!enhance_joy_dirty(NULL), "saved");
    /* A steering range the player sets is theirs, even at 1. */
    {
        struct xbox_joy_bind b = enhance_joy_config()->dev[0].src[0];
        b.range = 1.0f;
        b.range_set = 1;                /* the Wheel page's Steering lock row */
        enhance_joy_set_bind("046d_c29a", 0, &b);
        CHECK(NEAR(dev("046d_c29a")->src[0].range, 1.0f), "the set range is in force");
        collect();
        CHECK(!strcmp(pv("input.joy.046d_c29a.axis0_range"), "1.0"), "written at 1: %s",
              pv("input.joy.046d_c29a.axis0_range"));
    }
    enhance_joy_revert();
    CHECK(!enhance_joy_dirty(NULL) && NEAR(dev("046d_c29a")->src[0].range, 360.0f / 900.0f),
          "reverted");
}

int main(void)
{
    test_layers();
    test_errors();
    test_menu();
    test_wheel_keys();
    for (int i = 0; i < 3; i++)
        if (s_files[i])
            recomp_cfg_free(s_files[i]);
    fflush(stderr);
    printf("enhance_joy: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
