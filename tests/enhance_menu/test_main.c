/*
 * enhance_menu test: the in-game menu (src/enhance/enhance_menu.c) as a
 * title runs it, through xbox_enhance_init and xbox_InputGetState against a
 * fake input backend with its own clock, drawn by the real overlay:
 *
 *   start     menu.enabled off logs off and arms nothing; on logs the
 *             menu.open bindings
 *   navigate  F10 opens, the pages wrap, the selection skips info rows,
 *             the title reads a neutral pad with a frozen packet number,
 *             Esc closes and the held key stays the host's to its release
 *   mods      a toggle through on_enable runs at the next xbox_mod_frame;
 *             a mod without on_enable is "applies at restart"; a mod's
 *             item on its sub-list; a switch's help on the Mods list and
 *             its Enabled row (test_mods_toggle_help)
 *   capture   a key, a held pad chord, a refusal (a key the guest uses),
 *             Esc cancels, menu.open cannot be cleared
 *   save      config.toml gets only the changed keys: the binding as an
 *             array, an item, a value back at its default removed
 *   mouse     the Controls page's Mouse group and the capture choice
 *   snapshot  the pack's miss ring copied at the flip only while shown
 *   shaders   the Shaders page: the picker, the active preset's parameters
 *             live, Save as differences, the next start, Reset to preset
 *   profiles  the profile picker (broken and newer skipped), the chain
 *             rows, a stage's sub-list, Add, Move, Remove with its confirm,
 *             the fork of a bundled preset, Rename on keyboard and pad,
 *             Save as new, Duplicate, Delete, Save writing the files and
 *             present.profile, the list read when the page opens, Reset to
 *             defaults leaving the files
 *   shaders_hidden  no chain presenter, or no library: the page is left out
 *             of the tab strip and the paging, and why is said once
 *   pages     each page's draw list at 1920x1080 against a pinned sum
 *   files     the Files page (D6): Export settings with its unsaved values
 *             marked, a refused name, the replace confirm; Import's preview,
 *             Apply as unsaved changes undone by Exit without saving, a
 *             key with no setting kept through Save, menu.enabled = false
 *             written but not applied, the refusals, a shader profile under
 *             a free name; an unreadable folder, Open exports folder and
 *             Game Mode, RECOMP_CONFIG=none
 *
 * Runs in its working directory, where it writes config/config.toml. A
 * checksum of 0 below means "not pinned yet": the run prints the value.
 */
#include "../../src/apu/apu_gain.h"
#include "enhance.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_files.h"
#include "enhance_input.h"
#include "enhance_menu.h"
#include "enhance_touch.h"
#include "touch.h"
#include "touch_edit.h"
#include "enhance_menu_input.h"
#include "enhance_menu_layout.h"
#include "enhance_osk.h"
#include "enhance_padrec.h"
#include "enhance_prelaunch.h"
#include "pb_backend.h"
#include "enhance_text.h"
#include "file_browser.h"
#include "host_open.h"
#include "host_pad.h"
#include "input_backend.h"
#include "joy.h"
#include "ffb.h"
#include "enhance_joy.h"
#include "input_names.h"
#include "keyboard.h"
#include "mod.h"
#include "mouse.h"
#include "nv2a_backend_common.h"
#include "nv2a_overlay.h"
#include "nv2a_overlay_int.h"
#include "nv2a_pb_state.h"
#include "nv2a_present_chain.h"
#include "nv2a_tex_pack.h"
#include "pad_map.h"
#include "pad_session.h"
#include "pointer.h"
#include "recomp_env.h"
#include "recomp_exe_dir.h"
#include "saves_sign.h"
#include "saves_zip.h"
#include "shader_param_kinds.h"
#include "shader_profile_edit.h"
#include "text_input.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <sys/utime.h>
#define MKDIR(p) _mkdir(p)
#define rmdir _rmdir
#define getcwd _getcwd
#define chdir _chdir
#define DUP _dup
#define DUP2 _dup2
#define CLOSE _close
#define OPEN_TRUNC(p) _open(p, _O_WRONLY | _O_CREAT | _O_TRUNC, 0644)
#else
#include <unistd.h>
#include <utime.h>
#define MKDIR(p) mkdir(p, 0755)
#define DUP dup
#define DUP2 dup2
#define CLOSE close
#define OPEN_TRUNC(p) open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)
#endif

static int s_fail, s_checks;
static int s_pin;   /* --pin: print the page sums instead of checking them */
/* MENU_REF_OUT=<dir>: test_shots writes the menu, rasterised by the CPU
 * reference over a stand-in frame, as PPM to look at before pinning. */
static const char *s_ref_out;

#define CHECK(c) do { s_checks++; if (!(c)) { s_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- stubs for what the runtime would link ---------------------------- */
/* The display probe needs a window system: the Deck shots set
 * the display it would have found. */
static const struct nv2a_ovl_display *s_display;
void enhance_display_start(void)
{
    if (s_display)
        nv2a_overlay_set_display(s_display);
}
/* The outside-Steam warning reads the host environment. */
void enhance_display_steam_hint(void);
void enhance_display_steam_hint(void) {}

static int s_pacing = 1;
int xbox_PacingMode(void);
int xbox_PacingMode(void) { return s_pacing; }
void xbox_PacingSetMode(int mode);
void xbox_PacingSetMode(int mode) { s_pacing = mode; }
/* kernel_ramfs.c's switch, which this test does not link. */
void xbox_RamCacheEnable(int on);
void xbox_RamCacheEnable(int on) { (void)on; }
/* kernel_language.c, which this test does not link: the menu lists the
 * game's languages (s_langs), empty unless a test sets one. */
static const char *const k_no_langs[] = { NULL };
static const char *const *s_langs = k_no_langs;
static char s_lang_set[8];
uint32_t xbox_SetLanguage(const char *code);
uint32_t xbox_SetLanguage(const char *code)
{
    snprintf(s_lang_set, sizeof s_lang_set, "%s", code ? code : "");
    return 1;
}
const char *const *xbox_LanguagesShipped(void);
const char *const *xbox_LanguagesShipped(void) { return s_langs; }
uint32_t xbox_LanguageFromCode(const char *code);
uint32_t xbox_LanguageFromCode(const char *code) { return !strcmp(code, "fr") ? 4 : 1; }
const char *xbox_LanguageName(uint32_t lang);
const char *xbox_LanguageName(uint32_t lang) { return lang == 4 ? "French" : "English"; }
/* kernel_path.c: the shader cache root a chain profile composes under
 * (shader_profile_req.c); NULL: none yet, as before the save root is up. */
static const char *s_cache_root;
int xbox_path_shader_cache(char *out, size_t n);
int xbox_path_shader_cache(char *out, size_t n)
{
    if (!s_cache_root)
        return 0;
    snprintf(out, n, "%s", s_cache_root);
    return 1;
}

ptrdiff_t xbox_GetMemoryOffset(void);
ptrdiff_t xbox_GetMemoryOffset(void) { return 0; }

/* kernel_path.c and kernel_xbox.c: the running title and its save roots,
 * for the Saves page. s_tid 0: no title yet, as before the XBE loads. */
static uint32_t s_tid;
static const char *s_save_root[2];
static int s_saves_busy;
uint32_t xbox_path_title_id(void);
uint32_t xbox_path_title_id(void) { return s_tid; }
const char *xbox_path_title_name(void);
const char *xbox_path_title_name(void) { return s_tid ? "Test Title" : ""; }
int xbox_path_save_root(int tdata, char *out, size_t n);
int xbox_path_save_root(int tdata, char *out, size_t n)
{
    if (!s_tid || !s_save_root[tdata ? 1 : 0])
        return 0;
    snprintf(out, n, "%s", s_save_root[tdata ? 1 : 0]);
    return 1;
}
int xbox_saves_busy(void);
int xbox_saves_busy(void) { return s_saves_busy; }
/* Each read moves it by s_saves_gen_step: 1 plays a game that saves
 * while the page copies. */
static unsigned s_saves_gen, s_saves_gen_step;
unsigned xbox_saves_gen(void);
unsigned xbox_saves_gen(void)
{
    unsigned g = s_saves_gen;
    s_saves_gen += s_saves_gen_step;
    return g;
}
const char *xbox_saves_keys_id(void);
const char *xbox_saves_keys_id(void) { return "zero"; }
/* mod.c's v6 guest calls run guest code (recomp_guest_call.c, tested in
 * mod_guest_call); this test has none to run. */
int recomp_guest_call(const char *who, uint32_t va, uint32_t eax, uint32_t ecx, uint32_t edx,
                      const uint32_t *stack, uint32_t n_stack, uint32_t *eax_out);
int recomp_guest_call(const char *who, uint32_t va, uint32_t eax, uint32_t ecx, uint32_t edx,
                      const uint32_t *stack, uint32_t n_stack, uint32_t *eax_out)
{
    (void)who; (void)va; (void)eax; (void)ecx; (void)edx; (void)stack; (void)n_stack;
    (void)eax_out;
    return 0;
}
uint32_t recomp_guest_alloc(uint32_t size, uint32_t align);
uint32_t recomp_guest_alloc(uint32_t size, uint32_t align)
{
    (void)size; (void)align;
    return 0;
}

static struct nv2a_pb_present s_present = { 0x00C00000u, 640, 480, 2560, 0 };
const struct nv2a_pb_present *nv2a_pb_present_state(void) { return &s_present; }

/* ---- the fake pad backend --------------------------------------------- */

#define VK_F1  0x70
#define VK_F2  0x71
#define VK_F5  0x74
#define VK_F7  0x76
#define VK_F10 0x79

static uint64_t s_now = 1000;
static XBOX_INPUT_STATE f_pad[4];
static int f_conn[4] = { 1, 0, 0, 0 };
static uint32_t f_extra[4];

static uint64_t f_clock(void) { return __atomic_load_n(&s_now, __ATOMIC_ACQUIRE); }
static void advance(uint64_t ms) { __atomic_add_fetch(&s_now, ms, __ATOMIC_ACQ_REL); }

static DWORD f_get(DWORD p, XBOX_INPUT_STATE *s)
{
    if (p >= 4 || !f_conn[p])
        return ERROR_DEVICE_NOT_CONNECTED;
    *s = f_pad[p];
    return ERROR_SUCCESS;
}
static DWORD f_set(DWORD p, const XBOX_VIBRATION *v) { (void)p; (void)v; return ERROR_SUCCESS; }
static DWORD f_get_raw(DWORD p, InputRaw *raw, DWORD *packet, int extras)
{
    XBOX_INPUT_STATE s;
    DWORD rc = f_get(p, &s);
    if (rc == ERROR_SUCCESS) {
        xbox_PadRawFromGamepad(&s.Gamepad, extras ? f_extra[p] : 0, raw);
        *packet = s.dwPacketNumber;
    }
    return rc;
}
static DWORD f_read_raw(DWORD p, InputRaw *raw)
{
    if (p >= 4 || !f_conn[p])
        return ERROR_DEVICE_NOT_CONNECTED;
    xbox_PadRawFromGamepad(&f_pad[p].Gamepad, f_extra[p], raw);
    return ERROR_SUCCESS;
}

/* One fake wheel (input-wheel D7), listed only while f_njoy is set, so
 * every other case's Controls page has no wheels group. */
static int f_njoy;
static struct xbox_joy_raw f_jraw;
static int f_joy_list(struct xbox_joy_info *out, int max)
{
    if (!f_njoy || max < 1)
        return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->key, sizeof out->key, "046d_c24f");
    snprintf(out->name, sizeof out->name, "Test wheel");
    out->type = XBOX_JOY_TYPE_WHEEL;
    out->naxes = 6;
    out->nbuttons = 16;
    out->nhats = 1;
    out->open = 1;
    return 1;
}
static DWORD f_joy_read(int dev, struct xbox_joy_raw *raw)
{
    if (!f_njoy || dev != 0)
        return ERROR_DEVICE_NOT_CONNECTED;
    *raw = f_jraw;
    return ERROR_SUCCESS;
}

static const xbox_input_backend k_fake = {
    NULL, f_get_raw, f_set, xbox_InputKbmPoll, f_clock, f_read_raw, NULL, NULL,
    f_joy_list, f_joy_read, f_joy_read };
const xbox_input_backend xbox_input_host_backend = {
    NULL, f_get_raw, f_set, NULL, f_clock, NULL, NULL, NULL, NULL, NULL, NULL };

static void pad_clear(void)
{
    memset(f_pad, 0, sizeof f_pad);
    memset(f_extra, 0, sizeof f_extra);
    f_conn[0] = 1;
}
static void hold_btn(WORD w, int on)
{
    if (on)
        f_pad[0].Gamepad.wButtons |= w;
    else
        f_pad[0].Gamepad.wButtons &= (WORD)~w;
}
static void hold_a(int on) { f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_A] = on ? 255 : 0; }

static XBOX_INPUT_STATE poll0(void)
{
    XBOX_INPUT_STATE st;
    memset(&st, 0, sizeof st);
    xbox_InputGetState(0, &st);
    return st;
}

/* The flip's part: the live options requested apply there. */
static void flip(void)
{
    nv2a_host_opts_apply();
    nv2a_tex_pack_snapshot();
}

/* A key press and release, each seen by a poll a little apart, a flip
 * after each. */
static void tap(int vk)
{
    xbox_InputKeyEvent(vk, 1);
    advance(16);
    poll0();
    flip();
    xbox_InputKeyEvent(vk, 0);
    advance(16);
    poll0();
    flip();
}

/* Shift+Esc is Cancel (D7): the leave from any region, asking first when
 * unsaved. Esc alone is B, which goes to the rail and back, never out. */
static void esc_leave(void)
{
    xbox_InputKeyEvent(0x10, 1);
    tap(0x1B);
    xbox_InputKeyEvent(0x10, 0);
}

/* The Files page's Reset asks in the modal dialog (D7), Go Back focused:
 * past its swallow, Left to Reset and Enter. */
static void reset_yes(void)
{
    CHECK(enhance_menu_dialog() == 1 && strstr(enhance_menu_dialog_text(), "stock") != NULL);
    advance(160);
    tap(0x25);
    CHECK(enhance_menu_dialog() == 0);
    tap(0x0D);
    CHECK(enhance_menu_dialog() < 0);
}

/* ---- stderr capture ---------------------------------------------------- */

static int s_saved_fd = -1;
static char s_cap[32768];

static void capture_begin(void)
{
    int fd;
    fflush(stderr);
    s_saved_fd = DUP(2);
    fd = OPEN_TRUNC("menu_stderr.txt");
    if (s_saved_fd < 0 || fd < 0) { fprintf(stderr, "cannot capture stderr\n"); exit(2); }
    DUP2(fd, 2);
    CLOSE(fd);
}

static const char *capture_end(void)
{
    FILE *f;
    size_t n = 0;
    fflush(stderr);
    DUP2(s_saved_fd, 2);
    CLOSE(s_saved_fd);
    s_cap[0] = 0;
    f = fopen("menu_stderr.txt", "rb");
    if (f) {
        n = fread(s_cap, 1, sizeof s_cap - 1, f);
        fclose(f);
    }
    s_cap[n] = 0;
    {
        char *r = s_cap, *w = s_cap;
        for (; *r; r++)
            if (*r != '\r')
                *w++ = *r;
        *w = 0;
    }
    return s_cap;
}

/* ---- setup -------------------------------------------------------------- */

static void set_env(const char *k, const char *v)
{
#ifdef _WIN32
    char buf[512];
    snprintf(buf, sizeof buf, "%s=%s", k, v ? v : "");
    _putenv(buf);
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
    recomp_env_reload();
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(2);
    }
    fputs(text, f);
    fclose(f);
}

static char s_file[8192];

static const char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    size_t n = 0;
    s_file[0] = 0;
    if (!f)
        return s_file;
    n = fread(s_file, 1, sizeof s_file - 1, f);
    fclose(f);
    s_file[n] = 0;
    return s_file;
}

static const char *start_with(const char *toml, const struct xbox_mod *const *mods)
{
    const char *out;
    xbox_mod_shutdown();
    enhance_menu_reset_for_test();
    nv2a_present_chain_params_reset_for_test();
    nv2a_overlay_reset_for_test();
    xbox_InputSetBackend(&k_fake);
    xbox_InputKeysClear();
    xbox_InputPointerReset();
    pad_clear();
    if (toml)
        write_file("config/config.toml", toml);
    else
        remove("config/config.toml");
    xbox_mod_register_table(mods);
    capture_begin();
    xbox_enhance_init(".", NULL);
    out = capture_end();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
    poll0();
    return out;
}

#define ARMED "[menu]\nenabled = true\n"

/* The row with this label on the page shown: its value, or NULL. */
static char s_val[128];
static const char *row_value(const char *label)
{
    char l[96];
    int n = enhance_menu_rows();
    for (int i = 0; i < n; i++) {
        enhance_menu_row(i, l, sizeof l, s_val, sizeof s_val, NULL);
        if (!strcmp(l, label))
            return s_val;
    }
    return NULL;
}

static const char *selected_label(void)
{
    static char l[96];
    enhance_menu_row(enhance_menu_selected(), l, sizeof l, NULL, 0, NULL);
    return l;
}

/* A path row's value is `want`, or its end past the row's width. */
static int shown_path(const char *v, const char *want)
{
    size_t len = strlen(want);
    if (len < 96)
        return !strcmp(v, want);
    return !strncmp(v, "...", 3) && !strcmp(v + 3, want + len - 92);
}

/* `p` is <cwd>/<tail>, the working folder made absolute. */
static int is_cwd_path(const char *p, const char *tail)
{
    char cwd[1024], want[1200];
    if (!getcwd(cwd, sizeof cwd))
        return 0;
    snprintf(want, sizeof want, "%s/%s", cwd, tail);
    return shown_path(p, want);
}

static void open_menu(void)
{
    tap(VK_F10);
}

/* ---- a mod with on_enable, an action and an item; one without --------- */

static int s_enable_calls = -1, s_enable_last = -1, s_enable_thread_frame;
static int s_in_frame;
static void tm_enable(int on, void *u)
{
    (void)u;
    s_enable_calls++;
    s_enable_last = on;
    s_enable_thread_frame = s_in_frame;
}
static void tm_frame(void *u) { (void)u; }
static const char *const k_levels[] = { "low", "high", NULL };
static const struct enhance_item k_tm_level = {
    .key = "testmod.level", .label = "Level", .kind = ENHANCE_ITEM_CHOICE,
    .choices = k_levels, .def = "low" };
static int tm_init(const struct xbox_mod_api *api)
{
    static const char *const defs[] = { "F6", NULL };
    s_enable_calls = 0;
    api->on_frame(tm_frame, NULL);
    api->action_register("testmod.poke", "Poke", defs);
    api->menu_add(&k_tm_level);
    return api->on_enable(tm_enable, NULL) ? 0 : -1;
}
static const struct xbox_mod k_tm = { "testmod", tm_init, NULL, NULL };

static int pm_init(const struct xbox_mod_api *api) { (void)api; return 0; }
static const struct xbox_mod k_pm = { "plainmod", pm_init, NULL, NULL };

static const struct xbox_mod *const k_mods[] = { &k_tm, &k_pm, NULL };

/* ---- 1. start ------------------------------------------------------------- */

static void test_start(void)
{
    const char *out = start_with(NULL, NULL);
    CHECK(strstr(out, "[ENHANCE] menu.enabled=off\n") != NULL);
    open_menu();
    CHECK(!enhance_menu_is_open());

    out = start_with(ARMED, NULL);
    CHECK(strstr(out, "[ENHANCE] menu.enabled=on (F10, guide+a, paddle1, back+left_thumb@400)\n") != NULL);
    set_env("RECOMP_MENU", "0");
    out = start_with(ARMED, NULL);
    CHECK(strstr(out, "[ENHANCE] menu.enabled=off\n") != NULL);
    set_env("RECOMP_MENU", NULL);
}

/* ---- 2. navigation and the neutral pad ---------------------------------- */

static void test_navigate(void)
{
    XBOX_INPUT_STATE st, st2;
    start_with(ARMED, k_mods);
    f_pad[0].dwPacketNumber = 41;
    st = poll0();
    /* No fixed top: the Render scale slider ends at the frame's
     * fit to the GPU's texture limit (19 or more under the default). A
     * limit that fits 4 here, read at the open, keeps the taps below and
     * the options generation the Debug page's sum pins. */
    CHECK(nv2a_host_scale_max() >= 19);
    nv2a_host_set_max_dim(4 * nv2a_host_window_w(640, 480, 1));
    CHECK(nv2a_host_scale_max() == 4);
    open_menu();
    CHECK(enhance_menu_is_open());
    CHECK(enhance_menu_page() == 0);
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Render"));
    CHECK(enhance_menu_page_count() == 15);   /* Start: the launch page's; Wheel; Netplay */

    /* The title: no buttons, one packet number while the pad changes. A
     * trigger: the menu reads none, so the press does nothing there. */
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] = 255;
    f_pad[0].dwPacketNumber = 50;
    advance(16);
    st = poll0();
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] == 0);
    f_pad[0].dwPacketNumber = 51;
    advance(16);
    st2 = poll0();
    CHECK(st2.dwPacketNumber == st.dwPacketNumber);
    CHECK(st.dwPacketNumber != 41 && st.dwPacketNumber != 42 && st.dwPacketNumber != 50);
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] = 0;
    advance(16);
    poll0();

    /* Q from Render wraps to Save, E back. */
    tap('Q');
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Files"));
    tap('E');
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Render"));
    CHECK(!strcmp(selected_label(), "Render scale"));
    xbox_InputKeyEvent(0x28, 1);    /* Down */
    advance(16);
    poll0();
    CHECK(!strcmp(selected_label(), "2D on guest grid"));
    /* Held: the first repeat after 150 ms, then every 60. */
    advance(100);
    poll0();
    CHECK(!strcmp(selected_label(), "2D on guest grid"));
    advance(60);
    poll0();
    CHECK(!strcmp(selected_label(), "Anisotropic filtering"));
    advance(60);
    poll0();
    CHECK(!strcmp(selected_label(), "Scaling filter"));
    advance(60);
    poll0();
    CHECK(!strcmp(selected_label(), "Fullscreen"));
    xbox_InputKeyEvent(0x28, 0);
    advance(16);
    poll0();
    /* Q11: no wrap. Up from the first row goes to the rail (D7), Esc
     * back; Down past the last goes to the footer, on Cancel with nothing
     * to save, and Up comes back. */
    CHECK(enhance_menu_select_row("Render scale"));
    tap(0x26);
    CHECK(!strcmp(selected_label(), "Render scale"));
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    tap(0x1B);
    CHECK(enhance_menu_focus() == 0 && !strcmp(selected_label(), "Render scale"));
    CHECK(enhance_menu_select_row("AO radius"));
    tap(0x28);
    CHECK(enhance_menu_focus() == 2 && enhance_menu_footer_selected() == 0);
    CHECK(!strcmp(selected_label(), "AO radius"));
    tap(0x26);
    CHECK(enhance_menu_focus() == 0 && enhance_menu_footer_selected() == -1);
    CHECK(!strcmp(selected_label(), "AO radius"));

    /* Right on Render scale: 1 -> 2, at the flip; unsaved. */
    CHECK(enhance_menu_select_row("Render scale"));
    tap(0x27);
    CHECK(!strcmp(row_value("Render scale"), "2"));
    CHECK(enhance_menu_unsaved() == 1);
    tap(0x27);
    tap(0x27);
    tap(0x27);
    CHECK(!strcmp(row_value("Render scale"), "4"));     /* the GPU's top */
    tap(0x0D);                                          /* OK wraps */
    CHECK(!strcmp(row_value("Render scale"), "1"));
    CHECK(enhance_menu_unsaved() == 0);

    /* A choice wraps both ways. */
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x25);
    CHECK(!strcmp(row_value("Scaling filter"), "integer"));
    tap(0x27);
    CHECK(!strcmp(row_value("Scaling filter"), "nearest"));

    /* Esc is B (D6): the first goes to the rail, the one there back to
     * the rows, never out. Shift+Esc (Cancel) asks first: the A held
     * here stepped the filter, so the dialog comes up and N leaves
     * without saving. The title gets nothing while the keys are down, and
     * the pad button held through the close stays the host's to its
     * release. */
    hold_a(1);
    advance(16);
    poll0();
    tap(0x1B);
    CHECK(enhance_menu_is_open() && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    CHECK(enhance_menu_dialog() < 0);
    tap(0x1B);
    CHECK(enhance_menu_is_open() && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    CHECK(enhance_menu_dialog() < 0);
    xbox_InputKeyEvent(0x10, 1);
    xbox_InputKeyEvent(0x1B, 1);
    advance(16);
    st = poll0();
    CHECK(enhance_menu_is_open());
    CHECK(enhance_menu_dialog() == 2);
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0);
    xbox_InputKeyEvent(0x1B, 0);
    xbox_InputKeyEvent(0x10, 0);
    advance(160);
    poll0();
    xbox_InputKeyEvent('N', 1);
    advance(16);
    st = poll0();
    CHECK(!enhance_menu_is_open());
    CHECK(!strcmp(row_value("Scaling filter"), "nearest"));
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0);
    xbox_InputKeyEvent('N', 0);
    advance(16);
    st = poll0();
    advance(1100);
    st = poll0();
    CHECK(!enhance_menu_is_open());
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0);
    advance(16);
    st = poll0();
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0);
    hold_a(0);
    advance(16);
    poll0();
    hold_a(1);
    advance(16);
    st = poll0();
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255);
    hold_a(0);
    advance(16);
    poll0();

    /* F10 again opens, and F10 while open closes. */
    open_menu();
    CHECK(enhance_menu_is_open());
    open_menu();
    CHECK(!enhance_menu_is_open());
    nv2a_host_set_max_dim(0);                           /* the default again */
}

/* ---- 3. Mods ------------------------------------------------------------- */

static void test_mods(void)
{
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(row_value("testmod") && !strcmp(row_value("testmod"), "true"));
    CHECK(row_value("plainmod") && !strcmp(row_value("plainmod"), "true"));
    CHECK(xbox_mod_has_on_enable(0) && !xbox_mod_has_on_enable(1));

    /* Left toggles off: recorded now, on_enable at the next frame. */
    CHECK(enhance_menu_select_row("testmod"));
    tap(0x25);
    CHECK(!xbox_mod_enabled(0));
    CHECK(s_enable_calls == 0);
    s_in_frame = 1;
    xbox_mod_frame();
    s_in_frame = 0;
    CHECK(s_enable_calls == 1 && s_enable_last == 0 && s_enable_thread_frame);
    CHECK(!strcmp(row_value("testmod"), "false"));
    CHECK(enhance_menu_unsaved() == 1);

    /* Enter lists the mod's own items. */
    tap(0x0D);
    CHECK(row_value("Enabled") && !strcmp(row_value("Enabled"), "false"));
    CHECK(row_value("Level") && !strcmp(row_value("Level"), "low"));
    CHECK(enhance_menu_select_row("Enabled"));
    tap(0x0D);
    xbox_mod_frame();
    CHECK(s_enable_calls == 2 && s_enable_last == 1);
    CHECK(enhance_menu_select_row("Level"));
    tap(0x27);
    CHECK(!strcmp(row_value("Level"), "high"));
    /* Back leaves the sub-list, not the menu. */
    tap(0x08);
    CHECK(enhance_menu_is_open());
    CHECK(row_value("plainmod") != NULL);

    /* A mod without on_enable: the toggle is for the next start. */
    CHECK(enhance_menu_select_row("plainmod"));
    tap(0x27);
    CHECK(xbox_mod_state(1) == XBOX_MOD_RESTART);
    CHECK(strstr(enhance_menu_status(), "applies at restart") != NULL);
    open_menu();
}

/* A descriptor mod's toggle is its enable setting (mod-settings D4): Save
 * writes that key with the choice text, never mods."<id>", and turning it
 * on drops a stale mods."<id>" = false that would hold it off again. */
static const char *const k_dm_offon[] = { "off", "on", NULL };
static const struct xbox_mod_setting k_dm_set[] = {
    { "enabled", "dmod.enabled", NULL, NULL, "Descriptor mod", NULL, NULL,
      XBOX_SET_ENUM, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, k_dm_offon },
};
static const struct xbox_mod_desc k_dm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "Descriptor mod", NULL, NULL, NULL, k_dm_set, 1, NULL, 0
};
static void dm_enable(int on, void *u) { (void)u; (void)on; }
static int dm_init(const struct xbox_mod_api *api)
{
    return api->on_enable(dm_enable, NULL) ? 0 : -1;
}
static const struct xbox_mod k_dm = { "dmod", dm_init, NULL, &k_dm_desc };
static const struct xbox_mod *const k_dmods[] = { &k_dm, NULL };

static int pending_has(const char *key, const char *val)
{
    const char *keys[16], *vals[16];
    int n = enhance_menu_pending(keys, vals, 16);
    for (int i = 0; i < n; i++)
        if (!strcmp(keys[i], key))
            return val ? vals[i] && !strcmp(vals[i], val) : vals[i] == NULL;
    return 0;
}

static int pending_any(const char *key)
{
    const char *keys[16], *vals[16];
    int n = enhance_menu_pending(keys, vals, 16);
    for (int i = 0; i < n; i++)
        if (!strcmp(keys[i], key))
            return 1;
    return 0;
}

static void test_mods_desc_toggle(void)
{
    const char *f;
    start_with(ARMED, k_dmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(row_value("Descriptor mod") && !strcmp(row_value("Descriptor mod"), "false"));
    CHECK(enhance_menu_select_row("Descriptor mod"));
    tap(0x27);
    xbox_mod_frame();
    CHECK(xbox_mod_enabled(0));
    CHECK(pending_has("dmod.enabled", "\"on\""));
    CHECK(!pending_any("mods.dmod"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[dmod]\nenabled = \"on\"") != NULL);
    CHECK(strstr(f, "dmod = ") == NULL);
    open_menu();

    /* Back off is the stock: the key goes, not a mods.dmod = false. */
    start_with(ARMED "[dmod]\nenabled = \"on\"\n", k_dmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("Descriptor mod"), "true"));
    CHECK(enhance_menu_select_row("Descriptor mod"));
    tap(0x25);
    xbox_mod_frame();
    CHECK(pending_has("dmod.enabled", NULL));
    CHECK(!pending_any("mods.dmod"));
    open_menu();

    /* A stale switch off in the file goes when the toggle turns on. */
    start_with(ARMED "[mods]\ndmod = false\n", k_dmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("Descriptor mod"));
    tap(0x27);
    xbox_mod_frame();
    CHECK(pending_has("dmod.enabled", "\"on\""));
    CHECK(pending_has("mods.dmod", NULL));
    open_menu();
}

/* Third-party packages (mod API 14): mods."<id>" is off until set, so the
 * Mods page shows them off with no key, its toggle writes that key (true
 * on, removed off), the State row says the key is not set, and Reset
 * leaves them off even when the enable setting defaults on. */
static const struct xbox_mod_setting k_tp_set[] = {
    { "enabled", "tpmod.enabled", NULL, NULL, "TP mod", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 1, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_tp_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "TP mod", NULL, NULL, NULL, k_tp_set, 1, NULL, 0
};
static const struct xbox_mod k_tp = { "tpmod", dm_init, NULL, &k_tp_desc };
static const struct xbox_mod k_tpv2 = { "tpv2", NULL, NULL, NULL };
static const struct xbox_mod *const k_tpmods[] = { &k_tp, &k_tpv2, NULL };
static const unsigned char k_tp_third[] = { 1, 1 };

/* A third-party mod whose enable follows display.aspect: the setting is
 * forced, its toggle is mods."<id>" alone and stays switchable. */
static const struct xbox_mod_setting k_ta_set[] = {
    { "enable", "tamod.enable", NULL, NULL, "TA mod", NULL, NULL, XBOX_SET_ENUM,
      ENHANCE_LIVE, XBOX_SET_ENABLE | XBOX_SET_FOLLOWS_ASPECT, 1, 0, 0, 0, k_dm_offon },
};
static const struct xbox_mod_desc k_ta_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "TA mod", NULL, NULL, NULL, k_ta_set, 1, NULL, 0
};
static const struct xbox_mod k_ta = { "tamod", dm_init, NULL, &k_ta_desc };
static const struct xbox_mod *const k_tamods[] = { &k_ta, NULL };

/* The same switch on a mod without on_enable: a switch applies at restart. */
static int tb_init(const struct xbox_mod_api *api) { (void)api; return 0; }
static const struct xbox_mod_setting k_tb_set[] = {
    { "enable", "tbmod.enable", NULL, NULL, "TB mod", NULL, NULL, XBOX_SET_ENUM,
      ENHANCE_LIVE, XBOX_SET_ENABLE | XBOX_SET_FOLLOWS_ASPECT, 1, 0, 0, 0, k_dm_offon },
};
static const struct xbox_mod_desc k_tb_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "TB mod", NULL, NULL, NULL, k_tb_set, 1, NULL, 0
};
static const struct xbox_mod k_tb = { "tbmod", tb_init, NULL, &k_tb_desc };
static const struct xbox_mod *const k_tbmods[] = { &k_tb, NULL };

/* An enable bound to an env row (any row of the table will do). */
static const struct xbox_mod_setting k_te_set[] = {
    { "enabled", NULL, "RECOMP_HEAP_RECLAIM", NULL, "TE mod", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_te_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "TE mod", NULL, NULL, NULL, k_te_set, 1, NULL, 0
};
static const struct xbox_mod k_te = { "temod", dm_init, NULL, &k_te_desc };
static const struct xbox_mod *const k_temods[] = { &k_te, NULL };

static void open_detail(const char *mod);

static void test_mods_third_party(void)
{
    const char *f;
    char dpath[4096];

    xbox_mod_register_origins(k_tp_third);
    /* No key: off, whatever the enable setting's default says. */
    start_with(ARMED, k_tpmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(row_value("TP mod") && !strcmp(row_value("TP mod"), "false"));
    CHECK(row_value("tpv2") && !strcmp(row_value("tpv2"), "false"));
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(enhance_menu_select_row("TP mod"));
    tap(0x0D);
    CHECK(row_value("State") && !strcmp(s_val, "Off (mods.\"tpmod\" not set)"));
    tap(0x08);

    /* On: mods."<id>" = true for both; the enable row at its stock goes. */
    CHECK(enhance_menu_select_row("TP mod"));
    tap(0x27);
    xbox_mod_frame();
    CHECK(enhance_menu_select_row("tpv2"));
    tap(0x27);
    CHECK(pending_has("mods.tpmod", "true"));
    CHECK(pending_has("tpmod.enabled", NULL));
    CHECK(pending_has("mods.tpv2", "true"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "tpmod = true") != NULL && strstr(f, "tpv2 = true") != NULL);
    open_menu();

    /* Off: the key goes (absence is off), not mods."<id>" = false. */
    start_with(ARMED "[mods]\ntpmod = true\ntpv2 = true\n", k_tpmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("TP mod"), "true") && !strcmp(row_value("tpv2"), "true"));
    CHECK(enhance_menu_select_row("TP mod"));
    tap(0x25);
    xbox_mod_frame();
    CHECK(enhance_menu_select_row("tpv2"));
    tap(0x25);
    CHECK(pending_has("mods.tpmod", NULL));
    CHECK(pending_has("mods.tpv2", NULL));
    CHECK(!pending_has("mods.tpmod", "false"));
    open_menu();

    /* Reset everything: both back off, their keys removed. */
    start_with(ARMED "[mods]\ntpmod = true\ntpv2 = true\n", k_tpmods);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    xbox_mod_frame();
    CHECK(pending_has("mods.tpmod", NULL) && pending_has("mods.tpv2", NULL));
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("TP mod"), "false") && !strcmp(row_value("tpv2"), "false"));
    open_menu();

    /* Reset with nothing set leaves them off: it never writes mods."<id>"
     * = true from the enable setting's default on. */
    start_with(ARMED, k_tpmods);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    xbox_mod_frame();
    CHECK(!pending_any("mods.tpmod") && !pending_any("mods.tpv2"));
    CHECK(!xbox_mod_enabled(0) && !xbox_mod_enabled(1));
    open_menu();

    /* The defaults file turning one on makes that its stock: Reset puts
     * it back on, and no key is written. */
    snprintf(dpath, sizeof dpath, "%s/config.default.toml", recomp_exe_dir());
    write_file(dpath, "[mods]\ntpv2 = true\n");
    start_with(ARMED, k_tpmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("tpv2"), "true"));
    CHECK(enhance_menu_select_row("tpv2"));
    tap(0x25);
    CHECK(pending_has("mods.tpv2", "false"));
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    CHECK(!pending_any("mods.tpv2"));
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("tpv2"), "true"));
    open_menu();
    remove(dpath);

    /* An enable that follows display.aspect is forced, but the toggle is
     * mods."<id>": at 16:9 the player switches the mod on from the menu
     * (for the next start: it was never inited), and only that key is
     * written, never the forced setting. */
    xbox_mod_register_origins(k_tp_third);
    start_with(ARMED "[display]\naspect = \"16:9\"\n", k_tamods);
    open_menu();
    CHECK(xbox_mod_setting_forced(0, 0));
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(row_value("TA mod") && !strcmp(row_value("TA mod"), "false"));
    CHECK(enhance_menu_select_row("TA mod"));
    tap(0x27);
    CHECK(!strcmp(row_value("TA mod"), "true"));
    CHECK(xbox_mod_state(0) == XBOX_MOD_RESTART);
    CHECK(pending_has("mods.tamod", "true"));
    CHECK(!pending_any("tamod.enable"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "tamod = true") != NULL && strstr(f, "[tamod]") == NULL);
    open_menu();

    /* At 4:3 the setting holds it off, but the key still switches: off
     * removes it. */
    start_with(ARMED "[mods]\ntamod = true\n", k_tamods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("TA mod"), "true"));
    CHECK(!xbox_mod_enabled(0));
    CHECK(enhance_menu_select_row("TA mod"));
    tap(0x25);
    CHECK(!strcmp(row_value("TA mod"), "false"));
    CHECK(pending_has("mods.tamod", NULL));
    CHECK(!pending_any("tamod.enable"));
    open_menu();

    /* The State names what holds the mod off, whatever the toggle says:
     * 4:3 with the key set, and 4:3 with the key just switched on. */
    start_with(ARMED "[mods]\ntamod = true\n", k_tamods);
    open_menu();
    open_detail("TA mod");
    CHECK(row_value("State") && !strcmp(s_val, "Off (display.aspect)"));
    open_menu();
    start_with(ARMED, k_tamods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("TA mod"));
    tap(0x27);
    CHECK(xbox_mod_state(0) == XBOX_MOD_OFF);
    CHECK(!strcmp(row_value("TA mod"), "true"));
    tap(0x0D);
    CHECK(row_value("State") && !strcmp(s_val, "Off (display.aspect)"));
    open_menu();

    /* Started at 16:9 with on_enable: off and on again are live. */
    start_with(ARMED "[display]\naspect = \"16:9\"\n[mods]\ntamod = true\n", k_tamods);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("TA mod"));
    tap(0x25);
    CHECK(xbox_mod_state(0) == XBOX_MOD_OFF);
    xbox_mod_frame();
    tap(0x27);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);
    xbox_mod_frame();
    CHECK(!pending_any("mods.tamod") && !pending_any("tamod.enable"));
    open_menu();

    /* Without on_enable: off applies at restart. */
    start_with(ARMED "[display]\naspect = \"16:9\"\n[mods]\ntbmod = true\n", k_tbmods);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("TB mod"));
    tap(0x25);
    CHECK(xbox_mod_state(0) == XBOX_MOD_RESTART);
    tap(0x0D);
    CHECK(row_value("State") && !strcmp(s_val, "Off at restart"));
    tap(0x08);
    CHECK(enhance_menu_select_row("TB mod"));
    tap(0x27);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);    /* back to how it started */
    open_menu();

    /* An env row forcing the enable on: the toggle still switches the
     * key, live; forcing it off: the State names the row. */
    set_env("RECOMP_HEAP_RECLAIM", "1");
    start_with(ARMED "[mods]\ntemod = true\n", k_temods);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("TE mod"));
    tap(0x25);
    CHECK(xbox_mod_state(0) == XBOX_MOD_OFF);
    xbox_mod_frame();
    CHECK(pending_has("mods.temod", NULL) && !pending_any("temod.enabled"));
    tap(0x27);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);
    xbox_mod_frame();
    open_menu();
    set_env("RECOMP_HEAP_RECLAIM", "0");
    start_with(ARMED "[mods]\ntemod = true\n", k_temods);
    CHECK(xbox_mod_state(0) == XBOX_MOD_OFF);
    open_menu();
    open_detail("TE mod");
    CHECK(row_value("State") && !strcmp(s_val, "Off (RECOMP_HEAP_RECLAIM)"));
    open_menu();
    set_env("RECOMP_HEAP_RECLAIM", NULL);
    xbox_mod_register_origins(NULL);
}

/* A mod's switch shows its enable setting's help as the tooltip, on the
 * Mods list and on the mod page's Enabled row; a switch with no help (the
 * descriptor mod above) keeps an empty one. */
#define HM_HELP "Diagonals run as fast as straight ahead."
static const struct xbox_mod_setting k_hm_set[] = {
    { "enable", "hmod.enable", NULL, NULL, "Help mod", HM_HELP, NULL,
      XBOX_SET_ENUM, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, k_dm_offon },
};
static const struct xbox_mod_desc k_hm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "Help mod", "About the help mod.", NULL, NULL, k_hm_set, 1, NULL, 0
};
static const struct xbox_mod k_hm = { "hmod", dm_init, NULL, &k_hm_desc };
static const struct xbox_mod *const k_hmods[] = { &k_hm, &k_dm, NULL };

static int row_index(const char *label);

/* ---- a hidden mod (mod API v16) ---------------------------------------- */

/* XBOX_MOD_HIDDEN: the game's glue. It inits and runs whatever
 * mods."<id>" says, and no page, panel or dump lists it; with a
 * descriptor, or from a third-party package, it fails and is listed. */
static int s_hid_frames, s_hid_action;
static const struct xbox_mod k_hid;
static void hid_frame(void *u) { (void)u; s_hid_frames++; }
static const struct enhance_item k_hid_item = {
    .key = "hidmod.knob", .label = "Hidden knob", .kind = ENHANCE_ITEM_TOGGLE,
    .def = "false" };
static int hid_init(const struct xbox_mod_api *api)
{
    static const char *const defs[] = { "F8", NULL };
    api->on_frame(hid_frame, NULL);
    /* No player input: no page could free or rebind its key. */
    s_hid_action = api->action_register("hidmod.nudge", "Nudge", defs);
    api->menu_add(&k_hid_item);
    api->status(&k_hid, "Hidden panel");
    return 0;
}
static const struct xbox_mod k_hid = { "hidmod", hid_init, NULL, NULL, 0, NULL, XBOX_MOD_HIDDEN };
static const struct xbox_mod k_hidd = { "hidd", dm_init, NULL, &k_dm_desc, 0, NULL,
                                        XBOX_MOD_HIDDEN };
static const struct xbox_mod k_hidt = { "hidt", pm_init, NULL, NULL, 0, NULL, XBOX_MOD_HIDDEN };

static void test_mods_hidden(void)
{
    static const struct xbox_mod *const mods[] = { &k_hid, &k_pm, &k_hidd, NULL };
    static const struct xbox_mod *const tp[] = { &k_hidt, NULL };
    static const unsigned char third[] = { 1 };
    const char *out, *json;
    char st[64];

    s_hid_frames = 0;
    s_hid_action = 0;
    out = start_with(ARMED "[mods]\nhidmod = false\n", mods);
    CHECK(strstr(out, "[MOD] hidmod: hidden; mods.hidmod = false ignored\n") != NULL);
    CHECK(strstr(out, "[MOD] hidmod: off") == NULL);
    CHECK(s_hid_action == -1);
    CHECK(strstr(out, "[MOD] hidmod: action hidmod.nudge refused: a hidden mod has no player"
                      " input\n") != NULL);
    CHECK(enhance_action_find("hidmod.nudge") < 0);
    CHECK(strstr(out, "[MOD] hidd: hidden with a descriptor; left out\n") != NULL);
    CHECK(xbox_mod_hidden(0) && !xbox_mod_hidden(1) && !xbox_mod_hidden(2));
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON && xbox_mod_state(2) == XBOX_MOD_FAILED);
    CHECK(!strcmp(xbox_mod_fail_reason(2), "hidden with a descriptor"));
    xbox_mod_frame();
    CHECK(s_hid_frames == 1);
    /* No switch: the toggle entry changes nothing, and it still runs. */
    CHECK(xbox_mod_set_enabled(0, 0) == XBOX_MOD_ON && xbox_mod_enabled(0));
    xbox_mod_frame();
    CHECK(s_hid_frames == 2);
    /* Its status call landed, but there is no panel. */
    xbox_mod_status_text(0, st, sizeof st);
    CHECK(st[0] == 0);

    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(row_index("hidmod") < 0 && row_index("Hidden knob") < 0);
    CHECK(row_value("plainmod") != NULL);
    CHECK(row_index("hidd") >= 0);   /* refused: listed, as failed */
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_index("hidmod") < 0 && row_index("Nudge") < 0);
    CHECK(!pending_any("mods.hidmod"));
    open_menu();

    CHECK(xbox_mod_describe_write("hidden.json") == 0);
    json = read_file("hidden.json");
    CHECK(strstr(json, "\"plainmod\"") != NULL && strstr(json, "\"hidd\"") != NULL);
    CHECK(strstr(json, "hidmod") == NULL);
    remove("hidden.json");

    /* A player's package stays theirs to turn on: hidden is refused. */
    xbox_mod_register_origins(third);
    out = start_with(ARMED "[mods]\nhidt = true\n", tp);
    xbox_mod_register_origins(NULL);
    CHECK(strstr(out, "[MOD] hidt: hidden from a third-party package; left out\n") != NULL);
    CHECK(!xbox_mod_hidden(0) && xbox_mod_state(0) == XBOX_MOD_FAILED);
}

/* A netplay session's run (net-mods-off): the mods that are not
 * lockstep-safe are held off for that process, their rows locked with the
 * reason, nothing pending and nothing written; the next normal start runs
 * them as the config has them. */
extern int enhance_net_stub_asked;
static int s_safe_inits;
static int safe_init(const struct xbox_mod_api *api) { (void)api; s_safe_inits++; return 0; }
static const struct xbox_mod k_safe = { "safemod", safe_init, NULL, NULL, 0, NULL,
                                        XBOX_MOD_LOCKSTEP_SAFE };
static void test_mods_net_off(void)
{
    static const struct xbox_mod *const mods[] = { &k_dm, &k_pm, &k_safe, NULL };
    static const char toml[] = ARMED "[dmod]\nenabled = \"on\"\n";
    char before[4096];
    const char *out;

    enhance_net_stub_asked = 1;
    s_safe_inits = 0;
    out = start_with(toml, mods);
    snprintf(before, sizeof before, "%s", read_file("config/config.toml"));
    CHECK(strstr(out, "[ENHANCE] dmod.enabled=off (held off by the netplay session)\n") != NULL);
    CHECK(strstr(out, "[MOD] dmod: off for this netplay session") != NULL);
    CHECK(strstr(out, "[MOD] plainmod: off for this netplay session") != NULL);
    CHECK(xbox_mod_state(0) == XBOX_MOD_OFF && xbox_mod_state(1) == XBOX_MOD_OFF);
    CHECK(xbox_mod_state(2) == XBOX_MOD_ON && s_safe_inits == 1);
    CHECK(xbox_mod_net_off(0) == 2 && xbox_mod_net_off(1) == 2 && xbox_mod_net_off(2) == 0);
    CHECK(xbox_mod_net_off_reason(2) == NULL);
    /* The keys keep the player's normal play. */
    CHECK(xbox_mod_enabled(0) && xbox_mod_enabled(1));

    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(row_value("Descriptor mod") && !strcmp(row_value("Descriptor mod"), "false"));
    CHECK(row_value("plainmod") && !strcmp(row_value("plainmod"), "false"));
    CHECK(row_value("safemod") && !strcmp(row_value("safemod"), "true"));
    CHECK(enhance_menu_select_row("Descriptor mod"));
    tap(0x27);
    xbox_mod_frame();
    CHECK(strstr(enhance_menu_status(), "Off for the online session") != NULL);
    CHECK(enhance_menu_select_row("plainmod"));
    tap(0x27);
    xbox_mod_frame();
    CHECK(strstr(enhance_menu_status(), "Off for the online session") != NULL);
    CHECK(xbox_mod_state(0) == XBOX_MOD_OFF && xbox_mod_state(1) == XBOX_MOD_OFF);
    /* The mod's own page: its switch is locked too. */
    CHECK(enhance_menu_select_row("Descriptor mod"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Enabled"));
    tap(0x0D);
    xbox_mod_frame();
    CHECK(strstr(enhance_menu_status(), "Off for the online session") != NULL);
    tap(0x08);
    CHECK(!pending_any("dmod.enabled") && !pending_any("mods.dmod") && !pending_any("mods.plainmod"));
    CHECK(enhance_menu_unsaved() == 0);
    /* Through the API as well (an action, a script). */
    CHECK(xbox_mod_set_enabled(1, 0) == XBOX_MOD_OFF && xbox_mod_enabled(1));
    open_menu();
    CHECK(!strcmp(read_file("config/config.toml"), before));

    /* The relaunch back into normal play: as configured. */
    enhance_net_stub_asked = 0;
    out = start_with(toml, mods);
    CHECK(strstr(out, "netplay session") == NULL);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON && xbox_mod_state(1) == XBOX_MOD_ON);
    CHECK(xbox_mod_net_off(0) == 0 && xbox_mod_net_off(1) == 0);
    CHECK(xbox_mod_net_off_reason(0) == NULL);
}

static void test_mods_toggle_help(void)
{
    start_with(ARMED, k_hmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(enhance_menu_row_help(row_index("Help mod")), HM_HELP));
    CHECK(!strcmp(enhance_menu_row_help(row_index("Descriptor mod")), ""));
    CHECK(enhance_menu_select_row("Help mod"));
    tap(0x0D);
    CHECK(row_value("Enabled") != NULL);
    CHECK(!strcmp(enhance_menu_row_help(row_index("Enabled")), HM_HELP));
    tap(0x08);
    CHECK(enhance_menu_select_row("Descriptor mod"));
    tap(0x0D);
    CHECK(row_value("Enabled") != NULL);
    CHECK(!strcmp(enhance_menu_row_help(row_index("Enabled")), ""));
    open_menu();
}

/* A chord already bound in another order or case is the same chord (N5):
 * capturing it again adds nothing. */
static void test_capture_duplicate(void)
{
    start_with(ARMED "[input.actions]\n\"testmod.poke\" = [\"Left_Stick_Click+BACK@400\"]\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(enhance_menu_select_row("Poke"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 1);
    advance(16);
    poll0();
    advance(450);
    poll0();
    CHECK(!enhance_menu_capturing());
    CHECK(strstr(enhance_menu_status(), "is bound already") != NULL);
    /* The table parses pad names in lowercase only, so the row says this
     * one never fires (mod-settings B.4). */
    CHECK(!strcmp(row_value("Poke"), "Left_Stick_Click+BACK@400 (refused)"));
    CHECK(enhance_menu_unsaved() == 0);
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 0);
    advance(16);
    poll0();
    open_menu();
}

/* A key another action owns is refused, naming the owner: the
 * Deck grip Steam Input sends as F10 must not land on the stats strip
 * while F10 still opens the menu, or one press fires both. The capture
 * itself fires nothing, so the menu stays open through it. */
static void test_capture_owned(void)
{
    char before[128];
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(enhance_menu_select_row("Stats strip"));
    CHECK(row_value("Stats strip") != NULL);
    snprintf(before, sizeof before, "%s", row_value("Stats strip") ? s_val : "");
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap(VK_F10);
    CHECK(!enhance_menu_capturing());
    CHECK(enhance_menu_is_open());
    CHECK(strstr(enhance_menu_status(), "F10 refused: Open the menu has it (F10); clear it there first") != NULL);
    CHECK(row_value("Stats strip") && !strcmp(s_val, before));
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());
}

/* ---- 4. Controls: capture, refusal, clear; 5. Save ----------------------- */

/* The Render scale row is the player's value, not the GPU's fit of it:
 * a 30 that runs lower here reads 30, is not an edit, and a
 * save of another key leaves it 30 in the file. */
static void test_scale_asked(void)
{
    const char *f;
    nv2a_host_set_max_dim(2560);
    start_with(ARMED "[render]\nscale = 30\n", k_mods);
    CHECK(nv2a_host_render_scale() < 30 && nv2a_host_render_scale_asked() == 30);
    open_menu();
    CHECK(row_value("Render scale") && !strcmp(s_val, "30"));
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x27);
    CHECK(enhance_menu_unsaved() == 1);
    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "scale = 30") != NULL);
    CHECK(strstr(f, "scale = 4") == NULL && strstr(f, "scale = 2\n") == NULL);
    open_menu();
    nv2a_host_set_max_dim(0);
    start_with(ARMED, k_mods);
}

static void test_capture_and_save(void)
{
    const char *f;
    start_with(ARMED "[input]\nwalk_key = \"F8\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_value("Poke") && !strcmp(row_value("Poke"), "F6"));

    /* A key: the Enter that started it goes first, then F7. */
    CHECK(enhance_menu_select_row("Poke"));
    xbox_InputKeyEvent(0x0D, 1);
    advance(16);
    poll0();
    CHECK(enhance_menu_capturing());
    advance(16);
    poll0();
    CHECK(enhance_menu_capturing());
    xbox_InputKeyEvent(0x0D, 0);
    advance(16);
    poll0();
    tap(VK_F7);
    CHECK(!enhance_menu_capturing());
    CHECK(!strcmp(row_value("Poke"), "F6, F7"));
    CHECK(enhance_menu_unsaved() == 1);
    /* Live at once: F7 pokes while the menu is shut. */

    /* A pad chord held 400 ms. */
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    hold_btn(XBOX_GAMEPAD_BACK, 1);
    advance(16);
    poll0();
    hold_btn(XBOX_GAMEPAD_RIGHT_THUMB, 1);
    advance(16);
    poll0();
    advance(200);
    poll0();
    CHECK(enhance_menu_capturing());
    advance(250);
    poll0();
    CHECK(!enhance_menu_capturing());
    CHECK(!strcmp(row_value("Poke"), "F6, F7, back+right_stick_click@400"));
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_RIGHT_THUMB, 0);
    advance(16);
    poll0();

    /* Refused: the walk key. */
    tap(0x0D);
    tap(0x77);  /* F8 */
    CHECK(!enhance_menu_capturing());
    CHECK(strstr(enhance_menu_status(), "F8 refused") != NULL);
    CHECK(!strcmp(row_value("Poke"), "F6, F7, back+right_stick_click@400"));
    /* Esc cancels. */
    tap(0x0D);
    tap(0x1B);
    CHECK(!enhance_menu_capturing());
    CHECK(enhance_menu_is_open());
    CHECK(strstr(enhance_menu_status(), "cancelled") != NULL);
    /* menu.open keeps a binding. */
    CHECK(enhance_menu_select_row("Open the menu"));
    tap(0x2E);
    CHECK(strstr(enhance_menu_status(), "keeps a binding") != NULL);
    CHECK(!strcmp(row_value("Open the menu"), "F10, guide+a, paddle1, back+left_thumb@400"));

    /* An item, then one moved and moved back: neither that nor the
     * untouched keys reach the file. */
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x27);
    CHECK(enhance_menu_select_row("Render scale"));
    tap(0x27);
    tap(0x25);
    {
        const char *keys[16], *vals[16];
        int n = enhance_menu_pending(keys, vals, 16);
        CHECK(n == 2);
        CHECK(n >= 1 && !strcmp(keys[0], "present.filter") && vals[0]
              && !strcmp(vals[0], "\"linear\""));
        CHECK(n >= 2 && !strcmp(keys[1], "input.actions.testmod.poke") && vals[1]
              && !strcmp(vals[1], "[\"F6\", \"F7\", \"back+right_stick_click@400\"]"));
    }
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Saved 2 changes") != NULL);
    CHECK(enhance_menu_unsaved() == 0);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "filter = \"linear\"") != NULL);
    CHECK(strstr(f, "\"testmod.poke\" = [\"F6\", \"F7\", \"back+right_stick_click@400\"]") != NULL);
    CHECK(strstr(f, "scale") == NULL);
    CHECK(strstr(f, "walk_key = \"F8\"") != NULL);
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Nothing to save") != NULL);
    open_menu();

    /* The next start reads them back. */
    start_with(read_file("config/config.toml"), k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_value("Poke") && !strcmp(row_value("Poke"), "F6, F7, back+right_stick_click@400"));
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("Scaling filter") && !strcmp(row_value("Scaling filter"), "linear"));

    /* Back to the default: the key leaves the file. */
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x25);
    CHECK(!strcmp(row_value("Scaling filter"), "nearest"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "filter") == NULL);
    CHECK(strstr(f, "testmod.poke") != NULL);

    /* Reset asks first, then puts the binding back to its defaults. */
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    CHECK(strstr(enhance_menu_status(), "Reset to defaults") != NULL);
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "testmod.poke") == NULL);
    CHECK(strstr(f, "walk_key = \"F8\"") != NULL);
    open_menu();

    /* RECOMP_CONFIG=none: Save is off. */
    set_env("RECOMP_CONFIG", "none");
    set_env("RECOMP_MENU", "1");
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x27);
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Save is off") != NULL);
    open_menu();
    set_env("RECOMP_MENU", NULL);
    set_env("RECOMP_CONFIG", NULL);
}

/* ---- 6. the Mouse group ---------------------------------------------------- */

static void test_mouse(void)
{
    char l[96], v[128];
    int n, mouse = -1;
    start_with(ARMED, NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    n = enhance_menu_rows();
    for (int i = 0; i < n; i++) {
        int sel;
        enhance_menu_row(i, l, sizeof l, v, sizeof v, &sel);
        if (!strcmp(l, "Mouse")) {
            mouse = i;
            CHECK(!sel);
        }
    }
    CHECK(mouse > 0);
    /* The group is last: the capture choice, the release key, the free
     * keys and the state. */
    enhance_menu_row(mouse + 1, l, sizeof l, v, sizeof v, NULL);
    CHECK(!strcmp(l, "Capture") && !strcmp(v, "focus"));
    enhance_menu_row(mouse + 2, l, sizeof l, v, sizeof v, NULL);
    CHECK(!strcmp(l, "Release key") && !strcmp(v, "F9"));
    enhance_menu_row(mouse + 3, l, sizeof l, v, sizeof v, NULL);
    CHECK(!strcmp(l, "Free keys"));
    enhance_menu_row(mouse + 4, l, sizeof l, v, sizeof v, NULL);
    CHECK(!strcmp(l, "State") && !strcmp(v, "free: F9"));
    CHECK(mouse + 5 == n);

    /* The choice: focus -> never -> click, applied through the options. */
    CHECK(enhance_menu_select_row("Capture"));
    tap(0x27);
    CHECK(!strcmp(row_value("Capture"), "never"));
    tap(0x27);
    CHECK(!strcmp(row_value("Capture"), "click"));
    {
        xbox_mouse_opts o;
        xbox_InputMouseGetOpts(&o);
        CHECK(o.capture == XBOX_MOUSE_CAPTURE_CLICK);
    }
    CHECK(!strcmp(row_value("State"), "free: click to capture"));
    {
        const char *keys[4], *vals[4];
        CHECK(enhance_menu_pending(keys, vals, 4) == 1);
        CHECK(!strcmp(keys[0], "input.mouse_capture") && !strcmp(vals[0], "\"click\""));
    }
    open_menu();
}

/* ---- 6b. the Sticks group: input.pad_square_left / _right --------------- */

static void test_sticks(void)
{
    xbox_pad_setup ps;
    const char *f;
    char l[96], v[128];
    int n, at = -1;

    start_with(ARMED, NULL);
    xbox_InputPadSetup(&ps);
    CHECK(!ps.square_left && !ps.square_right);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    n = enhance_menu_rows();
    for (int i = 0; i < n; i++) {
        enhance_menu_row(i, l, sizeof l, v, sizeof v, NULL);
        if (!strcmp(l, "Sticks"))
            at = i;
    }
    CHECK(at > 0);
    enhance_menu_row(at + 1, l, sizeof l, v, sizeof v, NULL);
    CHECK(!strcmp(l, "Square left stick") && !strcmp(v, "false"));
    enhance_menu_row(at + 2, l, sizeof l, v, sizeof v, NULL);
    CHECK(!strcmp(l, "Square right stick") && !strcmp(v, "false"));

    /* The toggle installs the setup at once, the other stick untouched. */
    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    CHECK(!strcmp(row_value("Square left stick"), "true"));
    xbox_InputPadSetup(&ps);
    CHECK(ps.square_left && !ps.square_right);
    {
        const char *keys[4], *vals[4];
        CHECK(enhance_menu_pending(keys, vals, 4) == 1);
        CHECK(!strcmp(keys[0], "input.pad_square_left") && !strcmp(vals[0], "true"));
    }
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "pad_square_left = true") != NULL);
    CHECK(strstr(f, "pad_square_right") == NULL);
    open_menu();

    /* Save updates the loaded copy the input layer reads its knobs from:
     * a reload keeps the stick, and so does the next start. */
    capture_begin();
    enhance_input_reload();
    capture_end();
    xbox_InputPadSetup(&ps);
    CHECK(ps.square_left && !ps.square_right);
    start_with(read_file("config/config.toml"), NULL);
    xbox_InputPadSetup(&ps);
    CHECK(ps.square_left && !ps.square_right);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(!strcmp(row_value("Square left stick"), "true"));

    /* Back off: the key leaves the file and the setup is the identity. */
    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "pad_square_left") == NULL);
    xbox_InputPadSetup(&ps);
    CHECK(xbox_PadSetupIsIdentity(&ps));
    open_menu();
}

/* ---- 6c. a reload after Save ---------------------------------------------- */

/* enhance_input_reload reads the loaded copy of the files, not the disk:
 * Save keeps that copy in step, so a reload brings back the saved values,
 * not the ones from the start, while a key the environment forces still
 * reads the forced value over the file's. */
static void test_save_then_reload(void)
{
    xbox_pad_setup ps;
    xbox_mouse_opts mo;
    const char *f;

    set_env("RECOMP_INPUT_PAD_SQUARE_RIGHT", "false");
    start_with(ARMED "[input]\npad_square_right = true\n", NULL);
    xbox_InputPadSetup(&ps);
    CHECK(!ps.square_left && !ps.square_right);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(!strcmp(row_value("Square right stick"), "false"));
    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    CHECK(enhance_menu_select_row("Capture"));
    tap(0x27);
    tap(0x27);
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "pad_square_left = true") != NULL);
    CHECK(strstr(f, "mouse_capture = \"click\"") != NULL);
    CHECK(strstr(f, "pad_square_right = true") != NULL);
    open_menu();

    /* No re-read of the file: the saved values come from the copy. */
    capture_begin();
    enhance_input_reload();
    capture_end();
    xbox_InputPadSetup(&ps);
    CHECK(ps.square_left);
    CHECK(!ps.square_right);    /* the environment over the file */
    xbox_InputMouseGetOpts(&mo);
    CHECK(mo.capture == XBOX_MOUSE_CAPTURE_CLICK);
    CHECK(enhance_cfg_bool("input.pad_square_left", 0) == 1);
    CHECK(enhance_cfg_source_of("input.pad_square_left") == ENHANCE_SRC_FILE);
    CHECK(enhance_cfg_bool("input.pad_square_right", 1) == 0);
    CHECK(enhance_cfg_source_of("input.pad_square_right") == ENHANCE_SRC_ENV);

    /* The environment gone, the file's value decides at the next reload. */
    set_env("RECOMP_INPUT_PAD_SQUARE_RIGHT", NULL);
    capture_begin();
    enhance_input_reload();
    capture_end();
    xbox_InputPadSetup(&ps);
    CHECK(ps.square_left && ps.square_right);

    /* Back to stock for the tests after. */
    remove("config/config.toml");
    start_with(ARMED, NULL);
}

/* ---- 7. the miss snapshot ------------------------------------------------- */

static void test_snapshot(void)
{
    struct nv2a_tex_pack_miss m[4];
    start_with(ARMED, NULL);
    nv2a_tex_pack_miss(0x1111, 64, 64, 0x0C, 1);
    /* Nobody shows it: the flip takes no copy. */
    nv2a_tex_pack_snapshot();
    CHECK(nv2a_tex_pack_misses_snapshot(m, 4) == 0);
    open_menu();
    CHECK(enhance_menu_set_page("Pack"));
    nv2a_tex_pack_miss(0x2222, 128, 32, 0x12, 1);
    nv2a_tex_pack_miss(0x2222, 128, 32, 0x12, 1);
    nv2a_tex_pack_snapshot();
    CHECK(nv2a_tex_pack_misses_snapshot(m, 4) == 2);
    CHECK(m[0].hash == 0x2222 && m[0].count == 2 && m[1].hash == 0x1111);
    CHECK(row_value("Pack") && !strcmp(row_value("Pack"), "none"));
    /* Absolute: a launcher's cwd (a logs folder) says nothing to a player. */
    CHECK(row_value("Packs folder") && is_cwd_path(row_value("Packs folder"), "textures"));
    CHECK(row_value("Use the pack") == NULL);
    CHECK(row_value("Misses") && !strcmp(row_value("Misses"), "3"));
    CHECK(row_value("0000000000002222") != NULL
          && strstr(row_value("0000000000002222"), "128x32") != NULL);
    open_menu();
    /* Closed: later misses are not copied. */
    nv2a_tex_pack_miss(0x3333, 8, 8, 0x0C, 1);
    nv2a_tex_pack_snapshot();
    CHECK(nv2a_tex_pack_misses_snapshot(m, 4) == 2);
}

/* ---- 7b. the pack picker ------------------------------------------------- */

/* A one-entry v1 pack, an art entry: a 1x1 texel at scale 2. */
static void write_menu_pack(const char *path)
{
    unsigned char b[68];
    FILE *f;
    memset(b, 0, sizeof b);
    memcpy(b, NV2A_TEX_PACK_MAGIC, 4);
    b[4] = 1;                           /* version */
    b[8] = 1;                           /* count */
    b[12] = 2;                          /* scale */
    b[16] = 32;                         /* index offset */
    b[32] = 0x5A;                       /* hash */
    b[40] = 1; b[44] = 1; b[48] = 1;    /* 1x1, one level */
    b[56] = 64;                         /* texel offset */
    b[64] = 0xFF; b[67] = 0xFF;
    f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(2); }
    fwrite(b, 1, sizeof b, f);
    fclose(f);
}

static void shot(const char *name, int w, int h);

/* The picker lists the .pack files of <root>/textures, and only the
 * choice loads one: at the next flip, on the walker. "Pack art" is the
 * art kind's own bit. "none" drops the pack. */
static void test_pack_picker(void)
{
    unsigned gen;
    MKDIR("textures");
    write_menu_pack("textures/b.pack");
    write_menu_pack("textures/a.pack");
    write_file("textures/notes.txt", "not a pack");
    start_with(ARMED, NULL);
    CHECK(nv2a_tex_pack_count() == 0);              /* present, never loaded */
    open_menu();
    CHECK(enhance_menu_set_page("Pack"));
    CHECK(row_value("Pack") && !strcmp(row_value("Pack"), "none"));
    CHECK(enhance_menu_select_row("Pack"));
    gen = nv2a_tex_pack_gen();
    tap(0x27);
    CHECK(!strcmp(row_value("Pack"), "a.pack"));
    flip();
    CHECK(nv2a_tex_pack_count() == 1);
    CHECK(nv2a_tex_pack_gen() != gen);              /* every texture uploads again */
    CHECK(enhance_menu_unsaved() == 1);
    CHECK(row_value("File") && !strcmp(row_value("File"), "a.pack"));
    CHECK(row_value("Version") && !strcmp(row_value("Version"), "1"));
    CHECK(row_value("Use the pack") && !strcmp(row_value("Use the pack"), "true"));
    CHECK(row_value("Pack art") && !strcmp(row_value("Pack art"), "on"));
    CHECK(row_value("Hide tile repeats")
          && !strcmp(row_value("Hide tile repeats"), "no tiles marked in this pack"));
    if (s_ref_out)
        shot("1080p-compact-pack", 1920, 1080);
    /* The keys a player uses after a pick: the rows the load added are
     * reachable from the picker. */
    tap(0x28);
    CHECK(!strcmp(selected_label(), "Use the pack"));
    tap(0x28);
    CHECK(!strcmp(selected_label(), "Pack art"));
    CHECK(enhance_menu_select_row("Pack"));
    /* The next choice, then a wrap back to none past the end. */
    tap(0x27);
    flip();
    CHECK(!strcmp(row_value("Pack"), "b.pack") && nv2a_tex_pack_count() == 1);
    CHECK(!strcmp(row_value("File"), "b.pack"));
    tap(0x25);
    flip();
    CHECK(!strcmp(row_value("Pack"), "a.pack"));

    /* Pack art off: the bit, live at the flip; on again. */
    CHECK(enhance_menu_select_row("Pack art"));
    tap(0x27);
    flip();
    CHECK(!strcmp(row_value("Pack art"), "off"));
    CHECK(nv2a_host_opts()->pack_off & NV2A_PACK_OFF_ART);
    tap(0x27);
    flip();
    CHECK(!(nv2a_host_opts()->pack_off & NV2A_PACK_OFF_ART));

    /* none: dropped at the flip. */
    CHECK(enhance_menu_select_row("Pack"));
    tap(0x25);
    flip();
    CHECK(!strcmp(row_value("Pack"), "none"));
    CHECK(nv2a_tex_pack_count() == 0);
    CHECK(row_value("File") == NULL);
    open_menu();
    remove("textures/a.pack");
    remove("textures/b.pack");
    remove("textures/notes.txt");
    start_with(ARMED, NULL);
    nv2a_tex_pack_unload();
}

/* The packs folder sits beside the config folder, not in the cwd: the
 * macOS bundle and the SteamOS launcher run from a logs folder, so a
 * RECOMP_CONFIG elsewhere and another cwd must still find the pack. */
static void test_pack_beside_config(void)
{
    char home[1024], cfg[1200], want[1200];
    CHECK(getcwd(home, sizeof home) != NULL);
    MKDIR("pk_user");
    MKDIR("pk_user/config");
    MKDIR("pk_user/textures");
    MKDIR("pk_user/textures/dir.pack");     /* a folder is no pack */
    MKDIR("pk_run");
    write_menu_pack("pk_user/textures/c.pack");
    write_menu_pack("pk_user/textures/D.PACK");
    snprintf(cfg, sizeof cfg, "%s/pk_user/config/config.toml", home);
    write_file(cfg, ARMED);
    set_env("RECOMP_CONFIG", cfg);
    CHECK(chdir("pk_run") == 0);
    start_with(NULL, NULL);                         /* the menu armed by cfg */
    open_menu();
    CHECK(enhance_menu_set_page("Pack"));
    snprintf(want, sizeof want, "%s/pk_user/textures", home);
    CHECK(row_value("Packs folder") && shown_path(row_value("Packs folder"), want));
    CHECK(enhance_menu_select_row("Pack"));
    tap(0x27);
    CHECK(!strcmp(row_value("Pack"), "D.PACK"));    /* any case of .pack */
    tap(0x27);
    CHECK(!strcmp(row_value("Pack"), "c.pack"));
    flip();
    CHECK(nv2a_tex_pack_count() == 1);
    tap(0x27);
    CHECK(!strcmp(row_value("Pack"), "none"));      /* dir.pack not listed */
    flip();
    CHECK(nv2a_tex_pack_count() == 0);
    open_menu();
    CHECK(chdir(home) == 0);
    set_env("RECOMP_CONFIG", NULL);
    remove("pk_user/textures/c.pack");
    remove("pk_user/textures/D.PACK");
    remove("pk_user/config/config.toml");
    rmdir("pk_user/textures/dir.pack");
    rmdir("pk_user/textures");
    rmdir("pk_user/config");
    rmdir("pk_user");
    remove("pk_run/menu_stderr.txt");               /* start_with's capture */
    rmdir("pk_run");
    start_with(ARMED, NULL);
    nv2a_tex_pack_unload();
}

/* A configured path longer than a slot holds: picking another pack and
 * then the configured one again loads the whole path, not a cut one. */
static void test_pack_long_path(void)
{
    char home[1024], dir[200], path[260], toml[1600];
    int i;
    CHECK(getcwd(home, sizeof home) != NULL);
    for (i = 0; home[i]; i++)                       /* a TOML string: no escapes */
        if (home[i] == '\\')
            home[i] = '/';
    snprintf(dir, sizeof dir, "pk_long_");
    for (i = 0; i < 12; i++)
        strncat(dir, "abcdefghij", sizeof dir - strlen(dir) - 1);
    MKDIR(dir);
    MKDIR("textures");
    snprintf(path, sizeof path, "%s/long.pack", dir);
    write_menu_pack(path);
    write_menu_pack("textures/a.pack");
    snprintf(toml, sizeof toml, ARMED "[textures]\npack = \"%s/%s\"\n", home, path);
    CHECK(strlen(home) + 1 + strlen(path) >= 96);
    start_with(toml, NULL);
    CHECK(nv2a_tex_pack_count() == 1);
    open_menu();
    CHECK(enhance_menu_set_page("Pack"));
    CHECK(row_value("File") && !strcmp(row_value("File"), "long.pack"));
    CHECK(enhance_menu_select_row("Pack"));
    tap(0x25);                                      /* back to a.pack */
    flip();
    CHECK(!strcmp(row_value("File"), "a.pack"));
    tap(0x27);                                      /* the configured one */
    flip();
    CHECK(nv2a_tex_pack_count() == 1);
    CHECK(row_value("File") && !strcmp(row_value("File"), "long.pack"));
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
    remove(path);
    remove("textures/a.pack");
    rmdir(dir);
    start_with(ARMED, NULL);
    nv2a_tex_pack_unload();
}

/* A configured absolute path to a pack in the textures folder is that
 * pack's name: the row shows the name, not a path drawn over its label,
 * and the list has no second slot for the same file. The
 * Deck's launch.env names it so in RECOMP_TEXTURES_PACK: the same name,
 * and the row is read-only (a step is refused, Save writes no pack). */
static int row_at(const char *label);

static void test_pack_abs_path(void)
{
    char home[1024], toml[1400];
    int i;
    CHECK(getcwd(home, sizeof home) != NULL);
    for (i = 0; home[i]; i++)
        if (home[i] == '\\')
            home[i] = '/';
    MKDIR("textures");
    write_menu_pack("textures/a.pack");
    write_menu_pack("textures/b.pack");
    snprintf(toml, sizeof toml, ARMED "[textures]\npack = \"%s/textures/a.pack\"\n", home);
    start_with(toml, NULL);
    CHECK(nv2a_tex_pack_count() == 1);
    open_menu();
    CHECK(enhance_menu_set_page("Pack"));
    CHECK(row_value("Pack") && !strcmp(row_value("Pack"), "a.pack"));
    CHECK(enhance_menu_select_row("Pack"));
    tap(0x27);                                      /* b.pack, the next name */
    flip();
    CHECK(!strcmp(row_value("Pack"), "b.pack"));
    tap(0x25);                                      /* back: a.pack, once */
    flip();
    CHECK(!strcmp(row_value("Pack"), "a.pack"));
    tap(0x25);
    flip();
    CHECK(!strcmp(row_value("Pack"), "none"));
    open_menu();

    snprintf(toml, sizeof toml, "%s/textures/a.pack", home);
    set_env("RECOMP_TEXTURES_PACK", toml);
    start_with(ARMED, NULL);
    CHECK(nv2a_tex_pack_count() == 1);
    open_menu();
    CHECK(enhance_menu_set_page("Pack"));
    CHECK(row_value("Pack") && !strcmp(row_value("Pack"), "a.pack"));
    CHECK(enhance_menu_row_state(row_at("Pack")) & ENHANCE_ROW_FORCED);
    CHECK(enhance_menu_select_row("Pack"));
    tap(0x27);
    flip();
    CHECK(!strcmp(row_value("Pack"), "a.pack"));
    CHECK(!strncmp(enhance_menu_status(), "Set by ", 7));
    CHECK(enhance_menu_unsaved() == 0);
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "pack =") == NULL);
    CHECK(nv2a_tex_pack_count() == 1);
    set_env("RECOMP_TEXTURES_PACK", NULL);
    open_menu();
    remove("textures/a.pack");
    remove("textures/b.pack");
    start_with(ARMED, NULL);
    nv2a_tex_pack_unload();
}

/* ---- 8. each page's draw list -------------------------------------------- */

/* ---- 3b. a descriptor mod's page (mod-settings D5) ----------------------- */

static const char *const k_bm_hud[] = { "keep", "hide", NULL };
static const char *const k_bm_speed_alias[] = { "bmod_old_speed", NULL };
static const struct xbox_mod_setting k_bm_set[] = {
    { "enabled", "bmod.enabled", NULL, NULL, "Enabled", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 1, 0, 0, 0, NULL },
    { "speed", "bmod.speed", NULL, k_bm_speed_alias, "Speed",
      "Units per second, times the base speed.", "x",
      XBOX_SET_FLOAT, ENHANCE_LIVE, 0, 1, 0.05, 20, 0.05, NULL },
    { "hud", "bmod.hud", NULL, NULL, "HUD while flying", "Keep or hide the HUD.", NULL,
      XBOX_SET_ENUM, ENHANCE_LIVE_ACTIVATE, 0, 0, 0, 0, 0, k_bm_hud },
    { "quality", "bmod.quality", NULL, NULL, "Quality", NULL, NULL,
      XBOX_SET_INT, ENHANCE_LIVE_RESTART, 0, 2, 0, 4, 1, NULL },
    { "pinned", "bmod.pinned", "RECOMP_HEAP_QUARANTINE", NULL, "Pinned", NULL, NULL,
      XBOX_SET_INT, ENHANCE_LIVE, 0, 0, 0, 100, 1, NULL },
};
static const char *const k_bm_toggle_def[] = { "F7", NULL };
static const char *const k_bm_rise_def[] = { "rt", "x", "R", NULL };
static const char *const k_bm_move_def[] = { "left_stick", NULL };
static const char *const k_bm_mouse_def[] = { "Look", NULL };
static const struct xbox_mod_control k_bm_ctl[] = {
    { "toggle", "Toggle flight", "Start or stop flying.", NULL, XBOX_CTL_ACTION, k_bm_toggle_def,
      NULL, NULL },
    { "rise", "Rise", NULL, "while flying", XBOX_CTL_BUTTON, k_bm_rise_def, NULL, NULL },
    { "move", "Move", NULL, "while flying", XBOX_CTL_STICK, k_bm_move_def, NULL, NULL },
    { "mouse", "Mouse", NULL, "while flying", XBOX_CTL_INFO, k_bm_mouse_def, NULL, NULL },
};
#define BM_SUMMARY "Fly a detached camera around the stage. The game pauses its camera " \
                   "while you fly, and the HUD can hide so the shot is clean."
static const struct xbox_mod_desc k_bm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "B mod", BM_SUMMARY, "The test suite", "1.0",
    k_bm_set, 5, k_bm_ctl, 4
};
static void bm_enable(int on, void *u) { (void)u; (void)on; }
static int bm_init(const struct xbox_mod_api *api)
{
    return api->on_enable(bm_enable, NULL) ? 0 : -1;
}
static const struct xbox_mod k_bm = { "bmod", bm_init, NULL, &k_bm_desc };

/* Refused at validation (a second "speed"), its tables fine: the page
 * still lists what it offers, marked unavailable. */
static const struct xbox_mod_setting k_fm_set[] = {
    { "speed", "fmod.speed", NULL, NULL, "Speed", NULL, NULL,
      XBOX_SET_FLOAT, ENHANCE_LIVE, 0, 1, 0, 2, 0, NULL },
    { "speed", "fmod.speed2", NULL, NULL, "Speed again", NULL, NULL,
      XBOX_SET_FLOAT, ENHANCE_LIVE, 0, 1, 0, 2, 0, NULL },
};
static const char *const k_fm_def[] = { "F4", NULL };
static const struct xbox_mod_control k_fm_ctl[] = {
    { "go", "Go", NULL, NULL, XBOX_CTL_ACTION, k_fm_def, NULL, NULL },
    { "aim", "Aim", NULL, NULL, XBOX_CTL_INFO, k_bm_mouse_def, NULL, NULL },
};
static const struct xbox_mod_desc k_fm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "Failing mod", "Never runs.", NULL, NULL, k_fm_set, 2, k_fm_ctl, 2
};
static const struct xbox_mod k_fm = { "fmod", bm_init, NULL, &k_fm_desc };
static const struct xbox_mod *const k_bmods[] = { &k_tm, &k_bm, &k_fm, NULL };

static int row_index(const char *label)
{
    char l[96];
    for (int i = 0; i < enhance_menu_rows(); i++) {
        enhance_menu_row(i, l, sizeof l, NULL, 0, NULL);
        if (!strcmp(l, label))
            return i;
    }
    return -1;
}

/* The row after the one labelled label (the next row of a group). */
static const char *row_after(const char *label, int k)
{
    int i = row_index(label);
    if (i < 0 || !enhance_menu_row(i + k, NULL, 0, s_val, sizeof s_val, NULL))
        return NULL;
    return s_val;
}

static void open_detail(const char *mod)
{
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row(mod));
    tap(0x0D);
}

static void test_detail_rows(void)
{
    int i;
    set_env("RECOMP_HEAP_QUARANTINE", "7");
    start_with(ARMED "[bmod]\ntypo = 1\n", k_bmods);
    set_env("RECOMP_HEAP_QUARANTINE", NULL);
    open_menu();
    open_detail("B mod");
    /* The header, then Author, About (wrapped), State and Enabled. */
    CHECK(enhance_menu_row(0, NULL, 0, s_val, sizeof s_val, NULL) && !strcmp(s_val, "v1.0"));
    CHECK(row_value("B mod") != NULL);
    CHECK(row_value("Author") && !strcmp(s_val, "The test suite"));
    CHECK(row_value("About") != NULL);
    CHECK(row_value("State") && !strcmp(s_val, "On"));
    CHECK(row_value("Enabled") && !strcmp(s_val, "true"));
    /* No selectable text: the first stop is Enabled. */
    CHECK(!strcmp(selected_label(), "Enabled"));

    /* Controls: the action's bindings, the captured ones with the keys the
     * guest names come from, the info row; each with its note. */
    CHECK(row_value("Toggle flight") && !strcmp(s_val, "F7"));
    i = row_index("Toggle flight");
    CHECK(i >= 0 && !strcmp(enhance_menu_row_help(i), "Start or stop flying."));
    /* Two guest bindings and a host key: one separator each, none left
     * by the host key (the test's input map gives RT 3 and X C). */
    CHECK(row_value("Rise") && !strcmp(s_val, "rt, x, R (keys 3, C)"));
    CHECK(row_value("Move") && !strncmp(s_val, "left_stick", 10));
    CHECK(row_value("Mouse") && !strcmp(s_val, "Look"));
    i = row_index("Rise");
    CHECK(i >= 0 && strstr(enhance_menu_row_help(i), "A: add a key, a click or a game button") != NULL);
    /* A captured control's row is rebound by capture (test_ctl_capture);
     * Esc leaves it as it was. */
    CHECK(enhance_menu_select_row("Rise"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap(0x1B);
    CHECK(!enhance_menu_capturing());
    CHECK(row_value("Rise") && !strcmp(s_val, "rt, x, R (keys 3, C)"));

    /* Settings: each class as the descriptor gives it, the forced one
     * read-only with its env row named. */
    CHECK(row_value("Speed") && !strcmp(s_val, "1.00"));
    CHECK(enhance_menu_row_live(row_index("Speed")) == ENHANCE_LIVE);
    CHECK(!strcmp(enhance_menu_row_help(row_index("Speed")),
                  "Units per second, times the base speed."));
    CHECK(row_value("HUD while flying") && !strcmp(s_val, "keep"));
    CHECK(enhance_menu_row_live(row_index("HUD while flying")) == ENHANCE_LIVE_ACTIVATE);
    CHECK(row_value("Quality") && !strcmp(s_val, "2"));
    CHECK(enhance_menu_row_live(row_index("Quality")) == ENHANCE_LIVE_RESTART);
    CHECK(row_value("Pinned") && !strcmp(s_val, "7"));
    CHECK(enhance_menu_select_row("Pinned"));
    tap(0x27);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_HEAP_QUARANTINE") != NULL);
    CHECK(row_value("Pinned") && !strcmp(s_val, "7"));
    CHECK(!pending_any("bmod.pinned"));
    CHECK(row_index("Reset this mod") >= 0);
    /* The key under the mod's name nothing reads, kept. */
    CHECK(row_value("Unknown keys") != NULL);
    CHECK(row_value("bmod.typo") && !strcmp(s_val, "not read; kept"));

    /* A change moves the setting now and stages its key, written with the
     * kind's literal. */
    CHECK(enhance_menu_select_row("Speed"));
    tap(0x27);
    CHECK(row_value("Speed") && !strcmp(s_val, "1.05"));
    CHECK(xbox_mod_setting_value(1, 1) > 1.04 && xbox_mod_setting_value(1, 1) < 1.06);
    CHECK(pending_has("bmod.speed", "1.05"));
    CHECK(enhance_menu_unsaved() == 1);
    tap(0x25);
    CHECK(enhance_menu_unsaved() == 0);

    /* Back returns to the list, on the mod's row. */
    tap(0x08);
    CHECK(enhance_menu_is_open() && !strcmp(selected_label(), "B mod"));

    /* The refused mod: its reason, every row unavailable, no Reset. */
    open_detail("Failing mod");
    CHECK(row_value("State") && !strncmp(s_val, "Failed: ", 8));
    CHECK(row_value("Go") && !strcmp(s_val, "unavailable"));
    CHECK(row_value("Aim") && !strcmp(s_val, "unavailable"));
    CHECK(row_value("Speed") && !strcmp(s_val, "unavailable"));
    CHECK(row_index("Reset this mod") < 0);
    tap(0x08);

    /* A mod with no descriptor keeps its name, State, Enabled and items. */
    open_detail("testmod");
    CHECK(row_value("testmod") != NULL);
    CHECK(row_value("State") && !strcmp(s_val, "On"));
    CHECK(row_value("Level") && !strcmp(s_val, "low"));
    CHECK(row_index("Controls") < 0);
    open_menu();
}

/* ---- 3c. a link setting: a toolkit item's row on a mod's page ---------- */

static const struct xbox_mod_setting k_lk_set[] = {
    { "enable", "lmod.enable", NULL, NULL, "Enabled", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 1, 0, 0, 0, NULL },
    { "square", "input.pad_square_left", NULL, NULL, NULL, "Linked help", NULL,
      XBOX_SET_LINK, 0, 0, 0, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_lk_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Link mod", NULL, NULL, "1",
    k_lk_set, 2, NULL, 0
};
static const struct xbox_mod_api *s_lk_api;
static int lk_init(const struct xbox_mod_api *api)
{
    s_lk_api = api;
    return api->on_enable(bm_enable, NULL) ? 0 : -1;
}
static const struct xbox_mod k_lk = { "lmod", lk_init, NULL, &k_lk_desc };
static const struct xbox_mod *const k_lkmods[] = { &k_lk, NULL };

/* The row is the item's own slot: one value on both pages, one staged
 * key, one line in the file. */
/* The page index the tab strip names name, -1 for none. */
static int page_of(const char *name)
{
    for (int p = 0; p < enhance_menu_page_count(); p++)
        if (!strcmp(enhance_menu_page_name(p), name))
            return p;
    return -1;
}

static void test_link_row(void)
{
    xbox_pad_setup ps;
    const char *f;
    int i;

    start_with(ARMED, k_lkmods);
    open_menu();
    open_detail("Link mod");
    /* Under Settings, after Enabled, with the item's label and the
     * mod's help. */
    CHECK(row_index("Settings") > row_index("Enabled"));
    CHECK(row_value("Square left stick") && !strcmp(s_val, "false"));
    i = row_index("Square left stick");
    CHECK(i > row_index("Settings") && !strcmp(enhance_menu_row_help(i), "Linked help"));
    CHECK(s_lk_api->setting(&k_lk_desc, 1) == 0);

    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    CHECK(row_value("Square left stick") && !strcmp(s_val, "true"));
    xbox_InputPadSetup(&ps);
    CHECK(ps.square_left && !ps.square_right);
    CHECK(s_lk_api->setting(&k_lk_desc, 1) == 1);
    CHECK(pending_has("input.pad_square_left", "true"));
    CHECK(!pending_any("mods.lmod.square"));
    CHECK(enhance_menu_unsaved() == 1);
    /* Both tabs carry the unsaved dot: the change shows on both. */
    CHECK(enhance_menu_page_unsaved(page_of("Mods")));
    CHECK(enhance_menu_page_unsaved(page_of("Controls")));
    /* Controls shows it, as changed there. */
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_value("Square left stick") && !strcmp(s_val, "true"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "pad_square_left = true") != NULL);
    CHECK(strstr(strstr(f, "pad_square_left") + 1, "pad_square_left") == NULL);
    CHECK(strstr(f, "lmod.square") == NULL && strstr(f, "[mods]") == NULL);
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!enhance_menu_page_unsaved(page_of("Mods")));
    CHECK(!enhance_menu_page_unsaved(page_of("Controls")));

    /* Off on Controls: the mod's page and the mod follow. */
    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    CHECK(s_lk_api->setting(&k_lk_desc, 1) == 0);
    CHECK(enhance_menu_set_page("Mods"));
    open_detail("Link mod");
    CHECK(row_value("Square left stick") && !strcmp(s_val, "false"));
    /* Reset this mod leaves the item alone: it is the toolkit's. */
    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    CHECK(row_value("Square left stick") && !strcmp(s_val, "true"));
    CHECK(enhance_menu_select_row("Reset this mod"));
    tap(0x0D);
    CHECK(row_value("Square left stick") && !strcmp(s_val, "true"));
    tap(VK_F5);
    open_menu();

    /* Forced by its env row: read-only on the mod's page too. */
    set_env("RECOMP_INPUT_PAD_SQUARE_LEFT", "0");
    start_with(ARMED, k_lkmods);
    open_menu();
    open_detail("Link mod");
    CHECK(enhance_menu_select_row("Square left stick"));
    tap(0x27);
    CHECK(row_value("Square left stick") && !strcmp(s_val, "false"));
    CHECK(!strncmp(enhance_menu_status(), "Set by ", 7));
    CHECK(xbox_mod_setting_forced(0, 1));
    /* The mod's own set is refused the same way. */
    CHECK(xbox_mod_setting_set(0, 1, 1) == 0);
    xbox_InputPadSetup(&ps);
    CHECK(!ps.square_left);
    set_env("RECOMP_INPUT_PAD_SQUARE_LEFT", NULL);
    open_menu();
    remove("config/config.toml");
}

/* About is one paragraph row (D11.2) that wraps at the word that no
 * longer fits, at any panel width: its text is the summary whole, and a
 * narrower panel takes as many lines or more. */
static int wrap_lines(int w, char *joined, size_t n)
{
    int i, lines;
    char l[96];
    nv2a_overlay_set_placement(0, 0, w, 1080);
    open_menu();
    open_detail("B mod");
    i = row_index("About");
    joined[0] = 0;
    if (i >= 0)
        enhance_menu_row(i, l, sizeof l, joined, n, NULL);
    lines = enhance_menu_row_lines(i);
    open_menu();
    return lines;
}

static void test_detail_wrap(void)
{
    char a[512], b[512], c[512];
    int la, lb, lc;
    start_with(ARMED, k_bmods);
    la = wrap_lines(1920, a, sizeof a);
    lb = wrap_lines(1400, b, sizeof b);
    lc = wrap_lines(1100, c, sizeof c);
    CHECK(la >= 2 && lb > la && lc >= lb);
    CHECK(!strcmp(a, BM_SUMMARY) && !strcmp(b, BM_SUMMARY) && !strcmp(c, BM_SUMMARY));
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* Reset this mod stages the mod's own settings and bindings back to the
 * stock; its switch, other mods and the unknown key are left alone. */
static void test_detail_reset(void)
{
    const char *keys[16], *vals[16], *f;
    int n;
    start_with(ARMED "[bmod]\nspeed = 2.0\nhud = \"hide\"\ntypo = 1\n[testmod]\nlevel = \"high\"\n"
                     "[input.actions]\n\"bmod.toggle\" = [\"F8\"]\n",
               k_bmods);
    open_menu();
    open_detail("B mod");
    CHECK(row_value("Speed") && !strcmp(s_val, "2.00"));
    CHECK(row_value("Toggle flight") && !strcmp(s_val, "F8"));
    CHECK(enhance_menu_select_row("Reset this mod"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "B mod: reset to defaults") != NULL);
    CHECK(row_value("Speed") && !strcmp(s_val, "1.00"));
    CHECK(row_value("Toggle flight") && !strcmp(s_val, "F7"));
    n = enhance_menu_pending(keys, vals, 16);
    /* The patch, by hand: the three keys removed, nothing else. */
    CHECK(n == 3);
    CHECK(pending_has("bmod.speed", NULL) && pending_has("bmod.hud", NULL));
    CHECK(pending_has("input.actions.bmod.toggle", NULL));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "speed") == NULL && strstr(f, "hud") == NULL && strstr(f, "F8") == NULL);
    CHECK(strstr(f, "typo = 1") != NULL && strstr(f, "level = \"high\"") != NULL);
    open_menu();
}

/* A user-file alias goes under its key at the first Save, edits or none;
 * Enabled turned on drops a mods."<id>" = false. */
static void test_detail_save(void)
{
    const char *f;
    start_with("bmod_old_speed = 3.0\n" ARMED, k_bmods);
    open_menu();
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(pending_has("bmod.speed", "3.0") && pending_has("bmod_old_speed", NULL));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "bmod_old_speed") == NULL && strstr(f, "speed = 3.0") != NULL);
    CHECK(!pending_any("bmod.speed"));
    open_menu();

    start_with(ARMED "[mods]\nbmod = false\n", k_bmods);
    open_menu();
    open_detail("B mod");
    CHECK(row_value("State") && !strcmp(s_val, "Off (mods.\"bmod\" = false)"));
    CHECK(row_value("Toggle flight") && !strcmp(s_val, "F7 (mod off)"));
    CHECK(enhance_menu_select_row("Enabled"));
    tap(0x27);
    xbox_mod_frame();
    CHECK(pending_has("mods.bmod", NULL));
    open_menu();

    /* The player edits the new key while the old one is still in the
     * file: the edit wins, the alias's value is not written over it, and
     * the old key goes. */
    start_with("bmod_old_speed = 3.0\n" ARMED, k_bmods);
    open_menu();
    open_detail("B mod");
    CHECK(row_value("Speed") && !strcmp(s_val, "3.00"));
    CHECK(enhance_menu_select_row("Speed"));
    tap(0x27);
    CHECK(pending_has("bmod.speed", "3.05") && pending_has("bmod_old_speed", NULL));
    CHECK(!pending_has("bmod.speed", "3.0"));
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Saved 1 change, 1 renamed key") != NULL);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "bmod_old_speed") == NULL && strstr(f, "speed = 3.05") != NULL);
    CHECK(strstr(f, "speed = 3.0\n") == NULL);
    open_menu();

    /* An alias holding the stock: the old key goes, nothing is written
     * under the new one (no key the player never set). */
    start_with("bmod_old_speed = 1.0\n" ARMED, k_bmods);
    open_menu();
    CHECK(!pending_any("bmod.speed") && pending_has("bmod_old_speed", NULL));
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Saved 1 renamed key") != NULL);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "speed") == NULL);
    open_menu();
}

/* The capture refuses an input a dormant action holds, naming the mod and
 * the label, and a key a mod's captured control names (D3 rule 2). */
static void test_detail_conflicts(void)
{
    start_with(ARMED "[bmod]\nenabled = false\n", k_bmods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(enhance_menu_select_row("Stats strip"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap(0x76);  /* F7 */
    CHECK(strstr(enhance_menu_status(),
                 "F7 refused: B mod: Toggle flight has it (F7) (mod off); clear it there first")
          != NULL);
    CHECK(enhance_menu_select_row("Stats strip"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap('R');
    CHECK(strstr(enhance_menu_status(), "R refused: B mod: Rise uses it") != NULL);
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
}

/* A mod with two STICK rows, for the swap (D3). */
static const char *const k_sm_move_def[] = { "left_stick", NULL };
static const char *const k_sm_look_def[] = { "right_stick", NULL };
static const char *const k_sm_sink_def[] = { "y", NULL };
static const char *const k_sm_fly_def[] = { "guide+y", NULL };
static const struct xbox_mod_control k_sm_ctl[] = {
    { "fly", "Fly", NULL, NULL, XBOX_CTL_ACTION, k_sm_fly_def, NULL, NULL },
    { "move", "Move", NULL, NULL, XBOX_CTL_STICK, k_sm_move_def, NULL, NULL },
    { "look", "Look", NULL, NULL, XBOX_CTL_STICK, k_sm_look_def, NULL, NULL },
    { "sink", "Sink", NULL, NULL, XBOX_CTL_BUTTON, k_sm_sink_def, NULL, NULL },
};
static const struct xbox_mod_desc k_sm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "S mod", "Two sticks.", NULL, NULL, NULL, 0, k_sm_ctl, 4
};
static int sm_init(const struct xbox_mod_api *api) { (void)api; return 0; }
static const struct xbox_mod k_sm = { "smod", sm_init, NULL, &k_sm_desc };
static const struct xbox_mod *const k_smods[] = { &k_sm, NULL };

static void ctl_capture_start(const char *label)
{
    CHECK(enhance_menu_select_row(label));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
}

/* A pad input held for a few polls, then let go. */
static void pad_hold_release(void (*set)(int on))
{
    set(1);
    for (int i = 0; i < 3; i++) {
        advance(16);
        poll0();
    }
    set(0);
    advance(16);
    poll0();
    flip();
}
static void set_y(int on) { f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_Y] = on ? 255 : 0; }
static void set_paddle(int on) { f_extra[0] = on ? XBOX_HOST_PADDLE1 : 0; }
static void set_rx_hard(int on) { f_pad[0].Gamepad.sThumbRX = on ? 30000 : 0; }
static void set_rx_soft(int on) { f_pad[0].Gamepad.sThumbRX = on ? 12000 : 0; }

/* A captured control rebound from the Mods page (mod-settings D3): a key
 * or a game button joins its list, X drops the last, the conflicts are
 * refused with their owner, and Save writes [input.controls]. */
static void test_ctl_capture(void)
{
    char l[ENHANCE_ACTION_BINDS][ENHANCE_ACTION_TEXT];
    const char *f;
    start_with(ARMED, k_bmods);
    open_menu();
    open_detail("B mod");

    /* A host key joins the list and reads at once. */
    ctl_capture_start("Rise");
    tap('E');
    CHECK(!enhance_menu_capturing());
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 4
          && !strcmp(l[3], "E"));
    CHECK(xbox_mod_control_dirty(1, 1) && enhance_menu_unsaved() == 1);
    CHECK(pending_has("input.controls.bmod.rise", "[\"rt\", \"x\", \"R\", \"E\"]"));

    /* Already bound; an action's single key (rule 2); a paddle the game
     * never sees; a stick on a button row. */
    ctl_capture_start("Rise");
    tap('R');
    CHECK(strstr(enhance_menu_status(), "R is bound already") != NULL);
    ctl_capture_start("Rise");
    tap(VK_F7);
    CHECK(strstr(enhance_menu_status(), "F7 refused: F7 is B mod: Toggle flight") != NULL);
    ctl_capture_start("Rise");
    pad_hold_release(set_paddle);
    CHECK(strstr(enhance_menu_status(), "fly controls take buttons the game sees") != NULL);
    ctl_capture_start("Rise");
    pad_hold_release(set_rx_hard);
    CHECK(strstr(enhance_menu_status(), "a stick goes on a stick row") != NULL);
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 4);

    /* A game button, by its guest name. */
    ctl_capture_start("Rise");
    pad_hold_release(set_y);
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 5
          && !strcmp(l[4], "y"));

    /* X (Delete) drops the last; back at the stock nothing is staged. */
    CHECK(enhance_menu_select_row("Rise"));
    tap(0x2E);
    tap(0x2E);
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 3);
    CHECK(!xbox_mod_control_dirty(1, 1) && enhance_menu_unsaved() == 0);
    CHECK(!pending_any("input.controls.bmod.rise"));

    /* A stick row: a push under 0.6 is no capture, a full one is. */
    ctl_capture_start("Move");
    pad_hold_release(set_rx_soft);
    CHECK(enhance_menu_capturing());
    pad_hold_release(set_rx_hard);
    CHECK(!enhance_menu_capturing());
    CHECK(row_value("Move") && !strncmp(s_val, "right_stick", 11));

    /* Save writes the table key; the row stays as saved. */
    ctl_capture_start("Rise");
    tap('E');
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[input.controls]") != NULL);
    CHECK(strstr(f, "\"bmod.rise\" = [\"rt\", \"x\", \"R\", \"E\"]") != NULL);
    CHECK(strstr(f, "\"bmod.move\" = [\"right_stick\"]") != NULL);
    CHECK(enhance_menu_unsaved() == 0 && !xbox_mod_control_dirty(1, 1));

    /* Reset this mod stages the stock for each. */
    CHECK(enhance_menu_select_row("Reset this mod"));
    tap(0x0D);
    CHECK(xbox_mod_control_is_stock(1, 1) && xbox_mod_control_is_stock(1, 2));
    CHECK(pending_has("input.controls.bmod.rise", NULL));
    open_menu();

    /* The file's binding is the one in effect at the next start. */
    start_with(ARMED "[input.controls]\n\"bmod.rise\" = [\"E\"]\n", k_bmods);
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 1
          && !strcmp(l[0], "E"));
    open_menu();
}

/* Two STICK rows trade sticks; a BUTTON row keeps one binding; Revert puts
 * every control back. */
static void test_ctl_swap(void)
{
    char l[ENHANCE_ACTION_BINDS][ENHANCE_ACTION_TEXT];
    start_with(ARMED, k_smods);
    open_menu();
    open_detail("S mod");
    ctl_capture_start("Move");
    pad_hold_release(set_rx_hard);
    CHECK(xbox_mod_control_bindings(0, 1, l, ENHANCE_ACTION_BINDS, NULL) == 1
          && !strcmp(l[0], "right_stick"));
    CHECK(xbox_mod_control_bindings(0, 2, l, ENHANCE_ACTION_BINDS, NULL) == 1
          && !strcmp(l[0], "left_stick"));
    CHECK(enhance_menu_unsaved() == 2);
    CHECK(enhance_menu_select_row("Sink"));
    tap(0x2E);
    CHECK(strstr(enhance_menu_status(), "Sink keeps one binding") != NULL);
    /* y sits in fly's chord: a button may (rule 3). */
    CHECK(xbox_mod_control_bindings(0, 3, l, ENHANCE_ACTION_BINDS, NULL) == 1);
    enhance_menu_revert();
    CHECK(xbox_mod_control_bindings(0, 1, l, ENHANCE_ACTION_BINDS, NULL) == 1
          && !strcmp(l[0], "left_stick"));
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
}

/* The Controls page: the toolkit's actions, then each mod's under its
 * title, a dormant mod's group saying so; Mouse last. */
/* The touch controls' keys and rows (touch-controls D7, D9): silent in a
 * stock run on a desktop, where the Controls page has no Touch rows (no
 * screen answered); [touch] read, refused with file and line, the layer
 * armed; the three Controls rows live once the key is set. */
static void test_touch(void)
{
    const char *out;
    const struct xbox_touch_config *c;
    char v[32];

    out = start_with(ARMED, NULL);
    CHECK(!strstr(out, "[TOUCH]"));
    c = xbox_TouchConfig();
    CHECK(c && c->mode == XBOX_TOUCH_MODE_AUTO && !c->enabled);
    CHECK(!nv2a_overlay_layer_armed(NV2A_OVL_TOUCH));
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    if (xbox_TouchOffered()) {
        /* A phone or tablet host, or touch_test in the environment. */
        CHECK(row_value("Touch controls") && !strcmp(s_val, "auto"));
        CHECK(row_value("Touch opacity") && atof(s_val) == 0.5);
        CHECK(row_value("Touch size") && atof(s_val) == 1.0);
    } else {
        CHECK(row_index("Touch controls") < 0 && row_index("Touch size") < 0);
    }
    open_menu();

    out = start_with(ARMED "[touch]\ncontrols = \"on\"\nopacity = 5\nscale = 1.5\n"
                           "hide = [\"black\", \"turbo\", \"menu\"]\n"
                           "[touch.layout]\nface = [0.5, 0.25]\nstart = [2, 0.5]\nbogus = [0.1, 0.1]\n",
                     NULL);
    c = xbox_TouchConfig();
    CHECK(c && c->mode == XBOX_TOUCH_MODE_ON && c->enabled);
    CHECK(c && c->opacity == 1.0f && c->scale == 1.5f);
    CHECK(strstr(out, "[TOUCH] touch.opacity=5 held to 1"));
    /* Black hidden from the 14 controls; the keys are Custom (D3). */
    CHECK(strstr(out, "[TOUCH] touch.controls=on (on): opacity 1.00, scale 1.50, 13 controls"
                      " (Custom (config.toml)), from touch.layout keys"));
    /* Refusals name the file and line. */
    CHECK(strstr(out, "[TOUCH] config error: ") && strstr(out, "config.toml:7: ")
          && strstr(out, "turbo"));
    /* The menu button stays: the touch player's way into the menu. */
    CHECK(strstr(out, "'menu' stays"));
    CHECK(c && xbox_TouchLayoutFind(&c->layout, XBOX_TOUCH_IN_MENU) >= 0);
    CHECK(strstr(out, "config.toml:10: ") && strstr(out, "start"));
    CHECK(strstr(out, "config.toml:11: unknown control 'bogus'"));
    {
        struct xbox_touch_layout_def d;
        int f = c ? xbox_TouchLayoutFind(&c->layout, XBOX_TOUCH_IN_FACE) : -1;
        int st = c ? xbox_TouchLayoutFind(&c->layout, XBOX_TOUCH_IN_START) : -1;
        xbox_TouchLayoutDefault(&d);
        CHECK(f >= 0 && c->layout.c[f].x == 0.5f && c->layout.c[f].y == 0.25f);
        CHECK(st >= 0
              && c->layout.c[st].x == d.c[xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_START)].x);
        CHECK(c && xbox_TouchLayoutFind(&c->layout, XBOX_TOUCH_IN_BLACK) < 0);
    }
    /* No "unknown key" warning for the layout table: it is read. */
    CHECK(!strstr(out, "touch.layout.face"));
    CHECK(nv2a_overlay_layer_armed(NV2A_OVL_TOUCH));

    /* The rows, live. */
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_value("Touch controls") && !strcmp(s_val, "on"));
    enhance_touch_set("touch.controls", "off");
    CHECK(!xbox_TouchConfig()->enabled && xbox_TouchConfig()->mode == XBOX_TOUCH_MODE_OFF);
    CHECK(!strcmp(enhance_touch_get("touch.controls", v, sizeof v), "off"));
    enhance_touch_set("touch.scale", "0.75");
    CHECK(xbox_TouchConfig()->scale == 0.75f);
    enhance_touch_set("touch.opacity", "0.05");
    CHECK(xbox_TouchConfig()->opacity == 0.1f);
    enhance_touch_set("touch.controls", "maybe");   /* refused: unchanged */
    CHECK(xbox_TouchConfig()->mode == XBOX_TOUCH_MODE_OFF);
    CHECK(enhance_touch_get("touch.other", v, sizeof v) == NULL);
    /* Back to auto on a desktop: the rows stay under the cursor. */
    enhance_touch_set("touch.controls", "auto");
    CHECK(xbox_TouchConfig()->mode == XBOX_TOUCH_MODE_AUTO);
    CHECK(row_index("Touch controls") >= 0 && row_index("Touch size") >= 0);
    open_menu();
    xbox_TouchReset();
    start_with(ARMED, NULL);
}


/* ---- the touch layout editor (touch-layout-editor D6, D11, D13) -------- */

static void type_text(const char *t);

/* The window's part: the touch step, which also runs the editor's sync. */
static void touch_win(void)
{
    struct xbox_touch_inputs in;
    memset(&in, 0, sizeof in);
    in.enabled = 1;
    in.polled_ms = 1;
    in.menu_open = enhance_menu_is_open();
    xbox_TouchStep(&in, f_clock() + 5000);
}

/* A poll for the menu's hook, then the window, twice: a command reaches
 * the editor and its result comes back to the menu. */
static void touch_round(void)
{
    for (int i = 0; i < 2; i++) {
        advance(16);
        poll0();
        touch_win();
    }
    advance(16);
    poll0();
}

static void touch_tool(int b)
{
    struct xbox_touch_rect r = xbox_touch_edit_tool(xbox_TouchEditor(), b);
    xbox_TouchFingerDown(7, r.x, r.y);
    xbox_TouchFingerUp(7, r.x, r.y);
    touch_round();
}

static int touch_ok(const char *label)
{
    if (!enhance_menu_select_row(label))
        return 0;
    enhance_menu_event(ENHANCE_EV_OK, f_clock());
    return 1;
}

static void touch_edit_open(void)
{
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(touch_ok("Edit touch layout"));
    touch_win();
}

static void test_touch_editor(void)
{
    const struct xbox_touch_item *ls;
    struct xbox_touch_layout_def d;
    XBOX_INPUT_STATE st;
    int n;

    MKDIR("config");
    remove("config/touch-layouts/layout-1.toml");
    remove("config/touch-layouts/layout-1-b.toml");
    remove("config/touch-layouts/layout-1-copy.toml");
    remove("config/touch-layouts/mine.toml");
    remove("config/touch-layouts/acts.toml");
    start_with(ARMED "[touch]\ncontrols = \"on\"\n", NULL);
    xbox_TouchSetSafeArea(0, 0, 1000, 500, 1);
    touch_win();

    /* The Touch group's rows. */
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_value("Layout") && !strcmp(s_val, "Default"));
    CHECK(row_index("Edit touch layout") >= 0);
    CHECK(strstr(enhance_menu_row_help(row_index("Edit touch layout")), "pause it first") != NULL);

    /* Edit: the menu hidden, the pad neutral, the controls in EDIT. */
    CHECK(touch_ok("Edit touch layout"));
    CHECK(!enhance_menu_is_open());
    CHECK(!(nv2a_overlay_visible() & 1u << NV2A_OVL_MENU));
    touch_win();
    CHECK(xbox_TouchState() == XBOX_TOUCH_VIS_EDIT);
    hold_a(1);
    st = poll0();
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0);
    hold_a(0);
    poll0();

    /* Cancel with no change (Esc): closed, nothing written. */
    tap(0x1B);
    touch_round();
    touch_win();
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE && !enhance_touch_editing());
    CHECK(!read_file("config/touch-layouts/layout-1.toml")[0]);

    /* A drag, then Enter: Done saves Layout 1 and makes it active; the
     * menu's own changes are untouched. */
    touch_edit_open();
    ls = &xbox_TouchEditor()->lay.it[xbox_TouchEditor()->lay.ctl_item[0]];
    xbox_TouchFingerDown(3, ls->x, ls->y);
    xbox_TouchFingerMove(3, ls->x + 60, ls->y);
    xbox_TouchFingerUp(3, ls->x + 60, ls->y);
    tap(0x0D);
    touch_round();
    touch_win();
    CHECK(read_file("config/touch-layouts/layout-1.toml")[0]);
    CHECK(strstr(read_file("config/config.toml"), "layout-1") != NULL);
    CHECK(!strcmp(enhance_touch_active_name(), "Layout 1"));
    CHECK(enhance_menu_unsaved() == 0);

    /* Add: the menu opens on the palette; an action comes back selected. */
    touch_edit_open();
    n = xbox_TouchEditor()->work.n;
    touch_tool(XBOX_TOUCH_TB_ADD);
    CHECK(enhance_menu_is_open() && row_index("Pad inputs") >= 0 && row_index("Left stick") >= 0);
    CHECK(row_index("Menu") >= 0);
    CHECK(touch_ok("Stats strip"));
    CHECK(!enhance_menu_is_open());
    touch_win();
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT && xbox_TouchEditor()->work.n == n + 1
          && !strcmp(xbox_TouchEditor()->work.c[n].action, "overlay.stats"));

    /* Layouts from the editor: Default asks first (the edit is unsaved),
     * then the editor edits it. */
    touch_tool(XBOX_TOUCH_TB_LAYOUTS);
    CHECK(enhance_menu_is_open() && row_index("Back to the editor") >= 0
          && row_index("Save as new") >= 0);
    CHECK(touch_ok("Default"));
    CHECK(touch_ok("Edit this one"));
    CHECK(row_index("Discard your changes to Layout 1? A / Enter: yes") >= 0);
    CHECK(touch_ok("Discard your changes to Layout 1? A / Enter: yes"));
    CHECK(!enhance_menu_is_open());
    touch_win();
    xbox_TouchLayoutDefault(&d);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT
          && xbox_TouchLayoutEqual(&xbox_TouchEditor()->work, &d));
    CHECK(!strcmp(enhance_touch_active_name(), "Default"));
    /* Save as new with a typed name: written, active, still editing. */
    touch_tool(XBOX_TOUCH_TB_LAYOUTS);
    CHECK(touch_ok("Save as new"));
    type_text("Mine");
    tap(0x0D);
    CHECK(!enhance_menu_is_open());
    touch_win();
    CHECK(read_file("config/touch-layouts/mine.toml")[0]
          && !strcmp(enhance_touch_active_name(), "Mine"));
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT);
    /* The pad: B is Cancel, with nothing changed: closed. */
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_B] = 255;
    advance(16);
    poll0();
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_B] = 0;
    touch_round();
    touch_win();
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE);
    /* Closed with no change since the save: Mine (the default pad) plays,
     * not Layout 1, which played when the editor opened. */
    CHECK(xbox_TouchConfig() && xbox_TouchLayoutEqual(&xbox_TouchConfig()->layout, &d));

    /* Edit this one on a layout with an action button: the button keeps
     * its label in the editor (drawn, selectable), and a Cancel puts the
     * loaded layout in force. */
    touch_edit_open();
    touch_tool(XBOX_TOUCH_TB_ADD);
    CHECK(touch_ok("Stats strip"));
    touch_win();
    touch_tool(XBOX_TOUCH_TB_LAYOUTS);
    CHECK(touch_ok("Save as new"));
    type_text("Acts");
    tap(0x0D);
    touch_win();
    CHECK(read_file("config/touch-layouts/acts.toml")[0]);
    touch_tool(XBOX_TOUCH_TB_LAYOUTS);
    CHECK(touch_ok("Mine"));
    CHECK(touch_ok("Edit this one"));
    touch_win();
    touch_tool(XBOX_TOUCH_TB_LAYOUTS);
    CHECK(touch_ok("Acts"));
    CHECK(touch_ok("Edit this one"));
    CHECK(!enhance_menu_is_open());
    touch_win();
    {
        const struct xbox_touch_editor *e = xbox_TouchEditor();
        int k = xbox_TouchLayoutFind(&e->work, XBOX_TOUCH_IN_ACTION);
        CHECK(k >= 0 && !strcmp(e->work.c[k].action, "overlay.stats") && e->work.c[k].label[0]
              && e->lay.ctl_item[k] >= 0);
    }
    tap(0x1B);
    touch_round();
    touch_win();
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE);
    CHECK(!strcmp(enhance_touch_active_name(), "Acts"));
    CHECK(xbox_TouchConfig()
          && xbox_TouchLayoutFind(&xbox_TouchConfig()->layout, XBOX_TOUCH_IN_ACTION) >= 0);
    /* And back to Mine the same way. */
    touch_edit_open();
    touch_tool(XBOX_TOUCH_TB_LAYOUTS);
    CHECK(touch_ok("Mine"));
    CHECK(touch_ok("Edit this one"));
    touch_win();
    tap(0x1B);
    touch_round();
    touch_win();
    CHECK(!strcmp(enhance_touch_active_name(), "Mine"));
    CHECK(xbox_TouchConfig() && xbox_TouchLayoutEqual(&xbox_TouchConfig()->layout, &d));

    /* Layouts outside the editor: Load, Duplicate, Rename, Delete. */
    advance(400);
    poll0();
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(touch_ok("Layout"));
    CHECK(row_value("Mine") && !strcmp(s_val, "active"));
    CHECK(touch_ok("Layout 1"));
    CHECK(touch_ok("Load"));
    CHECK(!strcmp(enhance_touch_active_name(), "Layout 1"));
    CHECK(touch_ok("Layout 1"));
    CHECK(touch_ok("Duplicate"));
    CHECK(read_file("config/touch-layouts/layout-1-copy.toml")[0]);
    CHECK(touch_ok("Layout 1"));
    CHECK(touch_ok("Rename"));
    type_text(" b");
    tap(0x0D);
    CHECK(read_file("config/touch-layouts/layout-1-b.toml")[0]
          && !read_file("config/touch-layouts/layout-1.toml")[0]);
    CHECK(!strcmp(enhance_touch_active_name(), "Layout 1 b"));
    CHECK(touch_ok("Layout 1 b"));
    CHECK(touch_ok("Delete"));
    CHECK(touch_ok("Delete Layout 1 b? A / Enter: yes"));
    CHECK(!read_file("config/touch-layouts/layout-1-b.toml")[0]);
    CHECK(!strcmp(enhance_touch_active_name(), "Default"));
    enhance_menu_event(ENHANCE_EV_BACK, f_clock());
    CHECK(row_index("Edit touch layout") >= 0);
    open_menu();
    remove("config/touch-layouts/layout-1-copy.toml");
    remove("config/touch-layouts/mine.toml");
    remove("config/touch-layouts/acts.toml");
    remove("config/touch-layouts");
    xbox_TouchReset();
    start_with(ARMED, NULL);
}

static void test_controls_groups(void)
{
    char l[96];
    int t, m, b, mo;
    start_with(ARMED "[bmod]\nenabled = false\n", k_bmods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    t = row_index("Toolkit");
    m = row_index("testmod");
    b = row_index("B mod (mod off)");
    mo = row_index("Mouse");
    CHECK(t == 0 && m > t && b > m && mo > b);
    CHECK(row_index("Game") < 0);
    CHECK(enhance_menu_row(t + 1, l, sizeof l, NULL, 0, NULL) && !strcmp(l, "Open the menu"));
    CHECK(enhance_menu_row(m + 1, l, sizeof l, NULL, 0, NULL) && !strcmp(l, "Poke"));
    CHECK(enhance_menu_row(b + 1, l, sizeof l, NULL, 0, NULL) && !strcmp(l, "Toggle flight"));
    /* Captured controls show on the mod's own page only; the group
     * header says the mod is off, not each row. */
    CHECK(row_index("Rise") < 0);
    CHECK(row_after("B mod (mod off)", 1) && !strcmp(s_val, "F7"));
    open_menu();

    /* An action the title registers with no owner: its own group, between
     * the toolkit's and the mods'. */
    {
        static const char *const k_jump[] = { "F12", NULL };
        int g;
        start_with(ARMED, k_bmods);
        CHECK(enhance_action_register("game.jump", "Jump", k_jump) >= 0);
        open_menu();
        CHECK(enhance_menu_set_page("Controls"));
        t = row_index("Toolkit");
        g = row_index("Game");
        m = row_index("testmod");
        b = row_index("B mod");
        CHECK(t == 0 && g > t && m > g && b > m);
        CHECK(enhance_menu_row(g + 1, l, sizeof l, s_val, sizeof s_val, NULL) && !strcmp(l, "Jump")
              && !strcmp(s_val, "F12"));
        open_menu();
    }
}

/* ---- 7b. the Shaders page --------------------------------------------- */

/* The backend built a chain for the request in force: publish the stand-in
 * library's table (warpX 0.01 in 0..0.125 step 0.01; maskDark 0.5 in 0..2
 * step 0.05), as Metal and D3D11 do before their chain create. */
static void chain_built(void)
{
    void *preset = NULL;    /* the fake's fixed table */
    CHECK(nv2a_present_chain_lib() != NULL);
    nv2a_present_chain_params_publish(&preset, nv2a_present_chain_gen());
}

static void test_shaders(void)
{
    const char *f;
    float v = 0;
    unsigned applied;

    /* No shader: the picker and one info row. */
    start_with(ARMED, NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(row_value("Profile"), "Off"));
    CHECK(row_value("Parameters") && !strcmp(row_value("Parameters"), "no shader"));
    CHECK(!enhance_menu_select_row("Reset to preset"));
    open_menu();

    /* A shader whose chain is not up yet; the config holds an override for
     * it and one for another preset. */
    start_with(ARMED "[present]\nshader = \"crt-lottes\"\nshader_lib = \"" FAKE_LRS_PARAMS "\"\n"
               "[present.shader_params.crt-lottes]\nmaskDark = 0.8\n"
               "[present.shader_params.fsr]\nFSR_SHARPENING = 0.1\n", NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(row_value("Profile"), "crt-lottes"));
    CHECK(row_value("Chain") && !strcmp(row_value("Chain"), "building"));
    chain_built();
    flip();
    CHECK(row_value("warpX") && !strcmp(row_value("warpX"), "0.01"));
    CHECK(row_value("Lottes maskDark") && !strcmp(row_value("Lottes maskDark"), "0.80"));
    CHECK(enhance_menu_unsaved() == 0);

    /* Right: one step, live; the backend sees it at its next present. */
    applied = nv2a_present_chain_params_gen();
    CHECK(enhance_menu_select_row("warpX"));
    CHECK(enhance_menu_row_live(enhance_menu_selected()) == ENHANCE_LIVE);
    tap(0x27);
    CHECK(!strcmp(row_value("warpX"), "0.02"));
    CHECK(nv2a_present_chain_params_gen() != applied);
    CHECK(nv2a_present_chain_param_get("warpX", &v) && v > 0.0199f && v < 0.0201f);
    /* Left past the bottom stays there. */
    tap(0x25);
    tap(0x25);
    tap(0x25);
    CHECK(!strcmp(row_value("warpX"), "0.00"));
    CHECK(enhance_menu_unsaved() == 1);
    {
        const char *keys[16], *vals[16];
        int n = enhance_menu_pending(keys, vals, 16);
        CHECK(n == 1);
        CHECK(n == 1 && !strcmp(keys[0], "present.shader_params.crt-lottes.warpX") && vals[0]
              && !strcmp(vals[0], "0.0"));
    }
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Saved 1 change") != NULL);
    CHECK(enhance_menu_unsaved() == 0);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[present.shader_params.crt-lottes]") != NULL);
    CHECK(strstr(f, "warpX = 0.0") != NULL);
    CHECK(strstr(f, "maskDark = 0.8") != NULL);
    CHECK(strstr(f, "FSR_SHARPENING = 0.1") != NULL);

    /* Back to the preset's value: the key leaves the file. */
    CHECK(enhance_menu_select_row("Lottes maskDark"));
    for (int i = 0; i < 6; i++)
        tap(0x25);
    CHECK(!strcmp(row_value("Lottes maskDark"), "0.50"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "maskDark") == NULL);
    CHECK(strstr(f, "warpX = 0.0") != NULL);
    open_menu();

    /* The next start reads them back. */
    start_with(read_file("config/config.toml"), NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    chain_built();
    flip();
    CHECK(row_value("warpX") && !strcmp(row_value("warpX"), "0.00"));

    /* Reset to preset: this preset's overrides go, the other preset's
     * stay; Save writes the removal. */
    CHECK(enhance_menu_select_row("Reset to preset"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "crt-lottes") != NULL);
    CHECK(!strcmp(row_value("warpX"), "0.01"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "warpX") == NULL);
    CHECK(strstr(f, "FSR_SHARPENING = 0.1") != NULL);

    /* The Save page's Reset to defaults clears every preset's. */
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "FSR_SHARPENING") == NULL);
    open_menu();

    /* A key without the <preset>.<param> shape, or not a number, warns and
     * is skipped. */
    {
        const char *out = start_with(ARMED "[present.shader_params]\nwarpX = 1.0\n"
                                     "[present.shader_params.x]\ny = \"a\"\n", NULL);
        CHECK(strstr(out, "present.shader_params.warpX") != NULL);
        CHECK(strstr(out, "present.shader_params.x.y") != NULL);
        CHECK(!nv2a_present_chain_override_get("x", "y", NULL));
    }
    nv2a_present_chain_params_clear();
}

/* ---- 7b'. parameter kinds (overlay-revamp D5) ------------------------- */

/* A parameter the sidecar beside the exe declares a toggle: a pill, the
 * help first in the footer, and the store and Save keep the preset's
 * numbers (maskDark is 0..2, so off is 0 and on is 2). The sidecar keys it
 * on the pass file that declares it, which the chain reads from the
 * preset beside the exe. */
static void test_param_kinds(void)
{
    const char *f;
    float v = 0;
    int i;

    MKDIR("shaders");
    write_file("shaders/crt-lottes.slangp", "shaders = 1\nshader0 = \"kinds.slang\"\n");
    write_file("shaders/kinds.slang",
               "#pragma parameter maskDark \"Lottes maskDark\" 0.5 0.0 2.0 0.05\n");
    write_file("shaders/param-kinds.toml",
               "[[param]]\nfile = \"kinds.slang\"\nname = \"maskDark\"\nkind = \"toggle\"\n"
               "choices = [\"Soft\", \"Hard\"]\nhelp = \"How dark the mask gets\"\n");
    shader_param_kinds_builtin_reset(NULL);
    start_with(ARMED "[present]\nshader = \"crt-lottes\"\nshader_lib = \"" FAKE_LRS_PARAMS "\"\n",
               NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    chain_built();
    flip();
    CHECK(row_value("warpX") && !strcmp(row_value("warpX"), "0.01"));
    CHECK(row_value("Lottes maskDark") && !strcmp(row_value("Lottes maskDark"), "false"));
    CHECK(enhance_menu_select_row("Lottes maskDark"));
    i = enhance_menu_selected();
    CHECK(strstr(enhance_menu_row_help(i), "How dark the mask gets \xC2\xB7 maskDark \xC2\xB7 0..2")
          == enhance_menu_row_help(i));
    CHECK(strstr(enhance_menu_row_help(i), "on: Hard") != NULL);
    tap(0x27);
    CHECK(!strcmp(row_value("Lottes maskDark"), "true"));
    CHECK(nv2a_present_chain_param_get("maskDark", &v) && v == 2.0f);
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "maskDark = 2.0") != NULL);
    tap(0x0D);
    CHECK(!strcmp(row_value("Lottes maskDark"), "false"));
    CHECK(nv2a_present_chain_param_get("maskDark", &v) && v == 0.0f);
    open_menu();
    nv2a_present_chain_params_clear();
    remove("shaders/crt-lottes.slangp");
    remove("shaders/kinds.slang");
    remove("shaders/param-kinds.toml");
    rmdir("shaders");
    shader_param_kinds_builtin_reset(NULL);
}

/* ---- 7c. shader profiles (design D5, D10) ------------------------------ */

#define ONE_PASS "shaders = 1\nshader0 = \"x.slang\"\n"
#define PROFILES "config/shader-profiles"
#define CACHE "composed-cache"

/* The bundled presets beside the exe and the player's own under the root
 * (both the test's folder), one pass each: the edits find and compose them. */
static void shader_files(void)
{
    static const char *const k_names[] = { "crt-lottes", "crt-lottes-fast", "crt-hyllian", "fsr",
                                           "smaa", "cas", "stage_a", "stage_b", "broken_one",
                                           NULL };
    char path[128];
    MKDIR("shaders");
    write_file("shaders/x.slang", "#version 450\n");
    for (int i = 0; k_names[i]; i++) {
        snprintf(path, sizeof path, "shaders/%s.slangp", k_names[i]);
        write_file(path, ONE_PASS);
    }
}

static void shader_files_remove(void)
{
    static const char *const k_names[] = { "crt-lottes", "crt-lottes-fast", "crt-hyllian", "fsr",
                                           "smaa", "cas", "stage_a", "stage_b", "broken_one",
                                           NULL };
    char path[128];
    for (int i = 0; k_names[i]; i++) {
        snprintf(path, sizeof path, "shaders/%s.slangp", k_names[i]);
        remove(path);
    }
    remove("shaders/x.slang");
    rmdir("shaders");
}

/* The backend built the chain for the request in force: its own preset
 * file's table (a composed chain's has A1 SHARED B1 ORPHAN). */
static void chain_up(void)
{
    char path[1024];
    unsigned gen = nv2a_present_chain_gen(), g = 0;
    void *h = NULL;
    void *(*create)(const char *, void **) =
        (void *(*)(const char *, void **))nv2a_present_chain_lib()->sym("libra_preset_create");
    if (nv2a_present_chain_preset(path, sizeof path, &g) == 1)
        create(path, &h);
    nv2a_present_chain_params_publish(&h, gen);
    flip();
}

/* A pad button press and release, as tap() does for a key. */
static void press(WORD w)
{
    hold_btn(w, 1);
    advance(16);
    poll0();
    flip();
    hold_btn(w, 0);
    advance(16);
    poll0();
    flip();
}

static void press_a(void)
{
    hold_a(1);
    advance(16);
    poll0();
    flip();
    hold_a(0);
    advance(16);
    poll0();
    flip();
}

static void shift_tap_vk(int vk)
{
    xbox_InputKeyEvent(0x10, 1);
    tap(vk);
    xbox_InputKeyEvent(0x10, 0);
}

/* Text as the host's window types it (SDL_EVENT_TEXT_INPUT, WM_CHAR): into
 * the ring while a field wants text. */
static void type_text(const char *t)
{
    xbox_InputTextPushUtf8(t);
    advance(16);
    poll0();
    flip();
}

static void press_analog(int b)
{
    f_pad[0].Gamepad.bAnalogButtons[b] = 255;
    advance(16);
    poll0();
    flip();
    f_pad[0].Gamepad.bAnalogButtons[b] = 0;
    advance(16);
    poll0();
    flip();
}

#define CFG_PROF ARMED "[present]\nshader_lib = \"" FAKE_LRS_PARAMS "\"\n"

static void test_profiles(void)
{
    const char *f;
    int n0;

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\n"
                                      "stages = [\"user:stage_a\", \"user:stage_b\"]\n"
                                      "[params.stage_a]\nA1 = 1.5\n");
    write_file(PROFILES "/bad.toml", "version = 1\nname = \"Bad\"\nstages = \n");
    write_file(PROFILES "/newer.toml", "version = 2\nname = \"Newer\"\nstages = [\"fsr\"]\n");

    /* The picker: Off, the bundled, then the player's; a broken or newer
     * profile is listed but skipped. */
    start_with(CFG_PROF, NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    n0 = shader_edit_count();
    CHECK(n0 == 10);
    CHECK(!strcmp(row_value("Profile"), "Off"));
    CHECK(enhance_menu_select_row("Profile"));
    CHECK(enhance_menu_row_live(enhance_menu_selected()) == ENHANCE_LIVE);
    for (int i = 0; i < 4; i++)
        tap(0x27);
    CHECK(!strcmp(row_value("Profile"), "fsr"));
    tap(0x27);
    CHECK(!strcmp(row_value("Profile"), "smaa"));
    tap(0x27);
    CHECK(!strcmp(row_value("Profile"), "cas"));
    tap(0x27);
    CHECK(!strcmp(row_value("Profile"), "Mine"));
    tap(0x27);
    CHECK(!strcmp(row_value("Profile"), "Off"));
    tap(0x25);
    CHECK(!strcmp(row_value("Profile"), "Mine"));

    /* Mine's chain: its stages, its pass count once built, its value. */
    chain_up();
    CHECK(row_value("Chain") && !strcmp(row_value("Chain"), "2 passes"));
    CHECK(row_value("1  user:stage_a") != NULL);
    CHECK(row_value("2  user:stage_b") != NULL);
    /* Two stages: the parameters live in each stage's own list, and a name
     * no stage lists on the main page. */
    CHECK(row_value("a one") == NULL);
    CHECK(row_value("orphan") != NULL);
    CHECK(row_value("Rename") && !strcmp(s_val, "Mine"));
    CHECK(enhance_menu_unsaved() == 1);   /* the choice */
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "profile = \"mine\"") != NULL);
    CHECK(enhance_menu_unsaved() == 0);

    /* A stage's list: its preset, its parameters with the shared note,
     * Move, Remove, Reset; B goes back to the stage row. */
    CHECK(enhance_menu_select_row("2  user:stage_b"));
    tap(0x0D);
    CHECK(row_value("Preset") && !strcmp(s_val, "user:stage_b"));
    CHECK(row_value("b one") != NULL);
    CHECK(row_value("a one") == NULL);
    CHECK(row_value("orphan") == NULL);
    CHECK(row_value("shared") != NULL);
    tap(0x1B);
    CHECK(enhance_menu_is_open());
    CHECK(!strcmp(selected_label(), "2  user:stage_b"));

    /* Move: Left on a stage row, live; the selection follows it. */
    tap(0x25);
    CHECK(row_value("1  user:stage_b") != NULL && row_value("2  user:stage_a") != NULL);
    CHECK(!strcmp(selected_label(), "1  user:stage_b"));
    CHECK(shader_edit_dirty(shader_edit_active()));
    tap(0x25);   /* at the top: nothing */
    CHECK(!strcmp(selected_label(), "1  user:stage_b"));
    /* Move down from the stage's list. */
    tap(0x0D);
    CHECK(enhance_menu_select_row("Move down"));
    tap(0x0D);
    CHECK(row_value("Preset") && !strcmp(s_val, "user:stage_b"));
    tap(0x1B);
    CHECK(row_value("1  user:stage_a") != NULL && row_value("2  user:stage_b") != NULL);
    CHECK(!shader_edit_dirty(shader_edit_active()));

    /* Remove asks first; Esc keeps the stage. */
    CHECK(enhance_menu_select_row("2  user:stage_b"));
    tap(0x2E);
    CHECK(enhance_menu_select_row("Remove user:stage_b? A / Enter: yes"));
    tap(0x1B);
    CHECK(enhance_menu_is_open());
    CHECK(row_value("2  user:stage_b") != NULL);
    tap(0x2E);
    CHECK(enhance_menu_select_row("Remove user:stage_b? A / Enter: yes"));
    tap(0x0D);
    CHECK(row_value("2  user:stage_b") == NULL);
    chain_up();
    /* One stage: its parameters on the main list again. */
    CHECK(row_value("a one") && !strcmp(s_val, "1.5"));
    CHECK(enhance_menu_select_row("1  user:stage_a"));
    tap(0x2E);
    CHECK(strstr(enhance_menu_status(), "The last stage stays") != NULL);
    CHECK(row_value("1  user:stage_a") != NULL);

    /* Add: a preset that does not parse is refused; one that does goes
     * last. */
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("user:broken_one"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "does not parse") != NULL);
    CHECK(enhance_menu_select_row("user:stage_b"));
    tap(0x0D);
    CHECK(row_value("2  user:stage_b") != NULL);
    CHECK(!strcmp(selected_label(), "2  user:stage_b"));
    CHECK(strstr(enhance_menu_status(), "added") != NULL);

    /* Save writes the file. */
    tap(VK_F5);
    f = read_file(PROFILES "/mine.toml");
    CHECK(strstr(f, "user:stage_a") && strstr(f, "user:stage_b"));
    CHECK(strstr(f, "A1 = 1.5") != NULL);
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(read_file(CACHE "/slangp/mine.slangp")[0] != 0);

    /* Rename on the keyboard (D4): the host's text, in the player's
     * layout, types; Q and E and F5 are swallowed as keys (their text is
     * the ring's); Enter keeps it. No on-screen keys for a keyboard. */
    CHECK(enhance_menu_select_row("Rename"));
    tap(0x0D);
    CHECK(xbox_InputTextActive());
    CHECK(!enhance_menu_osk());
    for (int i = 0; i < 4; i++)
        tap(0x08);
    type_text("My ");
    tap('Q');
    tap('E');
    type_text("qe");
    tap(VK_F5);
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Shaders"));
    CHECK(row_value("Rename") && !strcmp(s_val, "My qe|"));
    tap(0x25);
    tap(0x2E);
    CHECK(row_value("Rename") && !strcmp(s_val, "My q|"));
    tap(0x0D);
    CHECK(!xbox_InputTextActive());
    CHECK(strstr(enhance_menu_status(), "Renamed to My q") != NULL);
    CHECK(row_value("Profile") && !strcmp(s_val, "My q"));
    /* The chain may still read the old composed file until a request
     * names the new one; then the old one goes. */
    CHECK(read_file(CACHE "/slangp/mine.slangp")[0] != 0);
    tap(VK_F5);
    f = read_file(PROFILES "/my-q.toml");
    CHECK(strstr(f, "name = \"My q\"") != NULL);
    CHECK(read_file(PROFILES "/mine.toml")[0] == 0);
    CHECK(read_file(CACHE "/slangp/mine.slangp")[0] != 0);
    CHECK(enhance_menu_select_row("Profile"));
    tap(0x27);
    CHECK(!strcmp(row_value("Profile"), "Off"));
    CHECK(read_file(CACHE "/slangp/mine.slangp")[0] == 0);
    tap(0x25);
    chain_up();
    CHECK(read_file(CACHE "/slangp/my-q.slangp")[0] != 0);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "profile = \"my-q\"") != NULL);

    /* Rename on the pad: the on-screen keyboard (D4) opens on q; A
     * types the focused key, the d-pad moves, X deletes; Shift gives one
     * capital; B cancels. */
    CHECK(enhance_menu_select_row("Rename"));
    press_a();
    CHECK(enhance_menu_osk());
    press_a();
    CHECK(row_value("Rename") && !strcmp(s_val, "My qq|"));
    /* The menu's global buttons are the editor's or nothing while it is
     * up: Y does not save, View does not ask to leave, L3 keeps the hints,
     * R3 is nothing; LB and RB move the text cursor, not the section. */
    {
        int pg = enhance_menu_page(), hints = enhance_menu_hints_inline();
        press_analog(XBOX_BUTTON_Y);
        press(XBOX_GAMEPAD_BACK);
        press(XBOX_GAMEPAD_LEFT_THUMB);
        press(XBOX_GAMEPAD_RIGHT_THUMB);
        CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0 && enhance_menu_osk());
        CHECK(enhance_menu_hints_inline() == hints);
        CHECK(row_value("Rename") && !strcmp(s_val, "My qq|"));
        press_analog(XBOX_BUTTON_WHITE);
        CHECK(row_value("Rename") && !strcmp(s_val, "My q|q"));
        press_analog(XBOX_BUTTON_BLACK);
        CHECK(row_value("Rename") && !strcmp(s_val, "My qq|"));
        CHECK(enhance_menu_page() == pg && enhance_menu_osk());
    }
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    press_a();
    CHECK(row_value("Rename") && !strcmp(s_val, "My qqw|"));
    press_analog(XBOX_BUTTON_X);
    CHECK(row_value("Rename") && !strcmp(s_val, "My qq|"));
    /* Down three rows: from w to the bottom row's Shift, then a capital
     * z. */
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press_a();
    press(XBOX_GAMEPAD_DPAD_UP);
    press_a();
    CHECK(row_value("Rename") && !strcmp(s_val, "My qqZ|"));
    /* Typed text from a keyboard puts the on-screen keys away. */
    type_text("y");
    CHECK(!enhance_menu_osk());
    CHECK(row_value("Rename") && !strcmp(s_val, "My qqZy|"));
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_B] = 255;
    advance(16);
    poll0();
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_B] = 0;
    advance(16);
    poll0();
    CHECK(strstr(enhance_menu_status(), "Rename cancelled") != NULL);
    CHECK(enhance_menu_is_open());
    CHECK(row_value("Profile") && !strcmp(s_val, "My q"));

    /* Save as new and Duplicate: unsaved copies, chosen; Delete of an
     * unsaved one leaves no file. */
    CHECK(enhance_menu_select_row("Save as new"));
    tap(0x0D);
    CHECK(row_value("Profile") && !strcmp(s_val, "Profile 1"));
    CHECK(enhance_menu_unsaved() > 0);
    CHECK(enhance_menu_select_row("Duplicate"));
    tap(0x0D);
    CHECK(row_value("Profile") && !strcmp(s_val, "Profile 1 copy"));
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Delete this profile? A / Enter: yes"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Deleted Profile 1 copy") != NULL);
    CHECK(!strcmp(row_value("Profile"), "Off"));

    /* Delete a saved one: its file and present.profile go at once. */
    CHECK(enhance_menu_select_row("Profile"));
    tap(0x25);
    tap(0x25);
    CHECK(!strcmp(row_value("Profile"), "My q"));
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Deleted My q") != NULL);
    CHECK(read_file(PROFILES "/my-q.toml")[0] == 0);
    CHECK(read_file(CACHE "/slangp/my-q.slangp")[0] == 0);
    f = read_file("config/config.toml");
    /* The key, not the word: shader_lib's path may hold "profile". */
    CHECK(strstr(f, "\nprofile =") == NULL);

    /* The fork: an edit on a bundled preset makes "<name> custom". */
    CHECK(enhance_menu_select_row("Profile"));
    for (int i = 0; i < 12 && strcmp(row_value("Profile"), "fsr"); i++)
        tap(0x27);
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("user:stage_a"));
    tap(0x0D);
    CHECK(row_value("Profile") && !strcmp(s_val, "fsr custom"));
    CHECK(strstr(enhance_menu_status(), "Now editing fsr custom") != NULL);
    CHECK(row_value("1  fsr") && row_value("2  user:stage_a"));
    /* F10 with the fork unsaved asks (D9a); Go Back keeps the menu. */
    open_menu();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    advance(160);
    tap(0x1B);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);

    /* The folder is read when the page opens: a file added meanwhile shows
     * at the next visit, and the unsaved profiles stay. */
    write_file(PROFILES "/later.toml", "version = 1\nname = \"Later\"\nstages = [\"fsr\"]\n");
    n0 = shader_edit_count();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(shader_edit_count() == n0 + 1);
    CHECK(!strcmp(row_value("Profile"), "fsr custom"));

    /* Reset to defaults: the picker to Off, the files stay. */
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(!strcmp(row_value("Profile"), "Off"));
    CHECK(read_file(PROFILES "/later.toml")[0] != 0);
    open_menu();

    remove(PROFILES "/later.toml");
    remove(PROFILES "/bad.toml");
    remove(PROFILES "/newer.toml");
    remove(PROFILES "/fsr-custom.toml");
    rmdir(PROFILES);
    remove(CACHE "/slangp/mine.slangp");
    remove(CACHE "/slangp/my-q.slangp");
    remove(CACHE "/slangp/~unsaved.slangp");   /* an unsaved profile's */
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
}

/* An env var holds the chain: every chain edit is refused, its row dimmed
 * with the var's name, and the request and the files stay as they were. */
static void test_profiles_forced(void)
{
    char req[64];
    int i, n0;

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\n"
                                      "stages = [\"user:stage_a\", \"user:stage_b\"]\n");
    set_env("RECOMP_PRESENT_PROFILE", "mine");
    start_with(CFG_PROF, NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    n0 = shader_edit_count();
    chain_up();
    for (int k = 0; k < 6; k++) {
        static const char *const rows[] = { "Save as new", "Duplicate", "Delete",
                                            "Rename",      "Add shader", "Profile" };
        i = row_index(rows[k]);
        CHECK(i >= 0 && strstr(enhance_menu_row_help(i), "Set by RECOMP_PRESENT_PROFILE"));
    }
    /* Move, Remove, Add, Save as new, Duplicate, Delete, Rename. */
    CHECK(enhance_menu_select_row("1  user:stage_a"));
    tap(0x27);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_PROFILE") != NULL);
    CHECK(row_value("1  user:stage_a") && row_value("2  user:stage_b"));
    tap(0x2E);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_PROFILE") != NULL);
    CHECK(!enhance_menu_select_row("Remove user:stage_a? A / Enter: yes"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Move down"));
    i = enhance_menu_selected();
    CHECK(strstr(enhance_menu_row_help(i), "Set by RECOMP_PRESENT_PROFILE") != NULL);
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_PROFILE") != NULL);
    CHECK(enhance_menu_select_row("Remove"));
    tap(0x0D);
    CHECK(!enhance_menu_select_row("Remove user:stage_a? A / Enter: yes"));
    tap(0x1B);
    CHECK(row_value("1  user:stage_a") && row_value("2  user:stage_b"));
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_PROFILE") != NULL);
    CHECK(enhance_menu_select_row("Save as new"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Duplicate"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    tap(0x0D);
    CHECK(enhance_menu_select_row("Rename"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_PROFILE") != NULL);
    CHECK(row_value("Rename") && !strcmp(s_val, "Mine"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    CHECK(shader_edit_count() == n0);
    CHECK(!shader_edit_dirty(shader_edit_active()));
    CHECK(read_file(PROFILES "/mine.toml")[0] != 0);
    CHECK(nv2a_present_chain_requested_profile(req, sizeof req) && !strcmp(req, "mine"));
    open_menu();

    /* RECOMP_PRESENT_SHADER the same, on a bundled preset. */
    set_env("RECOMP_PRESENT_PROFILE", NULL);
    set_env("RECOMP_PRESENT_SHADER", "fsr");
    start_with(CFG_PROF, NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "fsr"));
    chain_up();
    CHECK(enhance_menu_select_row("Save as new"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_SHADER") != NULL);
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Set by RECOMP_PRESENT_SHADER") != NULL);
    CHECK(row_value("Profile") && !strcmp(s_val, "fsr"));
    nv2a_present_chain_requested(req, sizeof req);
    CHECK(!strcmp(req, "fsr"));
    open_menu();
    set_env("RECOMP_PRESENT_SHADER", NULL);

    remove(PROFILES "/mine.toml");
    rmdir(PROFILES);
    remove(CACHE "/slangp/mine.slangp");
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
}

/* start_with under a per-title file, T1/config.toml over config.toml. */
static void start_titled(const char *user, const char *title)
{
    MKDIR("T1");
    write_file("T1/config.toml", title);
    write_file("config/config.toml", user);
    xbox_mod_shutdown();
    enhance_menu_reset_for_test();
    nv2a_present_chain_params_reset_for_test();
    xbox_InputSetBackend(&k_fake);
    xbox_InputKeysClear();
    pad_clear();
    xbox_mod_register_table(NULL);
    capture_begin();
    xbox_enhance_init(".", "T1");
    capture_end();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
    poll0();
}

/* Delete takes present.profile out of every file that names the profile,
 * not only the one Save writes; one it cannot write is named in the
 * status. */
static void test_profiles_delete_layers(void)
{
    static const char mine[] = "version = 1\nname = \"Mine\"\nstages = [\"fsr\"]\n";
    const char *f;

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/mine.toml", mine);
    start_titled(CFG_PROF "profile = \"mine\"\n", ARMED "[present]\nprofile = \"mine\"\n");
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    tap(0x0D);
    CHECK(!strcmp(enhance_menu_status(), "Deleted Mine"));
    CHECK(read_file(PROFILES "/mine.toml")[0] == 0);
    f = read_file("T1/config.toml");
    CHECK(strstr(f, "profile =") == NULL);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "\nprofile =") == NULL);
    CHECK(strstr(f, "shader_lib") != NULL);
    open_menu();

#ifndef _WIN32
    /* The user file under the title file, in a folder it cannot write. */
    write_file(PROFILES "/mine.toml", mine);
    start_titled(CFG_PROF "profile = \"mine\"\n", ARMED);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    chmod("config", 0555);
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    tap(0x0D);
    chmod("config", 0755);
    f = enhance_menu_status();
    CHECK(strstr(f, "Deleted Mine; present.profile still names it in ") != NULL);
    CHECK(strstr(f, "config.toml") != NULL);
    CHECK(read_file(PROFILES "/mine.toml")[0] == 0);
    CHECK(strstr(read_file("config/config.toml"), "\nprofile = \"mine\"") != NULL);
    open_menu();
#endif

    remove("T1/config.toml");
    rmdir("T1");
    rmdir(PROFILES);
    remove(CACHE "/slangp/mine.slangp");
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
}

/* The start's profile request waits for the first present. The Shaders
 * page opened before it loads the file's values at its own first request;
 * opened after, the store's (edited) values stand. */
static void test_profiles_early(void)
{
    float v = 0;

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/early.toml", "version = 1\nname = \"Early\"\n"
                                       "stages = [\"user:stage_a\"]\n[params.stage_a]\nA1 = 1.5\n");
    start_with(CFG_PROF "profile = \"early\"\n", NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Early"));
    CHECK(!nv2a_present_chain_profile_value_get("early", "A1", &v));
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("user:stage_b"));
    tap(0x0D);
    CHECK(row_value("2  user:stage_b") != NULL);
    CHECK(nv2a_present_chain_profile_value_get("early", "A1", &v) && v == 1.5f);
    open_menu();

    /* After the first present: an edit on the page survives the next
     * request. */
    start_with(CFG_PROF "profile = \"early\"\n", NULL);
    chain_up();
    CHECK(nv2a_present_chain_profile_value_get("early", "A1", &v) && v == 1.5f);
    nv2a_present_chain_profile_value_load("early", "A1", 2.5f);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("user:stage_b"));
    tap(0x0D);
    CHECK(row_value("2  user:stage_b") != NULL);
    CHECK(nv2a_present_chain_profile_value_get("early", "A1", &v) && v == 2.5f);
    open_menu();

    remove(PROFILES "/early.toml");
    rmdir(PROFILES);
    remove(CACHE "/slangp/early.slangp");
    remove(CACHE "/slangp/~unsaved.slangp");
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
}

/* A long chain error on the Chain header is cut to the room the label
 * leaves: drawn whole from the right edge, it ran over "Chain" and out of
 * the panel (seen on Metal with a missing stage's path). */
static uint32_t premul_of(mu_Color c)
{
    unsigned char b[4] = { (unsigned char)((c.r * c.a + 127) / 255),
                           (unsigned char)((c.g * c.a + 127) / 255),
                           (unsigned char)((c.b * c.a + 127) / 255), c.a };
    uint32_t v;
    memcpy(&v, b, 4);
    return v;
}

static void test_profiles_long_error(void)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    const struct nv2a_ovl_list *l;
    uint32_t bad = premul_of(t->bad), accent = premul_of(t->accent);
    float bad_y = 1e9f, bad_x = 1e9f, label_x = -1e9f;

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/far.toml",
               "version = 1\nname = \"Far\"\nstages = [\"user:stage_a\", \"shaders/"
               "MW-a-preset-named-WIDE-MMMMWWWWMMMMWWWWMMMMWWWWMMMMWWWWMMMMWWWW.slangp\"]\n");
    start_with(CFG_PROF "profile = \"far\"\n", NULL);
    chain_up();
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Chain") && strstr(s_val, "MW-a-preset-named-WIDE") != NULL);
    enhance_menu_draw(100000);
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(l != NULL && l->nvtx > 0);
    for (uint32_t i = 0; l && i < l->nvtx; i++)
        if (l->vtx[i].rgba == bad && l->vtx[i].y < bad_y)
            bad_y = l->vtx[i].y;
    /* The topmost red text is the header's; "Chain" sits on its line. */
    for (uint32_t i = 0; l && i < l->nvtx; i++) {
        const struct nv2a_ovl_vtx *v = &l->vtx[i];
        if (v->y < bad_y - 2 || v->y > bad_y + 10)
            continue;
        if (v->rgba == bad && v->x < bad_x)
            bad_x = v->x;
        if (v->rgba == accent && v->x > label_x)
            label_x = v->x;
    }
    CHECK(label_x > 0);
    CHECK(bad_x > label_x);
    open_menu();

    remove(PROFILES "/far.toml");
    rmdir(PROFILES);
    remove(CACHE "/slangp/far.slangp");
    remove(CACHE "/slangp/~unsaved.slangp");
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
}

static uint32_t sum_of(const struct nv2a_ovl_list *l)
{
    return nv2a_overlay_list_sum(l->vtx, l->nvtx, l->idx, l->nidx, l->cmd, l->ncmd);
}

static void test_pages(void)
{
    /* Render, Shaders, Pack, Audio, Game, Mods, Stats, Controls, Debug,
     * Saves, Recordings, Files. Saves with no title yet: its rows hold no dates;
     * Recordings with no folder yet: no file rows. RECOMP_PB_BACKEND is
     * unset, so the backend is this build's default, cpu (pb_backend.h):
     * Render's AO rows say they do nothing, Pack says ignored, Debug names
     * cpu. Debug lists every RECOMP_TRACE channel, so a new channel moves
     * its sum alone (overlay-menu-rework P4's `overlay`, gles-backend P0's
     * `pb_census`, the glyph pages' `glyphs`). P4's Menu colours
     * row lengthens Render: its scrollbar's thumb is shorter. Files gains the
     * launch page's switch (prelaunch-screen). The Start section shows only
     * while the launch page runs: not drawn here. Pack's Hits row names the
     * level-0 hits too. Debug gains tilt-steering's `tilt`
     * channel, then input-wheel's `joy`, then wheel-page-ffb's `ffb`.
     * Controls is unchanged: with no joystick listed and none bound, its
     * wheels group is not shown. */
    /* coop-p1-lockstep: the rail's Netplay entry moves every page's
     * section toolbar; Netplay itself is pinned too (index 14, after the
     * unshown Start and Wheel). coop-net-stats adds its Connection strip
     * row to Netplay, coop-p4-fullscreen-view its Own full-screen view row,
     * coop-pacing its Adaptive delay row; Debug gains coop-pacing's
     * `net_pace` channel. net-lan-discovery adds the Find games on this
     * network row (the stub's discovery is off, so no host list); its
     * default off (review round 1) drops the row's changed mark. */
    static const uint32_t k_sum[15] = {
        0x933B58F1u, 0x0E4F71D9u, 0xAA64681Bu, 0xBC5905C0u, 0xDB7FC15Fu, 0xA9842AD8u,
        0xD96A8876u, 0x2F3BDE1Cu, 0xCFA49530u, 0x459C781Du, 0x2B0A8512u, 0x67BAC9DDu,
        0u, 0u, 0x3E169088u };
    /* Files shows Open exports folder only off Game Mode. Pack with a pack
     * loaded: with none it names the packs folder, an absolute path that
     * moves with the build folder. */
    set_env("RECOMP_HOST_GAMESCOPE", NULL);
    MKDIR("textures");
    write_menu_pack("textures/sum.pack");
    start_with(ARMED "[textures]\npack = \"sum.pack\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_is_open());
    for (int p = 0; p < enhance_menu_page_count(); p++) {
        const struct nv2a_ovl_list *l;
        uint32_t want = p < 15 ? k_sum[p] : 0;  /* a page after Netplay lands unpinned */
        /* Start shows only while the launch page runs (test_prelaunch). */
        if (!enhance_menu_page_shown(p))
            continue;
        CHECK(enhance_menu_set_page(enhance_menu_page_name(p)));
        enhance_menu_draw(100000);
        l = nv2a_overlay_acquire(NV2A_OVL_MENU);
        CHECK(l != NULL);
        if (!l)
            continue;
        CHECK(l->ncmd > 0 && l->sum == sum_of(l));
        /* A page with no pin fails: --pin prints every sum to pin a new
         * or changed page. The sum is over positions quantised to 1/16 px
         * (nv2a_overlay_list_sum), so a compiler's last float bit or a
         * host's libm does not move it; only a layout change does. */
        if (s_pin)
            printf("page %s = 0x%08X\n", enhance_menu_page_name(p), l->sum);
        else if (l->sum != want) {
            s_fail++;
            fprintf(stderr, "FAIL page %s: 0x%08X, want 0x%08X%s\n", enhance_menu_page_name(p),
                    l->sum, want, want ? "" : " (unpinned: run with --pin)");
        }
    }
    open_menu();
    CHECK(!(nv2a_overlay_visible() & (1u << NV2A_OVL_MENU)));
    remove("textures/sum.pack");
    start_with(ARMED, NULL);
    nv2a_tex_pack_unload();
}

/* The library in force for every other test: the stand-in, loaded once,
 * under a presenter that says it runs chains (Metal and D3D11 do at init). */
static void shaders_supported(void)
{
    nv2a_present_chain_lib_reset_for_test();
    nv2a_present_chain_set_lib(FAKE_LRS_PARAMS);
    CHECK(nv2a_present_chain_lib() != NULL);
    nv2a_present_chain_host("test");
}

static int page_index(const char *name)
{
    for (int p = 0; p < enhance_menu_page_count(); p++)
        if (!strcmp(enhance_menu_page_name(p), name))
            return p;
    return -1;
}

/* Shaders hidden where none can run (the user, 2026-10-29). */
static void test_shaders_hidden(void)
{
    const char *out;
    int sp = page_index("Shaders");

    /* Supported with no shader: the page stays, for its picker. */
    start_with(ARMED, NULL);
    open_menu();
    CHECK(enhance_menu_page_shown(sp));
    CHECK(enhance_menu_set_page("Shaders"));
    open_menu();

    /* The library does not load (as on a Windows without D3DX9). */
    nv2a_present_chain_lib_reset_for_test();
    nv2a_present_chain_host("test");
    start_with(ARMED "[present]\nshader = \"crt-lottes\"\n"
               "shader_lib = \"no-such-librashader.bin\"\n", NULL);
    capture_begin();
    open_menu();
    out = capture_end();
    CHECK(enhance_menu_is_open());
    CHECK(strstr(out, "[SHADER] the menu's Shaders page is hidden: librashader not found") != NULL);
    CHECK(!enhance_menu_page_shown(sp));
    CHECK(!enhance_menu_set_page("Shaders"));
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Render"));
    /* The picker is not moved to Render. */
    CHECK(row_value("Profile") == NULL);
    tap('E');
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Pack"));
    tap('Q');
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Render"));
    tap('Q');
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Files"));
    tap('E');
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Render"));
    /* Said once: a second open is quiet. */
    open_menu();
    capture_begin();
    open_menu();
    out = capture_end();
    CHECK(enhance_menu_is_open() && !strstr(out, "Shaders page is hidden"));
    open_menu();

    /* The library loads, but no presenter runs chains (the SDL renderer,
     * the CPU rasteriser's window on Windows). */
    nv2a_present_chain_lib_reset_for_test();
    start_with(ARMED "[present]\nshader_lib = \"" FAKE_LRS_PARAMS "\"\n", NULL);
    capture_begin();
    open_menu();
    out = capture_end();
    CHECK(strstr(out, "Shaders page is hidden: this presenter runs no shader chain") != NULL);
    CHECK(!enhance_menu_set_page("Shaders"));
    open_menu();

    shaders_supported();
}

/* Opening the menu never loads librashader: it runs on the title's pad
 * thread, and under Proton the Deck's pad went dead once the library
 * loaded at the first open. The page shows while the file is
 * there; the library loads when a shader is chosen, and a file that then
 * fails to load hides the page from the next open. */
static void test_shaders_no_load_on_open(void)
{
    char bad[1024];
    const char *out;
    FILE *f;
    int sp = page_index("Shaders");

    nv2a_present_chain_lib_reset_for_test();
    nv2a_present_chain_host("test");
    start_with(ARMED "[present]\nshader_lib = \"" FAKE_LRS_PARAMS "\"\n", NULL);
    capture_begin();
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    open_menu();
    open_menu();
    out = capture_end();
    CHECK(enhance_menu_page_shown(sp));
    CHECK(!strstr(out, "librashader ABI"));
    CHECK(!strstr(out, "Shaders page is hidden"));
    open_menu();
    /* The same library, asked for by a backend, does load (and says so). */
    capture_begin();
    CHECK(nv2a_present_chain_lib() != NULL);
    out = capture_end();
    CHECK(strstr(out, "librashader ABI") != NULL);

    /* A file that is there but no library: shown until a load fails. A
     * relative shader_lib is under the exe's folder. */
    snprintf(bad, sizeof bad, "%s/not_librashader.bin", recomp_exe_dir());
    f = fopen(bad, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs("not a library\n", f);
        fclose(f);
    }
    nv2a_present_chain_lib_reset_for_test();
    nv2a_present_chain_host("test");
    start_with(ARMED "[present]\nshader_lib = \"not_librashader.bin\"\n", NULL);
    capture_begin();
    open_menu();
    out = capture_end();
    CHECK(enhance_menu_page_shown(sp));
    CHECK(!strstr(out, "present.shader off"));
    open_menu();
    capture_begin();
    CHECK(nv2a_present_chain_lib() == NULL);
    open_menu();
    out = capture_end();
    CHECK(strstr(out, "Shaders page is hidden: librashader failed to load") != NULL);
    CHECK(!enhance_menu_page_shown(sp));
    open_menu();
    remove(bad);

    shaders_supported();
}

/* Choosing a profile before the library has loaded loads nothing on the
 * menu's (the pad's) thread: the request waits for the present thread,
 * whose first describe loads it, then the chain and its names are there. */
static void test_shaders_pick_no_load(void)
{
    const char *out;

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\n"
                                      "stages = [\"user:stage_a\", \"user:stage_b\"]\n"
                                      "[params.stage_a]\nA1 = 1.5\n");
    nv2a_present_chain_lib_reset_for_test();
    nv2a_present_chain_host("test");
    start_with(CFG_PROF, NULL);
    capture_begin();
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(enhance_menu_select_row("Profile"));
    tap(0x27);   /* a bundled preset, then back */
    tap(0x25);
    tap(0x25);   /* Off wraps to Mine */
    CHECK(!strcmp(row_value("Profile"), "Mine"));
    CHECK(enhance_menu_select_row("1  user:stage_a"));
    tap(0x0D);   /* the stage's list reads its names */
    tap(0x1B);
    out = capture_end();
    CHECK(!strstr(out, "librashader ABI"));
    CHECK(nv2a_present_chain_lib_state() == 0);
    CHECK(nv2a_present_chain_wanted());

    /* The present thread: its next present runs the request, which loads. */
    capture_begin();
    nv2a_present_chain_gen();
    out = capture_end();
    CHECK(strstr(out, "librashader ABI") != NULL);
    CHECK(nv2a_present_chain_lib_state() == 1);
    chain_up();
    CHECK(row_value("Chain") && !strcmp(row_value("Chain"), "2 passes"));
    CHECK(row_value("a one") == NULL);   /* stage_a's names are known now */
    CHECK(row_value("orphan") != NULL);
    open_menu();
    if (enhance_menu_is_open() && enhance_menu_dialog() >= 0) {
        advance(160);
        tap(0x0D);
    }

    remove(PROFILES "/mine.toml");
    rmdir(PROFILES);
    remove(CACHE "/slangp/mine.slangp");
    remove(CACHE "/slangp/~unsaved.slangp");
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
    shaders_supported();
}

/* Save under a root whose folders do not exist yet makes all of them (N7). */
static void test_save_deep(void)
{
    const char *f;
    remove("deep/a/b/config/config.toml");
    rmdir("deep/a/b/config");
    rmdir("deep/a/b");
    rmdir("deep/a");
    rmdir("deep");
    set_env("RECOMP_MENU", "1");
    start_with(NULL, NULL);
    xbox_mod_shutdown();
    enhance_menu_reset_for_test();
    capture_begin();
    xbox_enhance_init("deep/a/b", NULL);
    capture_end();
    poll0();
    open_menu();
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x27);
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Saved 1 change") != NULL);
    f = read_file("deep/a/b/config/config.toml");
    CHECK(strstr(f, "filter = \"linear\"") != NULL);
    open_menu();
    set_env("RECOMP_MENU", NULL);
    remove("deep/a/b/config/config.toml");
    rmdir("deep/a/b/config");
    rmdir("deep/a/b");
    rmdir("deep/a");
    rmdir("deep");
}

/* A Save that leaves keys out for [table]s in a config under a long path
 * (a macOS ~/Library/Application Support/... one) names every key in the
 * log, and the status line gives the count. */
#define LONGROOT "lr_Library_Application_Support_with_a_long_user_name_and_a_game_folder" \
                 "_name_that_runs_on_well_past_what_the_old_buffer_held_xx"
static void test_save_tables(void)
{
    const char *f, *log;
    MKDIR(LONGROOT);
    MKDIR(LONGROOT "/config");
    write_file(LONGROOT "/config/config.toml",
               ARMED "[mods.testmod]\nx = 1\n[mods.plainmod]\ny = 1\n");
    xbox_mod_shutdown();
    enhance_menu_reset_for_test();
    nv2a_overlay_reset_for_test();
    xbox_InputSetBackend(&k_fake);
    xbox_InputKeysClear();
    pad_clear();
    xbox_mod_register_table(k_mods);
    capture_begin();
    xbox_enhance_init(LONGROOT, NULL);
    capture_end();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
    poll0();
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("testmod"));
    tap(0x25);
    CHECK(enhance_menu_select_row("plainmod"));
    tap(0x27);
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x27);
    capture_begin();
    tap(VK_F5);
    log = capture_end();
    CHECK(strstr(enhance_menu_status(), "Saved; 2 keys left out") != NULL);
    CHECK(strstr(log, "2 keys left out") != NULL);
    CHECK(strstr(log, "mods.testmod is the table [mods.testmod]") != NULL);
    CHECK(strstr(log, "; mods.plainmod is the table [mods.plainmod]; write its keys flat"
                      " under [mods] (left as it is)\n") != NULL);
    f = read_file(LONGROOT "/config/config.toml");
    CHECK(strstr(f, "filter = \"linear\"") != NULL);
    CHECK(strstr(f, "testmod = ") == NULL && strstr(f, "plainmod = ") == NULL);
    open_menu();
    remove(LONGROOT "/config/config.toml");
    rmdir(LONGROOT "/config");
    rmdir(LONGROOT);
}

/* A title's STAGE item keeps its row as before the descriptor classes:
 * its label, its value and its class. */
static const char *const k_gm_lv[] = { "near", "far", NULL };
static const struct enhance_item k_gm_stage = {
    "fx.lod", "Draw distance", "Game", ENHANCE_ITEM_CHOICE, k_gm_lv, 0, 0, 0, NULL,
    NULL, NULL, ENHANCE_LIVE_STAGE, 0, "near", NULL, NULL
};
static void test_stage_row(void)
{
    int i;
    start_with(ARMED, NULL);
    CHECK(enhance_menu_add(&k_gm_stage));
    open_menu();
    CHECK(enhance_menu_set_page("Game"));
    i = row_index("Draw distance");
    CHECK(i >= 0 && enhance_menu_row_live(i) == ENHANCE_LIVE_STAGE);
    CHECK(row_value("Draw distance") && !strcmp(s_val, "near"));
    CHECK(enhance_menu_select_row("Draw distance"));
    tap(0x27);
    CHECK(row_value("Draw distance") && !strcmp(s_val, "far"));
    CHECK(pending_has("fx.lod", "\"far\""));
    CHECK(enhance_menu_row_live(-1) == -1);
    open_menu();
}

/* ---- D10 badges, revert, the D9a dialog, the footer keys -------------- */

static int row_at(const char *label)
{
    char l[96];
    int n = enhance_menu_rows();
    for (int i = 0; i < n; i++) {
        enhance_menu_row(i, l, sizeof l, NULL, 0, NULL);
        if (!strcmp(l, label))
            return i;
    }
    return -1;
}

#define ST_U ENHANCE_ROW_UNSAVED
#define ST_N ENHANCE_ROW_NONDEFAULT
#define ST_F ENHANCE_ROW_FORCED
static int state_of(const char *label) { return enhance_menu_row_state(row_at(label)); }

/* A game's code default (enhance_cfg_set_code_default) is the menu's stock:
 * present.pacing set to spin, as a Windows build does. Sleep, then, is a
 * change that is saved and survives the next start; spin and Reset go back
 * to it and drop the key. */
static void test_code_default(void)
{
    const char *f;
    CHECK(enhance_cfg_set_code_default("present.pacing", "spin"));
    start_with(ARMED, k_mods);
    CHECK(s_pacing == 0);                       /* the init applied it */
    open_menu();
    CHECK(row_value("Frame pacing") && !strcmp(row_value("Frame pacing"), "spin"));
    CHECK(!(state_of("Frame pacing") & (ST_U | ST_N)));
    CHECK(enhance_menu_select_row("Frame pacing"));
    tap(0x27);
    CHECK(!strcmp(row_value("Frame pacing"), "sleep"));
    CHECK(s_pacing == 1);
    CHECK(state_of("Frame pacing") & ST_N);
    {
        const char *keys[4], *vals[4];
        int n = enhance_menu_pending(keys, vals, 4);
        CHECK(n == 1 && !strcmp(keys[0], "present.pacing") && !strcmp(vals[0], "\"sleep\""));
    }
    tap(VK_F5);
    CHECK(strstr(enhance_menu_status(), "Saved 1 change") != NULL);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "pacing = \"sleep\"") != NULL);
    open_menu();

    /* The next start sleeps; back to spin drops the key. */
    start_with(read_file("config/config.toml"), k_mods);
    CHECK(s_pacing == 1);
    open_menu();
    CHECK(!strcmp(row_value("Frame pacing"), "sleep"));
    CHECK(enhance_menu_select_row("Frame pacing"));
    tap(0x25);
    CHECK(!strcmp(row_value("Frame pacing"), "spin"));
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "pacing") == NULL);
    open_menu();

    /* Reset to defaults goes to the code default, not the item's sleep. */
    start_with(ARMED "[present]\npacing = \"sleep\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(!strcmp(row_value("Frame pacing"), "spin"));
    CHECK(s_pacing == 0);
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "pacing") == NULL);
    open_menu();

    CHECK(enhance_cfg_set_code_default("present.pacing", NULL));
    start_with(ARMED, k_mods);
    CHECK(s_pacing == 1);                       /* the toolkit's sleep again */
}

/* A bool code default: true or false only, as the file spells it. Reset
 * goes back to it, not to the item's own false. */
static void test_code_default_bool(void)
{
    CHECK(enhance_cfg_set_code_default("present.fullscreen", "true"));
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(row_value("Fullscreen") && !strcmp(row_value("Fullscreen"), "true"));
    CHECK(!(state_of("Fullscreen") & (ST_U | ST_N)));
    CHECK(enhance_menu_select_row("Fullscreen"));
    tap(0x0D);
    CHECK(!strcmp(row_value("Fullscreen"), "false"));
    CHECK(state_of("Fullscreen") & ST_N);
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "fullscreen = false") != NULL);
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(!strcmp(row_value("Fullscreen"), "true"));
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "fullscreen") == NULL);
    open_menu();

    /* "on" is the menu's spelling, not the file's: ignored, as the lookup
     * ignores it. */
    CHECK(enhance_cfg_set_code_default("present.fullscreen", "on"));
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(!strcmp(row_value("Fullscreen"), "false"));
    CHECK(!(state_of("Fullscreen") & ST_N));
    open_menu();
    CHECK(enhance_cfg_set_code_default("present.fullscreen", NULL));
    start_with(ARMED, k_mods);
}

/* config.default.toml beats a game's code default, in the stock value too. */
static void test_code_default_under_defaults(void)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/config.default.toml", recomp_exe_dir());
    write_file(path, "[present]\npacing = \"sleep\"\n");
    CHECK(enhance_cfg_set_code_default("present.pacing", "spin"));
    start_with(ARMED, k_mods);
    CHECK(s_pacing == 1);
    open_menu();
    CHECK(!strcmp(row_value("Frame pacing"), "sleep"));
    CHECK(!(state_of("Frame pacing") & ST_N));
    CHECK(enhance_menu_select_row("Frame pacing"));
    tap(0x25);
    CHECK(!strcmp(row_value("Frame pacing"), "spin"));
    CHECK(state_of("Frame pacing") & ST_N);
    {
        const char *keys[4], *vals[4];
        int n = enhance_menu_pending(keys, vals, 4);
        CHECK(n == 1 && !strcmp(keys[0], "present.pacing") && !strcmp(vals[0], "\"spin\""));
    }
    enhance_menu_revert();
    open_menu();
    CHECK(enhance_cfg_set_code_default("present.pacing", NULL));
    remove(path);
}

/* D10 cases 1-7: "unsaved" is against the saved value, "non-default"
 * against stock, and an env-forced row is neither changeable nor unsaved. */
static void test_badges(void)
{
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_select_row("Render scale"));
    CHECK(state_of("Render scale") == 0);                       /* 1 fresh */
    tap(0x27);
    CHECK(state_of("Render scale") == (ST_U | ST_N));           /* 2 set */
    tap(VK_F5);
    CHECK(state_of("Render scale") == ST_N);                    /* 3 saved */
    CHECK(enhance_menu_unsaved() == 0);
    tap(0x27);
    CHECK(state_of("Render scale") == (ST_U | ST_N));
    tap(0x25);
    CHECK(!strcmp(row_value("Render scale"), "2"));
    CHECK(state_of("Render scale") == ST_N);                    /* 4 back */
    CHECK(enhance_menu_unsaved() == 0);
    tap(0x2E);                                                  /* Delete: clear */
    CHECK(!strcmp(row_value("Render scale"), "1"));
    CHECK(state_of("Render scale") == ST_U);                    /* 5 cleared */
    CHECK(strstr(enhance_menu_status(), "reset to default (1)") != NULL);
    enhance_menu_revert();
    CHECK(!strcmp(row_value("Render scale"), "2"));
    CHECK(state_of("Render scale") == ST_N);                    /* 6 revert */
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());

    /* 7: forced by the environment. */
    set_env("RECOMP_PRESENT_FILTER", "linear");
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_select_row("Scaling filter"));
    CHECK(state_of("Scaling filter") == (ST_F | ST_N));
    tap(0x27);
    tap(0x2E);
    CHECK(!(state_of("Scaling filter") & ST_U));
    CHECK(strstr(enhance_menu_status(), "Set by") != NULL);
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());
    set_env("RECOMP_PRESENT_FILTER", NULL);
}

/* Revert per kind: a value, a mod toggle and a binding go back to the
 * saved state through set(), and each leaves unsaved at 0. */
static void test_revert(void)
{
    const char *t[2] = { "F6", "F7" };
    const char *back[1] = { "F6" };
    int poke;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_select_row("Scaling filter"));
    tap(0x27);
    CHECK(!strcmp(row_value("Scaling filter"), "linear"));
    flip();
    CHECK(nv2a_host_opts()->present_filter == 1);
    CHECK(enhance_menu_unsaved() == 1);
    enhance_menu_revert();
    flip();
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!strcmp(row_value("Scaling filter"), "nearest"));
    CHECK(nv2a_host_opts()->present_filter == 0);   /* set() saw the saved value */

    /* A mod toggle. */
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(enhance_menu_select_row("testmod"));
    tap(0x25);
    CHECK(!xbox_mod_enabled(0));
    CHECK(enhance_menu_unsaved() == 1);
    CHECK(state_of("testmod") & ST_U);
    enhance_menu_revert();
    CHECK(xbox_mod_enabled(0));
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!(state_of("testmod") & ST_U));

    /* A binding: changed, reverted; changed and put back by hand is clean. */
    CHECK(enhance_menu_set_page("Controls"));
    poke = enhance_action_find("testmod.poke");
    CHECK(poke >= 0);
    enhance_action_set_bindings(poke, t, 2);
    CHECK(enhance_menu_unsaved() == 1);
    CHECK(state_of("Poke") == (ST_U | ST_N));
    enhance_menu_revert();
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!strcmp(row_value("Poke"), "F6"));
    CHECK(state_of("Poke") == 0);
    enhance_action_set_bindings(poke, t, 2);
    enhance_action_set_bindings(poke, back, 1);
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(state_of("Poke") == 0);

    /* The same through the menu's capture (action_set): F7 added, all
     * cleared, F6 captured again leaves the row clean. */
    CHECK(enhance_menu_select_row("Poke"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap(VK_F7);
    CHECK(!strcmp(row_value("Poke"), "F6, F7"));
    CHECK(enhance_menu_unsaved() == 1);
    tap(0x2E);
    CHECK(!strcmp(row_value("Poke"), "none"));
    CHECK(enhance_menu_unsaved() == 1);
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap(0x75);  /* F6 */
    CHECK(!enhance_menu_capturing());
    CHECK(!strcmp(row_value("Poke"), "F6"));
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(state_of("Poke") == 0);
    advance(16);
    poll0();
    open_menu();
    CHECK(!enhance_menu_is_open());

    /* An off-grid value as loaded: within half a step of what the item
     * shows, so it is clean, and a step there and back stays clean. */
    start_with(ARMED "[render]\nscale = 2.4\n", k_mods);
    open_menu();
    CHECK(enhance_menu_select_row("Render scale"));
    CHECK(!(state_of("Render scale") & ST_U));
    CHECK(enhance_menu_unsaved() == 0);
    tap(0x27);
    CHECK(enhance_menu_unsaved() == 1);
    tap(0x25);
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());
}

static void change_scale_at(int line)
{
    int ok = enhance_menu_set_page("Render") && enhance_menu_select_row("Render scale");
    tap(0x27);
    ok = ok && enhance_menu_unsaved() == 1;
    if (!ok)
        fprintf(stderr, "change_scale failed from line %d\n", line);
    CHECK(ok);
}
#define change_scale() change_scale_at(__LINE__)

static void shift_esc(void)
{
    xbox_InputKeyEvent(0x10, 1);
    tap(0x1B);
    xbox_InputKeyEvent(0x10, 0);
}

static void pad_tap(WORD w)
{
    hold_btn(w, 1);
    advance(16);
    poll0();
    hold_btn(w, 0);
    advance(16);
    poll0();
}

static void hold_b(int on) { f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_B] = on ? 255 : 0; }

static void pad_b(void)
{
    hold_b(1);
    advance(16);
    poll0();
    hold_b(0);
    advance(16);
    poll0();
}

/* Revert on the Shaders page: a preset override, and through
 * shader_edit_revert() a rename, an unsaved New, a fork and the choice.
 * Then the dialog's deleted-profile line, and a Cmd+S typed into a name. */
static void test_revert_shaders(void)
{
    int n0;
    float v = 0;

    /* A preset override goes back to the saved value. */
    start_with(ARMED "[present]\nshader = \"crt-lottes\"\nshader_lib = \"" FAKE_LRS_PARAMS "\"\n"
               "[present.shader_params.crt-lottes]\nwarpX = 0.03\n", NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    chain_built();
    flip();
    CHECK(row_value("warpX") && !strcmp(s_val, "0.03"));
    CHECK(enhance_menu_select_row("warpX"));
    tap(0x27);
    CHECK(!strcmp(row_value("warpX"), "0.04"));
    CHECK(enhance_menu_unsaved() == 1);
    enhance_menu_revert();
    flip();
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(row_value("warpX") && !strcmp(s_val, "0.03"));
    CHECK(nv2a_present_chain_param_get("warpX", &v) && v > 0.0299f && v < 0.0301f);
    open_menu();
    CHECK(!enhance_menu_is_open());
    nv2a_present_chain_params_clear();

    MKDIR(PROFILES);
    MKDIR(CACHE);
    MKDIR(CACHE "/slangp");
    s_cache_root = CACHE;
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\n"
                                      "stages = [\"user:stage_a\", \"user:stage_b\"]\n");
    start_with(CFG_PROF "profile = \"mine\"\n", NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    chain_up();
    n0 = shader_edit_count();
    CHECK(enhance_menu_unsaved() == 0);

    /* The choice. */
    CHECK(enhance_menu_select_row("Profile"));
    tap(0x27);
    CHECK(strcmp(row_value("Profile"), "Mine"));
    CHECK(enhance_menu_unsaved() > 0);
    enhance_menu_revert();
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    CHECK(enhance_menu_unsaved() == 0);

    /* A rename, with a Cmd+S typed while the name is open: it is spent
     * there, not a Save once the name ends. */
    CHECK(enhance_menu_select_row("Rename"));
    tap(0x0D);
    for (int i = 0; i < 4; i++)
        tap(0x08);
    type_text("Z");
    xbox_InputShortcutPost('S');
    advance(16);
    poll0();
    tap(0x0D);
    advance(16);
    poll0();
    CHECK(row_value("Profile") && !strcmp(s_val, "Z"));
    CHECK(enhance_menu_unsaved() > 0);
    CHECK(read_file(PROFILES "/z.toml")[0] == 0);
    enhance_menu_revert();
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    CHECK(row_value("Rename") && !strcmp(s_val, "Mine"));
    CHECK(enhance_menu_unsaved() == 0);

    /* An unsaved New goes. */
    CHECK(enhance_menu_select_row("Save as new"));
    tap(0x0D);
    CHECK(row_value("Profile") && !strcmp(s_val, "Profile 1"));
    CHECK(shader_edit_count() == n0 + 1);
    enhance_menu_revert();
    CHECK(shader_edit_count() == n0);
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    CHECK(enhance_menu_unsaved() == 0);

    /* A fork of a bundled preset goes, and the choice comes back. */
    CHECK(enhance_menu_select_row("Profile"));
    for (int i = 0; i < 12 && strcmp(row_value("Profile"), "fsr"); i++)
        tap(0x27);
    CHECK(enhance_menu_select_row("Add shader"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("user:stage_a"));
    tap(0x0D);
    CHECK(row_value("Profile") && !strcmp(s_val, "fsr custom"));
    enhance_menu_revert();
    CHECK(shader_edit_count() == n0);
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    CHECK(enhance_menu_unsaved() == 0);

    /* The deleted-profile line: a Delete is written at once, so the
     * dialog says Exit without saving does not bring it back. */
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Deleted Mine") != NULL);
    CHECK(shader_edit_deleted());
    change_scale();
    CHECK(enhance_menu_set_page("Shaders"));
    esc_leave();
    CHECK(enhance_menu_dialog() == 2);
    CHECK(strstr(enhance_menu_dialog_text(), "Deleted profiles are gone already") != NULL);
    advance(160);
    tap('G');
    /* A save is the new base: the line goes with it. */
    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!shader_edit_deleted());
    open_menu();
    CHECK(!enhance_menu_is_open());

    remove(PROFILES "/mine.toml");
    rmdir(PROFILES);
    remove(CACHE "/slangp/mine.slangp");
    remove(CACHE "/slangp/~unsaved.slangp");
    rmdir(CACHE "/slangp");
    rmdir(CACHE);
    s_cache_root = NULL;
    nv2a_present_chain_params_clear();
}

/* D9a: every way out asks while something is unsaved; Go Back has the
 * focus, the opening key is swallowed for 150 ms, and the dialog's
 * buttons and access keys do what they say. */
static void test_dialog(void)
{
    const char *f;
    int sel;
    start_with(ARMED, k_mods);
    open_menu();

    /* Nothing unsaved: each trigger just closes. */
    esc_leave();
    CHECK(!enhance_menu_is_open());
    open_menu();
    shift_esc();
    CHECK(!enhance_menu_is_open());
    open_menu();
    pad_b();                                    /* to the rail (D6) */
    CHECK(enhance_menu_is_open() && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    pad_b();                                    /* there: back, never out */
    CHECK(enhance_menu_is_open() && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    pad_tap(XBOX_GAMEPAD_START);                /* Start (Menu): Close, on its release */
    CHECK(!enhance_menu_is_open());
    open_menu();
    pad_tap(XBOX_GAMEPAD_BACK);                 /* View, on its release */
    CHECK(!enhance_menu_is_open());

    /* With a change: each asks, and B, Esc and View are Go Back. */
    open_menu();
    change_scale();
    sel = enhance_menu_selected();
    esc_leave();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    CHECK(strstr(enhance_menu_dialog_text(), "1 setting changed since the last save.") != NULL);
    CHECK(strstr(enhance_menu_dialog_text(), "Render scale") != NULL);
    /* The swallow: a key within 150 ms of the opening does nothing. */
    tap(0x25);
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    tap(0x25);
    CHECK(enhance_menu_dialog() == 1);
    tap(0x1B);                                  /* Esc: Go Back */
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Render"));
    CHECK(enhance_menu_selected() == sel);
    CHECK(enhance_menu_unsaved() == 1);
    /* Go Back leaves the focus where the leave came from: the rows. */
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);

    pad_b();
    CHECK(enhance_menu_dialog() < 0 && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    pad_tap(XBOX_GAMEPAD_START);                /* from the rail too */
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    pad_b();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    pad_tap(XBOX_GAMEPAD_START);                /* Start in the dialog: Go Back */
    advance(160);
    pad_tap(XBOX_GAMEPAD_START);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    pad_b();

    pad_tap(XBOX_GAMEPAD_BACK);
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    pad_tap(XBOX_GAMEPAD_BACK);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);

    shift_esc();
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    tap('G');
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);

    /* F10 asks too, and a second F10 is Go Back. */
    open_menu();
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    open_menu();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);

    /* Y (Save) is not a dialog shortcut; Enter on the focus is. */
    open_menu();
    advance(160);
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_Y] = 255;
    advance(16);
    poll0();
    f_pad[0].Gamepad.bAnalogButtons[XBOX_BUTTON_Y] = 0;
    advance(16);
    poll0();
    CHECK(enhance_menu_dialog() == 2);
    tap(0x0D);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);

    /* N: exit without saving, the change reverted. */
    esc_leave();
    advance(160);
    tap('N');
    CHECK(!enhance_menu_is_open());
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!strcmp(row_value("Render scale"), "1"));

    /* S: exit and save. */
    open_menu();
    change_scale();
    esc_leave();
    advance(160);
    tap('S');
    CHECK(!enhance_menu_is_open());
    f = read_file("config/config.toml");
    CHECK(strstr(f, "scale = 2") != NULL);

    /* A save that fails keeps the dialog up with the reason. */
    open_menu();
    change_scale();
    remove("config/config.toml");
    MKDIR("config/config.toml");
    esc_leave();
    advance(160);
    tap('S');
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    CHECK(strstr(enhance_menu_dialog_text(), "Save failed") != NULL);
    rmdir("config/config.toml");
    /* The failed Exit and Save is inert until the dialog opens again,
     * even with the folder fixed. */
    tap('S');
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    tap(0x25);
    tap(0x0D);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 1);
    CHECK(enhance_menu_unsaved() == 1);
    tap('G');
    CHECK(enhance_menu_dialog() < 0);
    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());

    /* Ctrl+S and Cmd+S in the dialog are swallowed: no save, no exit. */
    open_menu();
    change_scale();
    esc_leave();
    advance(160);
    xbox_InputKeyEvent(0x11, 1);
    tap('S');
    xbox_InputKeyEvent(0x11, 0);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    CHECK(enhance_menu_unsaved() == 1);
    xbox_InputShortcutPost('S');
    advance(16);
    poll0();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    CHECK(enhance_menu_unsaved() == 1);
    tap('N');
    CHECK(!enhance_menu_is_open());

    /* RECOMP_CONFIG=none: Exit and Save is off, the dialog stays. */
    set_env("RECOMP_CONFIG", "none");
    set_env("RECOMP_MENU", "1");
    start_with(ARMED, k_mods);
    open_menu();
    change_scale();
    esc_leave();
    advance(160);
    tap('S');
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    tap(0x25);
    tap(0x0D);                                  /* Enter on the dimmed Save */
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 1);
    tap('N');
    CHECK(!enhance_menu_is_open());
    set_env("RECOMP_MENU", NULL);
    set_env("RECOMP_CONFIG", NULL);

    /* The deleted-profile line shows only after a delete; covered by the
     * profile tests' delete path through shader_edit_deleted(). */
}

/* The footer's keys: Ctrl+S and the host's Cmd+S save, L3 on its release
 * moves the hints, and the chord that opened the menu fires neither. */
static void test_footer_keys(void)
{
    start_with(ARMED "[input.actions]\n\"menu.open\" = [\"F10\", \"back+left_stick_click@400\"]\n",
               k_mods);
    open_menu();
    change_scale();
    xbox_InputKeyEvent(0x11, 1);
    tap('S');
    xbox_InputKeyEvent(0x11, 0);
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(strstr(enhance_menu_status(), "Saved") != NULL);
    change_scale();
    xbox_InputShortcutPost('S');
    advance(16);
    poll0();
    CHECK(enhance_menu_unsaved() == 0);

    CHECK(enhance_menu_hints_inline() == 0);
    pad_tap(XBOX_GAMEPAD_LEFT_THUMB);
    CHECK(enhance_menu_hints_inline() == 1);
    /* No status until hints draw at the rows (B or C). */
    CHECK(strstr(enhance_menu_status(), "Hints") == NULL);
    pad_tap(XBOX_GAMEPAD_LEFT_THUMB);
    CHECK(enhance_menu_hints_inline() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());

    /* A Cmd+S while shut is the host's: it never saves at the next open. */
    xbox_InputShortcutPost('S');
    advance(16);
    poll0();

    /* Open on the chord: letting go of View and L3 is neither Cancel nor
     * the hints toggle. */
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 1);
    for (int i = 0; i < 30 && !enhance_menu_is_open(); i++) {
        advance(20);
        poll0();
    }
    CHECK(enhance_menu_is_open());
    change_scale();
    advance(16);
    poll0();
    hold_btn(XBOX_GAMEPAD_LEFT_THUMB, 0);
    advance(16);
    poll0();
    hold_btn(XBOX_GAMEPAD_BACK, 0);
    advance(16);
    poll0();
    CHECK(enhance_menu_is_open());
    CHECK(enhance_menu_dialog() < 0);
    CHECK(enhance_menu_hints_inline() == 0);
    CHECK(enhance_menu_unsaved() == 1);   /* no stray Cmd+S saved it */

    /* View and L3 pressed while open, the toggle held: with a change the
     * toggle asks, and letting go is neither Cancel nor the hints. */
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 1);
    for (int i = 0; i < 30 && enhance_menu_dialog() < 0; i++) {
        advance(20);
        poll0();
    }
    CHECK(enhance_menu_dialog() == 2);
    advance(200);
    poll0();
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 0);
    advance(16);
    poll0();
    advance(16);
    poll0();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    CHECK(enhance_menu_hints_inline() == 0);
    tap('G');
    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);

    /* The same with nothing unsaved: the toggle closes, the release
     * neither reopens, asks nor toggles the hints. */
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 1);
    for (int i = 0; i < 30 && enhance_menu_is_open(); i++) {
        advance(20);
        poll0();
    }
    CHECK(!enhance_menu_is_open());
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_LEFT_THUMB, 0);
    for (int i = 0; i < 4; i++) {
        advance(16);
        poll0();
    }
    CHECK(!enhance_menu_is_open());
    CHECK(enhance_menu_hints_inline() == 0);
    open_menu();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    CHECK(enhance_menu_hints_inline() == 0);
    open_menu();
    CHECK(!enhance_menu_is_open());
}

/* D2: R3 on its release flips the size, written at once and alone; the
 * start reads it back, and RECOMP_CONFIG=none keeps it to the session. */
static void test_size(void)
{
    const struct nv2a_ovl_list *l;
    uint32_t compact;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_size() == 0);
    enhance_menu_draw(100000);
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    compact = l ? l->sum : 0;
    change_scale();
    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_size() == 1);
    CHECK(enhance_menu_unsaved() == 1);   /* the pending change stays pending */
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_size = \"expanded\"") != NULL);
    CHECK(strstr(s_file, "enabled = true") != NULL);
    CHECK(strstr(s_file, "render") == NULL);   /* the pending scale is not written */
    enhance_menu_draw(100000);
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(l && l->sum != compact);
    tap(VK_F5);
    open_menu();
    CHECK(!enhance_menu_is_open());

    start_with(read_file("config/config.toml"), k_mods);
    CHECK(enhance_menu_size() == 1);
    open_menu();
    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_size() == 0);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_size = \"compact\"") != NULL);
    open_menu();

    set_env("RECOMP_CONFIG", "none");
    set_env("RECOMP_MENU", "1");
    start_with(ARMED "[overlay]\nmenu_size = \"expanded\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_is_open());
    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_size() == 1);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_size = \"expanded\"") != NULL);
    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_size() == 0);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_size = \"expanded\"") != NULL);   /* untouched */
    open_menu();
    set_env("RECOMP_MENU", NULL);
    set_env("RECOMP_CONFIG", NULL);
}

/* R3 is no size toggle when it is part of the menu.open chord, under the
 * leave dialog, or while a capture takes the next input. */
static void test_size_guards(void)
{
    start_with(ARMED "[input.actions]\n\"menu.open\" = [\"F10\", \"back+right_stick_click@400\"]\n",
               k_mods);
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_RIGHT_THUMB, 1);
    for (int i = 0; i < 30 && !enhance_menu_is_open(); i++) {
        advance(20);
        poll0();
    }
    CHECK(enhance_menu_is_open());
    hold_btn(XBOX_GAMEPAD_RIGHT_THUMB, 0);
    advance(16);
    poll0();
    hold_btn(XBOX_GAMEPAD_BACK, 0);
    advance(16);
    poll0();
    CHECK(enhance_menu_is_open() && enhance_menu_size() == 0);
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_RIGHT_THUMB, 1);
    for (int i = 0; i < 30 && enhance_menu_is_open(); i++) {
        advance(20);
        poll0();
    }
    CHECK(!enhance_menu_is_open());
    hold_btn(XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_RIGHT_THUMB, 0);
    for (int i = 0; i < 4; i++) {
        advance(16);
        poll0();
    }
    CHECK(!enhance_menu_is_open() && enhance_menu_size() == 0);

    /* The leave dialog keeps the size. */
    open_menu();
    change_scale();
    open_menu();
    CHECK(enhance_menu_dialog() == 2);
    advance(200);
    poll0();
    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_dialog() == 2 && enhance_menu_size() == 0);
    tap('G');
    tap(VK_F5);
    open_menu();
    CHECK(!enhance_menu_is_open());

    /* A capture takes R3 as its input, never as the toggle. */
    start_with(ARMED, k_bmods);
    open_menu();
    open_detail("B mod");
    ctl_capture_start("Rise");
    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_size() == 0);
    for (int i = 0; i < 4; i++) {
        advance(16);
        poll0();
    }
    CHECK(enhance_menu_size() == 0);
}

/* D1: the rail keeps its width with the focus on it (it used to unfold
 * over the rows), only its ring shows the focus; LB/RB leave no timed
 * redraw behind (the peek is gone: the breadcrumb names the page). */
static void test_toolbar_fold(void)
{
    const struct nv2a_ovl_list *l;
    const struct menu_layout *lay;
    uint32_t content, rail;
    int bar_w, view_x;
    uint64_t gen;
    start_with(ARMED, k_mods);
    open_menu();
    enhance_menu_draw(f_clock());
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    content = l ? l->sum : 0;
    lay = enhance_menu_last_layout();
    CHECK(lay != NULL);
    bar_w = lay ? lay->bar.w : -1;
    view_x = lay ? lay->viewport.x : -1;
    enhance_menu_set_toolbar_focus(1);
    enhance_menu_draw(f_clock());
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    rail = l ? l->sum : 0;
    CHECK(rail != content);                     /* the ring moved */
    lay = enhance_menu_last_layout();
    CHECK(lay && lay->bar.w == bar_w && lay->viewport.x == view_x);
    enhance_menu_set_toolbar_focus(0);

    tap(0x22);                                  /* PageDown: the next section */
    tap(0x21);                                  /* and back */
    poll0();
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    gen = l ? l->gen : 0;
    advance(1600);
    poll0();
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(l && l->gen == gen);                  /* nothing timed to redraw */
    open_menu();
    CHECK(!enhance_menu_is_open());
}

/* The header names the game the window title carries. */
static void test_header_game(void)
{
    const struct nv2a_ovl_list *l;
    uint32_t bare;
    char longname[300];
    start_with(ARMED, k_mods);
    CHECK(!strcmp(nv2a_overlay_game(), ""));
    open_menu();
    enhance_menu_draw(100000);
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    bare = l ? l->sum : 0;
    nv2a_overlay_set_game("BLiNX 2: Masters of Time & Space");
    CHECK(!strcmp(nv2a_overlay_game(), "BLiNX 2: Masters of Time & Space"));
    enhance_menu_draw(100000);
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(l && l->sum != bare);
    /* A long name is cut on a character's edge, never in a sequence. */
    memset(longname, 'a', sizeof longname);
    for (int i = 120; i < 140; i += 2) {
        longname[i] = (char)0xC3;
        longname[i + 1] = (char)0xA9;
    }
    longname[sizeof longname - 1] = 0;
    nv2a_overlay_set_game(longname);
    CHECK(strlen(nv2a_overlay_game()) <= 127);
    CHECK(((unsigned char)nv2a_overlay_game()[strlen(nv2a_overlay_game()) - 1] & 0xC0) != 0xC0);
    nv2a_overlay_set_game(NULL);
    CHECK(!strcmp(nv2a_overlay_game(), ""));
    open_menu();
}

/* The overlay scale and fit rows: live, quarter steps, a step
 * sets the scale at once and Cancel puts it back. */
/* overlay.theme (overlay-menu-rework D9): the Render page's "Menu colours"
 * row. With no source (this build has no preset, no overlay.accent, no
 * theme.toml) it is unavailable: dimmed, forced, the reason in its help
 * and in the status when a change is refused, the theme stock. With an
 * accent it switches live: game puts a theme in force at once, stock and
 * Cancel put stock back. */
static void test_theme_row(void)
{
    int i;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("Menu colours") && !strcmp(row_value("Menu colours"), "stock"));
    i = row_at("Menu colours");
    CHECK(enhance_menu_row_state(i) & ENHANCE_ROW_FORCED);
    CHECK(strstr(enhance_menu_row_help(i), "no colour theme") != NULL);
    CHECK(enhance_menu_select_row("Menu colours"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(!strcmp(row_value("Menu colours"), "stock"));
    CHECK(strstr(enhance_menu_status(), "no colour theme") != NULL);
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock());
    CHECK(enhance_menu_unsaved() == 0);
    open_menu();

    /* Unavailable off its default (game in the file, no source): X and
     * Reset to defaults leave it, refused as a step is. */
    start_with(ARMED "[overlay]\ntheme = \"game\"\n", k_mods);
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock());
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("Menu colours") && !strcmp(row_value("Menu colours"), "game"));
    CHECK(enhance_menu_select_row("Menu colours"));
    tap(0x2E);
    CHECK(!strcmp(row_value("Menu colours"), "game"));
    CHECK(strstr(enhance_menu_status(), "no colour theme") != NULL);
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    reset_yes();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(!strcmp(row_value("Menu colours"), "game"));
    open_menu();

    start_with(ARMED "[overlay]\naccent = \"#E0533A\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    i = row_at("Menu colours");
    CHECK(!(enhance_menu_row_state(i) & ENHANCE_ROW_FORCED));
    CHECK(enhance_menu_row_live(i) == ENHANCE_LIVE);
    CHECK(strstr(enhance_menu_row_help(i), "game's") != NULL);
    CHECK(enhance_menu_select_row("Menu colours"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(!strcmp(row_value("Menu colours"), "game"));
    CHECK(nv2a_ovl_theme() != nv2a_ovl_theme_stock());
    {
        struct nv2a_ovl_theme want;
        nv2a_ovl_theme_solve(&want, 0xE0533A, 0xE0533A, NULL, NULL);
        CHECK(!memcmp(nv2a_ovl_theme(), &want, sizeof want));
    }
    press(XBOX_GAMEPAD_DPAD_LEFT);
    CHECK(!strcmp(row_value("Menu colours"), "stock"));
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock());
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(nv2a_ovl_theme() != nv2a_ovl_theme_stock());
    enhance_menu_revert();
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock());
    open_menu();
    start_with(ARMED, k_mods);
}

static void test_ui_scale_row(void)
{
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("Overlay scale") != NULL);
    for (int i = 0; i < enhance_menu_rows(); i++) {
        char lb[96];
        enhance_menu_row(i, lb, sizeof lb, NULL, 0, NULL);
        if (!strcmp(lb, "Overlay scale") || !strcmp(lb, "Overlay fit"))
            CHECK(enhance_menu_row_live(i) == ENHANCE_LIVE);
    }
    nv2a_overlay_set_ui_fit(0);
    CHECK(nv2a_ovl_ui_scale(1080) == 1.0f);
    CHECK(enhance_menu_select_row("Overlay scale"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(!strcmp(row_value("Overlay scale"), "1.25"));
    CHECK(nv2a_ovl_ui_scale(1080) == 1.25f);
    enhance_menu_revert();
    CHECK(nv2a_ovl_ui_scale(1080) == 1.0f);
    nv2a_overlay_set_ui_fit(1);
    open_menu();
}

/* audio.volume: the Audio page's one row, live, 5% steps; a
 * step sets the APU's level at once, Cancel puts it back, Save writes the
 * key alone, and the start reads it back and clamps it. */
static void test_volume_row(void)
{
    const char *f;
    start_with(ARMED, k_mods);
    CHECK(apu_master_volume() == 100);
    open_menu();
    CHECK(enhance_menu_set_page("Audio"));
    CHECK(row_value("Master volume") && !strcmp(row_value("Master volume"), "100"));
    for (int i = 0; i < enhance_menu_rows(); i++) {
        char lb[96];
        enhance_menu_row(i, lb, sizeof lb, NULL, 0, NULL);
        if (!strcmp(lb, "Master volume"))
            CHECK(enhance_menu_row_live(i) == ENHANCE_LIVE);
    }
    CHECK(enhance_menu_select_row("Master volume"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);   /* at the top already */
    CHECK(!strcmp(row_value("Master volume"), "100"));
    press(XBOX_GAMEPAD_DPAD_LEFT);
    CHECK(!strcmp(row_value("Master volume"), "95"));
    CHECK(apu_master_volume() == 95);
    enhance_menu_revert();
    CHECK(apu_master_volume() == 100);
    CHECK(enhance_menu_is_open());   /* Cancel keeps the menu up */
    CHECK(enhance_menu_select_row("Master volume"));
    press(XBOX_GAMEPAD_DPAD_LEFT);
    press(XBOX_GAMEPAD_DPAD_LEFT);
    CHECK(apu_master_volume() == 90);
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[audio]\nvolume = 90") != NULL);

    /* Back to 100 and saved: stock again, so the key leaves the file. */
    start_with(ARMED "[audio]\nvolume = 90\n", k_mods);
    CHECK(apu_master_volume() == 90);
    open_menu();
    CHECK(enhance_menu_set_page("Audio"));
    CHECK(enhance_menu_select_row("Master volume"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(apu_master_volume() == 100);
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "volume") == NULL);

    start_with(ARMED "[audio]\nvolume = 40\n", k_mods);
    CHECK(apu_master_volume() == 40);
    start_with(ARMED "[audio]\nvolume = 250\n", k_mods);
    CHECK(apu_master_volume() == 100);
    /* Below the range: silence, with a warning, never a wrap. */
    f = start_with(ARMED "[audio]\nvolume = -20\n", k_mods);
    CHECK(apu_master_volume() == 0);
    CHECK(strstr(f, "audio.volume=-20 out of range") != NULL);

    /* The environment over the file: the row shows it and is read-only. */
    set_env("RECOMP_AUDIO_VOLUME", "30");
    start_with(ARMED "[audio]\nvolume = 80\n", k_mods);
    CHECK(apu_master_volume() == 30);
    CHECK(enhance_cfg_source_of("audio.volume") == ENHANCE_SRC_ENV);
    open_menu();
    CHECK(enhance_menu_set_page("Audio"));
    CHECK(row_value("Master volume") && !strcmp(s_val, "30"));
    CHECK(enhance_menu_row_state(row_at("Master volume")) & ENHANCE_ROW_FORCED);
    CHECK(enhance_menu_select_row("Master volume"));
    press(XBOX_GAMEPAD_DPAD_LEFT);
    CHECK(!strcmp(row_value("Master volume"), "30"));
    CHECK(apu_master_volume() == 30);
    CHECK(!strncmp(enhance_menu_status(), "Set by ", 7));

    /* A value that is not a number is refused, and the file decides. */
    set_env("RECOMP_AUDIO_VOLUME", "abc");
    f = start_with(ARMED "[audio]\nvolume = 80\n", k_mods);
    CHECK(strstr(f, "RECOMP_AUDIO_VOLUME=abc is not an integer; ignored") != NULL);
    CHECK(apu_master_volume() == 80);
    set_env("RECOMP_AUDIO_VOLUME", NULL);

    start_with(ARMED, k_mods);
    CHECK(apu_master_volume() == 100);
}

/* present.vsync: a live row on the Render page; stock is each
 * presenter's own answer (nv2a_host_vsync passes it through), on and off
 * replace it. RECOMP_PRESENT_VSYNC is the env tier and keeps its 1 and 0;
 * a code default (a Deck build's "on") is the menu's stock and the start's. */
static void test_vsync_row(void)
{
    const char *f;
    start_with(ARMED, k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    CHECK(nv2a_host_vsync(1) == 1 && nv2a_host_vsync(0) == 0);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("VSync") && !strcmp(s_val, "stock"));
    CHECK(enhance_menu_row_live(row_at("VSync")) == ENHANCE_LIVE);
    CHECK(enhance_menu_select_row("VSync"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(!strcmp(row_value("VSync"), "on"));
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_ON);
    CHECK(nv2a_host_vsync(0) == 1);   /* D3D11's stock off becomes on */
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(!strcmp(row_value("VSync"), "off"));
    CHECK(nv2a_host_vsync(1) == 0);   /* the SDL window's stock on becomes off */
    enhance_menu_revert();
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    CHECK(enhance_menu_select_row("VSync"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[present]\nvsync = \"off\"") != NULL);

    /* Read back at the start, logged when not stock; stock saved drops the
     * key, and a stock start logs nothing about it. */
    f = start_with(ARMED "[present]\nvsync = \"off\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_OFF);
    CHECK(strstr(f, "present.vsync=off") != NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("VSync"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);   /* wraps to stock */
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "vsync") == NULL);
    f = start_with(ARMED, k_mods);
    CHECK(strstr(f, "present.vsync") == NULL);
    f = start_with(ARMED "[present]\nvsync = \"maybe\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);

    /* The environment: the older 1 and 0, and the words; forced in the menu. */
    set_env("RECOMP_PRESENT_VSYNC", "1");
    start_with(ARMED "[present]\nvsync = \"off\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_ON);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("VSync") && !strcmp(s_val, "on"));
    CHECK(enhance_menu_row_state(row_at("VSync")) & ENHANCE_ROW_FORCED);
    CHECK(enhance_menu_select_row("VSync"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_ON);
    set_env("RECOMP_PRESENT_VSYNC", "0");
    start_with(ARMED, k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_OFF);
    set_env("RECOMP_PRESENT_VSYNC", "stock");
    start_with(ARMED "[present]\nvsync = \"on\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    /* An older spelling beside a file value: the env still wins, and each
     * presenter reads it by its own older rule (SDL and D3D11 alike). */
    set_env("RECOMP_PRESENT_VSYNC", "yes");
    f = start_with(ARMED "[present]\nvsync = \"off\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    CHECK(strstr(f, "present.vsync=") == NULL);
    CHECK(nv2a_host_vsync(nv2a_host_vsync_stock("yes", 1)) == 1);
    CHECK(nv2a_host_vsync(nv2a_host_vsync_stock("yes", 0)) == 1);
    set_env("RECOMP_PRESENT_VSYNC", "00");
    start_with(ARMED "[present]\nvsync = \"on\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    CHECK(nv2a_host_vsync(nv2a_host_vsync_stock("00", 1)) == 0);
    CHECK(nv2a_host_vsync_stock("", 1) == 0 && nv2a_host_vsync_stock(NULL, 1) == 1);
    set_env("RECOMP_PRESENT_VSYNC", NULL);

    /* A host's Deck default (xbox_host_is_deck, no SDL): SteamDeck=1 says
     * so; otherwise the SMBIOS board, which no test host is. */
    set_env("SteamDeck", "1");
    CHECK(xbox_host_is_deck());
    if (xbox_host_is_deck())
        CHECK(enhance_cfg_set_code_default("present.vsync", "on"));
    start_with(ARMED, k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_ON);
    CHECK(enhance_cfg_set_code_default("present.vsync", NULL));
    set_env("SteamDeck", NULL);
    CHECK(xbox_host_is_deck() == xbox_host_deck_board());
#if defined(__APPLE__)
    CHECK(!xbox_host_is_deck());
#endif

    /* The default hook: a game or host's code default is the start's value
     * and the menu's stock, so Reset and Save treat "on" as the default. */
    CHECK(enhance_cfg_set_code_default("present.vsync", "on"));
    f = start_with(ARMED, k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_ON);
    CHECK(strstr(f, "present.vsync=on") != NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("VSync") && !strcmp(s_val, "on"));
    CHECK(enhance_menu_select_row("VSync"));
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    press(XBOX_GAMEPAD_DPAD_RIGHT);   /* off, stock, on */
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_ON);
    tap(VK_F5);
    CHECK(strstr(read_file("config/config.toml"), "vsync") == NULL);
    start_with(ARMED "[present]\nvsync = \"stock\"\n", k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
    CHECK(enhance_cfg_set_code_default("present.vsync", NULL));

    start_with(ARMED, k_mods);
    CHECK(nv2a_host_vsync_mode() == NV2A_VSYNC_STOCK);
}

/* system.language: no Language row for a game that names no
 * languages; with a list, a restart row on the Game page offering those
 * only, its value from the config, and enhance.c hands the kernel the
 * config's code at start. */
static void test_language_row(void)
{
    static const char *const langs[] = { "en", "fr", NULL };
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Game"));
    CHECK(row_value("Language") == NULL);
    open_menu();

    s_langs = langs;
    start_with(ARMED "[system]\nlanguage = \"fr\"\n", k_mods);
    CHECK(!strcmp(s_lang_set, "fr"));
    open_menu();
    CHECK(enhance_menu_set_page("Game"));
    CHECK(row_value("Language") && !strcmp(row_value("Language"), "fr"));
    for (int i = 0; i < enhance_menu_rows(); i++) {
        char lb[96];
        enhance_menu_row(i, lb, sizeof lb, NULL, 0, NULL);
        if (!strcmp(lb, "Language"))
            CHECK(enhance_menu_row_live(i) == ENHANCE_LIVE_RESTART);
    }
    open_menu();
    s_langs = k_no_langs;
    start_with(ARMED, k_mods);
    CHECK(!strcmp(s_lang_set, "en"));
}

/* The menu's sizes and toolbar states as pictures (MENU_REF_OUT only):
 * the review of a layout change, since a sum says only that it moved. */
static void shot(const char *name, int w, int h)
{
    const struct nv2a_ovl_list *l;
    uint32_t *px;
    char path[1024];
    FILE *f;
    nv2a_overlay_set_placement(0, 0, w, h);
    enhance_menu_draw(f_clock());
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(l != NULL);
    if (!l)
        return;
    px = calloc((size_t)w * h, 4);
    if (!px)
        return;
    nv2a_ovl_ref_draw(px, w, h, l, nv2a_overlay_atlas());
    snprintf(path, sizeof path, "%s/%s.ppm", s_ref_out, name);
    f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const unsigned char *p = (const unsigned char *)&px[y * w + x];
                /* A stand-in frame: a diagonal gradient, so the backdrop's
                 * dimming and the panel's edges show. */
                int bg[3] = { 40 + 120 * x / w, 70 + 90 * y / h, 150 - 80 * x / w };
                unsigned char o[3];
                for (int k = 0; k < 3; k++)
                    o[k] = (unsigned char)(p[k] + bg[k] * (255 - p[3]) / 255);
                fwrite(o, 1, 3, f);
            }
        fclose(f);
    }
    free(px);
}

static void test_shots(void)
{
    static const struct { const char *tag; int w, h; } k_out[] = {
        { "1080p", 1920, 1080 }, { "720p", 1280, 720 }, { "narrow", 600, 800 } };
    if (!s_ref_out)
        return;
    start_with(ARMED, k_mods);
    nv2a_overlay_set_game("BLiNX 2: Masters of Time & Space");
    open_menu();
    for (unsigned o = 0; o < sizeof k_out / sizeof k_out[0]; o++)
        for (int size = 0; size < 2; size++)
            for (int bar = 0; bar < 2; bar++) {
                char name[64];
                if (enhance_menu_size() != size)
                    pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
                enhance_menu_set_toolbar_focus(bar);
                snprintf(name, sizeof name, "%s-%s-%s", k_out[o].tag,
                         size ? "expanded" : "compact", bar ? "open" : "folded");
                shot(name, k_out[o].w, k_out[o].h);
            }
    enhance_menu_set_toolbar_focus(0);
    if (enhance_menu_size() != 0)
        pad_tap(XBOX_GAMEPAD_RIGHT_THUMB);
    CHECK(enhance_menu_set_page("Controls"));
    shot("1080p-compact-controls", 1920, 1080);
    CHECK(enhance_menu_set_page("Stats"));
    shot("1080p-compact-stats", 1920, 1080);
    CHECK(enhance_menu_set_page("Recordings"));
    shot("1080p-compact-recordings", 1920, 1080);
    open_menu();
    /* The Deck's panel: baked and drawn at its 800 lines. */
    {
        struct nv2a_ovl_display deck = { 1280, 800, 1.0f, 0, 0 };
        nv2a_overlay_display_mark_deck(&deck, "1");
        s_display = &deck;
        start_with(ARMED, k_mods);
        s_display = NULL;
        nv2a_overlay_set_game("BLiNX 2: Masters of Time & Space");
        open_menu();
        shot("deck-compact-folded", 1280, 800);
        CHECK(enhance_menu_set_page("Controls"));
        shot("deck-compact-controls", 1280, 800);
        open_menu();
        nv2a_overlay_reset_for_test();
    }
    /* The Deck's 4:3 surface at ui 2: the label room. */
    {
        struct nv2a_ovl_display deck = { 1280, 800, 1.0f, 0, 0 };
        nv2a_overlay_display_mark_deck(&deck, "1");
        s_display = &deck;
        start_with(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
        s_display = NULL;
        open_menu();
        enhance_menu_set_toolbar_focus(0);
        shot("deck43-ui2-render", 1067, 800);
        open_menu();
        nv2a_overlay_reset_for_test();
    }
    nv2a_overlay_set_game(NULL);
    remove("config/config.toml");
}

/* A.8: every built-in row has its help, and each section its intro. */
static void test_help(void)
{
    static const char *const pages[] = { "Render", "Pack", "Stats", "Controls" };
    start_with(ARMED, k_mods);
    open_menu();
    for (unsigned p = 0; p < sizeof pages / sizeof pages[0]; p++) {
        CHECK(enhance_menu_set_page(pages[p]));
        for (int i = 0; i < enhance_menu_rows(); i++) {
            char l[96];
            if (enhance_menu_row_live(i) < 0)
                continue;
            enhance_menu_row(i, l, sizeof l, NULL, 0, NULL);
            if (!enhance_menu_row_help(i) || !enhance_menu_row_help(i)[0]) {
                fprintf(stderr, "no help: %s/%s\n", pages[p], l);
                CHECK(0);
            }
        }
    }
    for (int p = 0; p < enhance_menu_page_count(); p++)
        CHECK(enhance_menu_page_intro_text(p) && enhance_menu_page_intro_text(p)[0]);
    CHECK(enhance_menu_page_intro("Game", "Options this title adds."));
    CHECK(!enhance_menu_page_intro("Nope", "x"));
    CHECK(!strcmp(enhance_menu_page_intro_text(4), "Options this title adds."));
    open_menu();
    CHECK(!enhance_menu_is_open());
}

/* ---- overlay-revamp C: the pad's regions, the mouse, hints, the OSK ----- */

/* D3's owner table: the global buttons and the section buttons are two
 * sets, and every event sits on the set its kind belongs to, so no section
 * binds a global button. */
static void test_owner_table(void)
{
    int n;
    const struct menu_pad_event *ev = menu_pad_events(&n);
    uint32_t g = menu_owner_mask(MENU_OWN_GLOBAL), sec = menu_owner_mask(MENU_OWN_SECTION);
    CHECK(g && sec && !(g & sec));
    for (int i = 0; i < n; i++) {
        int global = ev[i].ev == ENHANCE_EV_SAVE || ev[i].ev == ENHANCE_EV_CANCEL
                     || ev[i].ev == ENHANCE_EV_CLOSE
                     || ev[i].ev == ENHANCE_EV_HINTS || ev[i].ev == ENHANCE_EV_SIZE
                     || ev[i].ev == ENHANCE_EV_PAGE_PREV || ev[i].ev == ENHANCE_EV_PAGE_NEXT
                     || ev[i].ev == ENHANCE_EV_SCROLL_UP || ev[i].ev == ENHANCE_EV_SCROLL_DOWN;
        int own = menu_button_owner(ev[i].src);
        if (own != (global ? MENU_OWN_GLOBAL : MENU_OWN_SECTION)) {
            fprintf(stderr, "pad event %d on src %d: owner %d\n", ev[i].ev, ev[i].src, own);
            CHECK(0);
        }
        /* Only a global button acts on its release (a game's chord). */
        CHECK(!ev[i].on_release || own == MENU_OWN_GLOBAL);
        for (int j = 0; j < i; j++)
            CHECK(ev[j].src != ev[i].src);
    }
    CHECK(menu_focus_cycle(MENU_FOCUS_CONTENT, 1) == MENU_FOCUS_FOOTER);
    CHECK(menu_focus_cycle(MENU_FOCUS_FOOTER, 1) == MENU_FOCUS_TOOLBAR);
    CHECK(menu_focus_cycle(MENU_FOCUS_TOOLBAR, -1) == MENU_FOCUS_FOOTER);
    /* D7's new buttons: LT/RT the focused region's, Start global on its
     * release, RS global and repeating; only directions repeat. */
    for (int i = 0; i < n; i++) {
        if (ev[i].src == INPUT_SRC_LEFT_TRIGGER)
            CHECK(ev[i].ev == ENHANCE_EV_PAGE_UP && !ev[i].on_release);
        if (ev[i].src == INPUT_SRC_RIGHT_TRIGGER)
            CHECK(ev[i].ev == ENHANCE_EV_PAGE_DOWN && !ev[i].on_release);
        if (ev[i].src == INPUT_SRC_START)
            CHECK(ev[i].ev == ENHANCE_EV_CLOSE && ev[i].on_release);
        if (ev[i].src == INPUT_SRC_RSTICK_UP)
            CHECK(ev[i].ev == ENHANCE_EV_SCROLL_UP && ev[i].repeat);
        CHECK(!ev[i].repeat
              || (ev[i].ev >= ENHANCE_EV_UP && ev[i].ev <= ENHANCE_EV_RIGHT)
              || ev[i].ev == ENHANCE_EV_SCROLL_UP || ev[i].ev == ENHANCE_EV_SCROLL_DOWN);
    }
}

static const struct menu_layout *lay_now(void);

/* Q11 and Q12 on the pad: Down past the last row is the footer, B at the
 * top is the rail, and a B there comes back (D6). */
static void test_pad_regions(void)
{
    int last;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    for (int i = 0; i < 60 && enhance_menu_focus() == MENU_FOCUS_CONTENT; i++)
        press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_focus() == MENU_FOCUS_FOOTER);
    CHECK(enhance_menu_footer_selected() == MENU_FB_CANCEL);   /* nothing to save */
    last = enhance_menu_selected();
    press(XBOX_GAMEPAD_DPAD_DOWN);                             /* no wrap */
    CHECK(enhance_menu_focus() == MENU_FOCUS_FOOTER);
    press(XBOX_GAMEPAD_DPAD_RIGHT);
    CHECK(enhance_menu_footer_selected() == MENU_FB_SAVE);
    press(XBOX_GAMEPAD_DPAD_LEFT);
    CHECK(enhance_menu_footer_selected() == MENU_FB_CANCEL);
    press(XBOX_GAMEPAD_DPAD_UP);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT && enhance_menu_selected() == last);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_focus() == MENU_FOCUS_FOOTER);
    pad_b();                                                   /* B: back to the row */
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT && enhance_menu_selected() == last);

    /* With a change the footer opens on Save, and A there saves. */
    change_scale();
    for (int i = 0; i < 60 && enhance_menu_focus() == MENU_FOCUS_CONTENT; i++)
        press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_footer_selected() == MENU_FB_SAVE);
    press_a();
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(enhance_menu_is_open());

    /* The rail (D6): B at a section's root goes there, on the shown
     * section. Up and Down move its cursor and only preview: the page and
     * the header stay, the pane names the cursor's section. A or Right
     * commits; B goes back to the rows with the page unchanged. */
    press(XBOX_GAMEPAD_DPAD_UP);
    CHECK(enhance_menu_set_page("Render"));
    pad_b();
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_page() == 0 && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    {
        char all[2048], shown[2048];
        int cue;
        lay_now();
        CHECK(enhance_menu_detail_drawn(all, sizeof all, shown, sizeof shown, &cue) > 0);
        CHECK(!strncmp(all, enhance_menu_page_name(1), strlen(enhance_menu_page_name(1))));
        CHECK(strstr(all, "preview only") != NULL);
    }
    press(XBOX_GAMEPAD_DPAD_DOWN);
    pad_b();                                   /* the preview drops */
    CHECK(enhance_menu_page() == 0 && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    pad_b();
    press(XBOX_GAMEPAD_DPAD_UP);               /* wraps: the last section */
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_page() == 0);
    press(XBOX_GAMEPAD_DPAD_RIGHT);            /* commits the cursor's: the next */
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT && enhance_menu_page() == 1);
    pad_b();
    press(XBOX_GAMEPAD_DPAD_UP);
    press_a();
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT && enhance_menu_page() == 0);
    /* LT and RT in the rail: the first and last section, still a
     * preview; LB and RB commit and stay in the rail. */
    pad_b();
    press_analog(XBOX_BUTTON_RTRIGGER);
    CHECK(enhance_menu_page() == 0 && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    press_a();
    /* The last shown: Start is the launch page's only. */
    CHECK(enhance_menu_page() == page_of("Files"));
    pad_b();
    press_analog(XBOX_BUTTON_BLACK);        /* wraps to the first */
    CHECK(enhance_menu_page() == 0 && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    pad_b();
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    /* Tab from the content goes to the footer, Shift+Tab back. */
    tap(0x09);
    CHECK(enhance_menu_focus() == MENU_FOCUS_FOOTER);
    shift_tap_vk(0x09);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    /* LB/RB from the footer: the section, and the focus to its rows. */
    tap(0x28);
    for (int i = 0; i < 60 && enhance_menu_focus() == MENU_FOCUS_CONTENT; i++)
        press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_focus() == MENU_FOCUS_FOOTER);
    press_analog(XBOX_BUTTON_BLACK);
    CHECK(enhance_menu_page() == 1 && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    press_analog(XBOX_BUTTON_WHITE);
    pad_b();
    pad_b();
    CHECK(enhance_menu_is_open());             /* B, B never leaves (D6) */
    pad_tap(XBOX_GAMEPAD_START);
    CHECK(!enhance_menu_is_open());

    /* Start with a change: the dialog, and its B is Go Back to the rows. */
    open_menu();
    change_scale();
    pad_b();
    pad_b();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    pad_tap(XBOX_GAMEPAD_START);
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    pad_b();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    CHECK(enhance_menu_unsaved() == 1);
    enhance_menu_revert();
    pad_tap(XBOX_GAMEPAD_START);
    CHECK(!enhance_menu_is_open());
}

/* ---- the pointer ---- */

static const struct menu_layout *lay_now(void)
{
    enhance_menu_draw(f_clock());
    return enhance_menu_last_layout();
}

#define CX(r) ((r).x + (r).w / 2)
#define CY(r) ((r).y + (r).h / 2)

static void ptr_step(void)
{
    advance(16);
    poll0();
    flip();
}

static void ptr_move(int x, int y)
{
    xbox_InputPointerMove(x, y);
    ptr_step();
}

static void ptr_click(unsigned b, int x, int y)
{
    xbox_InputPointerButton(b, 1, x, y);
    ptr_step();
    xbox_InputPointerButton(b, 0, x, y);
    ptr_step();
}

static const struct menu_layout_row *vrow(const struct menu_layout *l, int index)
{
    for (int i = 0; l && i < l->nvrow; i++)
        if (l->row[i].index == index && !l->row[i].clipped)
            return &l->row[i];
    return NULL;
}

/* The first row in view with this control: 0 a pill, 1 a track, 2 arrows. */
static const struct menu_layout_row *vrow_with(const struct menu_layout *l, int what)
{
    for (int i = 0; l && i < l->nvrow; i++) {
        const struct menu_layout_row *r = &l->row[i];
        if (r->clipped)
            continue;
        if ((what == 0 && r->pill.w > 0) || (what == 1 && r->track.w > 0)
            || (what == 2 && r->next.w > 0 && r->prev.w > 0))
            return r;
    }
    return NULL;
}

static const char *row_val(int index)
{
    enhance_menu_row(index, NULL, 0, s_val, sizeof s_val, NULL);
    return s_val;
}

/* A resting mouse never takes the selection: only motion past 2 px at the
 * ui scale does. The cursor hides on a pad or key press. The menu holds
 * the mouse: a mod's divert is off while it is open. */
static void test_pointer_motion(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r3;
    int thr, x, y, dx, dy;
    start_with(ARMED, k_mods);
    enhance_input_capture(1);
    CHECK(xbox_InputMouseTakeCounts(&dx, &dy) == 1);
    open_menu();
    CHECK(xbox_InputMouseTakeCounts(&dx, &dy) == 0);   /* held: no divert */
    CHECK(xbox_InputMouseCursorHidden());
    CHECK(enhance_menu_set_page("Render"));
    l = lay_now();
    CHECK(l != NULL);
    r3 = vrow(l, 3);
    CHECK(r3 != NULL);
    if (!l || !r3)
        return;
    thr = menu_pointer_threshold(l->s);
    x = CX(r3->r);
    y = CY(r3->r);
    ptr_move(x, y);
    CHECK(enhance_menu_selected() == 3);
    CHECK(enhance_menu_device() == ENHANCE_DEV_MOUSE);
    CHECK(!xbox_InputMouseCursorHidden());
    tap(0x26);
    CHECK(enhance_menu_selected() == 2);
    CHECK(enhance_menu_device() == ENHANCE_DEV_KEYBOARD);
    CHECK(xbox_InputMouseCursorHidden());
    ptr_step();                                 /* a still mouse */
    CHECK(enhance_menu_selected() == 2);
    ptr_move(x + thr - 1, y);                   /* under the threshold */
    CHECK(enhance_menu_selected() == 2);
    CHECK(enhance_menu_device() == ENHANCE_DEV_KEYBOARD);
    ptr_move(x + thr, y);
    CHECK(enhance_menu_selected() == 3);
    CHECK(enhance_menu_device() == ENHANCE_DEV_MOUSE);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    CHECK(enhance_menu_selected() == 4);
    CHECK(enhance_menu_device() == ENHANCE_DEV_PAD);
    CHECK(xbox_InputMouseCursorHidden());
    open_menu();
    CHECK(!enhance_menu_is_open());
    CHECK(!xbox_InputMouseCursorHidden());
    CHECK(xbox_InputMouseTakeCounts(&dx, &dy) == 1);   /* the divert is back */
    /* A capture given back while the menu holds the mouse stays given back. */
    open_menu();
    enhance_input_capture(0);
    open_menu();
    CHECK(xbox_InputMouseTakeCounts(&dx, &dy) == 0);
    /* And one taken meanwhile waits for the close. */
    open_menu();
    enhance_input_capture(1);
    CHECK(xbox_InputMouseTakeCounts(&dx, &dy) == 0);
    open_menu();
    CHECK(xbox_InputMouseTakeCounts(&dx, &dy) == 1);
    enhance_input_capture(0);
}

/* D3 under Proton: the game holds the mouse, and Wine sends the
 * window no move while it does, so the pointer still holds a stale place
 * when F10 opens the menu. The release that follows leaves the cursor at
 * the window's centre and Wine posts a move there: the resting cursor, not
 * the player's motion. Neither takes the selection or the device; a real
 * move after it does. */
static void test_pointer_placed_on_open(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r3;
    int thr, x, y, sel;
    start_with(ARMED, k_mods);
    xbox_InputPointerMove(3, 4);            /* the place before the capture */
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    l = lay_now();
    r3 = l ? vrow(l, 3) : NULL;
    CHECK(r3 != NULL);
    if (!l || !r3)
        return;
    thr = menu_pointer_threshold(l->s);
    x = CX(r3->r);
    y = CY(r3->r);
    sel = enhance_menu_selected();
    CHECK(sel != 3);
    CHECK(enhance_menu_device() == ENHANCE_DEV_KEYBOARD);
    xbox_InputPointerPlace(x, y);           /* the host's release */
    ptr_step();
    xbox_InputPointerMove(x, y);            /* Wine's move after it */
    ptr_step();
    CHECK(enhance_menu_selected() == sel);
    CHECK(enhance_menu_device() == ENHANCE_DEV_KEYBOARD);
    /* Placed and echoed between two steps, then a still mouse. */
    xbox_InputPointerPlace(x, y + 1);
    xbox_InputPointerMove(x, y + 1);
    ptr_step();
    ptr_step();
    CHECK(enhance_menu_selected() == sel);
    CHECK(enhance_menu_device() == ENHANCE_DEV_KEYBOARD);
    /* The player's motion counts from there. */
    ptr_move(x + thr, y + 1);
    CHECK(enhance_menu_selected() == 3);
    CHECK(enhance_menu_device() == ENHANCE_DEV_MOUSE);
    open_menu();
    CHECK(!enhance_menu_is_open());
    /* The warp's place told before the open, its move late after it (the
     * Deck: the window grew, the move to the new centre came with F10). */
    xbox_InputPointerMove(320, 240);
    xbox_InputPointerPlace(x, y);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    tap(0x24);                              /* Home: the first row, by key */
    sel = enhance_menu_selected();
    CHECK(sel != 3);
    xbox_InputPointerMove(x, y);
    ptr_step();
    CHECK(enhance_menu_selected() == sel);
    CHECK(enhance_menu_device() == ENHANCE_DEV_KEYBOARD);
    open_menu();
}

/* Binding rows carry a glyph form next to the plain text (F.2). */
static void test_ctl_glyphs(void)
{
    start_with(ARMED, k_bmods);
    open_menu();
    open_detail("B mod");
    CHECK(enhance_menu_row_glyph(row_index("Rise")) != NULL
          && !strcmp(enhance_menu_row_glyph(row_index("Rise")),
                     "{bind:rt}, {bind:x}, {bind:R} (keys {key:3}, {key:C})"));
    CHECK(enhance_menu_row_glyph(row_index("Toggle flight")) != NULL
          && !strcmp(enhance_menu_row_glyph(row_index("Toggle flight")), "{bind:F7}"));
    CHECK(enhance_menu_row_glyph(row_index("Speed")) != NULL
          && !enhance_menu_row_glyph(row_index("Speed"))[0]);
    CHECK(enhance_menu_row_glyph(-1) == NULL);
}

/* Reset <mod> controls: the bindings go back, the settings stay. */
static void test_ctl_reset(void)
{
    start_with(ARMED "[bmod]\nspeed = 2.0\n"
                     "[input.actions]\n\"bmod.toggle\" = [\"F8\"]\n"
                     "[input.controls]\n\"bmod.rise\" = [\"y\"]\n",
               k_bmods);
    open_menu();
    open_detail("B mod");
    CHECK(row_value("Rise") && !strcmp(s_val, "y (key V)"));
    CHECK(enhance_menu_select_row("Reset b mod controls"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "controls reset to defaults") != NULL);
    CHECK(row_value("Toggle flight") && !strcmp(s_val, "F7"));
    CHECK(row_value("Rise") && !strcmp(s_val, "rt, x, R (keys 3, C)"));
    CHECK(row_value("Speed") && !strcmp(s_val, "2.00"));
    CHECK(pending_has("input.actions.bmod.toggle", NULL));
    CHECK(pending_has("input.controls.bmod.rise", NULL));
    CHECK(!pending_any("bmod.speed"));
    open_menu();
}

/* A mouse button binds a fly button; a stick row and an action refuse
 * it; the click that might have started the capture never binds. */
static void test_ctl_mouse(void)
{
    char l[ENHANCE_ACTION_BINDS][ENHANCE_ACTION_TEXT];
    start_with(ARMED, k_bmods);
    open_menu();
    open_detail("B mod");
    ptr_move(200, 200);
    xbox_InputMouseEnable(1);

    ctl_capture_start("Rise");
    ptr_click(XBOX_POINTER_RIGHT, 200, 200);
    CHECK(!enhance_menu_capturing());
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 4
          && !strcmp(l[3], "mouse2"));
    CHECK(pending_has("input.controls.bmod.rise", "[\"rt\", \"x\", \"R\", \"mouse2\"]"));

    /* Held from before the capture: it waits for the release, then binds
     * nothing until a fresh click. */
    CHECK(enhance_menu_select_row("Rise"));
    xbox_InputPointerButton(XBOX_POINTER_MIDDLE, 1, 200, 200);
    ptr_step();
    tap(0x0D);
    xbox_InputPointerButton(XBOX_POINTER_MIDDLE, 0, 200, 200);
    ptr_step();
    ptr_step();
    CHECK(enhance_menu_capturing());
    tap(0x1B);
    CHECK(!enhance_menu_capturing());
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 4);

    ctl_capture_start("Move");
    ptr_click(XBOX_POINTER_LEFT, 200, 200);
    CHECK(!enhance_menu_capturing());
    CHECK(strstr(enhance_menu_status(), "a stick row takes a stick") != NULL);

    ctl_capture_start("Toggle flight");
    ptr_click(XBOX_POINTER_LEFT, 200, 200);
    CHECK(!enhance_menu_capturing());
    CHECK(strstr(enhance_menu_status(), "mouse input") != NULL);
    CHECK(row_value("Toggle flight") && !strcmp(s_val, "F7"));

    /* input.mouse off: the pointer still reaches the menu, but the mouse
     * records no press, so the click is refused rather than bound dead. */
    xbox_InputMouseEnable(0);
    ctl_capture_start("Rise");
    ptr_click(XBOX_POINTER_MIDDLE, 200, 200);
    CHECK(!enhance_menu_capturing());
    CHECK(strstr(enhance_menu_status(), "mouse3 refused: the mouse is off; turn on input.mouse first")
          != NULL);
    CHECK(xbox_mod_control_bindings(1, 1, l, ENHANCE_ACTION_BINDS, NULL) == 4);
    xbox_InputMouseEnable(-1);
    open_menu();
}

static void test_pointer_clicks(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    char v0[128];
    int i, page, sel;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    l = lay_now();
    if (!l) {
        CHECK(0);
        return;
    }

    /* The pill, and the label: the row's A. */
    r = vrow_with(l, 0);
    CHECK(r != NULL);
    if (r) {
        i = r->index;
        snprintf(v0, sizeof v0, "%s", row_val(i));
        ptr_click(XBOX_POINTER_LEFT, CX(r->pill), CY(r->pill));
        CHECK(enhance_menu_selected() == i);
        CHECK(strcmp(row_val(i), v0) != 0);
        CHECK(enhance_menu_unsaved() == 1);
        ptr_click(XBOX_POINTER_LEFT, r->r.x + 4, CY(r->r));
        CHECK(!strcmp(row_val(i), v0));
        CHECK(enhance_menu_unsaved() == 0);
    }

    /* The arrows. */
    l = lay_now();
    r = vrow_with(l, 2);
    CHECK(r != NULL);
    if (r) {
        i = r->index;
        snprintf(v0, sizeof v0, "%s", row_val(i));
        ptr_click(XBOX_POINTER_LEFT, CX(r->next), CY(r->next));
        CHECK(strcmp(row_val(i), v0) != 0);
        ptr_click(XBOX_POINTER_LEFT, CX(r->prev), CY(r->prev));
        CHECK(!strcmp(row_val(i), v0));
    }

    /* The slider: a press at a point snaps there, a drag follows, a move
     * with no button held does not. */
    l = lay_now();
    r = vrow_with(l, 1);
    CHECK(r != NULL);
    if (r) {
        int lx = r->track.x, rx = r->track.x + r->track.w - 1, ty = CY(r->track);
        char hi[128], lo[128];
        i = r->index;
        xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, lx, ty);
        ptr_step();
        snprintf(lo, sizeof lo, "%s", row_val(i));
        xbox_InputPointerMove(rx, ty);
        ptr_step();
        snprintf(hi, sizeof hi, "%s", row_val(i));
        CHECK(strcmp(hi, lo) != 0);
        xbox_InputPointerMove(lx, ty);
        ptr_step();
        CHECK(!strcmp(row_val(i), lo));
        xbox_InputPointerMove(rx, ty);
        ptr_step();
        CHECK(!strcmp(row_val(i), hi));
        xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, rx, ty);
        ptr_step();
        ptr_move(lx, ty);
        CHECK(!strcmp(row_val(i), hi));
        enhance_menu_revert();
    }

    /* The header's hints and size buttons. */
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_HINTS]), CY(l->hbtn[MENU_HB_HINTS]));
    CHECK(enhance_menu_hints_inline());
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_HINTS]), CY(l->hbtn[MENU_HB_HINTS]));
    CHECK(!enhance_menu_hints_inline());
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_SIZE]), CY(l->hbtn[MENU_HB_SIZE]));
    CHECK(enhance_menu_size() == 1);
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_SIZE]), CY(l->hbtn[MENU_HB_SIZE]));
    CHECK(enhance_menu_size() == 0);

    /* A toolbar entry: that section, the content focused. */
    l = lay_now();
    CHECK(l->nsec > 2);
    ptr_click(XBOX_POINTER_LEFT, CX(l->sec[2]), CY(l->sec[2]));
    CHECK(enhance_menu_page() != 0);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->sec[0]), CY(l->sec[0]));
    CHECK(enhance_menu_page() == 0);

    /* Outside the panel: nothing. */
    l = lay_now();
    CHECK(l->panel.x + l->panel.w < l->place.w - 20);
    page = enhance_menu_page();
    sel = enhance_menu_selected();
    ptr_click(XBOX_POINTER_LEFT, l->place.w - 10, l->place.h / 2);
    CHECK(enhance_menu_is_open() && enhance_menu_page() == page && enhance_menu_selected() == sel);
    CHECK(enhance_menu_unsaved() == 0);
    xbox_InputPointerWheel(-3);
    ptr_step();
    CHECK(enhance_menu_is_open() && enhance_menu_selected() == sel);

    /* The footer's Save, then its Cancel leaves. */
    change_scale();
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->fbtn[MENU_FB_SAVE]), CY(l->fbtn[MENU_FB_SAVE]));
    CHECK(enhance_menu_unsaved() == 0);
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->fbtn[MENU_FB_CANCEL]), CY(l->fbtn[MENU_FB_CANCEL]));
    CHECK(!enhance_menu_is_open());

    /* The close button asks; the dialog's buttons and the right button. */
    open_menu();
    change_scale();
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_CLOSE]), CY(l->hbtn[MENU_HB_CLOSE]));
    CHECK(enhance_menu_dialog() >= 0);
    advance(160);
    l = lay_now();
    CHECK(l->dlg_on);
    ptr_click(XBOX_POINTER_LEFT, CX(l->dlg_btn[2]), CY(l->dlg_btn[2]));   /* Go Back */
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0 && enhance_menu_unsaved() == 1);
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_CLOSE]), CY(l->hbtn[MENU_HB_CLOSE]));
    advance(160);
    ptr_click(XBOX_POINTER_RIGHT, 10, 10);                               /* Go Back */
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_CLOSE]), CY(l->hbtn[MENU_HB_CLOSE]));
    advance(160);
    l = lay_now();
    ptr_click(XBOX_POINTER_LEFT, CX(l->dlg_btn[0]), CY(l->dlg_btn[0]));   /* Exit without saving */
    CHECK(!enhance_menu_is_open());

    /* The right button is the pad's B: the rail, then back (D6). */
    open_menu();
    l = lay_now();
    r = vrow(l, 1);
    CHECK(r != NULL);
    if (r) {
        ptr_click(XBOX_POINTER_RIGHT, CX(r->r), CY(r->r));
        CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
        ptr_click(XBOX_POINTER_RIGHT, CX(r->r), CY(r->r));
        CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    }
    CHECK(enhance_menu_is_open());
    open_menu();
    CHECK(!enhance_menu_is_open());
}

/* The wheel scrolls the rows and leaves the selection; the next key brings
 * it back into view. */
static void test_pointer_wheel(void)
{
    const struct menu_layout *l = NULL;
    int found = 0, sel, max;
    start_with(ARMED, k_mods);
    open_menu();
    for (int p = 0; p < enhance_menu_page_count() && !found; p++) {
        if (!enhance_menu_set_page(enhance_menu_page_name(p)))
            continue;
        l = lay_now();
        found = l && l->scrollbar;
    }
    CHECK(found);
    if (!found)
        return;
    l = lay_now();
    ptr_move(l->row[0].r.x + 4, CY(l->row[0].r));     /* over the label */
    sel = enhance_menu_selected();
    max = enhance_menu_rows() - l->vis;
    xbox_InputPointerWheel(-2);                 /* toward the player: down */
    ptr_step();
    l = lay_now();
    CHECK(l->scroll == (max < 2 ? max : 2));
    CHECK(enhance_menu_selected() == sel);
    xbox_InputPointerWheel(5);
    ptr_step();
    CHECK(lay_now()->scroll == 0);
    xbox_InputPointerWheel(-100);
    ptr_step();
    l = lay_now();
    CHECK(l->scroll == max);
    CHECK(enhance_menu_selected() == sel);
    tap(0x28);                                  /* re-anchors */
    l = lay_now();
    CHECK(enhance_menu_selected() >= l->scroll && enhance_menu_selected() < l->scroll + l->vis);
    open_menu();
}

/* A tap: the press and its release both between two menu steps (a
 * trackpad's tap, a touch, a window pumped at flips) still clicks, where it
 * was pressed. */
static void ptr_tap(unsigned b, int x, int y)
{
    xbox_InputPointerButton(b, 1, x, y);
    xbox_InputPointerButton(b, 0, x, y);
    ptr_step();
}

/* The review's cases: taps between steps, the dialog's swallow for the
 * pointer, a press after a wheel scroll spent on the re-anchor, a drag set
 * once on the item's grid. */
#define AN_ROWS 40
static struct enhance_item s_an[AN_ROWS];
static char s_an_key[AN_ROWS][16], s_an_label[AN_ROWS][16];

static void test_pointer_taps(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    char v0[128];
    int i, found = 0, sel;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    l = lay_now();
    r = vrow_with(l, 0);
    CHECK(r != NULL);
    if (r) {
        i = r->index;
        snprintf(v0, sizeof v0, "%s", row_val(i));
        ptr_tap(XBOX_POINTER_LEFT, CX(r->pill), CY(r->pill));
        CHECK(enhance_menu_selected() == i);
        CHECK(strcmp(row_val(i), v0) != 0);
        /* Tapped on the pill, then moved away before the step: the press's
         * place is the one that counts. */
        xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, CX(r->pill), CY(r->pill));
        xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, CX(r->pill), CY(r->pill));
        xbox_InputPointerMove(l->place.w - 10, l->place.h / 2);
        ptr_step();
        CHECK(!strcmp(row_val(i), v0));
        CHECK(enhance_menu_unsaved() == 0);
    }
    /* A right tap is the pad's B. */
    ptr_tap(XBOX_POINTER_RIGHT, 10, 10);
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    press_a();
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);

    /* The slider: a tap at its right end is its top, set once; Right adds
     * nothing past it. */
    l = lay_now();
    r = vrow_with(l, 1);
    CHECK(r != NULL);
    if (r) {
        char hi[128];
        i = r->index;
        ptr_tap(XBOX_POINTER_LEFT, r->track.x + r->track.w - 1, CY(r->track));
        snprintf(hi, sizeof hi, "%s", row_val(i));
        CHECK(enhance_menu_selected() == i);
        tap(0x27);
        CHECK(!strcmp(row_val(i), hi));
        ptr_tap(XBOX_POINTER_LEFT, r->track.x, CY(r->track));
        snprintf(v0, sizeof v0, "%s", row_val(i));
        CHECK(strcmp(v0, hi) != 0);
        tap(0x25);
        CHECK(!strcmp(row_val(i), v0));       /* the bottom */
        enhance_menu_revert();
    }

    /* The dialog's buttons and the right button wait out its swallow, as
     * the pad's do: a double click on the close button does not answer it. */
    change_scale();
    l = lay_now();
    ptr_tap(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_CLOSE]), CY(l->hbtn[MENU_HB_CLOSE]));
    CHECK(enhance_menu_dialog() >= 0);
    l = lay_now();
    CHECK(l->dlg_on);
    ptr_tap(XBOX_POINTER_LEFT, CX(l->dlg_btn[0]), CY(l->dlg_btn[0]));   /* Exit without saving */
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() >= 0);
    ptr_tap(XBOX_POINTER_RIGHT, 10, 10);
    CHECK(enhance_menu_dialog() >= 0);
    advance(160);
    ptr_tap(XBOX_POINTER_RIGHT, 10, 10);                               /* Go Back */
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0 && enhance_menu_unsaved() == 1);
    enhance_menu_revert();

    /* After a wheel scroll, the next press only brings the selection back
     * into view: Right on a row the player has not seen yet sets nothing.
     * A Game section long enough to scroll, every row a choice. */
    start_with(ARMED, NULL);
    for (i = 0; i < AN_ROWS; i++) {
        snprintf(s_an_key[i], sizeof s_an_key[i], "fx.an%d", i);
        snprintf(s_an_label[i], sizeof s_an_label[i], "Anchor %d", i);
        s_an[i] = k_gm_stage;
        s_an[i].key = s_an_key[i];
        s_an[i].label = s_an_label[i];
        CHECK(enhance_menu_add(&s_an[i]));
    }
    open_menu();
    CHECK(enhance_menu_set_page("Game"));
    l = lay_now();
    found = l && l->scrollbar;
    CHECK(found);
    if (found) {
        ptr_move(CX(l->row[0].r), CY(l->row[0].r));          /* the wheel goes where it points */
        CHECK(enhance_menu_select_row("Anchor 0"));
        sel = enhance_menu_selected();
        xbox_InputPointerWheel(-100);
        ptr_step();
        l = lay_now();
        CHECK(sel < l->scroll);
        tap(0x27);
        l = lay_now();
        CHECK(enhance_menu_selected() >= l->scroll && enhance_menu_selected() < l->scroll + l->vis);
        CHECK(enhance_menu_unsaved() == 0);
        tap(0x27);                                                   /* now it sets */
        CHECK(enhance_menu_unsaved() == 1);
        enhance_menu_revert();
    }
    open_menu();
}

/* D1, D5: help lives in the detail pane the layout reserves,
 * never over a row, under the key and the pointer alike; inline and off
 * give the pane's room back to the rows. */
static int rect_meet(struct menu_rect a, struct menu_rect b)
{
    return a.w > 0 && a.h > 0 && b.w > 0 && b.h > 0 && a.x < b.x + b.w && b.x < a.x + a.w
        && a.y < b.y + b.h && b.y < a.y + a.h;
}

/* The menu's list after time passes with nothing pressed: the same. The
 * card once seen came 350 to 500 ms after a selection settled, drawn
 * over the rows from the draw itself, outside the layout's rects. */
static int list_settles(void)
{
    const struct nv2a_ovl_list *ol;
    uint32_t sum;
    enhance_menu_draw(f_clock());
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    if (!ol)
        return 0;
    sum = ol->sum;
    for (int t = 0; t < 4; t++) {
        advance(200);
        poll0();
        enhance_menu_draw(f_clock());
        ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
        if (!ol || ol->sum != sum)
            return 0;
    }
    return 1;
}

static void test_tooltip(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    int vh;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_hints() == MENU_HINTS_DETAIL);
    CHECK(enhance_menu_set_page("Render"));
    tap(0x28);
    CHECK(enhance_menu_row_help(enhance_menu_selected())[0] != 0);
    CHECK(list_settles());                      /* the key's selection: no timed card */
    l = lay_now();
    CHECK(l->detail.h > 0 && l->detail_lines >= 1);
    for (int i = 0; i < l->nvrow; i++)
        CHECK(!rect_meet(l->row[i].r, l->detail));
    CHECK(!rect_meet(l->viewport, l->detail));
    vh = l->viewport.h;
    r = vrow(l, 3);
    CHECK(r != NULL);
    if (r) {
        struct menu_hit h;
        ptr_move(CX(r->r), CY(r->r));
        CHECK(enhance_menu_selected() == 3);
        CHECK(list_settles());                  /* the pointer resting on it: none */
        l = lay_now();
        for (int i = 0; i < l->nvrow; i++)
            CHECK(!rect_meet(l->row[i].r, l->detail));
        h = menu_hit(l, l->detail.x + 1, l->detail.y + 1);
        CHECK(h.region == MENU_HIT_DETAIL);
    }
    pad_b();                                    /* the rail: the pane stays */
    l = lay_now();
    CHECK(l->detail.h > 0);
    press_a();
    tap(0x70);                                  /* F1: inline */
    CHECK(enhance_menu_hints_inline());
    l = lay_now();
    CHECK(l->detail.h == 0 && l->viewport.h > vh);   /* the pane's room is the rows' */
    tap(0x70);                                  /* off */
    CHECK(enhance_menu_hints() == MENU_HINTS_OFF);
    CHECK(lay_now()->detail.h == 0);
    tap(0x70);
    CHECK(enhance_menu_hints() == MENU_HINTS_DETAIL);
    open_menu();

    start_with(ARMED "[overlay]\nmenu_hints = \"off\"\n", k_mods);
    CHECK(enhance_menu_hints() == MENU_HINTS_OFF);
    open_menu();
    tap(0x28);
    CHECK(lay_now()->detail.h == 0);
    open_menu();
    /* The pane's old name, from a config written before it. */
    start_with(ARMED "[overlay]\nmenu_hints = \"tooltip\"\n", k_mods);
    CHECK(enhance_menu_hints() == MENU_HINTS_DETAIL);
}

/* overlay.menu_hints: F1, L3 on its release and the header's ? cycle
 * detail, inline and off; it is written alone at once, and
 * RECOMP_CONFIG=none writes nothing. */
static void test_hints_key(void)
{
    start_with(ARMED, k_mods);
    CHECK(enhance_menu_hints() == MENU_HINTS_DETAIL);
    open_menu();
    change_scale();
    tap(0x70);
    CHECK(enhance_menu_hints() == MENU_HINTS_INLINE);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_hints = \"inline\"") != NULL);
    CHECK(strstr(s_file, "render") == NULL);    /* the pending scale stays pending */
    CHECK(enhance_menu_unsaved() == 1);
    hold_btn(XBOX_GAMEPAD_LEFT_THUMB, 1);
    advance(16);
    poll0();
    CHECK(enhance_menu_hints() == MENU_HINTS_INLINE);   /* not on the press */
    hold_btn(XBOX_GAMEPAD_LEFT_THUMB, 0);
    advance(16);
    poll0();
    CHECK(enhance_menu_hints() == MENU_HINTS_OFF);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_hints = \"off\"") != NULL);
    tap(0x70);
    CHECK(enhance_menu_hints() == MENU_HINTS_DETAIL);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_hints = \"detail\"") != NULL);
    tap(0x70);
    enhance_menu_revert();
    open_menu();
    start_with(read_file("config/config.toml"), k_mods);
    CHECK(enhance_menu_hints() == MENU_HINTS_INLINE);

    set_env("RECOMP_CONFIG", "none");
    set_env("RECOMP_MENU", "1");
    start_with(ARMED "[overlay]\nmenu_hints = \"off\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_hints() == MENU_HINTS_DETAIL);   /* the file is not read */
    tap(0x70);
    CHECK(enhance_menu_hints() == MENU_HINTS_INLINE);
    read_file("config/config.toml");
    CHECK(strstr(s_file, "menu_hints = \"off\"") != NULL);   /* untouched */
    open_menu();
    set_env("RECOMP_MENU", NULL);
    set_env("RECOMP_CONFIG", NULL);
}

/* The on-screen keyboard's model, geometry and hit test (D4). */
/* Esc and Backspace are B (D6): from a section's rows they go up to the
 * rail and from the rail back, never out; with Shift, Esc is Cancel,
 * through the dialog when a change is unsaved. */
static void test_back_keys(void)
{
    static const unsigned keys[] = { 0x1B, 0x08 };
    for (int k = 0; k < 2; k++) {
        start_with(ARMED, k_mods);
        open_menu();
        CHECK(enhance_menu_set_page("Render"));
        CHECK(enhance_menu_select_row("Scaling filter"));
        if (enhance_menu_focus() != MENU_FOCUS_CONTENT)
            tap(0x28);
        CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
        tap(keys[k]);
        CHECK(enhance_menu_is_open() && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
        tap(keys[k]);
        CHECK(enhance_menu_is_open() && enhance_menu_focus() == MENU_FOCUS_CONTENT);
        esc_leave();
        CHECK(!enhance_menu_is_open());

        open_menu();
        CHECK(enhance_menu_set_page("Render"));
        CHECK(enhance_menu_select_row("Scaling filter"));
        if (enhance_menu_focus() != MENU_FOCUS_CONTENT)
            tap(0x28);
        tap(0x27);
        CHECK(enhance_menu_unsaved() == 1);
        tap(keys[k]);
        CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR && enhance_menu_dialog() < 0);
        tap(keys[k]);
        CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT && enhance_menu_dialog() < 0);
        esc_leave();
        CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
        advance(160);
        tap('N');
        CHECK(!enhance_menu_is_open());
    }
}

/* The page shown with a row whose control is this (vrow_with's what), or
 * NULL; the layout is the page's. */
static const struct menu_layout_row *page_with(int what, const struct menu_layout **lp)
{
    for (int p = 0; p < enhance_menu_page_count(); p++) {
        const struct menu_layout *l;
        const struct menu_layout_row *r;
        if (!enhance_menu_set_page(enhance_menu_page_name(p)))
            continue;
        l = lay_now();
        r = vrow_with(l, what);
        if (r) {
            *lp = l;
            return r;
        }
    }
    return NULL;
}

/* One notch over a control: the value one step along, as the pad's Right
 * (or Left) gives it, live and unsaved; the rows stay where they are. */
static void wheel_check(int x, int y, int index)
{
    char v0[128], v1[128];
    int scroll = lay_now()->scroll, unsaved = enhance_menu_unsaved();
    snprintf(v0, sizeof v0, "%s", row_val(index));
    ptr_move(x, y);
    xbox_InputPointerWheel(1);
    ptr_step();
    snprintf(v1, sizeof v1, "%s", row_val(index));
    CHECK(strcmp(v1, v0) != 0);
    CHECK(enhance_menu_unsaved() == unsaved + 1);
    CHECK(enhance_menu_selected() == index && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    CHECK(lay_now()->scroll == scroll);
    xbox_InputPointerWheel(-1);
    ptr_step();
    CHECK(!strcmp(row_val(index), v0));
    CHECK(enhance_menu_unsaved() == unsaved);
    /* The pad's step from the same value lands where the notch did. */
    tap(0x27);
    CHECK(!strcmp(row_val(index), v1));
    tap(0x25);
    CHECK(!strcmp(row_val(index), v0));
}

/* The wheel over a slider or a choice steps it, one step a notch; over a
 * label it scrolls (test_pointer_wheel). */
static void test_pointer_wheel_steps(void)
{
    const struct menu_layout *l = NULL;
    const struct menu_layout_row *r;
    int index;
    start_with(ARMED, k_mods);
    open_menu();
    r = page_with(1, &l);
    CHECK(r != NULL);
    if (r) {
        index = r->index;
        wheel_check(CX(r->track), CY(r->track), index);
    }
    r = page_with(2, &l);
    CHECK(r != NULL);
    if (r) {
        index = r->index;
        wheel_check(CX(r->next), CY(r->next), index);
        r = vrow(lay_now(), index);
        CHECK(r != NULL);
        if (r)
            wheel_check((r->prev.x + r->prev.w + r->next.x) / 2, CY(r->next), index);
        /* Over "<" in the row's top margin, off the arrow's 6u box: the
         * wheel still steps (it scrolled), and a click steps back as the
         * pad's Left does (no part was OK, a step forward). */
        r = vrow(lay_now(), index);
        CHECK(r != NULL && r->prev.y > r->r.y);
        if (r) {
            char v0[128], v1[128];
            int px = CX(r->prev), py = r->r.y + 1;
            wheel_check(px, py, index);
            snprintf(v0, sizeof v0, "%s", row_val(index));
            ptr_move(px, py);
            ptr_click(XBOX_POINTER_LEFT, px, py);
            snprintf(v1, sizeof v1, "%s", row_val(index));
            CHECK(strcmp(v1, v0) != 0);
            CHECK(enhance_menu_selected() == index);
            /* The pad's Right undoes it and its Left does it again. */
            tap(0x27);
            CHECK(!strcmp(row_val(index), v0));
            tap(0x25);
            CHECK(!strcmp(row_val(index), v1));
            tap(0x27);
        }
    }
    open_menu();
}

/* The Deck at its floor (s 4/3) and at ui 2, as the player has it. */
static void deck_start(const char *toml, const struct xbox_mod *const *mods)
{
    static struct nv2a_ovl_display deck = { 1280, 800, 1.0f, 0, 0 };
    nv2a_overlay_display_mark_deck(&deck, "1");
    s_display = &deck;
    start_with(toml, mods);
    s_display = NULL;
    nv2a_overlay_set_placement(0, 0, 1280, 800);
}

/* A mod's name as its page's header is fitted (D11.7): cased and drawn
 * whole it ran under the scrollbar and out of the panel, with no
 * ellipsis. On the Deck at ui 2, as the player has it. */
static const struct xbox_mod_desc k_hfm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "Wide Mod Name Running Well Past The Header Edge Of Its Own Page",
    "Long.", NULL, "1.0", NULL, 0, NULL, 0
};
static const struct xbox_mod k_hfm = { "hfmod", bm_init, NULL, &k_hfm_desc };
static const struct xbox_mod *const k_hfmods[] = { &k_hfm, NULL };

static void test_header_fit(void)
{
    const struct nv2a_ovl_list *l;
    const struct menu_layout *ly;
    const struct menu_layout_row *r;
    uint32_t accent = premul_of(nv2a_ovl_theme()->header_text);
    float right = -1e9f;
    int n = 0;

    deck_start(ARMED, k_hfmods);
    open_menu();
    open_detail("Wide Mod Name Running Well Past The Header Edge Of Its Own Page");
    enhance_menu_draw(100000);
    l = nv2a_overlay_acquire(NV2A_OVL_MENU);
    ly = enhance_menu_last_layout();
    r = vrow(ly, 0);
    CHECK(l != NULL && r != NULL);
    for (uint32_t i = 0; l && r && i < l->nvtx; i++) {
        const struct nv2a_ovl_vtx *v = &l->vtx[i];
        if (v->rgba != accent || v->y < (float)r->line.y || v->y > (float)(r->line.y + r->line.h))
            continue;
        n++;
        if (v->x > right)
            right = v->x;
    }
    CHECK(n > 0);
    CHECK(r && right <= (float)(r->line.x + r->line.w) + 0.5f);
    open_menu();
}

/* The Files reset's dialog at ui 2 on the Deck's 4:3 (the game's
 * 1067x800 inside 1280x800). Its two sentences were drawn one line each,
 * cut at the dialog's edge ("Every setting, binding and sh..."): the body
 * wraps to the dialog's width, as the leave dialog's would, and the box
 * grows to its lines. */
static void test_dialog_body_wraps(void)
{
    const struct menu_layout *l;
    const char *shown, *body;
    char joined[1024];
    size_t n = 0;
    int lines = 1;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
    nv2a_overlay_set_placement(106, 0, 1067, 800);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    CHECK(enhance_menu_dialog() == 1);
    l = lay_now();
    CHECK(l != NULL && l->dlg_on);
    shown = enhance_menu_dialog_shown();
    body = enhance_menu_dialog_text();
    CHECK(strstr(shown, "\xE2\x80\xA6") == NULL);         /* no line cut */
    for (const char *c = shown; *c && n + 1 < sizeof joined; c++) {
        lines += *c == '\n';
        joined[n++] = *c == '\n' ? ' ' : *c;
    }
    joined[n] = 0;
    {
        char want[1024];
        size_t m = 0;
        for (const char *c = body; *c && m + 1 < sizeof want; c++)
            want[m++] = *c == '\n' ? ' ' : *c;
        want[m] = 0;
        CHECK(!strcmp(joined, want));                      /* every word drawn */
    }
    CHECK(lines > 2);                                      /* it wrapped */
    /* The box holds every line, the hint and the buttons inside it. */
    if (l && l->dlg_on) {
        CHECK(l->dlg_line_y + (lines + 1) * l->dlg_line_h <= l->dlg_btn[0].y);
        CHECK(l->dlg.y >= l->panel.y && l->dlg.y + l->dlg.h <= l->panel.y + l->panel.h);
    }
    esc_leave();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* A paragraph taller than the viewport goes on in rows that each fit it,
 * so the wheel reaches every line: at ui 2 on the Deck an About is two
 * lines a row; as one row its tail was out of reach (one row is the
 * scroll's step). */
/* A paragraph row's lines are drawn lh[PARA] apart. The glyph
 * quads inside the row's text box, grouped into lines by their tops (a gap
 * over half a line starts the next); each line's highest top is its
 * tallest glyph's (a capital's or an ascender's, a few pixels apart), so
 * line to line they step by the pitch within a quarter unit; at the body's
 * pitch they would step a unit short. Returns the lines seen,
 * -1 off the pitch. */
static int para_pitch_ok(const struct menu_layout *l, const struct menu_layout_row *vr)
{
    const struct nv2a_ovl_list *ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    float tops[512], line[16];
    int nt = 0, nl = 0, lh = l->lh[MENU_ROLE_PARA];
    for (uint32_t i = 0; ol && i + 3 < ol->nvtx && nt < 512; i += 4) {
        float y0 = ol->vtx[i].y, y1 = y0, x0 = ol->vtx[i].x;
        for (int k = 1; k < 4; k++) {
            float y = ol->vtx[i + k].y;
            y0 = y < y0 ? y : y0;
            y1 = y > y1 ? y : y1;
            x0 = ol->vtx[i + k].x < x0 ? ol->vtx[i + k].x : x0;
        }
        if (y1 - y0 >= lh || x0 < vr->text.x || x0 >= vr->text.x + vr->text.w
            || y0 < vr->text.y - 1 || y1 > vr->text.y + vr->text.h + 1)
            continue;
        tops[nt++] = y0;
    }
    for (int i = 1; i < nt; i++)   /* insertion sort: a few hundred tops */
        for (int k = i; k > 0 && tops[k] < tops[k - 1]; k--) {
            float t = tops[k];
            tops[k] = tops[k - 1];
            tops[k - 1] = t;
        }
    for (int i = 0; i < nt && nl < 16; i++)
        if (!nl || tops[i] - line[nl - 1] > lh / 2)
            line[nl++] = tops[i];
    for (int i = 1; i < nl; i++) {
        float d = line[i] - line[i - 1];
        if (d < lh - l->u / 4.0f || d > lh + l->u / 4.0f) {
            printf("para line %d at %.1f, %.1f under the last; want %d\n", i, line[i], d, lh);
            return -1;
        }
    }
    return nl;
}

static void test_para_reach(void)
{
    const struct menu_layout *l;
    int about, last, seen[64] = {0}, off = 0, pitched = 0;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_bmods);
    open_menu();
    open_detail("B mod");
    about = row_index("About");
    CHECK(about >= 0);
    if (about < 0) {
        open_menu();
        nv2a_overlay_reset_for_test();
        return;
    }
    l = lay_now();
    CHECK(l->u == 11);
    /* About, then its further rows: no label, each its slice of the text. */
    for (last = about; last + 1 < enhance_menu_rows() && last + 1 < 64; last++) {
        char lb[96], v[128];
        enhance_menu_row(last + 1, lb, sizeof lb, v, sizeof v, NULL);
        if (lb[0] || enhance_menu_row_lines(last + 1) < 1)
            break;
        off = (int)(strstr(BM_SUMMARY + off, v) ? strstr(BM_SUMMARY + off, v) - BM_SUMMARY : -1);
        CHECK(off > 0);
        if (off < 0)
            break;
    }
    CHECK(last > about);
    {
        int total = 0;
        for (int i = about; i <= last; i++)
            total += enhance_menu_row_lines(i);
        CHECK(total >= 4);
    }
    /* Over the labels' column, where the wheel scrolls: up to the top
     * (the selection's follow left the page scrolled to it), then down a
     * row a notch to the end. */
    ptr_move(l->viewport.x + 2 * l->u, l->viewport.y + 4);
    xbox_InputPointerWheel(100);
    ptr_step();
    CHECK(lay_now()->scroll == 0);
    for (int step = 0; step < 64; step++) {
        l = lay_now();
        for (int i = 0; i < l->nvrow; i++) {
            const struct menu_layout_row *vr = &l->row[i];
            if (vr->index >= about && vr->index <= last) {
                CHECK(vr->r.h <= l->viewport.h);
                if (!vr->clipped) {
                    int nl = para_pitch_ok(l, vr);
                    seen[vr->index] = 1;
                    CHECK(nl == enhance_menu_row_lines(vr->index));
                    pitched += nl > 1;
                }
            }
        }
        if (l->scroll >= l->max_scroll)
            break;
        xbox_InputPointerWheel(-1);
        ptr_step();
    }
    for (int i = about; i <= last; i++)
        CHECK(seen[i]);
    CHECK(pitched > 0);
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* D12: the Deck's footer with the pairs the menu draws, measured as it
 * draws them (key caps and all), for the pad, the keys and the mouse:
 * the buttons keep their glyphs and two pairs at least stay. */
static void test_footer_deck(void)
{
    const struct menu_layout *l;
    deck_start(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    for (int d = 0; d < 3; d++) {
        if (d == 0)
            press(XBOX_GAMEPAD_DPAD_DOWN);
        else if (d == 1)
            tap(0x28);
        else {
            ptr_move(300, 300);
            ptr_move(340, 320);
        }
        CHECK(enhance_menu_device() == (d == 0 ? ENHANCE_DEV_PAD : d == 1 ? ENHANCE_DEV_KEYBOARD
                                                                         : ENHANCE_DEV_MOUSE));
        l = lay_now();
        CHECK(l->u == 5);
        CHECK(l->foot_glyph && !l->foot_shrunk && l->nhint >= 2);
        if (l->nhint > 2)
            CHECK(l->summary.w > 0);
        printf("Deck footer, device %d: %d pairs, summary %s, Cancel %d, Save %d\n", d, l->nhint,
               l->summary.w ? "shown" : "dropped", l->fbtn[0].w, l->fbtn[1].w);
    }
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* D11.7 under hints = inline: a help longer than its two lines ends in an
 * ellipsis, never cut silently mid-sentence. */
static void test_inline_hint_cut(void)
{
    static const char *const pages[] = { "Render", "Pack", "Controls", "Debug" };
    int cut = 0, whole = 0;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\nmenu_hints = \"inline\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_hints() == MENU_HINTS_INLINE);
    for (size_t p = 0; p < sizeof pages / sizeof pages[0]; p++) {
        const struct menu_layout *l;
        if (!enhance_menu_set_page(pages[p]))
            continue;
        l = lay_now();
        for (int k = 0; k < l->nvrow; k++) {
            char d[1024], flat[1024];
            const char *help = enhance_menu_row_help(l->row[k].index);
            int n = enhance_menu_row_hint_drawn(l->row[k].index, d, sizeof d);
            size_t len;
            if (n < 0 || !help)
                continue;
            CHECK(n >= 1 && n <= 2);
            snprintf(flat, sizeof flat, "%s", d);
            for (char *c = flat; *c; c++)
                if (*c == '\n')
                    *c = ' ';
            len = strlen(flat);
            if (!strcmp(flat, help)) {
                whole++;
            } else {
                CHECK(len >= 3 && !strcmp(flat + len - 3, "\xE2\x80\xA6"));
                cut++;
            }
        }
    }
    CHECK(cut > 0 && whole > 0);
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* D5, D11.7: a help longer than the 160 bytes a row once held
 * reaches the pane whole; the pane shows what fits and ends in the
 * overflow cue, never a sentence cut short with no cue. */
#define LM_HELP "Draws each character's model at its full detail at every distance, where " \
                "the game swaps in a coarser one past a few metres. Costs some speed in busy " \
                "stages; the change shows at the next stage load."
#define LM_ON_HELP "Sharper characters: {ctl:go} swaps the models."
#define LM_ABOUT "Keeps the characters at their best model. The game keeps three models of " \
                 "each character and picks one by the distance to the camera, so a character " \
                 "a few metres off is drawn with a fraction of its polygons. This mod pins " \
                 "the finest one. It costs some speed in the busiest stages, more so with " \
                 "the render scale up, and none at all in the menus. Turn it off to compare, " \
                 "or if a stage slows down on a handheld."
static const struct xbox_mod_setting k_lm_set[] = {
    { "enabled", "lmod.enabled", NULL, NULL, "Enabled", LM_ON_HELP, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 1, 0, 0, 0, NULL },
    { "detail", "lmod.detail", NULL, NULL, "Character detail", LM_HELP, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, 0, 0, 0, 0, 0, NULL },
    /* A unit as long as a row: the value takes the label's whole room. */
    { "spin", "lmod.spin", NULL, NULL, "Spin", NULL,
      " turns a second about the vertical axis, for each character on screen",
      XBOX_SET_INT, ENHANCE_LIVE, 0, 0, 0, 10, 1, NULL },
};
static const char *const k_lm_go_def[] = { "F6", NULL };
/* The Free camera's HUD and flight keys, labels, "while flying" and
 * bindings as they filled a ui 2 row on the Deck's 4:3 surface. */
static const char *const k_lm_hud_def[] = { "F7", NULL };
static const char *const k_lm_fly_def[] = { "F4", "guide+y", NULL };
static const struct xbox_mod_control k_lm_ctl[] = {
    { "go", "Swap models", NULL, NULL, XBOX_CTL_ACTION, k_lm_go_def, NULL, NULL },
    { "hud", "Toggle HUD", NULL, "while flying", XBOX_CTL_ACTION, k_lm_hud_def, NULL, NULL },
    { "fly", "Toggle flight", NULL, NULL, XBOX_CTL_ACTION, k_lm_fly_def, NULL, NULL },
};
static const struct xbox_mod_desc k_lm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "Long mod", LM_ABOUT, NULL, NULL, k_lm_set, 3, k_lm_ctl, 3
};
static const struct xbox_mod k_lm = { "lmod", bm_init, NULL, &k_lm_desc };
static const struct xbox_mod *const k_lmods[] = { &k_lm, NULL };

/* The pane's lines joined back into the text they wrap: a break eats the
 * spaces before it, one here. */
static void unwrap(char *s)
{
    for (; *s; s++)
        if (*s == '\n')
            *s = ' ';
}

static void detail_long_at(int deck)
{
    char all[2048], shown[2048];
    const struct menu_layout *l;
    int n, cue;
    if (deck)
        deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_lmods);
    else
        start_with(ARMED, k_lmods);
    open_menu();
    open_detail("Long mod");
    CHECK(enhance_menu_select_row("Character detail"));
    enhance_menu_set_toolbar_focus(0);
    CHECK(strlen(LM_HELP) > 160);
    CHECK(enhance_menu_row_help(enhance_menu_selected())
          && !strcmp(enhance_menu_row_help(enhance_menu_selected()), LM_HELP));
    l = lay_now();
    n = enhance_menu_detail_drawn(all, sizeof all, shown, sizeof shown, &cue);
    CHECK(l && n >= 2 && l->detail_lines >= 1);
    if (l && n >= 2) {
        /* Every line the help wraps to, then the meta: the whole text. */
        unwrap(all);
        CHECK(!strncmp(all, LM_HELP, strlen(LM_HELP)));
        /* The cue exactly when lines are left over, and then the shown
         * text stops short of the help on a prefix of it. */
        CHECK(cue == (n > l->detail_lines));
        if (deck)
            CHECK(cue && l->detail_lines < n);
        unwrap(shown);
        if (cue)
            CHECK(strlen(shown) < strlen(LM_HELP) && !strncmp(LM_HELP, shown, strlen(shown)));
        printf("long help (%s): %d lines, %d shown, cue %d\n", deck ? "Deck ui 2" : "1080p", n,
               l->detail_lines, cue);
    }
    open_menu();
    if (deck)
        nv2a_overlay_reset_for_test();
}

static void test_detail_long_help(void)
{
    detail_long_at(0);
    detail_long_at(1);
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* The colour the reference raster gives the pixel at x, y of the menu. */
static uint32_t menu_px(int w, int h, int x, int y)
{
    const struct nv2a_ovl_list *ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    uint32_t *px, c;
    if (!ol || x < 0 || y < 0 || x >= w || y >= h)
        return 0;
    px = calloc((size_t)w * h, 4);
    if (!px)
        return 0;
    nv2a_ovl_ref_draw(px, w, h, ol, nv2a_overlay_atlas());
    c = px[(size_t)y * w + x];
    free(px);
    return c;
}

/* An RGB at most d from want's in each channel (the raster's bytes are
 * R, G, B, A in memory). */
static int px_near(uint32_t c, uint32_t want_rgb, int d)
{
    const unsigned char *p = (const unsigned char *)&c;
    for (int k = 0; k < 3; k++) {
        int w = (int)(want_rgb >> (16 - 8 * k) & 0xff);
        if (p[k] - w > d || w - p[k] > d)
            return 0;
    }
    return 1;
}

/* D6: the selected row has its 1u accent bar and ring only
 * while the rows have the focus; with the rail's or the footer's, the
 * selection fill alone marks the remembered row. */
static void test_sel_row_marks(void)
{
    static const uint32_t k_accent = 0x4FB3FF, k_sel = 0x243A4E;
    start_with(ARMED, k_mods);
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    for (int f = 0; f < 3; f++) {
        const struct menu_layout *l;
        const struct menu_layout_row *r;
        uint32_t bar, mid;
        if (f == 0)
            enhance_menu_set_toolbar_focus(0);
        else if (f == 1)
            enhance_menu_set_toolbar_focus(1);
        else {
            enhance_menu_set_toolbar_focus(0);
            for (int i = 0; i < 60 && enhance_menu_focus() == MENU_FOCUS_CONTENT; i++)
                press(XBOX_GAMEPAD_DPAD_DOWN);
            CHECK(enhance_menu_focus() == MENU_FOCUS_FOOTER);
        }
        l = lay_now();
        r = l ? vrow(l, enhance_menu_selected()) : NULL;
        CHECK(r != NULL);
        if (!r)
            continue;
        /* The bar's middle (also the ring's left edge), and the fill. */
        bar = menu_px(1920, 1080, r->r.x + l->u / 2, r->r.y + r->r.h / 2);
        mid = menu_px(1920, 1080, r->r.x + 3 * l->u, r->r.y + l->ring + 1);
        if (f == 0) {
            CHECK(px_near(bar, k_accent, 8));
        } else {
            CHECK(!px_near(bar, k_accent, 40) && px_near(bar, k_sel, 8));
            CHECK(px_near(mid, k_sel, 8));
        }
    }
    open_menu();
}

/* D2: a value draws in tabular digits, whose zero is plain:
 * Anisotropic filtering's "0" was drawn in the body font and showed the
 * face's slashed one. Found by its glyphs' atlas texels in the list. */
static void test_value_zero(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    const struct nv2a_ovl_list *ol;
    struct nv2a_ovl_quad qt, qf;
    float x = 0;
    int plain = 0, slashed = 0, i;
    start_with(ARMED, k_mods);
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(row_value("Anisotropic filtering") && !strcmp(s_val, "0"));
    i = row_index("Anisotropic filtering");
    l = lay_now();
    r = l ? vrow(l, i) : NULL;
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(r && ol && r->value.w > 0);
    if (!r || !ol) {
        open_menu();
        return;
    }
    nv2a_ovl_font_glyph(nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 1), '0', &x, 0, &qt);
    x = 0;
    nv2a_ovl_font_glyph(nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 0), '0', &x, 0, &qf);
    CHECK(qt.u0 != qf.u0 || qt.v0 != qf.v0);
    for (uint32_t k = 0; k < ol->nvtx; k++) {
        const struct nv2a_ovl_vtx *v = &ol->vtx[k];
        if (v->x < (float)r->value.x - 1 || v->x > (float)(r->value.x + r->value.w) + 1
            || v->y < (float)r->r.y || v->y > (float)(r->r.y + r->r.h))
            continue;
        plain += v->u == qt.u0 && v->v == qt.v0;
        slashed += v->u == qf.u0 && v->v == qf.v0;
    }
    CHECK(plain > 0 && slashed == 0);
    open_menu();
}

/* The selected row's label, "" for none. */
static const char *sel_label(void)
{
    static char lb[96];
    lb[0] = 0;
    enhance_menu_row(enhance_menu_selected(), lb, sizeof lb, NULL, 0, NULL);
    return lb;
}

/* A split About's rows come and go with the hints and the size,
 * and the selection is a row index; it stays on the setting selected
 * (one below the About), or OK and Left/Right would act on another. */
static void test_sel_keeps_row(void)
{
    int rows0, changed = 0;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_lmods);
    open_menu();
    open_detail("Long mod");
    CHECK(enhance_menu_select_row("Character detail"));
    enhance_menu_set_toolbar_focus(0);
    lay_now();
    rows0 = enhance_menu_rows();
    CHECK(!strcmp(sel_label(), "Character detail"));
    for (int k = 0; k < 5; k++) {
        const struct menu_layout *l = lay_now();
        if (k < 3) {
            tap(0x70);          /* F1: hints detail -> inline -> off -> detail */
        } else {
            /* The header's Size, there and back. */
            ptr_click(XBOX_POINTER_LEFT, CX(l->hbtn[MENU_HB_SIZE]), CY(l->hbtn[MENU_HB_SIZE]));
            CHECK(enhance_menu_size() == (k == 3));
        }
        l = lay_now();
        changed |= enhance_menu_rows() != rows0;
        CHECK(!strcmp(sel_label(), "Character detail"));
        CHECK(l && vrow(l, enhance_menu_selected()) != NULL);
    }
    CHECK(changed);             /* the About did split differently */
    enhance_menu_revert();
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* D3's focusable rows: with the first focusable row selected
 * the rows above it (the header and the About) show from the top. At ui 2
 * on the Deck the header, the About and Enabled are taller than the
 * viewport; Enabled stays in view and the scroll goes no further than it
 * needs. At ui 1 they fit: the scroll is the top. Both on opening and
 * after Down and Up back. */
static void first_row_top_at(float ui)
{
    char toml[128];
    const struct menu_layout *l;
    int first, scroll0 = -1;
    snprintf(toml, sizeof toml, ARMED "[overlay]\nui_scale = %.1f\n", ui);
    deck_start(toml, k_bmods);
    open_menu();
    open_detail("B mod");
    enhance_menu_set_toolbar_focus(0);
    first = row_index("Enabled");
    CHECK(first >= 0 && enhance_menu_selected() == first);
    for (int pass = 0; pass < 2; pass++) {
        const struct menu_layout_row *r;
        l = lay_now();
        r = l ? vrow(l, first) : NULL;
        CHECK(r != NULL && enhance_menu_selected() == first);
        if (!l || !r)
            break;
        if (ui < 1.5f) {
            int about = row_index("About");
            CHECK(l->scroll == 0 && l->row[0].index == 0 && !l->row[0].clipped);
            CHECK(about >= 0 && vrow(l, about) != NULL);
        } else {
            /* Enabled is the last row in view: one row less of scroll and
             * it would not be. */
            CHECK(l->scroll > 0 && l->row[l->nvrow - 1].index >= first);
            CHECK(r->r.y + r->r.h <= l->viewport.y + l->viewport.h);
            if (pass == 0)
                scroll0 = l->scroll;
            else
                CHECK(l->scroll == scroll0);
        }
        printf("first row at ui %.1f, pass %d: scroll %d, rows %d..%d\n", ui, pass, l->scroll,
               l->row[0].index, l->row[l->nvrow - 1].index);
        press(XBOX_GAMEPAD_DPAD_DOWN);
        press(XBOX_GAMEPAD_DPAD_DOWN);
        lay_now();
        CHECK(enhance_menu_selected() > first);
        press(XBOX_GAMEPAD_DPAD_UP);
        press(XBOX_GAMEPAD_DPAD_UP);
    }
    open_menu();
    nv2a_overlay_reset_for_test();
}

static void test_first_row_top(void)
{
    first_row_top_at(1.0f);
    first_row_top_at(2.0f);
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* The next focusable row after i, -1 for none. */
static int next_focusable(int i)
{
    for (int k = i + 1; k < enhance_menu_rows(); k++) {
        int sel = 0;
        enhance_menu_row(k, NULL, 0, NULL, 0, &sel);
        if (sel)
            return k;
    }
    return -1;
}

/* Deck runs: one Down moved two rows on a mod's
 * page under a split About, the selection showing on the right row for a
 * frame and then moving on by itself. Each Down, key or pad, moves one
 * focusable row and stays there over the frames after it; or, where the
 * jump would pass a row nothing selects without showing it (a section
 * header over a tall inline-hint row at ui 2), it first scrolls a row
 * and keeps the selection (D6, menu_layout_move), and the next Down
 * moves the one row. */
static void one_step_at(float ui, const char *hints, int pad)
{
    char toml[160];
    int steps = 0;
    snprintf(toml, sizeof toml, ARMED "[overlay]\nui_scale = %.1f\nmenu_hints = \"%s\"\n", ui,
             hints);
    deck_start(toml, k_bmods);
    open_menu();
    open_detail("B mod");
    enhance_menu_set_toolbar_focus(0);
    lay_now();
    for (;;) {
        int from = enhance_menu_selected(), want = next_focusable(from);
        char a[96], b[96];
        if (want < 0)
            break;
        for (int k = 0; k < 4; k++) {
            int sc = lay_now()->scroll;
            if (pad)
                press(XBOX_GAMEPAD_DPAD_DOWN);
            else
                tap(0x28);
            for (int f = 0; f < 4; f++) {
                lay_now();
                advance(16);
                poll0();
            }
            if (enhance_menu_selected() != from)
                break;
            /* A read-scroll: the rows moved by one, the selection held. */
            CHECK(lay_now()->scroll == sc + 1);
        }
        enhance_menu_row(want, a, sizeof a, NULL, 0, NULL);
        enhance_menu_row(enhance_menu_selected(), b, sizeof b, NULL, 0, NULL);
        if (enhance_menu_selected() != want)
            printf("ui %.1f %s %s: Down from %d went to %d (%s), want %d (%s)\n", ui, hints,
                   pad ? "pad" : "key", from, enhance_menu_selected(), b, want, a);
        CHECK(enhance_menu_selected() == want);
        if (enhance_menu_selected() != want || ++steps > 40)
            break;
    }
    CHECK(steps >= 4);
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* Down held ms, drawn at 60 Hz as the game draws it. */
static void hold_down_key(int ms)
{
    xbox_InputKeyEvent(0x28, 1);
    for (int t = 0; t < ms; t += 16) {
        advance(16);
        poll0();
        flip();
        lay_now();
    }
    xbox_InputKeyEvent(0x28, 0);
    for (int f = 0; f < 4; f++) {
        advance(16);
        poll0();
        flip();
        lay_now();
    }
}

/* The Deck run's script held Down 0.1 s on the Mods list and 0.2 s on the
 * mod's page: the second is past REPEAT_FIRST (150 ms, D4), so the held
 * key repeated once, the right row showing for a few frames before the
 * repeat. A hold under it moves one row; one past it, two. */
static void test_held_down(void)
{
    int from, one, two;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_bmods);
    open_menu();
    open_detail("B mod");
    enhance_menu_set_toolbar_focus(0);
    lay_now();
    from = enhance_menu_selected();
    one = next_focusable(from);
    two = next_focusable(one);
    CHECK(one > from && two > one);
    hold_down_key(100);
    CHECK(enhance_menu_selected() == one);
    hold_down_key(140);
    CHECK(enhance_menu_selected() == two);
    from = two;
    one = next_focusable(from);
    two = next_focusable(one);
    CHECK(one > from && two > one);
    hold_down_key(200);
    CHECK(enhance_menu_selected() == two);
    open_menu();
    nv2a_overlay_reset_for_test();
}

static void test_one_step(void)
{
    static const char *const k_hints[] = { "detail", "inline" };
    for (int u = 0; u < 2; u++)
        for (int h = 0; h < 2; h++)
            for (int pad = 0; pad < 2; pad++)
                one_step_at(u ? 2.0f : 1.0f, k_hints[h], pad);
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* The atlas texels of c in font f, to find its glyphs in the list. */
static int glyph_quads_in(const struct nv2a_ovl_list *ol, mu_Font f, uint32_t c,
                          struct menu_rect in)
{
    struct nv2a_ovl_quad q;
    float x = 0;
    int n = 0;
    nv2a_ovl_font_glyph(f, c, &x, 0, &q);
    for (uint32_t k = 0; k < ol->nvtx; k++) {
        const struct nv2a_ovl_vtx *v = &ol->vtx[k];
        if (v->x >= (float)in.x && v->x <= (float)(in.x + in.w) && v->y >= (float)in.y
            && v->y <= (float)(in.y + in.h) && v->u == q.u0 && v->v == q.v0)
            n++;
    }
    return n;
}

/* Deck runs: the Mods list showed a mod's help with its
 * {ctl:go} as raw text, in the pane and in an inline hint: the token's
 * owner was the mod whose page is open, none on the list. The row's own
 * mod owns it now: no brace is drawn, and the text is as wide as with
 * the token expanded. */
/* ---- P2: the pad-first moves ---- */

/* The last focusable row before i, -1 for none. */
static int prev_focusable(int i)
{
    for (int k = i - 1; k >= 0; k--) {
        int sel = 0;
        enhance_menu_row(k, NULL, 0, NULL, 0, &sel);
        if (sel)
            return k;
    }
    return -1;
}

/* LT and RT page onto the paged view's first and last focusable rows,
 * each whole in view; Home and End (and the rail's LT and RT) go to the
 * ends (D7). */
static void test_page_moves(void)
{
    const struct menu_layout *l;
    int first, last, prev = -1, guard = 0;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    enhance_menu_set_toolbar_focus(0);
    first = next_focusable(-1);
    last = prev_focusable(enhance_menu_rows());
    CHECK(first >= 0 && last > first);
    l = lay_now();
    CHECK(l->max_scroll > 0);
    tap(0x23);                                  /* End */
    l = lay_now();
    CHECK(enhance_menu_selected() == last && vrow(l, last) && l->scroll == l->max_scroll);
    tap(0x24);                                  /* Home */
    l = lay_now();
    CHECK(enhance_menu_selected() == first && vrow(l, first) && l->scroll == 0);
    /* RT a page at a time: forward, the selection whole each time, to the
     * last row. */
    while (enhance_menu_selected() != prev && guard++ < 40) {
        int sc = lay_now()->scroll;
        prev = enhance_menu_selected();
        press_analog(XBOX_BUTTON_RTRIGGER);
        l = lay_now();
        CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
        CHECK(vrow(l, enhance_menu_selected()) != NULL);
        CHECK(l->scroll >= sc && enhance_menu_selected() >= prev);
    }
    CHECK(enhance_menu_selected() == last);
    tap(0x21);                                  /* PgUp: LT's key */
    CHECK(enhance_menu_selected() < last && vrow(lay_now(), enhance_menu_selected()));
    for (int k = 0; k < 40 && enhance_menu_selected() != first; k++)
        press_analog(XBOX_BUTTON_LTRIGGER);
    CHECK(enhance_menu_selected() == first && lay_now()->scroll == 0);
    /* On the rail LT and RT go to the first and last sections, the page
     * kept until A. */
    press(XBOX_GAMEPAD_DPAD_UP);
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    press_analog(XBOX_BUTTON_RTRIGGER);
    CHECK(enhance_menu_rail_cursor() != enhance_menu_page());
    {
        int cur = enhance_menu_rail_cursor();
        press_a();
        CHECK(enhance_menu_page() == cur && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    }
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* RS scrolls the detail pane: a long help at ui 2 on the Deck reads to
 * its end and back, the selection kept (D5, D7). */
static void test_rs_pane(void)
{
    char all[2048], shown[2048], top[2048];
    int cue = 0, sel, n;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_lmods);
    open_menu();
    open_detail("Long mod");
    CHECK(enhance_menu_select_row("Character detail"));
    enhance_menu_set_toolbar_focus(0);
    sel = enhance_menu_selected();
    lay_now();
    n = enhance_menu_detail_drawn(all, sizeof all, top, sizeof top, &cue);
    CHECK(n >= 2 && cue);
    f_pad[0].Gamepad.sThumbRY = -30000;         /* down */
    for (int f = 0; f < 120 && cue; f++) {
        advance(16);
        poll0();
        flip();
        lay_now();
        enhance_menu_detail_drawn(all, sizeof all, shown, sizeof shown, &cue);
    }
    f_pad[0].Gamepad.sThumbRY = 0;
    advance(16);
    poll0();
    flip();
    lay_now();
    enhance_menu_detail_drawn(all, sizeof all, shown, sizeof shown, &cue);
    CHECK(!cue && strcmp(shown, top) != 0);
    /* The pane's foot is the text's: the last shown line is the last (at
     * ui 2 the pane holds one line). */
    {
        const char *e = strrchr(all, '\n'), *f = strrchr(shown, '\n');
        e = e ? e + 1 : all;
        f = f ? f + 1 : shown;
        CHECK(!strcmp(e, f));
    }
    CHECK(enhance_menu_selected() == sel && enhance_menu_focus() == MENU_FOCUS_CONTENT);
    f_pad[0].Gamepad.sThumbRY = 30000;          /* up */
    for (int f = 0; f < 120; f++) {
        advance(16);
        poll0();
        flip();
    }
    f_pad[0].Gamepad.sThumbRY = 0;
    advance(16);
    poll0();
    flip();
    lay_now();
    enhance_menu_detail_drawn(all, sizeof all, shown, sizeof shown, &cue);
    CHECK(!strcmp(shown, top) && cue);
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* LB and RB keep each page's place (D6): a mod's page and its selection
 * come back as left, and B from it then lands on the mod in the list. */
static void test_page_state(void)
{
    int on, mods_page, bm;
    start_with(ARMED, k_bmods);
    open_menu();
    CHECK(enhance_menu_set_page("Mods"));
    mods_page = enhance_menu_page();
    bm = row_index("B mod");
    CHECK(bm >= 0 && enhance_menu_select_row("B mod"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Enabled"));
    on = enhance_menu_selected();
    press_analog(XBOX_BUTTON_BLACK);            /* RB */
    CHECK(enhance_menu_page() != mods_page);
    press_analog(XBOX_BUTTON_WHITE);            /* LB */
    CHECK(enhance_menu_page() == mods_page);
    CHECK(enhance_menu_selected() == on && row_index("Enabled") == on);
    pad_b();
    CHECK(enhance_menu_page() == mods_page && enhance_menu_selected() == bm);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    pad_b();
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    open_menu();
}

/* The Files reset's dialog: G and B are Go Back, R is Reset (D7). */
static void test_reset_dialog(void)
{
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    CHECK(enhance_menu_dialog() == 1);
    CHECK(enhance_menu_unsaved() == 0);
    advance(160);
    tap('G');
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0 && enhance_menu_unsaved() == 0);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    tap(0x0D);
    advance(160);
    pad_b();
    CHECK(enhance_menu_dialog() < 0 && enhance_menu_unsaved() == 0);
    tap(0x0D);
    advance(160);
    tap('R');
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    esc_leave();
    if (enhance_menu_dialog() >= 0) {
        advance(160);
        tap('N');
    }
    CHECK(!enhance_menu_is_open());
}

/* D7's footer: the verb first, then the way back as pair 2 on every row
 * (Sections at a section's root, Back below it), the rail's own set. */
static void test_footer_pairs(void)
{
    char h[512];
    int n;
    start_with(ARMED, k_bmods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("Scaling filter"));
    enhance_menu_set_toolbar_focus(0);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press(XBOX_GAMEPAD_DPAD_UP);
    lay_now();
    n = enhance_menu_footer_hints(h, sizeof h);
    CHECK(n >= 2);
    {
        char *nl = strchr(h, '\n'), *p2 = nl ? nl + 1 : h;
        CHECK(nl && strstr(p2, "{pad:east}") == p2 && strstr(p2, "Sections") != NULL);
    }
    open_detail("B mod");
    CHECK(enhance_menu_select_row("Enabled"));
    lay_now();
    n = enhance_menu_footer_hints(h, sizeof h);
    {
        char *nl = strchr(h, '\n'), *p2 = nl ? nl + 1 : h;
        CHECK(n >= 2 && nl && strstr(p2, "Back") != NULL && strstr(p2, "Sections") == NULL);
    }
    enhance_menu_set_toolbar_focus(1);
    lay_now();
    n = enhance_menu_footer_hints(h, sizeof h);
    CHECK(n >= 2 && strstr(h, "Open") != NULL && strstr(h, "Preview") != NULL);
    open_menu();

    /* A root row with no value control: Left goes to the rail too, its
     * glyph and B's apart (D7's "◀ Ⓑ Sections"). */
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    enhance_menu_set_toolbar_focus(0);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press(XBOX_GAMEPAD_DPAD_UP);
    CHECK(enhance_menu_select_row("Reset to defaults"));
    lay_now();
    enhance_menu_footer_hints(h, sizeof h);
    if (!strstr(h, "{pad:dpad_left} {pad:east} Sections"))
        printf("footer pairs: %s\n", h);
    CHECK(strstr(h, "{pad:dpad_left} {pad:east} Sections") != NULL);
    open_menu();

    /* The rail's cursor is the shown page while the rows have the focus,
     * after RB as well. */
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    enhance_menu_set_toolbar_focus(0);
    press_analog(XBOX_BUTTON_BLACK);
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    CHECK(enhance_menu_rail_cursor() == enhance_menu_page());
    open_menu();
}

/* The pointer's P2 pieces (D7): a header button acts on its release over
 * it, so a press dragged off does nothing; the scrollbar's thumb drags and
 * its track pages; a hover on the rail previews its section. */
static void test_pointer_p2(void)
{
    const struct menu_layout *l;
    struct menu_rect c, th;
    int sc, page;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    enhance_menu_set_toolbar_focus(0);
    l = lay_now();
    c = l->hbtn[MENU_HB_CLOSE];
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, CX(c), CY(c));
    ptr_step();
    CHECK(enhance_menu_is_open());
    xbox_InputPointerMove(l->viewport.x + 4, l->viewport.y + 4);
    ptr_step();
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, l->viewport.x + 4, l->viewport.y + 4);
    ptr_step();
    CHECK(enhance_menu_is_open());

    /* The thumb dragged to the track's foot: the last scroll; a click on
     * the track over it pages up by vis - 1. */
    l = lay_now();
    CHECK(l->scrollbar && l->max_scroll > 0);
    th = l->sb_thumb;
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, CX(th), CY(th));
    ptr_step();
    xbox_InputPointerMove(CX(th), l->sb_track.y + l->sb_track.h + 40);
    ptr_step();
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, CX(th), l->sb_track.y + l->sb_track.h + 40);
    ptr_step();
    l = lay_now();
    CHECK(l->scroll == l->max_scroll);
    sc = l->scroll;
    ptr_click(XBOX_POINTER_LEFT, CX(l->sb_track), l->sb_track.y + 1);
    l = lay_now();
    CHECK(l->scroll == (sc - (l->vis > 1 ? l->vis - 1 : 1) > 0 ? sc - (l->vis - 1) : 0));

    /* Hover on another section: the rail's cursor, the page kept. */
    page = enhance_menu_page();
    for (int i = 0; i < l->nsec; i++) {
        if (l->sec[i].h <= 0)
            continue;
        ptr_move(CX(l->sec[i]), CY(l->sec[i]));
        if (enhance_menu_rail_cursor() == page)
            continue;
        CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR && enhance_menu_page() == page);
        {
            int cur = enhance_menu_rail_cursor();
            ptr_click(XBOX_POINTER_LEFT, CX(l->sec[i]), CY(l->sec[i]));
            CHECK(enhance_menu_page() == cur);
        }
        break;
    }
    CHECK(enhance_menu_page() != page);
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* Review of P2: the open menu's keys are its own. Home and End page the
 * menu and must not also fire a game's binding on them (the free camera's
 * camera.free.reset and .freeze), nor PgUp, PgDn or Tab; closed, they do. */
static void test_menu_keys_swallow(void)
{
    static const char *const k_home[] = { "Home", NULL }, *const k_end[] = { "End", NULL };
    static const char *const k_pgup[] = { "PageUp", NULL }, *const k_pgdn[] = { "PageDown", NULL };
    static const char *const k_tab[] = { "Tab", NULL };
    static const int vks[] = { 0x24, 0x23, 0x21, 0x22, 0x09 };
    int id[5];
    start_with(ARMED, k_bmods);
    id[0] = enhance_action_register("game.home", "Home", k_home);
    id[1] = enhance_action_register("game.end", "End", k_end);
    id[2] = enhance_action_register("game.pgup", "PgUp", k_pgup);
    id[3] = enhance_action_register("game.pgdn", "PgDn", k_pgdn);
    id[4] = enhance_action_register("game.tab", "Tab", k_tab);
    advance(16);
    poll0();                                         /* the table rebuilt */
    for (int i = 0; i < 5; i++) {
        CHECK(id[i] >= 0);
        enhance_action_pressed(id[i]);
        tap(vks[i]);
        CHECK(enhance_action_pressed(id[i]) == 1);   /* closed: the game's */
    }
    open_menu();
    CHECK(enhance_menu_is_open());
    for (int i = 0; i < 5; i++) {
        tap(vks[i]);
        CHECK(!enhance_action_pressed(id[i]));
    }
    CHECK(enhance_menu_is_open());
    open_menu();                                     /* F10 still closes */
    CHECK(!enhance_menu_is_open());
    tap(0x24);
    CHECK(enhance_action_pressed(id[0]) == 1);
}

/* Review of P2: the pointer off the window's top edge mid-drag (the host
 * captures it while the button is held). The thumb follows it clamped to
 * the edge, to the top; the release out there ends the grab and the
 * header press, so a later press never steers the scroll or clicks Close.
 * The grab and Close cases cover the off-window release and click()'s
 * clears together: either one alone keeps them passing, so they fail only
 * with both reverted. The clamp case is the off-window path's alone. */
static void test_pointer_off_window(void)
{
    const struct menu_layout *l;
    struct menu_rect th;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    enhance_menu_set_toolbar_focus(0);
    tap(0x23);                                   /* End: the last scroll */
    l = lay_now();
    CHECK(l->scrollbar && l->scroll == l->max_scroll && l->max_scroll > 0);
    th = l->sb_thumb;
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, CX(th), CY(th));
    ptr_step();
    xbox_InputPointerMove(CX(th), -40);
    ptr_step();
    CHECK(lay_now()->scroll == 0);
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, CX(th), -40);
    ptr_step();
    /* At the top, a press on the header's empty band (no control under
     * it), the pointer's first event back in the window, dragged down to
     * the rows' foot: with the grab left over, the rows followed it as
     * the thumb. (Any motion with the button up between clears it.) */
    tap(0x24);
    l = lay_now();
    CHECK(l->scroll == 0);
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, l->crumb.x + 2, CY(l->crumb));
    ptr_step();
    xbox_InputPointerMove(l->crumb.x + 2, l->viewport.y + l->viewport.h - 4);
    ptr_step();
    CHECK(lay_now()->scroll == 0);
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, l->crumb.x + 2, l->viewport.y + l->viewport.h - 4);
    ptr_step();
    /* A header press released off the window does nothing, and leaves no
     * press behind: a later press on the empty band let go over Close is
     * not Close's click. */
    l = lay_now();
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, CX(l->hbtn[MENU_HB_CLOSE]),
                            CY(l->hbtn[MENU_HB_CLOSE]));
    ptr_step();
    xbox_InputPointerMove(CX(l->hbtn[MENU_HB_CLOSE]), -10);
    ptr_step();
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, CX(l->hbtn[MENU_HB_CLOSE]), -10);
    ptr_step();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    /* The next press straight on a row (a header row: no action of its
     * own), dragged and let go over Close. */
    CHECK(l->nvrow > 0);
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, l->row[0].r.x + 4, CY(l->row[0].r));
    ptr_step();
    xbox_InputPointerMove(CX(l->hbtn[MENU_HB_CLOSE]), CY(l->hbtn[MENU_HB_CLOSE]));
    ptr_step();
    xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, CX(l->hbtn[MENU_HB_CLOSE]),
                            CY(l->hbtn[MENU_HB_CLOSE]));
    ptr_step();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    open_menu();
    nv2a_overlay_reset_for_test();
}

/* Review of P2: a rail hover is a preview that never lingers (D6). The
 * pointer leaving the rail for the rows' column gives the rows the focus
 * back and the cursor goes home; a pad press first makes the rail the
 * user's, and then leaving it with the pointer keeps it. */
static void test_rail_hover_ends(void)
{
    const struct menu_layout *l;
    int page, i, other = -1;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    enhance_menu_set_toolbar_focus(0);
    page = enhance_menu_page();
    l = lay_now();
    for (i = 0; i < l->nsec && other < 0; i++)
        if (l->sec[i].h > 0 && i != 0) {
            ptr_move(CX(l->sec[i]), CY(l->sec[i]));
            if (enhance_menu_rail_cursor() != page)
                other = i;
        }
    CHECK(other >= 0 && enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    /* Into the panel's empty header band: not the rail, not a row. */
    ptr_move(l->crumb.x + 2, CY(l->crumb));
    CHECK(enhance_menu_focus() == MENU_FOCUS_CONTENT);
    CHECK(enhance_menu_rail_cursor() == page && enhance_menu_page() == page);
    /* Hover again, then a pad Down on the rail: the rail is the user's. */
    ptr_move(CX(l->sec[other]), CY(l->sec[other]));
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    press(XBOX_GAMEPAD_DPAD_DOWN);
    ptr_move(l->crumb.x + 4, CY(l->crumb));
    CHECK(enhance_menu_focus() == MENU_FOCUS_TOOLBAR);
    open_menu();
}

/* Review of P2: the toggle's frame skips the menu's input step, so a
 * release button going down in that frame (Start with F10, or a bare
 * menu.open on such a button where the game leaves it unmapped) was a
 * fresh press at the next, armed, and its release was Close: Go Back in
 * the leave dialog the toggle had just opened. What is held at the toggle
 * is spent. */
static void test_start_toggle(void)
{
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_is_open());
    change_scale();
    CHECK(enhance_menu_unsaved() == 1);
    xbox_InputKeyEvent(VK_F10, 1);
    hold_btn(XBOX_GAMEPAD_START, 1);
    advance(16);
    poll0();
    flip();
    xbox_InputKeyEvent(VK_F10, 0);
    for (int i = 0; i < 12; i++) {
        advance(20);
        poll0();
    }
    CHECK(enhance_menu_dialog() == 2);
    hold_btn(XBOX_GAMEPAD_START, 0);
    for (int i = 0; i < 4; i++) {
        advance(16);
        poll0();
    }
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() == 2);
    tap('N');
    CHECK(!enhance_menu_is_open());
}

/* Re-review of P2: a swallowed key press is spent until its release, not
 * just while the menu reads it. Home held through F10's close, G held
 * through the dialog's Go Back, and F5 (padrec.stop) held while the pad
 * closes the menu fire nothing after; let go and pressed again, they
 * fire. */
static void key_frames(int n)
{
    for (int i = 0; i < n; i++) {
        advance(16);
        poll0();
        flip();
    }
}

static void test_menu_keys_held(void)
{
    static const char *const k_home[] = { "Home", NULL }, *const k_g[] = { "G", NULL };
    const char *out;
    int home, g;
    start_with(ARMED, k_mods);
    home = enhance_action_register("game.home", "Home", k_home);
    g = enhance_action_register("game.g", "G", k_g);
    CHECK(home >= 0 && g >= 0);
    key_frames(1);

    /* Home held through F10. */
    open_menu();
    xbox_InputKeyEvent(0x24, 1);
    key_frames(2);
    open_menu();
    CHECK(!enhance_menu_is_open());
    key_frames(30);
    CHECK(!enhance_action_pressed(home));
    xbox_InputKeyEvent(0x24, 0);
    key_frames(2);
    CHECK(!enhance_action_pressed(home));
    tap(0x24);
    CHECK(enhance_action_pressed(home) == 1);

    /* G held through Go Back: the menu reads G only in the dialog. */
    open_menu();
    change_scale();
    esc_leave();
    CHECK(enhance_menu_dialog() == 2);
    advance(160);
    xbox_InputKeyEvent('G', 1);
    key_frames(2);
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    key_frames(30);
    CHECK(!enhance_action_pressed(g));
    xbox_InputKeyEvent('G', 0);
    key_frames(2);
    tap('G');
    CHECK(enhance_action_pressed(g) == 1);
    enhance_menu_revert();
    open_menu();
    CHECK(!enhance_menu_is_open());

    /* F5 held while the pad's Start closes the menu: no padrec.stop. */
    open_menu();
    xbox_InputKeyEvent(0x74, 1);
    key_frames(2);
    capture_begin();
    press(XBOX_GAMEPAD_START);
    key_frames(30);
    out = capture_end();
    CHECK(!enhance_menu_is_open());
    CHECK(strstr(out, "padrec.stop") == NULL);
    xbox_InputKeyEvent(0x74, 0);
    key_frames(2);
    capture_begin();
    tap(0x74);
    key_frames(2);
    out = capture_end();
    CHECK(strstr(out, "padrec.stop") != NULL);
}

/* The menu reads S only with Ctrl, or in the leave dialog: a bare S
 * binding (here with the left stick's S moved off it) fires with the menu
 * open. An S that went down with Ctrl stays the menu's when Ctrl goes
 * first. Files' reset dialog reads R and G, not N and S. */
static void test_menu_bare_s(void)
{
    static const char *const k_s[] = { "S", NULL }, *const k_n[] = { "N", NULL };
    int s, n;
    start_with(ARMED "[input.bindings]\nleft_stick_down = \"F11\"\n", k_mods);
    s = enhance_action_register("game.s", "S", k_s);
    n = enhance_action_register("game.n", "N", k_n);
    CHECK(s >= 0 && n >= 0);
    key_frames(1);
    open_menu();
    CHECK(enhance_menu_is_open() && enhance_menu_dialog() < 0);
    tap('S');
    CHECK(enhance_action_pressed(s) == 1);

    xbox_InputKeyEvent(XBOX_VK_CONTROL, 1);
    xbox_InputKeyEvent('S', 1);
    key_frames(2);
    xbox_InputKeyEvent(XBOX_VK_CONTROL, 0);
    key_frames(10);
    CHECK(!enhance_action_pressed(s));
    xbox_InputKeyEvent('S', 0);
    key_frames(2);
    tap('S');
    CHECK(enhance_action_pressed(s) == 1);

    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Reset to defaults"));
    tap(0x0D);
    CHECK(enhance_menu_dialog() == 1);
    advance(160);
    tap('N');
    CHECK(enhance_action_pressed(n) == 1 && enhance_menu_dialog() == 1);
    tap('S');
    CHECK(enhance_action_pressed(s) == 1 && enhance_menu_dialog() == 1);
    tap('G');
    CHECK(enhance_menu_dialog() < 0);
    open_menu();
}

static void test_mods_list_ctl(void)
{
    for (int inl = 0; inl < 2; inl++) {
        const struct menu_layout *l;
        const struct menu_layout_row *r;
        const struct nv2a_ovl_list *ol;
        mu_Font fs;
        start_with(inl ? ARMED "[overlay]\nmenu_hints = \"inline\"\n" : ARMED, k_lmods);
        nv2a_overlay_set_placement(0, 0, 1920, 1080);
        open_menu();
        CHECK(enhance_menu_set_page("Mods"));
        CHECK(enhance_menu_select_row("Long mod"));
        enhance_menu_set_toolbar_focus(0);
        CHECK(strstr(enhance_menu_row_help(enhance_menu_selected()), "{ctl:go}") != NULL);
        l = lay_now();
        ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
        r = l ? vrow(l, enhance_menu_selected()) : NULL;
        CHECK(l && ol && r);
        if (!l || !ol || !r)
            continue;
        fs = nv2a_ovl_role_font(OVL_ROLE_SMALL, l->s, 0);
        if (inl) {
            CHECK(r->hint.h > 0);
            CHECK(glyph_quads_in(ol, fs, 'S', r->hint) > 0);    /* the hint is drawn */
            CHECK(glyph_quads_in(ol, fs, '{', r->hint) == 0);
        } else {
            CHECK(l->detail.h > 0);
            CHECK(glyph_quads_in(ol, fs, 'S', l->detail) > 0);
            CHECK(glyph_quads_in(ol, fs, '{', l->detail) == 0);
        }
        open_menu();
    }
}

/* How many of the glyphs of s (in f) the list draws inside r. */
static int text_quads_in(const struct nv2a_ovl_list *ol, mu_Font f, const char *s,
                         struct menu_rect r)
{
    int n = 0;
    for (; *s; s++)
        if (*s != ' ')
            n += glyph_quads_in(ol, f, (unsigned char)*s, r);
    return n;
}

/* Deck runs: at ui 2 on the 4:3 surface (1067x800) the Render
 * scale slider's value, track and knob sat across its label and the 2D
 * row's pill over its "scale 2+" note. The track narrows for the label;
 * a note with no room is dropped; nothing of either is drawn under a
 * control. */
static void test_label_room(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    const struct nv2a_ovl_list *ol;
    mu_Font fb, fs;
    int i;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
    nv2a_overlay_set_placement(0, 0, 1067, 800);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    enhance_menu_set_toolbar_focus(0);
    l = lay_now();
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    CHECK(l && ol && l->u == 11);
    if (!l || !ol) {
        open_menu();
        nv2a_overlay_reset_for_test();
        return;
    }
    fb = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 0);
    fs = nv2a_ovl_role_font(OVL_ROLE_SMALL, l->s, 0);
    i = row_index("Render scale");
    r = vrow(l, i);
    CHECK(r && r->track.w > 0 && r->value.w > 0);
    if (r) {
        CHECK(r->line.x + nv2a_ovl_text_width(fb, "Render scale", -1) + 2 * l->u <= r->value.x);
        CHECK(r->track.w < 40 * l->u);
        CHECK(text_quads_in(ol, fb, "Render scale", r->track) == 0);
        CHECK(text_quads_in(ol, fb, "Render scale", r->value) == 0);
        CHECK(text_quads_in(ol, fb, "Render scale", r->label) > 0);
    }
    i = row_index("2D on guest grid");
    r = vrow(l, i);
    CHECK(r && r->pill.w > 0);
    if (r) {
        CHECK(r->label.x + r->label.w + 2 * l->u <= r->pill.x);
        CHECK(text_quads_in(ol, fs, "scale2+", r->pill) == 0);
        CHECK(text_quads_in(ol, fb, "2D on guest grid", r->pill) == 0);
    }
    open_menu();
    nv2a_overlay_reset_for_test();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* Review: the first-row scroll is an event
 * of a key or pad move landing there, not a rule of every frame. A hover
 * onto Enabled with the About scrolled off left the list where it was,
 * and a click on its pill after a wheel scroll toggles it without the
 * list moving under the pointer; a pad Up onto it still shows the top. */
static void test_first_row_pointer(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    int first, sc, top;
    deck_start(ARMED "[overlay]\nui_scale = 1.5\n", k_lmods);
    open_menu();
    open_detail("Long mod");
    enhance_menu_set_toolbar_focus(0);
    first = row_index("Enabled");
    l = lay_now();
    top = l->scroll;
    printf("first-row pointer: first %d top %d sel %d\n", first, top, enhance_menu_selected());
    CHECK(enhance_menu_selected() == first && top > 0 && top < first);
    /* Down until the list scrolls past the top's, Enabled still in view. */
    for (int k = 0; k < 8 && lay_now()->scroll <= top; k++)
        press(XBOX_GAMEPAD_DPAD_DOWN);
    l = lay_now();
    sc = l->scroll;
    printf("first-row pointer: scroll %d sel %d\n", sc, enhance_menu_selected());
    CHECK(sc > top && sc <= first && enhance_menu_selected() > first);
    /* The pointer onto Enabled: it takes the selection, the list stays. */
    r = vrow(l, first);
    CHECK(r != NULL);
    if (r) {
        ptr_move(r->line.x + 3 * l->u, CY(r->r) + 3);
        ptr_move(r->line.x + 4 * l->u, CY(r->r));
        l = lay_now();
        CHECK(enhance_menu_selected() == first && l->scroll == sc);
        CHECK(lay_now()->scroll == sc);
    }
    /* Pad Down then Up onto it: the top again (the selected row wins). */
    press(XBOX_GAMEPAD_DPAD_DOWN);
    press(XBOX_GAMEPAD_DPAD_UP);
    l = lay_now();
    CHECK(enhance_menu_selected() == first && l->scroll == top);
    /* The wheel to Enabled at the top, then a click on its pill. */
    r = vrow(l, first);
    if (r) {
        int on;
        char v[16];
        ptr_move(r->line.x + 2 * l->u, l->viewport.y + 4);
        for (int k = 0; k < 8 && lay_now()->scroll <= top; k++) {
            xbox_InputPointerWheel(-1);
            ptr_step();
        }
        l = lay_now();
        sc = l->scroll;
        CHECK(sc > top && sc <= first);
        r = vrow(l, first);
        CHECK(r && r->pill.w > 0);
        if (r) {
            snprintf(v, sizeof v, "%s", row_val(first));
            on = !strcmp(v, "true");
            ptr_click(XBOX_POINTER_LEFT, CX(r->pill), CY(r->pill));
            l = lay_now();
            CHECK(l->scroll == sc);
            CHECK(!strcmp(row_val(first), on ? "false" : "true"));
            CHECK(lay_now()->scroll == sc);
        }
    }
    enhance_menu_revert();
    open_menu();
    nv2a_overlay_reset_for_test();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* Review: a crowded range's track narrowed
 * against the value shown, so it moved as the value went from "1" to
 * "1.1" and a drag mapped the pointer through a rect its own steps
 * changed. AO strength at ui 2 on the 4:3 surface: the track holds still
 * over every value, and a drag held at one x keeps one value. */
static void test_track_still(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    struct menu_rect t0;
    int i, n = 0, moved = 0;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_mods);
    nv2a_overlay_set_placement(0, 0, 1067, 800);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("AO strength"));
    enhance_menu_set_toolbar_focus(0);
    i = row_index("AO strength");
    l = lay_now();
    r = vrow(l, i);
    CHECK(r && r->track.w > 0 && r->track.w < 40 * l->u);
    if (!r) {
        open_menu();
        nv2a_overlay_reset_for_test();
        return;
    }
    t0 = r->track;
    for (int k = 0; k < 25; k++)
        press(XBOX_GAMEPAD_DPAD_LEFT);
    CHECK(!strcmp(row_val(i), "0"));
    for (int k = 0; k <= 21; k++) {
        l = lay_now();
        r = vrow(l, i);
        CHECK(r != NULL);
        if (r && (r->track.x != t0.x || r->track.w != t0.w))
            moved++;
        n++;
        press(XBOX_GAMEPAD_DPAD_RIGHT);
    }
    CHECK(!strcmp(row_val(i), "2") && n == 22 && moved == 0);
    /* A drag held near one x: the same value at every motion event. */
    l = lay_now();
    r = vrow(l, i);
    if (r) {
        int x = r->track.x + r->track.w * 9 / 20, y = CY(r->track);
        char v0[32];
        xbox_InputPointerButton(XBOX_POINTER_LEFT, 1, x, y);
        ptr_step();
        snprintf(v0, sizeof v0, "%s", row_val(i));
        for (int k = 0; k < 6; k++) {
            xbox_InputPointerMove(x + 1, y);
            ptr_step();
            lay_now();
            xbox_InputPointerMove(x, y);
            ptr_step();
            lay_now();
            CHECK(!strcmp(row_val(i), v0));
        }
        xbox_InputPointerButton(XBOX_POINTER_LEFT, 0, x, y);
        ptr_step();
    }
    enhance_menu_revert();
    open_menu();
    nv2a_overlay_reset_for_test();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* Review: a label with no room left (a
 * value as wide as the row) drew fit's bare "…" over the value. With
 * less room than the ellipsis it is not drawn at all: the row holds one
 * ellipsis, the value's own cut. */
static void test_label_no_room(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    const struct nv2a_ovl_list *ol;
    int i;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_lmods);
    nv2a_overlay_set_placement(0, 0, 1067, 800);
    open_menu();
    open_detail("Long mod");
    CHECK(enhance_menu_select_row("Spin"));
    enhance_menu_set_toolbar_focus(0);
    i = row_index("Spin");
    l = lay_now();
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    r = l ? vrow(l, i) : NULL;
    CHECK(r && ol);
    if (r && ol) {
        mu_Font fb = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 0);
        CHECK(r->label.w < nv2a_ovl_text_width(fb, "\xE2\x80\xA6", -1));
        CHECK(glyph_quads_in(ol, fb, 0x2026, r->r) <= 1);
        CHECK(text_quads_in(ol, fb, "Sp", r->r) == 0 || r->label.w > 0);
    }
    enhance_menu_revert();
    open_menu();
    nv2a_overlay_reset_for_test();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* Deck runs: at ui 2 on the 4:3 surface a choice's
 * value ("0" for Anisotropic filtering) and a binding's names ("Toggle HUD
 * while flying") were cut to a bare ellipsis by a long lead. The value
 * keeps its own text: a choice's rect holds "0" whole, and the binding row
 * draws its key's cap, the note giving way first and the label whole. */
static void test_value_room(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    const struct nv2a_ovl_list *ol;
    int i;
    deck_start(ARMED "[overlay]\nui_scale = 2.0\n", k_lmods);
    nv2a_overlay_set_placement(0, 0, 1067, 800);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("Anisotropic filtering"));
    enhance_menu_set_toolbar_focus(0);
    i = row_index("Anisotropic filtering");
    l = lay_now();
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    r = l ? vrow(l, i) : NULL;
    CHECK(r && ol);
    if (r && ol) {
        mu_Font fv = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 1);
        CHECK(r->value.w >= nv2a_ovl_text_width(fv, "0", -1));
        CHECK(glyph_quads_in(ol, fv, '0', r->value) == 1);
        CHECK(glyph_quads_in(ol, fv, 0x2026, r->value) == 0);
    }
    open_detail("Long mod");
    CHECK(enhance_menu_select_row("Toggle HUD"));
    enhance_menu_set_toolbar_focus(0);
    i = row_index("Toggle HUD");
    l = lay_now();
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    r = l ? vrow(l, i) : NULL;
    CHECK(r && ol);
    if (r && ol) {
        mu_Font fv = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 1);
        struct menu_rect right = r->line;
        right.x += right.w / 2;
        right.w -= right.w / 2;
        mu_Font fb = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 0);
        mu_Font fs = nv2a_ovl_role_font(OVL_ROLE_SMALL, l->s, 0);
        /* Its key on a cap (caption letters), no ellipsis in the row. */
        CHECK(text_quads_in(ol, nv2a_ovl_role_font(OVL_ROLE_CAPTION, l->s, 0), "F7", right) == 2);
        CHECK(glyph_quads_in(ol, fv, 0x2026, r->r) == 0);
        CHECK(glyph_quads_in(ol, fb, 0x2026, r->r) == 0);
        /* The label whole, "while flying" dropped for the key. */
        CHECK(text_quads_in(ol, fb, "HUD", r->line) == 3);
        CHECK(glyph_quads_in(ol, fs, 'w', r->line) == 0 && glyph_quads_in(ol, fs, 'y', r->line) == 0);
    }
    /* Two bindings' names: a third of the line, not half, so the label
     * stays whole (at half it was "Toggle fli...") and the names are cut
     * after "F4". */
    CHECK(enhance_menu_select_row("Toggle flight"));
    i = row_index("Toggle flight");
    l = lay_now();
    ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
    r = l ? vrow(l, i) : NULL;
    CHECK(r && ol);
    if (r && ol) {
        mu_Font fb = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 0);
        mu_Font fv = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 1);
        struct menu_rect lab = r->line;
        lab.w = nv2a_ovl_text_width(fb, "Toggle flight", -1) + l->u;
        CHECK(glyph_quads_in(ol, fb, 0x2026, lab) == 0);
        CHECK(glyph_quads_in(ol, fb, 't', lab) == 1);   /* flight's last letter */
        CHECK(text_quads_in(ol, fv, "F4", r->line) == 2);
    }
    enhance_menu_revert();
    open_menu();
    nv2a_overlay_reset_for_test();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* Review: the Deck's 4:3 surface at ui 2 in
 * the expanded size. With the pane, "Anisotropic filtering" had 50 px
 * and fit drew a bare "..." for it; under inline hints a choice's "0" had
 * 27 px and drew one. A cut label or value now shows its first character
 * before an ellipsis, or nothing. */
static void test_expanded_no_bare(void)
{
    static const struct { const char *row; char v; } k_rows[] = {
        {"Anisotropic filtering", '0'}, {"Scaling filter", 'n'}, {"Frame pacing", 's'},
        {"Present surface", 'a'},
    };
    for (int h = 0; h < 2; h++) {
        deck_start(h ? ARMED "[overlay]\nui_scale = 2.0\nmenu_size = \"expanded\"\n"
                           "menu_hints = \"inline\"\n"
                     : ARMED "[overlay]\nui_scale = 2.0\nmenu_size = \"expanded\"\n", k_lmods);
        nv2a_overlay_set_placement(0, 0, 1067, 800);
        open_menu();
        CHECK(enhance_menu_size() == 1);
        CHECK(enhance_menu_set_page("Render"));
        enhance_menu_set_toolbar_focus(0);
        for (size_t k = 0; k < sizeof k_rows / sizeof k_rows[0]; k++) {
            const struct menu_layout *l;
            const struct menu_layout_row *r;
            const struct nv2a_ovl_list *ol;
            CHECK(enhance_menu_select_row(k_rows[k].row));
            l = lay_now();
            ol = nv2a_overlay_acquire(NV2A_OVL_MENU);
            r = l ? vrow(l, row_index(k_rows[k].row)) : NULL;
            CHECK(r && ol);
            if (r && ol) {
                mu_Font fb = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 0);
                mu_Font fv = nv2a_ovl_role_font(OVL_ROLE_BODY, l->s, 1);
                struct menu_rect lead = r->line;
                lead.w = r->prev.x - r->line.x;
                if (!k)
                    printf("expanded hints %s: aniso label %d value %d\n", h ? "inline" : "detail",
                           r->label.w, r->value.w);
                if (glyph_quads_in(ol, fb, 0x2026, lead))
                    CHECK(glyph_quads_in(ol, fb, (unsigned char)k_rows[k].row[0], lead) > 0);
                if (glyph_quads_in(ol, fv, 0x2026, r->value))
                    CHECK(glyph_quads_in(ol, fv, (unsigned char)k_rows[k].v, r->value) > 0);
                /* The short value is whole. */
                if (k_rows[k].v == '0')
                    CHECK(glyph_quads_in(ol, fv, '0', r->value) == 1
                          && glyph_quads_in(ol, fv, 0x2026, r->value) == 0);
            }
        }
        enhance_menu_revert();
        open_menu();
    }
    nv2a_overlay_reset_for_test();
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* A word wider than the line breaks at a character, and the
 * last line, joined with the rest to be cut with an ellipsis, gets no
 * space at that break ("Superlongw ordname"). */
static void test_wrap_mid_word(void)
{
    char text[400], out[1200], flat[1200];
    int n;
    start_with(ARMED, k_mods);      /* the atlas the widths come from */
    text[0] = 0;
    for (int i = 0; i < 20; i++)
        strcat(text, "abcdefghij");
    strcat(text, " tail");
    n = enhance_menu_wrap_for_test(text, 300, 2, 2, out, sizeof out);
    CHECK(n == 2);
    /* Joined back with nothing at the break: the text itself. */
    {
        size_t o = 0;
        for (const char *c = out; *c; c++)
            if (*c != '\n')
                flat[o++] = *c;
        flat[o] = 0;
    }
    CHECK(!strcmp(flat, text));
    n = enhance_menu_wrap_for_test(text, 300, 2, 1, out, sizeof out);
    CHECK(n == 2 && strlen(out) > 3 && !strcmp(out + strlen(out) - 3, "\xE2\x80\xA6"));
    CHECK(strchr(out, ' ') == NULL);
}

/* The on-screen keys come up for a rename started by the mouse or a touch
 * while no key has been used; once one has, the host's text is enough. */
static void test_osk_pointer(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r;
    int i;
    MKDIR(PROFILES);
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\n"
                                      "stages = [\"user:stage_a\"]\n");
    start_with(CFG_PROF "profile = \"mine\"\n", NULL);
    enhance_menu_open(f_clock());       /* no key: the pad chord or a host call */
    CHECK(enhance_menu_is_open());
    CHECK(enhance_menu_set_page("Shaders"));
    CHECK(row_value("Profile") && !strcmp(s_val, "Mine"));
    i = row_index("Rename");
    CHECK(i >= 0);
    l = lay_now();
    r = vrow(l, i);
    CHECK(r != NULL);
    if (r) {
        ptr_move(CX(r->r) + 3, CY(r->r));
        ptr_click(XBOX_POINTER_LEFT, CX(r->r), CY(r->r));
        CHECK(xbox_InputTextActive() && enhance_menu_osk());
        tap(0x1B);                      /* a key: from here the keyboard is known */
        CHECK(!xbox_InputTextActive());
        ptr_click(XBOX_POINTER_LEFT, CX(r->r), CY(r->r));
        CHECK(xbox_InputTextActive() && !enhance_menu_osk());
        tap(0x1B);
    }
    CHECK(row_value("Rename") && !strcmp(s_val, "Mine"));
    esc_leave();
    CHECK(!enhance_menu_is_open());
    remove(PROFILES "/mine.toml");
    rmdir(PROFILES);
}

/* Under present.surface = internal the pointer is in the window's pixels
 * and the placement in the output's: the menu maps through the view the
 * presenter publishes. Here the output is stretched 2x into the window. */
static void test_pointer_view(void)
{
    const struct menu_layout *l;
    const struct menu_layout_row *r = NULL;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    l = lay_now();
    for (int i = l ? l->nvrow - 1 : -1; i >= 0 && !r; i--) {
        int sel;
        enhance_menu_row(l->row[i].index, NULL, 0, NULL, 0, &sel);
        if (sel && !l->row[i].clipped && l->row[i].index != enhance_menu_selected())
            r = &l->row[i];
    }
    CHECK(r != NULL);
    if (r) {
        int index = r->index, x = r->r.x + 4, y = CY(r->r);
        nv2a_overlay_set_view(0, 0, 3840, 2160, 1920, 1080);
        ptr_move(2 * x + 9, 2 * y);
        ptr_move(2 * x, 2 * y);
        CHECK(enhance_menu_selected() == index);
        /* A click lands on the arrow drawn under it, at its window pixel. */
        r = vrow_with(lay_now(), 2);
        CHECK(r != NULL);
        if (r) {
            char v0[128];
            int ci = r->index, cx = CX(r->next), cy = CY(r->next);
            snprintf(v0, sizeof v0, "%s", row_val(ci));
            ptr_move(2 * cx, 2 * cy);
            ptr_click(XBOX_POINTER_LEFT, 2 * cx, 2 * cy);
            CHECK(enhance_menu_selected() == ci && strcmp(row_val(ci), v0) != 0);
            CHECK(enhance_menu_unsaved() == 1);
        }
        nv2a_overlay_set_view(0, 0, 0, 0, 0, 0);
    }
    esc_leave();
    if (enhance_menu_dialog() >= 0) {
        advance(160);
        tap('N');
    }
    CHECK(!enhance_menu_is_open());
}

/* The Deck's report: render.scale 3 under present.surface =
 * internal is a 1920x1440 back buffer shrunk into a window held to the
 * 1067x800 screen. A touch on the size button, then on the expanded
 * panel's Save at the far bottom-right, lands on what is drawn there. */
#define HELD_X(x) (((x) * 1067 + 960) / 1920)
#define HELD_Y(y) (((y) * 800 + 720) / 1440)
static void test_pointer_held(void)
{
    const struct menu_layout *l;
    start_with(ARMED, k_mods);
    nv2a_overlay_set_placement(0, 0, 1920, 1440);
    nv2a_overlay_set_view(0, 0, 1067, 800, 1920, 1440);
    open_menu();
    CHECK(enhance_menu_set_page("Render"));
    change_scale();
    l = lay_now();
    CHECK(enhance_menu_size() == 0);
    ptr_tap(XBOX_POINTER_LEFT, HELD_X(CX(l->hbtn[MENU_HB_SIZE])), HELD_Y(CY(l->hbtn[MENU_HB_SIZE])));
    CHECK(enhance_menu_size() == 1);
    l = lay_now();
    CHECK(l->fbtn[MENU_FB_SAVE].x + l->fbtn[MENU_FB_SAVE].w > 1920 * 3 / 4 &&
          l->fbtn[MENU_FB_SAVE].y > 1440 * 3 / 4);
    CHECK(enhance_menu_unsaved() == 1);
    ptr_tap(XBOX_POINTER_LEFT, HELD_X(CX(l->fbtn[MENU_FB_SAVE])), HELD_Y(CY(l->fbtn[MENU_FB_SAVE])));
    CHECK(enhance_menu_unsaved() == 0);
    l = lay_now();
    ptr_tap(XBOX_POINTER_LEFT, HELD_X(CX(l->hbtn[MENU_HB_SIZE])), HELD_Y(CY(l->hbtn[MENU_HB_SIZE])));
    CHECK(enhance_menu_size() == 0);
    l = lay_now();
    ptr_tap(XBOX_POINTER_LEFT, HELD_X(CX(l->hbtn[MENU_HB_CLOSE])), HELD_Y(CY(l->hbtn[MENU_HB_CLOSE])));
    CHECK(!enhance_menu_is_open());
    nv2a_overlay_set_view(0, 0, 0, 0, 0, 0);
    nv2a_overlay_set_placement(0, 0, 1920, 1080);
}

/* A slider drag answers a pending ask with no, as the pad's step does. */
static void test_drag_cancels_ask(void)
{
    const struct menu_layout_row *r;
    MKDIR(PROFILES);
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\n"
                                      "stages = [\"user:stage_a\", \"user:stage_b\"]\n");
    start_with(CFG_PROF "profile = \"mine\"\n", NULL);
    open_menu();
    CHECK(enhance_menu_set_page("Shaders"));
    chain_up();
    CHECK(enhance_menu_select_row("1  user:stage_a"));
    tap(0x2E);
    CHECK(enhance_menu_select_row("Remove user:stage_a? A / Enter: yes"));
    r = vrow_with(lay_now(), 1);
    CHECK(r != NULL);
    if (r) {
        int x = r->track.x + 1, y = CY(r->track);
        char v0[128];
        snprintf(v0, sizeof v0, "%s", row_val(r->index));
        ptr_move(x + 5, y);
        ptr_click(XBOX_POINTER_LEFT, x, y);
        CHECK(strcmp(row_val(r->index), v0) != 0);
        CHECK(!enhance_menu_select_row("Remove user:stage_a? A / Enter: yes"));
        CHECK(row_value("1  user:stage_a") && row_value("2  user:stage_b"));
    }
    esc_leave();
    if (enhance_menu_dialog() >= 0) {
        advance(160);
        tap('N');
    }
    CHECK(!enhance_menu_is_open());
    remove(PROFILES "/mine.toml");
    rmdir(PROFILES);
}

static void test_osk(void)
{
    struct osk k;
    struct osk_layout ly;
    char out[8];
    int first, row, col;
    const char *label;
    enhance_osk_open(&k);
    CHECK(k.on && k.row == 1 && k.col == 0);
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_TEXT && !strcmp(out, "q"));
    enhance_osk_move(&k, 0, -1);
    CHECK(k.row == 0 && k.col == 0);
    enhance_osk_move(&k, 0, -1);                /* rows wrap: the bottom row */
    CHECK(k.row == OSK_ROWS - 1 && k.col == 0);
    CHECK(enhance_osk_key(k.row, k.col, 0, &first, &label) == OSK_KEY_SHIFT);
    enhance_osk_move(&k, 1, 0);                 /* a wide key is one stop */
    CHECK(k.col == 2);
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_TEXT && !strcmp(out, " "));
    enhance_osk_move(&k, 1, 0);
    CHECK(k.col == 8);
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_DONE);
    enhance_osk_move(&k, 1, 0);
    CHECK(k.col == 0);
    enhance_osk_move(&k, -1, 0);
    CHECK(k.col == 8);
    enhance_osk_move(&k, -1, 0);
    CHECK(k.col == 2);
    enhance_osk_move(&k, 0, -1);                /* up from Space: its column */
    CHECK(k.row == 3 && k.col == 2);
    enhance_osk_move(&k, 0, 1);
    enhance_osk_move(&k, -1, 0);
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_NONE && k.shift);
    k.row = 2;
    k.col = 0;
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_TEXT && !strcmp(out, "A"));
    CHECK(!k.shift);                            /* one capital */
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_TEXT && !strcmp(out, "a"));
    k.row = 3;
    k.col = 9;
    CHECK(enhance_osk_press(&k, out, sizeof out) == OSK_ACT_BACKSPACE);
    CHECK(enhance_osk_key(3, 9, 0, &first, &label) == OSK_KEY_BACKSPACE && !strcmp(label, "Del"));
    CHECK(enhance_osk_key(OSK_ROWS, 0, 0, &first, &label) < 0 && !label);
    enhance_osk_close(&k);
    CHECK(!k.on);

    /* Under the field when it fits, else above; inside the area. */
    enhance_osk_layout(100, 100, 300, 40, 1920, 1080, 40, 4, &ly);
    CHECK(ly.panel.y == 100 + 40 + 4 && ly.panel.x == 100);
    CHECK(ly.cell[4][2].w == 6 * 40 + 5 * 4 && ly.span[4][2] == 6 && ly.span[4][3] == 0);
    CHECK(enhance_osk_hit(&ly, CX(ly.cell[1][3]), CY(ly.cell[1][3]), &row, &col) && row == 1 && col == 3);
    CHECK(enhance_osk_hit(&ly, ly.cell[4][2].x + ly.cell[4][2].w - 2, CY(ly.cell[4][2]), &row, &col)
          && row == 4 && col == 2);
    CHECK(!enhance_osk_hit(&ly, ly.panel.x - 5, ly.panel.y, &row, &col));
    enhance_osk_layout(1900, 1000, 300, 40, 1920, 1080, 40, 4, &ly);
    CHECK(ly.panel.y + ly.panel.h <= 1000);
    CHECK(ly.panel.x + ly.panel.w <= 1920);

    CHECK(strstr(enhance_osk_hint(1), "Steam + X") != NULL);
    CHECK(strstr(enhance_osk_hint(0), "Steam") == NULL);
}

static void test_input_rules(void)
{
    static const int w[] = { 10, 20, 30 };
    CHECK(menu_hints_fit(w, 3, 5, 70) == 3);
    CHECK(menu_hints_fit(w, 3, 5, 69) == 2);
    CHECK(menu_hints_fit(w, 3, 5, 35) == 2);
    CHECK(menu_hints_fit(w, 3, 5, 34) == 1);
    CHECK(menu_hints_fit(w, 3, 5, 9) == 0);
    CHECK(menu_pointer_threshold(1.0f) == 2);
    CHECK(menu_pointer_threshold(2.0f) == 4);
    CHECK(menu_pointer_threshold(0.2f) == 1);
    CHECK(!menu_pointer_moved(10, 10, 11, 9, 1.0f));
    CHECK(menu_pointer_moved(10, 10, 12, 10, 1.0f));
    CHECK(menu_pointer_moved(10, 10, 10, 8, 1.0f));
}

/* ---- Files: import and export (design D6) ------------------------------ */

#define EXPORTS "config/exports"

static int status_has(const char *s) { return strstr(enhance_menu_status(), s) != NULL; }

/* The menu open: Files, then a main row's browser, which opens on the
 * Exports folder. */
static void files_open(const char *row)
{
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row(row));
    tap(0x0D);
}

/* Drop what is unsaved and close. */
static void files_quit(void)
{
    enhance_menu_revert();
    if (enhance_menu_is_open())
        open_menu();
    CHECK(!enhance_menu_is_open());
}

static void name_type(const char *t)
{
    for (int i = 0; i < 48; i++)
        tap(0x08);
    type_text(t);
    tap(0x0D);
}

static void files_unit(void)
{
    char kind[EF_KIND_MAX], out[128], err[128];
    int format = -1;
    recomp_cfg *c;
    const char *k[1] = { "render.scale" }, *v[1] = { "2" };
    char *x;
    CHECK(ef_marker("\xEF\xBB\xBF\n# a note\n# xbr-export: config 3\nk = 1\n", kind, sizeof kind,
                    &format) == 1);
    CHECK(!strcmp(kind, "config") && format == 3);
    CHECK(ef_marker("k = 1\n# xbr-export: config 1\n", kind, sizeof kind, &format) == 0);
    CHECK(ef_marker("", kind, sizeof kind, &format) == 0);
    c = recomp_cfg_load_string("a = 1.0\nb = \"q\\\"\"\nc = [1, \"x\", true]\nd = 0.1\ne = 3\n",
                               "t", err, sizeof err);
    CHECK(c != NULL);
    if (c) {
        CHECK(ef_literal(c, "a", out, sizeof out) && !strcmp(out, "1.0"));
        CHECK(ef_literal(c, "b", out, sizeof out) && !strcmp(out, "\"q\\\"\""));
        CHECK(ef_literal(c, "c", out, sizeof out) && !strcmp(out, "[1, \"x\", true]"));
        CHECK(ef_literal(c, "d", out, sizeof out) && !strcmp(out, "0.1"));
        CHECK(ef_literal(c, "e", out, sizeof out) && !strcmp(out, "3"));
        CHECK(!ef_literal(c, "none", out, sizeof out));
        CHECK(!ef_literal(c, "c", out, 6));
        recomp_cfg_free(c);
    }
    /* An export of an export: one marker, CRLF kept. */
    x = ef_export_config("# xbr-export: config 1\r\n[render]\r\nscale = 1\r\n", k, v, 1, k, 1, err,
                         sizeof err);
    CHECK(x != NULL);
    if (x) {
        static const char head[] = "# xbr-export: config 1\r\n"
                                   "# xbr-export: 1 unsaved value included: render.scale\r\n";
        CHECK(!strncmp(x, head, sizeof head - 1));
        CHECK(strstr(x + 1, "# xbr-export: config") == NULL);
        CHECK(strstr(x, "scale = 2\r\n") != NULL);
        free(x);
    }
}

/* While a name is being typed (the rename field, the on-screen keys)
 * every key is the text's: name_begin quiets the actions layer, so a
 * game's key binding, a letter or not, stays quiet, and fires again once
 * the edit ends ('1' is the guest's left trigger, so only P and F12
 * bind). */
static void test_name_keys_swallow(void)
{
    static const char *const k_p[] = { "P", NULL }, *const k_f12[] = { "F12", NULL };
    static const int vks[] = { 'P', 0x7B };
    int id[2];
    files_unit();
    start_with(ARMED, k_mods);
    id[0] = enhance_action_register("game.p", "P", k_p);
    id[1] = enhance_action_register("game.f12", "F12", k_f12);
    advance(16);
    poll0();                                         /* the table rebuilt */
    for (int i = 0; i < 2; i++) {
        CHECK(id[i] >= 0);
        enhance_action_pressed(id[i]);
        tap(vks[i]);
        CHECK(enhance_action_pressed(id[i]) == 1);
    }
    open_menu();
    files_open("Export settings");
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    CHECK(xbox_InputTextActive());
    for (int i = 0; i < 2; i++) {
        tap(vks[i]);
        CHECK(!enhance_action_pressed(id[i]));
    }
    tap(0x1B);                                       /* the edit ends */
    CHECK(!xbox_InputTextActive() && enhance_menu_is_open());
    for (int i = 0; i < 2; i++) {
        tap(vks[i]);
        CHECK(enhance_action_pressed(id[i]) == 1);
    }
    open_menu();
    CHECK(!enhance_menu_is_open());
}

static void test_files_export(void)
{
    const char *f;
    char want[64];
    files_unit();
    start_with(ARMED, k_mods);
    open_menu();
    change_scale();
    files_open("Export settings");
    CHECK(row_value("Exports") != NULL);
    CHECK(row_value("Export here as") && !strncmp(s_val, "settings-", 9)
          && strstr(s_val, ".toml"));
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    CHECK(xbox_InputTextActive());
    /* A refused name keeps the field, with the reason. */
    name_type("a/b");
    CHECK(xbox_InputTextActive());
    CHECK(enhance_menu_status()[0] != 0);
    CHECK(!fb_exists(EXPORTS "/a"));
    tap(0x1B);
    CHECK(!xbox_InputTextActive());
    CHECK(status_has("Export cancelled"));
    CHECK(row_value("Exports") != NULL);   /* Esc took the field only */

    /* Written with the unsaved value, marked, and named in the status. */
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("mine");
    CHECK(!xbox_InputTextActive());
    CHECK(status_has("Exported to ") && status_has("mine.toml")
          && status_has("1 unsaved value included"));
    f = read_file(EXPORTS "/mine.toml");
    CHECK(!strncmp(f, "# xbr-export: config 1\n", 23));
    CHECK(strstr(f, "# xbr-export: 1 unsaved value included: render.scale\n") != NULL);
    CHECK(strstr(f, "scale = 2") != NULL);
    CHECK(strstr(f, "enabled = true") != NULL);
    CHECK(!fb_exists(EXPORTS "/mine.toml.tmp"));
    CHECK(enhance_menu_unsaved() == 1);           /* an export saves nothing */
    CHECK(strstr(read_file("config/config.toml"), "scale") == NULL);
    CHECK(row_value("mine.toml") != NULL);        /* the listing refreshed */

    /* The same name asks, on No; No keeps the file. */
    change_scale();
    files_open("Export settings");
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("mine");
    snprintf(want, sizeof want, "%s", selected_label());
    CHECK(!strcmp(want, "No"));
    CHECK(row_value("Yes, replace it") != NULL);
    tap(0x0D);
    CHECK(status_has("Not replaced"));
    CHECK(strstr(read_file(EXPORTS "/mine.toml"), "scale = 2") != NULL);
    /* B is No too; Yes replaces. */
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("MINE.toml");
    tap(0x1B);
    CHECK(status_has("Not replaced") && row_value("Export here as") != NULL);
    CHECK(enhance_menu_select_row("mine.toml"));   /* A on a file: its name */
    tap(0x0D);
    CHECK(xbox_InputTextActive());
    tap(0x0D);
    CHECK(enhance_menu_select_row("Yes, replace it"));
    tap(0x0D);
    CHECK(status_has("Exported to "));
    CHECK(strstr(read_file(EXPORTS "/mine.toml"), "scale = 3") != NULL);

    /* B goes up to the places, then back to the page. */
    tap(0x1B);
    CHECK(row_value("Exports") && row_value("Home"));
    tap(0x1B);
    CHECK(row_value("Import") && row_value("Export settings"));
    files_quit();

    /* A saved profile exports its file; none is dimmed with the why. */
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Export shader profile");
    CHECK(status_has("Only a saved profile exports"));
    CHECK(row_value("Import") != NULL);
    files_quit();
    shader_files();
    MKDIR(PROFILES);
    write_file(PROFILES "/mine.toml", "version = 1\nname = \"Mine\"\nstages = [\"fsr\"]\n");
    start_with(CFG_PROF "profile = \"mine\"\n", k_mods);
    open_menu();
    files_open("Export shader profile");
    CHECK(row_value("Export here as") && !strncmp(s_val, "mine-", 5));
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("prof");
    CHECK(!strcmp(read_file(EXPORTS "/prof.toml"),
                  "version = 1\nname = \"Mine\"\nstages = [\"fsr\"]\n"));
    files_quit();
    shader_files_remove();
    remove(PROFILES "/mine.toml");
    remove(EXPORTS "/prof.toml");
    remove(EXPORTS "/mine.toml");
}

/* An import names a forced third-party enable setting as set by the
 * environment and leaves it alone; its mods."<id>" goes through the
 * toggle, so Save writes it once. */
static void test_files_import_third_party(void)
{
    const char *f;
    MKDIR("config/exports");
    write_file(EXPORTS "/tp.toml", "[tamod]\nenable = \"on\"\n[mods]\ntamod = true\n");
    xbox_mod_register_origins(k_tp_third);
    start_with(ARMED, k_tamods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("tp.toml"));
    tap(0x0D);
    CHECK(row_value("Changes") && !strcmp(s_val, "1"));
    CHECK(row_value("Set by the environment") && strstr(s_val, "tamod.enable"));
    CHECK(row_value("Kept as written") && !strcmp(s_val, "0"));
    CHECK(enhance_menu_select_row("Apply"));
    tap(0x0D);
    CHECK(enhance_menu_set_page("Mods"));
    CHECK(!strcmp(row_value("TA mod"), "true"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "tamod = true") != NULL && strstr(f, "[tamod]") == NULL);
    CHECK(strstr(f, "tamod = true") && !strstr(strstr(f, "tamod = true") + 1, "tamod = true"));
    files_quit();
    remove(EXPORTS "/tp.toml");
    xbox_mod_register_origins(NULL);
}

static void test_files_import(void)
{
    const char *f;
    MKDIR("config/exports");
    write_file(EXPORTS "/imp.toml", "[render]\nscale = 3\n[future]\nthing = 7\n");

    /* The preview, then Apply: unsaved changes, and Exit without saving
     * drops every one, the kept key with them. */
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("imp.toml"));
    tap(0x0D);
    CHECK(row_value("Changes") && !strcmp(s_val, "1"));
    CHECK(row_value("Kept as written") && !strcmp(s_val, "1"));
    CHECK(row_value("future.thing") != NULL);
    CHECK(enhance_menu_unsaved() == 0);           /* nothing before Apply */
    CHECK(enhance_menu_select_row("Apply"));
    tap(0x0D);
    CHECK(status_has("1 change, 1 kept as written"));
    CHECK(enhance_menu_unsaved() == 2);
    CHECK(row_value("Import") != NULL);           /* back on the page */
    CHECK(enhance_menu_set_page("Render"));
    CHECK(!strcmp(row_value("Render scale"), "3"));
    esc_leave();
    advance(160);
    CHECK(enhance_menu_dialog() == 2);
    tap('N');                                     /* Exit without saving */
    CHECK(!enhance_menu_is_open());
    CHECK(enhance_menu_unsaved() == 0);
    CHECK(!strcmp(row_value("Render scale"), "1"));
    CHECK(strstr(read_file("config/config.toml"), "thing") == NULL);

    /* A key with no slot survives Save, as it was read. */
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("imp.toml"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Apply"));
    tap(0x0D);
    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[future]\nthing = 7") != NULL);
    CHECK(strstr(f, "scale = 3") != NULL);
    files_quit();

    /* menu.enabled = false is written on Save, never applied to the menu
     * that is open; the preview says when it applies. Cancel changes
     * nothing first. */
    write_file(EXPORTS "/off.toml", "[menu]\nenabled = false\n[render]\nscale = 2\n");
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("off.toml"));
    tap(0x0D);
    CHECK(row_value("menu.enabled = false") && strstr(s_val, "next start"));
    CHECK(enhance_menu_select_row("Cancel"));
    tap(0x0D);
    CHECK(status_has("Import cancelled") && enhance_menu_unsaved() == 0);
    CHECK(enhance_menu_select_row("off.toml"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Apply"));
    tap(0x0D);
    CHECK(status_has("next start"));
    CHECK(enhance_menu_is_open());
    tap(VK_F5);
    CHECK(enhance_menu_is_open());
    CHECK(strstr(read_file("config/config.toml"), "enabled = false") != NULL);
    tap(VK_F10);
    CHECK(!enhance_menu_is_open());
    open_menu();                                  /* still armed this run */
    CHECK(enhance_menu_is_open());
    open_menu();
    {
        const char *out = start_with(read_file("config/config.toml"), k_mods);
        CHECK(strstr(out, "menu.enabled=off") != NULL);
    }

    /* Refusals leave everything as it was: a file that does not parse, a
     * newer format, an export of something else, a text that is not, a
     * file over the cap. */
    write_file(EXPORTS "/bad.toml", "[render\nscale = 3\n");
    write_file(EXPORTS "/newer.toml", "# xbr-export: config 9\n[render]\nscale = 3\n");
    write_file(EXPORTS "/save.toml", "# xbr-export: savestate 1\n[render]\nscale = 3\n");
    {
        FILE *b = fopen(EXPORTS "/bin.toml", "wb");
        if (b) {
            fwrite("scale = 3\n\0\0", 1, 12, b);
            fclose(b);
        }
        b = fopen(EXPORTS "/big.toml", "wb");
        if (b) {
            for (int i = 0; i < 300 * 1024 / 16; i++)
                fputs("# padding......\n", b);
            fclose(b);
        }
    }
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    {
        static const struct { const char *file, *says; } k_ref[] = {
            { "bad.toml", "Not imported" },
            { "newer.toml", "newer build" },
            { "save.toml", "not of settings" },
            { "bin.toml", "not a text file" },
            { "big.toml", "over 256 KB" },
        };
        for (size_t i = 0; i < sizeof k_ref / sizeof k_ref[0]; i++) {
            CHECK(enhance_menu_select_row(k_ref[i].file));
            tap(0x0D);
            CHECK(status_has(k_ref[i].says));
            CHECK(row_value("Apply") == NULL && row_value("..") != NULL);
            CHECK(enhance_menu_unsaved() == 0);
        }
    }
    files_quit();

    /* Env-forced and mistyped keys are skipped and named. */
    write_file(EXPORTS "/mixed.toml",
               "[present]\nfilter = \"nearest\"\n[render]\nscale = \"big\"\n");
    set_env("RECOMP_PRESENT_FILTER", "linear");
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("mixed.toml"));
    tap(0x0D);
    CHECK(row_value("Changes") && !strcmp(s_val, "0"));
    CHECK(row_value("Set by the environment") && strstr(s_val, "present.filter"));
    CHECK(row_value("Skipped") && strstr(s_val, "render.scale"));
    files_quit();
    set_env("RECOMP_PRESENT_FILTER", NULL);

    /* A render.scale past this GPU's top (a file from a larger GPU) is
     * lowered to the top, as the config path does, not skipped. */
    write_file(EXPORTS "/big-scale.toml", "[render]\nscale = 99999\n");
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("big-scale.toml"));
    tap(0x0D);
    CHECK(row_value("Changes") && !strcmp(s_val, "1"));
    CHECK(!row_value("Skipped") || !strstr(s_val, "render.scale"));
    files_quit();
    remove(EXPORTS "/big-scale.toml");

    /* A shader profile: copied under a name not taken, never replacing. */
    MKDIR(PROFILES);
    write_file(PROFILES "/later.toml", "version = 1\nname = \"Later\"\nstages = [\"fsr\"]\n");
    write_file(EXPORTS "/p.toml", "version = 1\nname = \"Later\"\nstages = [\"fsr\"]\n");
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("p.toml"));
    tap(0x0D);
    CHECK(row_value("Name") && !strcmp(s_val, "Later"));
    CHECK(row_value("Stages") && !strcmp(s_val, "1"));
    CHECK(enhance_menu_select_row("Apply"));
    tap(0x0D);
    CHECK(status_has("Imported as later-2.toml"));
    CHECK(!strcmp(read_file(PROFILES "/later-2.toml"), read_file(EXPORTS "/p.toml")));
    CHECK(enhance_menu_unsaved() == 0);
    files_quit();

    /* A name with no ASCII letter or digit has no slug: the file's stem
     * names the copy. */
    write_file(EXPORTS "/neon.toml",
               "version = 1\nname = \"\xE2\x98\x85 \xE2\x98\x85\"\nstages = [\"fsr\"]\n");
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("neon.toml"));
    tap(0x0D);
    CHECK(row_value("Saved as") && !strncmp(s_val, "neon.toml", 9));
    CHECK(enhance_menu_select_row("Apply"));
    tap(0x0D);
    CHECK(status_has("Imported as neon.toml"));
    CHECK(!strcmp(read_file(PROFILES "/neon.toml"), read_file(EXPORTS "/neon.toml")));
    files_quit();
    remove(PROFILES "/neon.toml");

    /* The kept keys' cap (64 a session): the same file again takes its
     * keys' places, not 40 more; a file over the cap is refused whole. */
    {
        char body[4096];
        size_t at;
        at = (size_t)snprintf(body, sizeof body, "[render]\nscale = 2\n[keep]\n");
        for (int i = 0; i < 40; i++)
            at += (size_t)snprintf(body + at, sizeof body - at, "a%d = %d\n", i, i);
        write_file(EXPORTS "/k40.toml", body);
        at = (size_t)snprintf(body, sizeof body, "[render]\nscale = 3\n[more]\n");
        for (int i = 0; i < 30; i++)
            at += (size_t)snprintf(body + at, sizeof body - at, "b%d = %d\n", i, i);
        write_file(EXPORTS "/k30.toml", body);
        at = (size_t)snprintf(body, sizeof body, "[many]\n");
        for (int i = 0; i < 65; i++)
            at += (size_t)snprintf(body + at, sizeof body - at, "c%d = %d\n", i, i);
        write_file(EXPORTS "/k65.toml", body);
    }
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    for (int round = 0; round < 2; round++) {
        CHECK(enhance_menu_select_row("k40.toml"));
        tap(0x0D);
        CHECK(row_value("Kept as written") && !strcmp(s_val, "40"));
        CHECK(enhance_menu_select_row("Apply"));
        tap(0x0D);
        CHECK(status_has("40 kept as written"));
        CHECK(enhance_menu_unsaved() == 41);
        files_open("Import");
    }
    CHECK(enhance_menu_select_row("k30.toml"));
    tap(0x0D);
    CHECK(status_has("70 keys to keep as written, at most 64"));
    CHECK(row_value("Apply") == NULL && enhance_menu_unsaved() == 41);
    CHECK(enhance_menu_set_page("Render"));
    CHECK(!strcmp(row_value("Render scale"), "2"));
    files_quit();
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("k65.toml"));
    tap(0x0D);
    CHECK(status_has("65 keys to keep as written, at most 64"));
    CHECK(enhance_menu_unsaved() == 0);
    files_quit();

    remove(PROFILES "/later.toml");
    remove(PROFILES "/later-2.toml");
    {
        static const char *const k_rm[] = { "imp", "off", "bad", "newer", "save", "bin", "big",
                                            "mixed", "p", "neon", "k40", "k30", "k65", NULL };
        char p[96];
        for (int i = 0; k_rm[i]; i++) {
            snprintf(p, sizeof p, EXPORTS "/%s.toml", k_rm[i]);
            remove(p);
        }
    }
    remove("config/config.toml");
}

static void test_files_folders(void)
{
    char path[XBOX_HOST_OPEN_PATH_MAX];
    MKDIR("config/exports");
#ifndef _WIN32
    /* An unreadable folder says so (no system picker before phase I). */
    MKDIR(EXPORTS "/locked");
    chmod(EXPORTS "/locked", 0);
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(enhance_menu_select_row("locked/"));
    tap(0x0D);
    if (geteuid() != 0)
        CHECK(row_value("This folder cannot be read") != NULL);
    tap(0x1B);
    CHECK(row_value("locked/") != NULL);
    files_quit();
    chmod(EXPORTS "/locked", 0755);
    rmdir(EXPORTS "/locked");
#endif

    /* Open exports folder: the host's file manager, asked through the
     * present thread's slot; none in Game Mode. */
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Open exports folder"));
#ifndef _WIN32
    tap(0x0D);
    CHECK(status_has("Opening ") && status_has("exports"));
    CHECK(xbox_HostOpenTake(path, sizeof path) == 1);
    CHECK(strstr(path, "config/exports") != NULL);
    CHECK(xbox_HostOpenTake(path, sizeof path) == 0);
    {
        /* The default user root is ".": a file URL needs the path made
         * absolute, existing or not, and encoded. */
        char url[3 * XBOX_HOST_OPEN_PATH_MAX + 8], cwd[1024];
        CHECK(getcwd(cwd, sizeof cwd) != NULL);
        CHECK(xbox_HostOpenFileUrl("./" EXPORTS, url, sizeof url));
        CHECK(!strncmp(url, "file:///", 8) && strstr(url, "file://./") == NULL);
        CHECK(strstr(url, "/" EXPORTS) != NULL && strstr(url, "/./") == NULL);
        CHECK(xbox_HostOpenFileUrl("no such/dir", url, sizeof url));
        CHECK(!strncmp(url, "file:///", 8) && strstr(url, "/no%20such/dir") != NULL);
        CHECK(xbox_HostOpenFileUrl("/tmp/a#b", url, sizeof url));
        CHECK(!strcmp(url, "file:///tmp/a%23b"));
        CHECK(!xbox_HostOpenFileUrl("x", url, 4));
    }
#else
    /* Windows opens the folder at once (ShellExecuteW): not in a ctest. */
    (void)path;
#endif
    open_menu();
    set_env("RECOMP_HOST_GAMESCOPE", "1");
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(row_value("Import") != NULL && row_value("Open exports folder") == NULL);
    open_menu();
    set_env("RECOMP_HOST_GAMESCOPE", NULL);

    /* RECOMP_CONFIG=none: no user folder, nothing to import or export. */
    set_env("RECOMP_CONFIG", "none");
    set_env("RECOMP_MENU", "1");
    start_with(ARMED, k_mods);
    open_menu();
    files_open("Import");
    CHECK(status_has("RECOMP_CONFIG=none"));
    CHECK(row_value("Open exports folder") == NULL);
    files_quit();
    set_env("RECOMP_MENU", NULL);
    set_env("RECOMP_CONFIG", NULL);
    rmdir(EXPORTS);
}

/* ---- Saves: export and import (openspec overlay-saves) ----------------- */

#define SV_U "saves_hdd/UDATA"
#define SV_T "saves_hdd/TDATA"
#define SV_SAVE SV_U "/4d530065/0123456789AB"

/* A SaveMeta.xbx as the dashboard writes it: UTF-16LE, a BOM, Name=. */
static void sv_meta(const char *path, const char *name)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        exit(2);
    fputc(0xFF, f);
    fputc(0xFE, f);
    for (const char *c = "Name="; *c; c++) {
        fputc(*c, f);
        fputc(0, f);
    }
    for (const char *c = name; *c; c++) {
        fputc(*c, f);
        fputc(0, f);
    }
    fclose(f);
}

static void sv_tree(const char *data)
{
    MKDIR("saves_hdd");
    MKDIR(SV_U);
    MKDIR(SV_T);
    MKDIR(SV_U "/4d530065");
    MKDIR(SV_SAVE);
    sv_meta(SV_SAVE "/SaveMeta.xbx", "Slot A");
    write_file(SV_SAVE "/progress.bin", data);
}

static void sv_tree_remove(void)
{
    remove(SV_SAVE "/SaveMeta.xbx");
    remove(SV_SAVE "/progress.bin");
    rmdir(SV_SAVE);
    rmdir(SV_U "/4d530065");
    rmdir(SV_U);
    rmdir(SV_T);
    rmdir("saves_hdd");
}

/* The backup the import wrote, by its name's shape. */
static int sv_backup_emit(void *ctx, const struct fb_entry *e)
{
    char *out = ctx;
    if (!e->is_dir && strstr(e->name, "test-title-saves-backup-") && strstr(e->name, ".zip"))
        snprintf(out, 160, EXPORTS "/save-backups/%s", e->name);
    return 0;
}

static void test_saves(void)
{
    char backup[160] = "";
    s_save_root[0] = SV_U;
    s_save_root[1] = SV_T;
    MKDIR("config/exports");

    /* Before the XBE loads: no title, nothing to move. */
    s_tid = 0;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Saves"));
    CHECK(row_value("Save folder") && strstr(s_val, "not known"));
    CHECK(enhance_menu_select_row("Export saves"));
    tap(0x0D);
    CHECK(status_has("not known until the game has started"));
    files_quit();

    /* A title with no saves yet. */
    s_tid = 0x4d530065;
    MKDIR("saves_hdd");
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Saves"));
    CHECK(row_value("No saves yet") != NULL);
    CHECK(row_value("Folder") && strstr(s_val, "4d530065"));
    CHECK(enhance_menu_select_row("Export saves"));
    tap(0x0D);
    CHECK(status_has("No saves yet"));
    files_quit();

    /* One save, listed by its SaveMeta name, then exported. */
    sv_tree("first");
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Saves"));
    CHECK(row_value("Slot A") != NULL);
    if (s_ref_out)
        shot("1080p-compact-saves", 1920, 1080);
    CHECK(enhance_menu_select_row("Export saves"));
    tap(0x0D);
    CHECK(row_value("Export here as") && !strncmp(s_val, "test-title-saves-", 17)
          && strstr(s_val, ".zip"));
    /* B: back to Saves, not Files. */
    tap(0x1B);
    CHECK(row_value("Exports") != NULL);
    tap(0x1B);
    CHECK(!strcmp(enhance_menu_page_name(enhance_menu_page()), "Saves"));
    CHECK(row_value("Export saves") != NULL);
    /* A save in progress refuses the export at the write. */
    CHECK(enhance_menu_select_row("Export saves"));
    tap(0x0D);
    s_saves_busy = 1;
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("sv");
    CHECK(status_has("The game is saving"));
    CHECK(!fb_exists(EXPORTS "/sv.zip"));
    s_saves_busy = 0;
    /* A save that starts while the zip is read: the copy is dropped. */
    s_saves_gen_step = 1;
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("sv");
    CHECK(status_has("The game is saving"));
    CHECK(!fb_exists(EXPORTS "/sv.zip"));
    s_saves_gen_step = 0;
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    name_type("sv");
    CHECK(status_has("Exported to ") && status_has("sv.zip"));
    CHECK(fb_exists(EXPORTS "/sv.zip"));
    files_quit();

    /* A file that is no saves zip: refused at the pick, nothing changes. */
    write_file(EXPORTS "/bad.zip", "not a zip");
    write_file(SV_SAVE "/progress.bin", "second");
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Saves"));
    CHECK(enhance_menu_select_row("Import saves"));
    tap(0x0D);
    CHECK(row_value("sv.zip") != NULL && row_value("bad.zip") != NULL);
    CHECK(enhance_menu_select_row("bad.zip"));
    tap(0x0D);
    CHECK(status_has("Not imported: "));
    CHECK(row_value("sv.zip") != NULL);

    /* The good one: a preview first, Cancel changes nothing. */
    CHECK(enhance_menu_select_row("sv.zip"));
    tap(0x0D);
    CHECK(row_value("Import and quit") != NULL);
    CHECK(row_value("Game") && !strcmp(s_val, "Test Title"));
    CHECK(row_value("Slot A") != NULL);
    CHECK(row_value("Replaces") && strstr(s_val, "backed up first"));
    if (s_ref_out)
        shot("1080p-compact-saves-import", 1920, 1080);
    CHECK(enhance_menu_select_row("Cancel"));
    tap(0x0D);
    CHECK(status_has("Import cancelled"));
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "second"));

    /* Busy at "Import and quit": refused, the preview kept. */
    CHECK(enhance_menu_select_row("sv.zip"));
    tap(0x0D);
    s_saves_busy = 1;
    CHECK(enhance_menu_select_row("Import and quit"));
    tap(0x0D);
    CHECK(status_has("The game is saving"));
    CHECK(row_value("Import and quit") != NULL);
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "second"));
    s_saves_busy = 0;
    /* A save during the backup: refused, nothing written. */
    s_saves_gen_step = 1;
    CHECK(enhance_menu_select_row("Import and quit"));
    tap(0x0D);
    CHECK(status_has("The game is saving"));
    CHECK(row_value("Import and quit") != NULL);
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "second"));
    CHECK(fb_list_host(EXPORTS "/save-backups", sv_backup_emit, backup, NULL) != 0
          || !backup[0]);
    s_saves_gen_step = 0;
    CHECK(enhance_menu_select_row("Import and quit"));

    /* Imported: the old saves backed up, the zip's in, and with no window
     * to take the quit the page says to quit by hand. */
    tap(0x0D);
    CHECK(status_has("Saves imported") && status_has("Quit the game now"));
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "first"));
    CHECK(row_value("Saves imported") != NULL);
    CHECK(row_value("Slot A") != NULL);
    CHECK(fb_list_host(EXPORTS "/save-backups", sv_backup_emit, backup, NULL) == 0);
    CHECK(backup[0] != 0);
    files_quit();

    remove(backup);
    remove(EXPORTS "/sv.zip");
    remove(EXPORTS "/bad.zip");

    /* A zip made under other console keys (pad-recording-ui R6): no longer
     * refused. The save with a recipe file is re-signed for this build by
     * saves-signing.toml beside the exe, the one with none is skipped, and
     * the preview says so in plain words. */
    {
        static const char *const sign =
            "format = 1\nsigning = \"resign\"\n[[signed]]\nglob = \"*/progress.bin\"\n"
            "size = 64\ndata = [0, 40]\ndigest = 40\nkey = \"roamable\"\n";
        /* Python: hmac.new(bytes(16), bytes((i*13+1)&255 for i in range(40)), sha1) */
        static const unsigned char want[20] = {
            0x25, 0xbe, 0x16, 0x65, 0x20, 0x18, 0x5d, 0x50, 0x9e, 0x0f,
            0xe3, 0x09, 0x54, 0x91, 0x58, 0x59, 0xaf, 0xec, 0x07, 0xfd };
        struct saves_manifest m = { 0 };
        struct sz_writer w;
        unsigned char data[64], *zip, meta[64];
        char man[512], spath[512], *got = NULL;
        size_t zl, gl = 0, ml = 0;
        int mn;
        for (int i = 0; i < 64; i++)
            data[i] = (unsigned char)((i * 13 + 1) & 0xff);
        meta[ml++] = 0xFF; meta[ml++] = 0xFE;
        for (const char *c = "Name=Slot B"; *c; c++) {
            meta[ml++] = (unsigned char)*c;
            meta[ml++] = 0;
        }
        m.format = 1;
        snprintf(m.kind, sizeof m.kind, "saves");
        m.title_id = 0x4d530065;
        snprintf(m.title, sizeof m.title, "Test Title");
        snprintf(m.keys, sizeof m.keys, "0123abcd");
        m.files = 3;
        m.bytes = 64 + ml + ml;
        mn = saves_manifest_write(&m, man, sizeof man);
        sz_writer_init(&w);
        sz_add_file(&w, SZ_MANIFEST, man, (size_t)mn, 0);
        sz_add_file(&w, "hdd/UDATA/4d530065/0123456789AB/SaveMeta.xbx", meta, ml, 0);
        sz_add_file(&w, "hdd/UDATA/4d530065/0123456789AB/progress.bin", data, 64, 0);
        sz_add_file(&w, "hdd/UDATA/4d530065/FFFFFFFFFFFF/SaveMeta.xbx", meta, ml, 0);
        CHECK(sz_finish(&w, &zip, &zl) == 0);
        CHECK(fb_write_atomic(EXPORTS "/console.zip", zip, zl) == FB_OK);
        free(zip);
        snprintf(spath, sizeof spath, "%s/" SAVES_SIGN_FILE, recomp_exe_dir());
        write_file(spath, sign);

        start_with(ARMED, k_mods);
        open_menu();
        CHECK(enhance_menu_set_page("Saves"));
        CHECK(enhance_menu_select_row("Import saves"));
        tap(0x0D);
        CHECK(enhance_menu_select_row("console.zip"));
        tap(0x0D);
        CHECK(row_value("Import and quit") != NULL);
        CHECK(row_value("Console keys") && strstr(s_val, "1 re-signed, 1 skipped"));
        CHECK(row_value("0123456789AB") && strstr(s_val, "re-signed (keys differed)"));
        CHECK(row_value("FFFFFFFFFFFF") && strstr(s_val, "skipped: this game's non-roamable"));
        CHECK(row_value("Skipped") && strstr(s_val, "runs without the skipped saves"));
        CHECK(enhance_menu_select_row("Import and quit"));
        tap(0x0D);
        CHECK(status_has("Saves imported"));
        CHECK(fb_read_file(SV_SAVE "/progress.bin", 1 << 16, &got, &gl) == FB_OK && gl == 64
              && !memcmp(got, data, 40) && !memcmp(got + 40, want, 20)
              && !memcmp(got + 60, data + 60, 4));
        free(got);
        CHECK(!fb_exists(SV_U "/4d530065/FFFFFFFFFFFF"));
        files_quit();

        /* no saves-signing.toml beside the exe: every save is skipped, so
         * nothing is left to import and the zip is refused at the pick */
        remove(spath);
        start_with(ARMED, k_mods);
        open_menu();
        CHECK(enhance_menu_set_page("Saves"));
        CHECK(enhance_menu_select_row("Import saves"));
        tap(0x0D);
        CHECK(enhance_menu_select_row("console.zip"));
        tap(0x0D);
        CHECK(status_has("Not imported: None of these saves can be re-signed"));
        files_quit();
        remove(EXPORTS "/console.zip");
        remove(SV_SAVE "/SaveMeta.xbx");
        while ((backup[0] = 0, fb_list_host(EXPORTS "/save-backups", sv_backup_emit, backup,
                                            NULL) == 0 && backup[0]))
            remove(backup);
    }

    rmdir(EXPORTS "/save-backups");
    sv_tree_remove();
    rmdir(EXPORTS);
    s_tid = 0;
    s_save_root[0] = s_save_root[1] = NULL;
}

/* ---- Recordings (pad-recording-ui R6) ------------------------------------ */

/* padrec_stub.c: the session's menu side, with no pad thread. */
void padrec_stub_set(const PadrecStatus *st);
void padrec_stub_env(const char *key);
void padrec_stub_reset(void);
const char *padrec_stub_meta_name(void);

#define RECS "config/recordings"

static void recs_clear(void)
{
    struct enhance_padrec_file f[ENHANCE_PADREC_FILES];
    int n = enhance_padrec_list(f, ENHANCE_PADREC_FILES);
    char path[512];
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof path, RECS "/%s", f[i].name);
        remove(path);
    }
    rmdir(RECS);
}

static int pr_state(void)
{
    PadrecStatus st;
    padrec_status(&st);
    return st.state;
}

static char s_toast[160];

static void toast_seen(const char *line)
{
    snprintf(s_toast, sizeof s_toast, "%s", line);
}

static void test_padrec_page(void)
{
    struct enhance_padrec_file f[4];
    char first[128], row[160];
    PadrecStatus st;

    padrec_stub_reset();
    recs_clear();
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(row_value("State") && !strcmp(s_val, "Idle"));
    CHECK(row_value("No recordings yet") != NULL);
    CHECK(row_value("Record") && !strcmp(s_val, "as the menu closes"));
    CHECK(row_value("Start point") && !strcmp(s_val, "none"));
    CHECK(row_value("Start") && !strcmp(s_val, "menu_close"));
    CHECK(row_value("Clock") && !strcmp(s_val, "auto"));
    CHECK(row_value("Strip") && !strcmp(s_val, "auto"));
    CHECK(row_value("Play again") == NULL && row_value("Stop") == NULL);

    /* The start point, typed into the row, goes into the record. */
    CHECK(enhance_menu_select_row("Start point"));
    tap(0x0D);
    CHECK(xbox_InputTextActive());
    type_text("2-1 start");
    tap(0x0D);
    CHECK(!xbox_InputTextActive());
    CHECK(row_value("Start point") && !strcmp(s_val, "2-1 start"));
    CHECK(status_has("2-1 start"));

    /* Record, armed: the file is made now, the steps wait for the close. */
    CHECK(enhance_menu_select_row("Record"));
    tap(0x0D);
    CHECK(status_has("Records from when the menu closes"));
    CHECK(pr_state() == PADREC_ARMED_REC);
    CHECK(row_value("State") && strstr(s_val, "Records when the menu closes"));
    CHECK(row_value("Stop recording") != NULL);
    CHECK(enhance_padrec_list(f, 4) == 1);
    CHECK(!strncmp(f[0].name, "pad-", 4) && strstr(f[0].name, ".pad"));
    snprintf(first, sizeof first, "%s", f[0].name);
    /* The header gets the stem, as the strip and the "playing" row show it. */
    CHECK(!strncmp(padrec_stub_meta_name(), first, strlen(first) - 4)
          && padrec_stub_meta_name()[strlen(first) - 4] == 0);
    /* A opens the file's page; a play, rename, export or delete of the
     * file being written waits for its stop. */
    CHECK(row_value(first) != NULL);
    CHECK(enhance_menu_select_row(first));
    tap(0x0D);
    CHECK(row_value("Play") != NULL && row_value("Rename") != NULL);
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(status_has("Stop the record first"));
    CHECK(enhance_menu_select_row("Rename"));
    tap(0x0D);
    CHECK(status_has("Stop the record first"));
    CHECK(!xbox_InputTextActive());
    CHECK(enhance_menu_select_row("Export"));
    tap(0x0D);
    CHECK(status_has("Stop the record first"));
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    CHECK(status_has("Stop the record first"));
    CHECK(row_value("Yes, delete it") == NULL);
    CHECK(pr_state() == PADREC_ARMED_REC);
    tap(0x08);                                    /* B: back to the list */
    CHECK(row_value("Rename") == NULL && row_value(first) != NULL);

    /* The close starts it; the shortcuts were dropped while open. */
    tap(VK_F5);
    CHECK(pr_state() == PADREC_ARMED_REC);
    open_menu();
    CHECK(!enhance_menu_is_open());
    CHECK(pr_state() == PADREC_REC);

    /* F1 with the menu closed: the record ends (a toggle). */
    tap(VK_F1);
    CHECK(pr_state() == PADREC_STOPPED);

    /* Play on the file's page, armed; Stop ends it. */
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(row_value(first) && strcmp(s_val, "playing"));
    CHECK(enhance_menu_select_row(first));
    tap(0x0D);
    CHECK(row_value("Play") && !strcmp(s_val, "as the menu closes"));
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(status_has("Plays when the menu closes"));
    CHECK(pr_state() == PADREC_ARMED_PLAY);
    CHECK(row_value("Play") && !strcmp(s_val, "playing"));
    tap(0x08);
    CHECK(row_value(first) && !strcmp(s_val, "playing"));
    CHECK(row_value("Record") != NULL);
    CHECK(enhance_menu_select_row("Record"));
    tap(0x0D);
    CHECK(status_has("Stop the playback first"));
    CHECK(row_value("Stop") != NULL);
    CHECK(enhance_menu_select_row("Stop"));
    tap(0x0D);
    CHECK(pr_state() == PADREC_STOPPED);
    CHECK(row_value("Play again") != NULL);
    CHECK(enhance_menu_select_row("Play again"));
    tap(0x0D);
    CHECK(pr_state() == PADREC_ARMED_PLAY);
    open_menu();
    CHECK(pr_state() == PADREC_PLAY);

    /* The counts as the file has them, and a warning. */
    padrec_status(&st);
    st.count = 120;
    st.total = 300;
    st.step = 2;
    st.nsteps = 5;
    snprintf(st.warn, sizeof st.warn, "late anchor");
    padrec_stub_set(&st);
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(row_value("Count") && !strcmp(s_val, "g120 of g300"));
    CHECK(row_value("Step") && !strcmp(s_val, "2 of 5"));
    CHECK(row_value("Warning") && !strcmp(s_val, "late anchor"));
    open_menu();

    /* F2 with the menu closed plays the last file now, not armed. */
    padrec_stop();
    tap(VK_F2);
    CHECK(pr_state() == PADREC_PLAY);

    /* The shortcuts keep the page's guards: F1 over a playback and F2
     * over a record are refused with the page's text, never a silent
     * replace or a play of the partial file. */
    s_toast[0] = 0;
    nv2a_overlay_toast_hook_for_test(toast_seen, NULL);
    tap(VK_F1);
    nv2a_overlay_poll(1);
    CHECK(pr_state() == PADREC_PLAY);
    CHECK(strstr(s_toast, "Record: Stop the playback first") != NULL);
    padrec_stop();
    tap(VK_F1);
    CHECK(pr_state() == PADREC_REC);
    s_toast[0] = 0;
    tap(VK_F2);
    nv2a_overlay_poll(1);
    CHECK(pr_state() == PADREC_REC);
    CHECK(strstr(s_toast, "Play: Stop the record first") != NULL);
    nv2a_overlay_toast_hook_for_test(NULL, NULL);
    tap(VK_F1);
    CHECK(pr_state() != PADREC_REC);
    padrec_stop();

    /* An env key drives the pad: the page only reads. */
    padrec_stub_env("RECOMP_PAD_SCRIPT");
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(row_value("Driven by") && !strcmp(s_val, "RECOMP_PAD_SCRIPT"));
    CHECK(enhance_menu_select_row("Record"));
    tap(0x0D);
    CHECK(status_has("Read only"));
    CHECK(pr_state() == PADREC_STOPPED);
    /* The file's page still opens, for its header and an export. */
    snprintf(row, sizeof row, "%s", first);
    CHECK(enhance_menu_select_row(row));
    tap(0x0D);
    CHECK(row_value("Play") != NULL);
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(status_has("Read only"));
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    CHECK(status_has("Read only"));
    CHECK(row_value("Yes, delete it") == NULL);
    CHECK(pr_state() == PADREC_STOPPED);
    open_menu();
    padrec_stub_env(NULL);

    /* padrec.start = "now": the page starts at once. */
    start_with(ARMED "[padrec]\nstart = \"now\"\n", k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(row_value("Record") && !strcmp(s_val, "now"));
    CHECK(row_value("Start") && !strcmp(s_val, "now"));
    CHECK(enhance_menu_select_row(first));
    tap(0x0D);
    CHECK(row_value("Play") && !strcmp(s_val, "now"));
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(pr_state() == PADREC_PLAY);
    CHECK(status_has("Playing"));
    open_menu();

    padrec_stub_reset();
    recs_clear();
    remove("config/config.toml");
}

/* A recording's time in the list, -1 when it is not there. */
static int64_t recs_mtime(const char *name)
{
    struct enhance_padrec_file f[ENHANCE_PADREC_FILES];
    int n = enhance_padrec_list(f, ENHANCE_PADREC_FILES);
    for (int i = 0; i < n; i++)
        if (!strcmp(f[i].name, name))
            return f[i].mtime;
    return -1;
}

int padrec_stub_chain(int i, const char **path, int *trusted, unsigned *flags,
                      const char **rec);

/* Setups and chains (pad-recording-ui R6, tasks 3.2-3.3): the Setup pick
 * (shipped ones first, then the player's kind = "setup" files), Play as a
 * chain, "Play setup, then record", the actions' confirm and the requires
 * row. The session side is padrec_stub's; tests/pad_session plays them. */
static void test_padrec_setups(void)
{
    static const char hdr[] = "# xbr-export: pad 1\n# xbr-pad: title_id = \"4d530065\"\n"
                              "# xbr-pad: origin = \"session\"\n# xbr-pad: clock = \"poll\"\n";
    char dir[1024], shipped[1100], head[160], times[160];
    const char *path, *rec;
    int trusted;
    unsigned flags;
    PadrecStatus st;

    padrec_stub_reset();
    recs_clear();
    s_tid = 0x4d530065;
    snprintf(dir, sizeof dir, "%s/pad-setups", recomp_exe_dir());
    MKDIR(dir);
    snprintf(shipped, sizeof shipped, "%s/stage.pad", dir);
    {
        char t[512];
        snprintf(t, sizeof t, "%s# xbr-pad: kind = \"setup\"\n"
                              "# xbr-pad: requires = [\"mods.test_need.enable\"]\n"
                              "g0:!test.open\ng5:@end\n", hdr);
        write_file(shipped, t);
    }
    MKDIR("config");
    MKDIR(RECS);
    {
        char t[512];
        snprintf(t, sizeof t, "%s# xbr-pad: kind = \"setup\"\ng0:!mine.act\ng3:@end\n", hdr);
        write_file(RECS "/mine.pad", t);
        snprintf(t, sizeof t, "%sg1:a\ng2:!run.act\ng3:!mine.act\ng9:@end\n", hdr);
        write_file(RECS "/run.pad", t);
    }

    start_with(ARMED, k_mods);
    nv2a_overlay_set_game("BLiNX 2");
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(row_value("Setup") && !strcmp(s_val, "none"));
    CHECK(row_value("Play setup, then record") == NULL);

    /* Shipped first. */
    CHECK(enhance_menu_select_row("Setup"));
    tap(0x0D);
    CHECK(row_value("Setup") && !strcmp(s_val, "stage.pad"));
    CHECK(row_value("Play setup, then record") != NULL);

    /* Its requires is off: refused and named. The key is no installed
     * mod's switch, so the page offers no Turn on and never writes it,
     * since the file may be someone else's (review 1, F1). */
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(status_has("mods.test_need.enable"));
    CHECK(padrec_stub_chain(0, NULL, NULL, NULL, NULL) == 0);
    CHECK(pr_state() == PADREC_IDLE);
    CHECK(row_value("Turn on") == NULL);
    CHECK(row_value("Needs") && !strcmp(s_val, "mods.test_need.enable"));
    CHECK(!enhance_menu_select_row("Needs"));
    {
        char why[160];
        const char *f;
        CHECK(!enhance_padrec_require_turnable("mods.test_need.enable"));
        CHECK(!enhance_padrec_require_turnable("debug.unsafe"));
        CHECK(enhance_padrec_require_turnable("mods.testmod"));
        CHECK(enhance_padrec_require_on("debug.unsafe", why, sizeof why) == -1);
        CHECK(strstr(why, "not a mod's switch") != NULL);
        CHECK(enhance_padrec_require_on("mods.test_need.enable", why, sizeof why) == -1);
        f = read_file("config/config.toml");
        CHECK(!f || (!strstr(f, "unsafe") && !strstr(f, "test_need")));
        CHECK(enhance_cfg_bool("mods.test_need.enable", 0) == 0);
    }
    /* The rest plays it with that requires gone. */
    {
        char t[512];
        snprintf(t, sizeof t, "%s# xbr-pad: kind = \"setup\"\ng0:!test.open\ng5:@end\n", hdr);
        write_file(shipped, t);
    }

    /* A shipped setup's actions fire unasked; the record waits at its end. */
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(status_has("then records"));
    CHECK(padrec_stub_chain(0, &path, &trusted, &flags, &rec) == 1);
    CHECK(!strcmp(path, shipped) && trusted == 1 && (flags & PADREC_ARMED));
    CHECK(strstr(rec, "recordings") && strstr(rec, ".pad"));
    CHECK(fb_exists(rec));
    CHECK(pr_state() == PADREC_ARMED_PLAY);
    padrec_stop();

    /* The player's setup next, then none again. */
    CHECK(enhance_menu_select_row("Setup"));
    tap(0x0D);
    CHECK(row_value("Setup") && !strcmp(s_val, "mine.pad"));

    /* Play on run.pad: the setup, then it. Their actions are asked
     * first, the focus on No; B and No play nothing. */
    CHECK(enhance_menu_select_row("run.pad"));
    tap(0x0D);
    CHECK(row_value("Actions") && !strcmp(s_val, "run.act, mine.act"));
    CHECK(row_value("Setup") && !strcmp(s_val, "mine.pad"));
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(row_value("Yes, play it") != NULL && row_value("Rename") == NULL);
    CHECK(row_value("Actions") && !strcmp(s_val, "mine.act, run.act"));
    tap(0x0D);                                    /* No */
    CHECK(status_has("Not played"));
    CHECK(row_value("Rename") != NULL);
    CHECK(pr_state() == PADREC_STOPPED);
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    tap(0x08);
    CHECK(status_has("Not played") && row_value("Rename") != NULL);
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Yes, play it"));
    tap(0x0D);
    CHECK(status_has("Plays when the menu closes"));
    CHECK(padrec_stub_chain(0, &path, &trusted, &flags, &rec) == 2);
    CHECK(strstr(path, "mine.pad") && trusted == 1 && !rec[0]);
    CHECK(padrec_stub_chain(1, &path, &trusted, NULL, NULL) == 2);
    CHECK(strstr(path, "run.pad") && trusted == 1);
    padrec_status(&st);
    CHECK(st.segs == 2);
    padrec_stop();

    /* The player's setup's page: its kind in Info. */
    tap(0x08);
    CHECK(enhance_menu_select_row("mine.pad"));
    tap(0x0D);
    CHECK(row_value("Kind") && !strcmp(s_val, "setup"));
    tap(0x08);

    /* none again; Play is then the file alone, untrusted with no actions
     * asked: a file with none plays at once. */
    CHECK(enhance_menu_select_row("Setup"));
    tap(0x0D);
    CHECK(row_value("Setup") && !strcmp(s_val, "none"));
    CHECK(row_value("Play setup, then record") == NULL);
    open_menu();

    /* The strip names the chain's place (R4). */
    memset(&st, 0, sizeof st);
    st.state = PADREC_PLAY;
    st.seg = 2;
    st.segs = 2;
    st.nsteps = 3;
    snprintf(st.name, sizeof st.name, "run");
    enhance_padrec_strip_text(&st, head, sizeof head, times, sizeof times);
    CHECK(strstr(head, "2/2 run") != NULL);
    st.segs = 1;
    enhance_padrec_strip_text(&st, head, sizeof head, times, sizeof times);
    CHECK(strstr(head, "/") == NULL && strstr(head, "run"));

    padrec_stub_reset();
    recs_clear();
    remove(shipped);
    rmdir(dir);
}

/* A requires key that is a mod's switch goes through the mod layer: the
 * enable setting's "off"/"on" choice counts (enhance_cfg_bool alone would
 * refuse it as not a bool), Turn on writes its literal and switches it live
 * when the mod can, and a mod that only switches at the next start stays
 * unmet until then, since its actions would be refused at their step. */
static int rm_init(const struct xbox_mod_api *api)
{
    (void)api;
    return 0;
}
static const struct xbox_mod_setting k_rm_set[] = {
    { "enable", "rmod.enable", NULL, NULL, "Restart mod", NULL, NULL,
      XBOX_SET_ENUM, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, k_dm_offon },
};
static const struct xbox_mod_desc k_rm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc),
    "Restart mod", NULL, NULL, NULL, k_rm_set, 1, NULL, 0
};
static const struct xbox_mod k_rm = { "rmod", rm_init, NULL, &k_rm_desc };
static const struct xbox_mod *const k_rqmods[] = { &k_dm, &k_rm, NULL };

/* The Setup row on stage.pad: the choice outlives a restart of the menu. */
static void pick_stage_setup(void)
{
    CHECK(enhance_menu_select_row("Setup"));
    for (int k = 0; k < 4 && row_value("Setup") && strcmp(s_val, "stage.pad"); k++)
        tap(0x0D);
    CHECK(row_value("Setup") && !strcmp(s_val, "stage.pad"));
}

static void test_padrec_requires_mod(void)
{
    static const char hdr[] = "# xbr-export: pad 1\n# xbr-pad: title_id = \"4d530065\"\n"
                              "# xbr-pad: origin = \"session\"\n# xbr-pad: clock = \"poll\"\n"
                              "# xbr-pad: kind = \"setup\"\n";
    char dir[1024], shipped[1100], t[512];
    const char *f;

    padrec_stub_reset();
    recs_clear();
    s_tid = 0x4d530065;
    snprintf(dir, sizeof dir, "%s/pad-setups", recomp_exe_dir());
    MKDIR(dir);
    snprintf(shipped, sizeof shipped, "%s/stage.pad", dir);
    snprintf(t, sizeof t, "%s# xbr-pad: requires = [\"dmod.enabled\"]\ng0:!test.open\ng5:@end\n",
             hdr);
    write_file(shipped, t);
    MKDIR("config");
    MKDIR(RECS);

    /* Already on in the file as the choice text: met. */
    start_with(ARMED "[dmod]\nenabled = \"on\"\n", k_rqmods);
    nv2a_overlay_set_game("BLiNX 2");
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    pick_stage_setup();
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(status_has("then records"));
    CHECK(padrec_stub_chain(0, NULL, NULL, NULL, NULL) == 1);
    padrec_stop();
    open_menu();

    /* Off: Turn on switches it live and writes "on". */
    padrec_stub_reset();
    start_with(ARMED, k_rqmods);
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    pick_stage_setup();
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(row_value("Turn on") && !strcmp(s_val, "dmod.enabled"));
    CHECK(enhance_menu_select_row("Turn on"));
    tap(0x0D);
    CHECK(status_has("is on: Play again"));
    xbox_mod_frame();
    CHECK(xbox_mod_enabled(0) && xbox_mod_state(0) == XBOX_MOD_ON);
    f = read_file("config/config.toml");
    CHECK(f && strstr(f, "[dmod]\nenabled = \"on\"") != NULL);
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(status_has("then records"));
    CHECK(padrec_stub_chain(0, NULL, NULL, NULL, NULL) == 1);
    padrec_stop();
    open_menu();

    /* A mod with no live switch: on at the next start, unmet until then. */
    snprintf(t, sizeof t, "%s# xbr-pad: requires = [\"rmod.enable\"]\ng0:!test.open\ng5:@end\n",
             hdr);
    write_file(shipped, t);
    padrec_stub_reset();
    start_with(ARMED, k_rqmods);
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    pick_stage_setup();
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(row_value("Turn on") && !strcmp(s_val, "rmod.enable"));
    CHECK(enhance_menu_select_row("Turn on"));
    tap(0x0D);
    CHECK(status_has("at the next start"));
    CHECK(xbox_mod_state(1) == XBOX_MOD_RESTART);
    CHECK(enhance_menu_select_row("Play setup, then record"));
    tap(0x0D);
    CHECK(status_has("rmod.enable"));
    CHECK(padrec_stub_chain(0, NULL, NULL, NULL, NULL) == 0);
    open_menu();

    padrec_stub_reset();
    recs_clear();
    remove(shipped);
    rmdir(dir);
}

/* Import, Info, rename, export and delete (pad-recording-ui R5, R6): a
 * recording made on another host, CRLF and all, with the game's title. */
static void test_padrec_files(void)
{
    static const char run[] = "# xbr-export: pad 1\r\n# xbr-pad: title = \"BLiNX 2\"\r\n"
                              "# xbr-pad: title_id = \"4d530065\"\r\n"
                              "# xbr-pad: origin = \"session\"\r\n"
                              "# xbr-pad: name = \"run\"\r\n# xbr-pad: clock = \"flip\"\r\n"
                              "# xbr-pad: length = 61\r\n# xbr-pad: host_os = \"macos\"\r\n"
                              "f10:a:5\r\nf40:@open:menu.xpr\r\nf45:b:2\r\nf60:@end\r\n";
    char kept[sizeof run + 64];
    const char *f, *steps = strstr(run, "f10:a:5");
    char why[160];
    int64_t week = (int64_t)time(NULL) - 7 * 86400;
    PadrecStatus st;
    FILE *big;

    padrec_stub_reset();
    recs_clear();
    s_tid = 0x4d530065;
    MKDIR(EXPORTS);
    write_file(EXPORTS "/other.pad", "# xbr-export: pad 1\n# xbr-pad: title = \"BLiNX\"\n"
                                     "# xbr-pad: title_id = \"4d530018\"\nf10:a\n");
    write_file(EXPORTS "/run.pad", run);
    big = fopen(EXPORTS "/big.pad", "wb");
    CHECK(big != NULL);
    if (big) {
        fseek(big, (5L << 20) - 1, SEEK_SET);
        fputc('\n', big);
        fclose(big);
    }
    write_file(EXPORTS "/notes.toml", "a = 1\n");

    start_with(ARMED, k_mods);
    nv2a_overlay_set_game("BLiNX 2");             /* the start resets it */
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    /* Recordings only, from Exports. */
    CHECK(row_value("run.pad") != NULL && row_value("notes.toml") == NULL);
    CHECK(enhance_menu_select_row("other.pad"));
    tap(0x0D);
    CHECK(status_has("a recording of BLiNX (4d530018), not of BLiNX 2 (4d530065)"));
    CHECK(enhance_menu_select_row("big.pad"));
    tap(0x0D);
    CHECK(status_has("over 4 MB: not imported"));
    /* The preview: its Info, then Import. */
    CHECK(enhance_menu_select_row("run.pad"));
    tap(0x0D);
    CHECK(row_value("File") && !strcmp(s_val, "run.pad"));
    CHECK(row_value("Game") && !strcmp(s_val, "BLiNX 2 (4d530065)"));
    CHECK(row_value("Another game") == NULL);
    CHECK(row_value("Made on") && !strcmp(s_val, "macos"));
    CHECK(row_value("Length") && !strcmp(s_val, "61 flips"));
    CHECK(row_value("Anchors") && !strcmp(s_val, "1"));
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(status_has("Imported as run.pad"));
    CHECK(!strcmp(read_file(RECS "/run.pad"), run));    /* byte for byte */
    CHECK(row_value("run.pad") != NULL && row_value("Record") != NULL);
    /* Again: a new name, nothing replaced. */
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("run.pad"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(status_has("Imported as run-2.pad"));

    /* The file's page: its header as Info. */
    CHECK(enhance_menu_select_row("run.pad"));
    tap(0x0D);
    CHECK(row_value("Game") && strstr(s_val, "4d530065"));
    CHECK(row_value("Origin") && !strcmp(s_val, "recorded in the game"));
    CHECK(row_value("Steps") != NULL && row_value("Cannot be played") == NULL);
    CHECK(enhance_menu_row_help(row_index("Play"))[0] && !strstr(
              enhance_menu_row_help(row_index("Play")), "not of"));

    /* A week-old recording, played once: a rename keeps its date, and
     * Play again follows it to its new name. */
    {
#ifdef _WIN32
        struct _utimbuf u = { (time_t)week, (time_t)week };
        CHECK(_utime(RECS "/run.pad", &u) == 0);
#else
        struct utimbuf u = { (time_t)week, (time_t)week };
        CHECK(utime(RECS "/run.pad", &u) == 0);
#endif
    }
    CHECK(enhance_padrec_play_file("run.pad", 0, why, sizeof why) == 0);
    padrec_stop();

    /* Rename: a refused name keeps the field; the header's name follows. */
    CHECK(enhance_menu_select_row("Rename"));
    tap(0x0D);
    CHECK(xbox_InputTextActive());
    name_type("CON");
    CHECK(xbox_InputTextActive());
    CHECK(enhance_menu_status()[0] != 0);
    name_type("run-2");
    CHECK(xbox_InputTextActive());
    CHECK(status_has("run-2.pad is taken"));
    name_type("first run");
    CHECK(!xbox_InputTextActive());
    CHECK(status_has("Renamed to first run.pad"));
    CHECK(!fb_exists(RECS "/run.pad"));
    f = read_file(RECS "/first run.pad");
    CHECK(strstr(f, "# xbr-pad: name = \"first run\"") != NULL);
    CHECK(strstr(f, "\"run\"") == NULL);
    CHECK(strstr(f, steps) != NULL);                     /* the steps, CRLF kept */
    snprintf(kept, sizeof kept, "%s", f);
    CHECK(row_value("Rename") != NULL);                  /* still on its page */
    CHECK(recs_mtime("first run.pad") == week);          /* not today's */
    CHECK(enhance_padrec_again(0, why, sizeof why) == 0);
    padrec_status(&st);
    CHECK(!strcmp(st.name, "first run"));
    padrec_stop();

    /* Export: its own name, the bytes as they are. */
    CHECK(enhance_menu_select_row("Export"));
    tap(0x0D);
    CHECK(row_value("Export here as") && !strcmp(s_val, "first run.pad"));
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    tap(0x0D);
    CHECK(status_has("Exported to ") && status_has("first run.pad"));
    CHECK(!strcmp(read_file(EXPORTS "/first run.pad"), kept));
    tap(0x08);                                    /* Exports, then the roots */
    tap(0x08);
    CHECK(row_value("Rename") != NULL);

    /* Delete asks first, the focus on No: A at once keeps it. */
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    CHECK(row_value("Yes, delete it") != NULL && row_value("Rename") == NULL);
    tap(0x0D);
    CHECK(status_has("Not deleted"));
    CHECK(fb_exists(RECS "/first run.pad"));
    CHECK(row_value("Rename") != NULL);
    CHECK(enhance_menu_select_row("Delete"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Yes, delete it"));
    tap(0x0D);
    CHECK(status_has("Deleted first run.pad"));
    CHECK(!fb_exists(RECS "/first run.pad"));
    CHECK(row_value("Record") != NULL && row_value("first run.pad") == NULL);
    why[0] = 0;
    CHECK(enhance_padrec_again(0, why, sizeof why) < 0 && strstr(why, "nothing played"));

    /* Copied in by hand, past the import: another game's file and one
     * recorded from boot show, with Play dimmed and refused. */
    write_file(RECS "/other.pad", "# xbr-export: pad 1\n# xbr-pad: title = \"BLiNX\"\n"
                                  "# xbr-pad: title_id = \"4d530018\"\n"
                                  "# xbr-pad: origin = \"session\"\nf10:a\nf20:@end\n");
    write_file(RECS "/boot.pad", "f10:a\nf20:@end\n");
    padrec_stub_set(&(PadrecStatus){ .serial = 9, .state = PADREC_STOPPED });
    CHECK(enhance_menu_select_row("other.pad"));
    tap(0x0D);
    CHECK(row_value("Another game") != NULL);
    CHECK(strstr(enhance_menu_row_help(row_index("Play")),
                 "a recording of BLiNX (4d530018), not of BLiNX 2 (4d530065)") != NULL);
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(status_has("Play: a recording of BLiNX"));
    CHECK(pr_state() == PADREC_STOPPED);
    /* The shortcut and Play again reach padrec_play, which checks the
     * title too (tests/pad_session). */
    tap(0x08);
    CHECK(enhance_menu_select_row("boot.pad"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_row_help(row_index("Play")), "Recorded from boot") != NULL);
    CHECK(enhance_menu_select_row("Play"));
    tap(0x0D);
    CHECK(status_has("Play: Recorded from boot"));
    tap(0x08);
    remove(RECS "/other.pad");
    remove(RECS "/boot.pad");
    padrec_stub_set(&(PadrecStatus){ .serial = 10, .state = PADREC_STOPPED });

    /* An env key: no import, rename or delete; Info and Export stay. */
    padrec_stub_env("RECOMP_PAD_SCRIPT");
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(status_has("Read only"));
    CHECK(row_value("Export here as") == NULL);
    CHECK(enhance_menu_select_row("run-2.pad"));
    tap(0x0D);
    CHECK(row_value("Steps") != NULL);
    CHECK(enhance_menu_select_row("Rename"));
    tap(0x0D);
    CHECK(status_has("Read only") && !xbox_InputTextActive());
    CHECK(enhance_menu_select_row("Export"));
    tap(0x0D);
    CHECK(row_value("Export here as") != NULL);
    files_quit();
    padrec_stub_env(NULL);

    padrec_stub_reset();
    recs_clear();
    remove(EXPORTS "/other.pad");
    remove(EXPORTS "/run.pad");
    remove(EXPORTS "/big.pad");
    remove(EXPORTS "/notes.toml");
    remove(EXPORTS "/first run.pad");
    rmdir(EXPORTS);
    remove("config/config.toml");
    nv2a_overlay_set_game(NULL);
    s_tid = 0;
}

/* A bug report from a recording's page, then imported on another machine:
 * the recordings copied in first, then the saves through the Saves
 * preview (pad-recording-ui R6). */
static int rp_emit(void *ctx, const struct fb_entry *e)
{
    char *out = ctx;
    if (!e->is_dir && strstr(e->name, "-report-") && strstr(e->name, ".zip"))
        snprintf(out, 160, "%s", e->name);
    return 0;
}

/* A report zip by hand: the chain's files under pad/, no saves. */
static void rp_write(const char *path, const char *pad_name, const char *pad)
{
    struct report_manifest *m = calloc(1, sizeof *m);
    struct sz_writer w;
    unsigned char *zip;
    char man[2048];
    size_t zl;
    int mn;
    CHECK(m != NULL);
    if (!m)
        return;
    m->s.format = 1;
    snprintf(m->s.kind, sizeof m->s.kind, "report");
    m->s.title_id = 0x4d530065;
    snprintf(m->s.title, sizeof m->s.title, "Test Title");
    snprintf(m->s.keys, sizeof m->s.keys, "zero");
    snprintf(m->game, sizeof m->game, "test-title");
    snprintf(m->host_os, sizeof m->host_os, "linux");
    m->nchain = 1;
    snprintf(m->chain[0], sizeof m->chain[0], "%s", pad_name);
    mn = report_manifest_write(m, man, sizeof man);
    CHECK(mn > 0);
    sz_writer_init(&w);
    sz_add_file(&w, SZ_REPORT, man, (size_t)mn, 0);
    sz_add_dir(&w, "pad/", 0);
    sz_add_file(&w, pad_name, pad, strlen(pad), 0);
    CHECK(sz_finish(&w, &zip, &zl) == 0);
    CHECK(fb_write_atomic(path, zip, zl) == FB_OK);
    free(zip);
    free(m);
}

static void test_padrec_report(void)
{
    static const char run[] = "# xbr-export: pad 1\n# xbr-pad: title = \"BLiNX 2\"\n"
                              "# xbr-pad: title_id = \"4d530065\"\n"
                              "# xbr-pad: origin = \"session\"\n"
                              "# xbr-pad: name = \"run\"\nf10:a:5\nf60:@end\n";
    char zipname[160] = "", path[256], backup[160] = "", err[SZ_ERR_MAX];
    struct report_manifest *m = calloc(1, sizeof *m);
    struct sz_archive a = { 0 };
    char *zip = NULL;
    size_t zl = 0;
    int trees = 0;

    CHECK(m != NULL);
    if (!m)
        return;
    padrec_stub_reset();
    recs_clear();
    s_tid = 0x4d530065;
    s_save_root[0] = SV_U;
    s_save_root[1] = SV_T;
    MKDIR(EXPORTS);
    sv_tree("first");
    MKDIR(RECS);
    write_file(RECS "/run.pad", run);

    /* The note, then the export: the recording and the saves in one zip. */
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(enhance_menu_select_row("run.pad"));
    tap(0x0D);
    CHECK(row_value("Report note") && !strcmp(s_val, "none"));
    CHECK(enhance_menu_select_row("Report note"));
    tap(0x0D);
    name_type("falls through the floor");
    CHECK(status_has("The report says"));
    CHECK(row_value("Report note") && !strcmp(s_val, "falls through the floor"));
    CHECK(enhance_menu_select_row("Export bug report"));
    tap(0x0D);
    CHECK(row_value("Export here as") && !strncmp(s_val, "test-title-report-", 18)
          && strstr(s_val, ".zip"));
    CHECK(enhance_menu_select_row("Export here as"));
    tap(0x0D);
    tap(0x0D);
    CHECK(status_has("Exported to "));
    files_quit();
    CHECK(fb_list_host(EXPORTS, rp_emit, zipname, NULL) == 0 && zipname[0]);
    snprintf(path, sizeof path, EXPORTS "/%s", zipname);
    CHECK(fb_read_file(path, SZ_MAX_ZIP, &zip, &zl) == FB_OK);
    CHECK(sz_read(zip, zl, &a, err, sizeof err) == 0);
    CHECK(report_zip_check(&a, 0x4d530065, m, &trees, err, sizeof err) == 0);
    CHECK(m->nchain == 1 && !strcmp(m->chain[0], "pad/1-run.pad"));
    CHECK(!strcmp(m->note, "falls through the floor"));
    CHECK(m->host_os[0] && !strcmp(m->game, "test-title"));
    CHECK(trees & SAVES_TREE_UDATA);
    {
        const struct sz_entry *e = sz_find(&a, "pad/1-run.pad");
        CHECK(e && e->size == strlen(run) && !memcmp(e->data, run, e->size));
    }
    sz_archive_free(&a);
    free(zip);

    /* Another machine: no recording, other saves. */
    recs_clear();
    write_file(SV_SAVE "/progress.bin", "second");
    rp_write(EXPORTS "/bad.zip", "pad/1-other.pad",
             "# xbr-export: pad 1\n# xbr-pad: title = \"BLiNX\"\n"
             "# xbr-pad: title_id = \"4d530018\"\nf10:a\n");
    rp_write(EXPORTS "/nosaves.zip", "pad/1-solo.pad", run);
    start_with(ARMED, k_mods);
    nv2a_overlay_set_game("BLiNX 2");
    open_menu();
    CHECK(enhance_menu_set_page("Recordings"));
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(row_value(zipname) != NULL && row_value("bad.zip") != NULL);
    /* A chain file for another game: the whole report refused. */
    CHECK(enhance_menu_select_row("bad.zip"));
    tap(0x0D);
    CHECK(status_has("Not imported: other.pad: a recording of BLiNX"));
    CHECK(!fb_exists(RECS "/other.pad"));
    /* No saves: the recording only. */
    CHECK(enhance_menu_select_row("nosaves.zip"));
    tap(0x0D);
    CHECK(row_value("Recording") && !strcmp(s_val, "solo.pad"));
    CHECK(row_value("Saves") && strstr(s_val, "none"));
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(status_has("Imported 1 recording; the report has no saves"));
    CHECK(!strcmp(read_file(RECS "/solo.pad"), run));
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "second"));
    /* The full one: its preview, Cancel changes nothing. */
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(enhance_menu_select_row(zipname));
    tap(0x0D);
    CHECK(row_value("Note") && !strcmp(s_val, "falls through the floor"));
    CHECK(row_value("Recording") && !strcmp(s_val, "run.pad"));
    CHECK(row_value("Saves") && strstr(s_val, "1 save,"));
    if (s_ref_out)
        shot("1080p-compact-report-import", 1920, 1080);
    CHECK(enhance_menu_select_row("Cancel"));
    tap(0x0D);
    CHECK(!fb_exists(RECS "/run.pad"));
    /* Import: the recording in, then the Saves page's own preview. */
    CHECK(enhance_menu_select_row(zipname));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Import"));
    tap(0x0D);
    CHECK(status_has("Imported 1 recording; now the saves"));
    CHECK(!strcmp(read_file(RECS "/run.pad"), run));
    CHECK(row_value("Import and quit") != NULL && row_value("Slot A") != NULL);
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "second"));
    CHECK(enhance_menu_select_row("Import and quit"));
    tap(0x0D);
    CHECK(status_has("Saves imported"));
    CHECK(!strcmp(read_file(SV_SAVE "/progress.bin"), "first"));
    files_quit();

    while ((backup[0] = 0, fb_list_host(EXPORTS "/save-backups", sv_backup_emit, backup,
                                        NULL) == 0 && backup[0]))
        remove(backup);
    rmdir(EXPORTS "/save-backups");
    remove(path);
    remove(EXPORTS "/bad.zip");
    remove(EXPORTS "/nosaves.zip");
    remove(SV_SAVE "/progress.bin");
    sv_tree_remove();
    rmdir(EXPORTS);
    padrec_stub_reset();
    recs_clear();
    remove("config/config.toml");
    nv2a_overlay_set_game(NULL);
    s_save_root[0] = s_save_root[1] = NULL;
    s_tid = 0;
    free(m);
}

/* ---- the launch page (enhance_prelaunch.h) -------------------------------- */

/* A row with this label among the page's rows. */
static int has_row(const char *label)
{
    return row_value(label) != NULL;
}

static void test_prelaunch(void)
{
    const char *out, *f, *v;
    char was[64];
    int start;

    /* Stock (a desktop): no key, no hook, no line; no Start section. */
    out = start_with(ARMED, NULL);
    CHECK(!strstr(out, "prelaunch"));
    CHECK(!enhance_prelaunch_wanted());
    start = page_of("Start");
    CHECK(start >= 0);
    open_menu();
    CHECK(!enhance_menu_page_shown(start));
    CHECK(enhance_menu_page_shown(page_of("Stats")));
    CHECK(!enhance_menu_set_page("Start") || enhance_menu_page() != start);
    /* Files keeps the switch, off on a desktop. */
    CHECK(enhance_menu_set_page("Files"));
    CHECK(row_value("Launch page") && !strcmp(row_value("Launch page"), "false"));
    esc_leave();

    /* Android's default (the code default the toolkit sets there): on,
     * logged, the hook set. */
    CHECK(enhance_cfg_set_code_default("prelaunch.show", "true"));
    out = start_with(ARMED, NULL);
    CHECK(strstr(out, "[ENHANCE] prelaunch.show=on: the launch page opens before the game\n"));
    CHECK(enhance_prelaunch_wanted());
    /* Without the menu it says why and stays out of the way. */
    out = start_with(NULL, NULL);
    CHECK(strstr(out, "prelaunch.show=on but the menu is off (menu.enabled)"));
    CHECK(!enhance_prelaunch_wanted());
    CHECK(!enhance_menu_prelaunch_begin(f_clock()));

    /* The menu's lock held (an overlay rebake at boot): begin says so
     * (-1) for the caller to retry, and opens once it is free. */
    start_with(ARMED, NULL);
    CHECK(nv2a_overlay_menu_trylock());
    CHECK(enhance_menu_prelaunch_begin(f_clock()) == -1);
    CHECK(!enhance_menu_is_open());
    nv2a_overlay_menu_unlock();

    /* The page: Start section, Start game focused, its switch already off
     * and unsaved; no Stats, Debug or Recordings before the game. The CPU
     * backend (this test's default) draws no scale, aspect, aniso or AO:
     * named in one row, not offered. */
    start_with(ARMED, NULL);
    CHECK(enhance_menu_prelaunch_begin(f_clock()));
    CHECK(enhance_menu_is_open() && enhance_menu_prelaunch_running());
    CHECK(enhance_menu_page() == start && enhance_menu_page_shown(start));
    CHECK(enhance_menu_size() == 1);                /* expanded */
    CHECK(!strcmp(selected_label(), "Start game"));
    CHECK(!enhance_menu_page_shown(page_of("Stats")));
    CHECK(!enhance_menu_page_shown(page_of("Debug")));
    CHECK(!enhance_menu_page_shown(page_of("Recordings")));
    CHECK(enhance_menu_page_shown(page_of("Mods")));
    v = row_value("Show this screen at launch");
    CHECK(v && !strcmp(v, "false"));
    CHECK(enhance_menu_unsaved() == 1);
    CHECK(!has_row("Render scale") && !has_row("Aspect ratio") && !has_row("Ambient occlusion"));
    v = row_value("Not on this renderer yet");
    CHECK(v && strstr(v, "Render scale") && strstr(v, "Aspect ratio"));
    CHECK(has_row("Scaling filter") && has_row("Stats strip") && has_row("Master volume"));
    CHECK(has_row("Fullscreen"));                   /* a desktop window */
    CHECK(!has_row("Game"));                        /* no game rows: the group goes */
    shot("prelaunch-cpu", 1920, 1080);

    /* A setting, then Start game: one Save writes both, the menu closes
     * once A is let go, and the page's mode ends saved. */
    CHECK(enhance_menu_select_row("Master volume"));
    tap(0x25);                                      /* Left: 95 */
    CHECK(enhance_menu_select_row("Start game"));
    press_a();
    poll0();
    CHECK(!enhance_menu_is_open());
    CHECK(!enhance_menu_prelaunch_running());
    CHECK(enhance_menu_prelaunch_end() == 1);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "[prelaunch]") && strstr(f, "show = false"));
    CHECK(strstr(f, "seen = true"));                /* the first-launch marker */
    CHECK(strstr(f, "volume = 95"));
    CHECK(enhance_menu_page() != start);
    CHECK(enhance_menu_size() == 0);                /* the player's size again */

    /* The next launch: the key says false, so no page and no line. */
    {
        char keep[sizeof s_file];
        snprintf(keep, sizeof keep, "%s", f);
        out = start_with(keep, NULL);
    }
    CHECK(!strstr(out, "prelaunch"));
    CHECK(!enhance_prelaunch_wanted());
    /* Files > Launch page back on: the default again, so Save removes it. */
    open_menu();
    CHECK(enhance_menu_set_page("Files"));
    CHECK(enhance_menu_select_row("Launch page"));
    tap(0x27);
    CHECK(!strcmp(row_value("Launch page"), "true"));
    tap(VK_F5);
    f = read_file("config/config.toml");
    CHECK(!strstr(f, "show =") && strstr(f, "seen = true"));
    esc_leave();

    /* Turned back on, it shows at every launch: the marker says this is no
     * first launch, so the switch opens on and Start game keeps it. */
    {
        char keep[sizeof s_file];
        snprintf(keep, sizeof keep, "%s", f);
        for (int launch = 0; launch < 2; launch++) {
            out = start_with(keep, NULL);
            CHECK(enhance_prelaunch_wanted());
            CHECK(enhance_menu_prelaunch_begin(f_clock()) == 1);
            v = row_value("Show this screen at launch");
            CHECK(v && !strcmp(v, "true"));
            CHECK(enhance_menu_unsaved() == 0);
            CHECK(enhance_menu_prelaunch_finish(1) == 0);
            poll0();
            enhance_menu_prelaunch_end();
            f = read_file("config/config.toml");
            CHECK(!strstr(f, "show =") && strstr(f, "seen = true"));
        }
    }
    /* A player's own file that turns it on (a desktop opt-in) is no first
     * launch either: the switch opens on. */
    CHECK(enhance_cfg_set_code_default("prelaunch.show", NULL));
    start_with(ARMED "[prelaunch]\nshow = true\n", NULL);
    CHECK(enhance_prelaunch_wanted());
    CHECK(enhance_menu_prelaunch_begin(f_clock()) == 1);
    v = row_value("Show this screen at launch");
    CHECK(v && !strcmp(v, "true"));
    CHECK(enhance_menu_prelaunch_finish(0) == 0);
    poll0();
    enhance_menu_prelaunch_end();
    CHECK(enhance_cfg_set_code_default("prelaunch.show", "true"));

    /* A config that cannot be written: Start game still starts the game
     * (the page closes), the save's failure in the log and a toast. */
    start_with(ARMED, NULL);
    CHECK(enhance_menu_prelaunch_begin(f_clock()) == 1);
    remove("config/config.toml");
    MKDIR("config/config.toml");
    CHECK(enhance_menu_prelaunch_finish(1) == -1);
    poll0();
    CHECK(!enhance_menu_prelaunch_running());
    /* The folder writable again before the page's end, as when the save
     * failed elsewhere (a shader profile): nothing was kept, so no marker
     * either, and the next launch is still the first one. */
    rmdir("config/config.toml");
    enhance_menu_prelaunch_end();
    f = read_file("config/config.toml");
    CHECK(!strstr(f, "seen"));
    /* RECOMP_PRELAUNCH on a phone's first launch: the env drives the
     * switch (read only, not turned off, not saved), so Start game writes
     * no marker either; the first launch without it is still to come. */
    set_env("RECOMP_PRELAUNCH", "1");
    start_with(ARMED, NULL);
    CHECK(enhance_menu_prelaunch_begin(f_clock()) == 1);
    v = row_value("Show this screen at launch");
    CHECK(v && !strcmp(v, "true"));
    CHECK(enhance_menu_prelaunch_finish(1) == 0);
    poll0();
    enhance_menu_prelaunch_end();
    f = read_file("config/config.toml");
    CHECK(!strstr(f, "seen"));
    set_env("RECOMP_PRELAUNCH", NULL);
    /* RECOMP_CONFIG=none: nothing could be kept, so no page, one line. */
    set_env("RECOMP_CONFIG", "none");
    set_env("RECOMP_MENU", "1");    /* no file armed the menu: the env does */
    out = start_with(ARMED, NULL);
    CHECK(strstr(out, "prelaunch.show=on but RECOMP_CONFIG=none saves nothing"));
    CHECK(!enhance_prelaunch_wanted());
    set_env("RECOMP_CONFIG", NULL);
    set_env("RECOMP_MENU", NULL);

    /* Cancel saves nothing: the page shows again next launch. */
    start_with(ARMED, NULL);
    CHECK(enhance_menu_prelaunch_begin(f_clock()));
    CHECK(enhance_menu_prelaunch_set("audio.volume", "50"));
    CHECK(!enhance_menu_prelaunch_set("render.scale", "2"));   /* not on the CPU path */
    CHECK(!enhance_menu_prelaunch_set("no.such", "1"));
    CHECK(enhance_menu_prelaunch_finish(0) == 0);
    poll0();
    CHECK(!enhance_menu_prelaunch_running());
    CHECK(enhance_menu_prelaunch_end() == 0);
    f = read_file("config/config.toml");
    CHECK(!strstr(f, "prelaunch") && !strstr(f, "volume"));

    /* GLES by its caps (7.1: scale, Hor+, aniso; no AO): scale and aspect
     * offered, AO named, and the Render section marks AO read only with
     * the reason. */
    set_env("RECOMP_PB_BACKEND", "gles");
    start_with(ARMED, NULL);
    CHECK(enhance_menu_prelaunch_begin(f_clock()));
    CHECK(has_row("Render scale") && has_row("Aspect ratio")
          && has_row("Anisotropic filtering"));
    v = row_value("Not on this renderer yet");
    CHECK(v && strstr(v, "Ambient occlusion") && !strstr(v, "Render scale"));
    shot("prelaunch-gles", 1920, 1080);
    CHECK(enhance_menu_set_page("Render"));
    CHECK(enhance_menu_select_row("Ambient occlusion"));
    CHECK(enhance_menu_row_help(enhance_menu_selected())
          && strstr(enhance_menu_row_help(enhance_menu_selected()), "OpenGL ES"));
    snprintf(was, sizeof was, "%s", row_value("Ambient occlusion"));
    tap(0x27);
    CHECK(!strcmp(row_value("Ambient occlusion"), was));  /* refused */
    CHECK(enhance_menu_prelaunch_finish(1) == 0);
    poll0();
    enhance_menu_prelaunch_end();

    /* Metal draws them all: offered, no "not on this renderer" row. */
    set_env("RECOMP_PB_BACKEND", "metal");
    if (pb_backend_is("metal")) {
        remove("config/config.toml");
        start_with(ARMED, NULL);
        CHECK(enhance_menu_prelaunch_begin(f_clock()));
        CHECK(has_row("Render scale") && has_row("Aspect ratio") && has_row("Ambient occlusion"));
        CHECK(!has_row("Not on this renderer yet"));
        shot("prelaunch-metal", 1920, 1080);
        CHECK(enhance_menu_prelaunch_set("render.scale", "2"));
        CHECK(enhance_menu_prelaunch_finish(1) == 0);
        poll0();
        CHECK(enhance_menu_prelaunch_end() == 1);
        f = read_file("config/config.toml");
        CHECK(strstr(f, "scale = 2"));
    }
    set_env("RECOMP_PB_BACKEND", NULL);

    /* RECOMP_PRELAUNCH over the default: forced off, no page. */
    set_env("RECOMP_PRELAUNCH", "0");
    start_with(ARMED, NULL);
    CHECK(!enhance_prelaunch_wanted());
    set_env("RECOMP_PRELAUNCH", NULL);

    CHECK(enhance_cfg_set_code_default("prelaunch.show", NULL));
    remove("config/config.toml");
    start_with(ARMED, NULL);
}

/* input-wheel D7: the wheels group, a device's page, capture by turning
 * and pressing, the live apply, X, B and Save. */
static void joy_frames(int16_t ax0, int16_t ax2, uint64_t ms)
{
    f_jraw.axis[0] = ax0;
    f_jraw.axis[2] = ax2;
    for (uint64_t t = 0; t < ms; t += 16) {
        advance(16);
        poll0();
    }
}

static int joy_pending_has(const char *key, const char *val)
{
    const char *keys[64], *vals[64];
    int n = enhance_menu_pending(keys, vals, 64);
    for (int i = 0; i < n; i++)
        if (!strcmp(keys[i], key))
            return val ? vals[i] && !strcmp(vals[i], val) : !vals[i];
    return 0;
}

static void test_joy_page(void)
{
    const char *f;
    start_with(ARMED, k_mods);
    open_menu();
    CHECK(enhance_menu_set_page("Controls"));
    CHECK(row_value("Test wheel") == NULL);     /* none listed: no group */

    memset(&f_jraw, 0, sizeof f_jraw);
    f_jraw.naxes = 6;
    f_jraw.nbuttons = 16;
    f_jraw.nhats = 1;
    f_jraw.axis[2] = 32767;                     /* a pedal resting at + */
    snprintf(f_jraw.key, sizeof f_jraw.key, "046d_c24f");
    f_njoy = 1;
    CHECK(row_value("Test wheel") && !strcmp(row_value("Test wheel"), "not bound"));
    CHECK(enhance_menu_select_row("Test wheel"));
    tap(0x0D);
    CHECK(row_value("Player") && !strcmp(row_value("Player"), "1"));
    CHECK(row_value("Left stick X") && !strcmp(row_value("Left stick X"), "-"));
    CHECK(xbox_JoyListening());
    CHECK(row_value("Id") && !strcmp(row_value("Id"), "046d_c24f"));

    /* Turned right and held: axis 0, full. */
    CHECK(enhance_menu_select_row("Left stick X"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    joy_frames(0, 32767, 352);                  /* the detector's settle */
    joy_frames(30000, 32767, 480);
    CHECK(!enhance_menu_capturing());
    CHECK(row_value("Left stick X") && !strcmp(row_value("Left stick X"), "Axis 0"));
    CHECK(row_value("Mode") && !strcmp(row_value("Mode"), "Full"));
    CHECK(row_value("Now") && !strcmp(row_value("Now"), "in 92% -> out 92%"));
    joy_frames(0, 32767, 32);

    /* The pedal pressed: axis 2, pedal, invert (its rest is the + end). */
    CHECK(enhance_menu_select_row("Right trigger"));
    tap(0x0D);
    joy_frames(0, 32767, 352);
    joy_frames(0, -32768, 480);
    CHECK(!enhance_menu_capturing());
    CHECK(row_value("Right trigger") && !strcmp(row_value("Right trigger"), "Axis 2"));
    joy_frames(0, 32767, 32);

    /* Esc cancels a capture and binds nothing. */
    CHECK(enhance_menu_select_row("A"));
    tap(0x0D);
    CHECK(enhance_menu_capturing());
    tap(0x1B);
    CHECK(!enhance_menu_capturing());
    CHECK(strstr(enhance_menu_status(), "cancelled") != NULL);
    CHECK(!strcmp(row_value("A"), "-"));

    /* Unsaved, and the keys Save writes. */
    CHECK(enhance_menu_unsaved() >= 1);
    CHECK(joy_pending_has("input.joy.046d_c24f.axis0", "\"left_x\""));
    CHECK(joy_pending_has("input.joy.046d_c24f.axis2", "\"right_trigger\""));
    CHECK(joy_pending_has("input.joy.046d_c24f.axis2_mode", "\"pedal\""));
    CHECK(joy_pending_has("input.joy.046d_c24f.axis2_invert", "true"));
    CHECK(joy_pending_has("input.joy.046d_c24f.name", "\"Test wheel\""));

    /* X (Delete) clears a target row. */
    CHECK(enhance_menu_select_row("Right trigger"));
    tap(0x2E);
    CHECK(!strcmp(row_value("Right trigger"), "-"));
    CHECK(!joy_pending_has("input.joy.046d_c24f.axis2", "\"right_trigger\""));

    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);
    f = read_file("config/config.toml");
    CHECK(strstr(f, "axis0 = \"left_x\"") != NULL);
    CHECK(strstr(f, "right_trigger") == NULL);

    /* B goes back to the page, which listens no more. */
    tap(0x1B);
    CHECK(row_value("Test wheel") && !strcmp(row_value("Test wheel"), "player 1, 1 bound"));
    CHECK(!xbox_JoyListening());

    /* Unplugged but bound: its row (past the listed ones) still opens its
     * own page, not the listed device at the same index. */
    f_njoy = 0;
    CHECK(row_value("046d_c24f") && !strcmp(row_value("046d_c24f"), "unplugged"));
    CHECK(enhance_menu_select_row("046d_c24f"));
    tap(0x0D);
    CHECK(row_value("Id") && !strcmp(row_value("Id"), "046d_c24f (unplugged)"));
    CHECK(row_value("Left stick X") && !strcmp(row_value("Left stick X"), "Axis 0"));
    tap(0x1B);
    memset(&f_jraw, 0, sizeof f_jraw);
    open_menu();
}

/* The Wheel page (wheel-page-ffb D4): shown while a wheel is listed, the
 * lock and the centre written as the Controls page's keys are, the force
 * rows once a force device is on the wheel's player, and the menu's
 * mute. */
static void test_wheel_page(void)
{
    struct xbox_joy_bind b;
    struct xbox_ffb_rec *rec;
    int h;

    start_with(ARMED, k_mods);
    f_njoy = 0;
    open_menu();
    CHECK(!enhance_menu_set_page("Wheel"));      /* no wheel: no page */
    CHECK(xbox_FfbMutes() & XBOX_FFB_MUTE_MENU);
    open_menu();                                 /* F10 closes */
    CHECK(!(xbox_FfbMutes() & XBOX_FFB_MUTE_MENU));

    memset(&f_jraw, 0, sizeof f_jraw);
    f_jraw.naxes = 6;
    f_jraw.nbuttons = 16;
    f_jraw.nhats = 1;
    f_jraw.axis[0] = 1200;
    snprintf(f_jraw.key, sizeof f_jraw.key, "046d_c24f");
    f_njoy = 1;
    xbox_JoyBindDefaults(&b, XBOX_JOY_MODE_FULL);
    b.target = XBOX_JOY_T_LEFT_X;
    enhance_joy_set_bind("046d_c24f", 0, &b);
    open_menu();
    CHECK(enhance_menu_set_page("Wheel"));
    CHECK(row_value("Device") && !strcmp(row_value("Device"), "Test wheel"));
    CHECK(row_value("Wheel rotation") && !strncmp(row_value("Wheel rotation"), "900 deg", 7));
    CHECK(row_value("Steering lock") && !strcmp(row_value("Steering lock"), "900 deg"));
    CHECK(row_value("Forces") != NULL);          /* no force device yet */
    CHECK(xbox_JoyListening());

    CHECK(enhance_menu_select_row("Steering lock"));
    tap(0x25);
    CHECK(!strcmp(row_value("Steering lock"), "890 deg"));
    {
        const char *keys[64], *vals[64];
        int n = enhance_menu_pending(keys, vals, 64), got = 0;
        for (int i = 0; i < n; i++)
            got |= !strcmp(keys[i], "input.joy.046d_c24f.axis0_range") && vals[i];
        CHECK(got);                              /* the lock is the range, written */
    }

    CHECK(enhance_menu_select_row("Set centre"));
    tap(0x0D);
    CHECK(!strcmp(row_value("Set centre"), "1200"));
    CHECK(joy_pending_has("input.joy.046d_c24f.axis0_centre", "1200"));

    CHECK(enhance_menu_select_row("Wheel rotation"));
    tap(0x25);
    CHECK(!strncmp(row_value("Wheel rotation"), "810 deg", 7));
    CHECK(joy_pending_has("input.joy.046d_c24f.wheel_degrees", "810"));

    /* A force device on player 1: its rows. */
    rec = xbox_FfbRecOpen(NULL, 0xFFu);
    h = xbox_FfbOpen(&xbox_ffb_rec_ops, rec, 0, "046d_c24f", NULL, NULL);
    CHECK(h >= 0);
    tap(0x25);
    tap(0x27);                                   /* a rebuild: back to 810 */
    CHECK(row_value("Strength") && !strcmp(row_value("Strength"), "75%"));
    CHECK(enhance_menu_select_row("Strength"));
    tap(0x25);
    CHECK(!strcmp(row_value("Strength"), "70%"));
    CHECK(joy_pending_has("input.joy.046d_c24f.ffb_strength", "70"));
    CHECK(enhance_menu_select_row("Test left"));
    tap(0x0D);
    CHECK(strstr(enhance_menu_status(), "Testing") != NULL);
    /* No scope row until the scope draws (tasks 9.4, 9.6). */
    CHECK(row_value("Force scope") == NULL && !enhance_menu_select_row("Force scope"));
    /* Forces off: the switch alone, so it can be turned back on once the
     * scan has detached the device (here the device stays). */
    CHECK(enhance_menu_select_row("Force feedback"));    /* the row, not its header */
    tap(0x0D);
    CHECK(enhance_menu_select_row("Force feedback"));
    enhance_menu_row(enhance_menu_selected(), NULL, 0, s_val, sizeof s_val, NULL);
    CHECK(!strcmp(s_val, "Off"));
    CHECK(row_value("Strength") == NULL && row_value("Test left") == NULL);
    CHECK(joy_pending_has("input.joy.046d_c24f.ffb", "false"));
    tap(0x0D);
    CHECK(enhance_menu_select_row("Force feedback"));
    enhance_menu_row(enhance_menu_selected(), NULL, 0, s_val, sizeof s_val, NULL);
    CHECK(!strcmp(s_val, "On") && row_value("Strength") != NULL);
    CHECK(enhance_menu_unsaved() >= 1);

    tap(VK_F5);
    CHECK(enhance_menu_unsaved() == 0);
    {
        const char *f = read_file("config/config.toml");
        CHECK(f && strstr(f, "ffb_strength = 70") && strstr(f, "axis0_centre = 1200")
              && !strstr(f, "ffb_scope"));
    }
    xbox_FfbClose(h, 1);
    open_menu();
    f_njoy = 0;
    memset(&f_jraw, 0, sizeof f_jraw);
}

int main(int argc, char **argv)
{
    s_pin = argc > 1 && !strcmp(argv[1], "--pin");
    s_ref_out = getenv("MENU_REF_OUT");
    MKDIR("config");
    set_env("RECOMP_CONFIG", NULL);
    set_env("RECOMP_MENU", NULL);
    set_env("RECOMP_TRACE", NULL);
    set_env("RECOMP_PB_BACKEND", NULL);
    shaders_supported();
    shader_files();
    test_start();
    test_navigate();
    test_mods();
    test_mods_desc_toggle();
    test_mods_third_party();
    test_files_import_third_party();
    test_mods_toggle_help();
    test_mods_hidden();
    test_mods_net_off();
    test_capture_and_save();
    test_code_default();
    test_code_default_under_defaults();
    test_capture_duplicate();
    test_capture_owned();
    test_detail_rows();
    test_detail_wrap();
    test_detail_reset();
    test_detail_save();
    test_detail_conflicts();
    test_ctl_capture();
    test_ctl_swap();
    test_controls_groups();
    test_mouse();
    test_sticks();
    test_save_then_reload();
    test_link_row();
    test_snapshot();
    test_shaders();
    test_param_kinds();
    test_profiles();
    test_profiles_forced();
    test_profiles_delete_layers();
    test_profiles_early();
    test_profiles_long_error();
    test_header_fit();
    test_pages();
    test_touch();
    test_touch_editor();
    /* After the pinned pages: it moves the host options gen they show. */
    test_code_default_bool();
    test_save_deep();   /* after the pins: its Save moves the Debug page's options gen */
    test_save_tables();
    test_stage_row();
    test_shaders_hidden();
    test_shaders_no_load_on_open();
    test_shaders_pick_no_load();
    test_badges();
    test_revert();
    test_revert_shaders();
    test_dialog();
    test_footer_keys();
    test_size();
    test_size_guards();
    test_toolbar_fold();
    test_header_game();
    test_ui_scale_row();
    test_theme_row();
    test_volume_row();
    test_vsync_row();
    test_language_row();
    test_help();
    test_owner_table();
    test_pad_regions();
    test_pointer_motion();
    test_pointer_placed_on_open();
    test_dialog_body_wraps();
    test_pointer_clicks();
    test_ctl_glyphs();
    test_ctl_reset();
    test_ctl_mouse();
    test_pointer_wheel();
    test_pointer_taps();
    test_pointer_wheel_steps();
    test_para_reach();
    test_footer_deck();
    test_inline_hint_cut();
    test_detail_long_help();
    test_sel_row_marks();
    test_value_zero();
    test_sel_keeps_row();
    test_first_row_top();
    test_wrap_mid_word();
    test_one_step();
    test_held_down();
    test_page_moves();
    test_rs_pane();
    test_page_state();
    test_reset_dialog();
    test_footer_pairs();
    test_pointer_p2();
    test_menu_keys_swallow();
    test_menu_keys_held();
    test_menu_bare_s();
    test_pointer_off_window();
    test_rail_hover_ends();
    test_start_toggle();
    test_mods_list_ctl();
    test_joy_page();
    test_wheel_page();
    test_label_room();
    test_first_row_pointer();
    test_track_still();
    test_label_no_room();
    test_value_room();
    test_expanded_no_bare();
    test_back_keys();
    test_osk_pointer();
    test_pointer_view();
    test_pointer_held();
    test_drag_cancels_ask();
    test_tooltip();
    test_hints_key();
    test_osk();
    test_input_rules();
    test_name_keys_swallow();
    test_files_export();
    test_files_import();
    test_files_folders();
    test_saves();
    test_padrec_page();
    test_padrec_files();
    test_padrec_report();
    test_padrec_setups();
    test_padrec_requires_mod();
    test_shots();
    test_prelaunch();
    /* Last: its requests move the host options gen the Debug page's pinned
     * sum draws. */
    test_pack_picker();
    test_pack_beside_config();
    test_pack_long_path();
    test_pack_abs_path();
    test_scale_asked();
    xbox_mod_shutdown();
    enhance_menu_reset_for_test();
    enhance_actions_reset();
    remove("config/config.toml");
    remove("menu_stderr.txt");
    shader_files_remove();
    printf("enhance_menu: %d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
