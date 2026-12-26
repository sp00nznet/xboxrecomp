/*
 * mod_origin test: mod API v14's origins (drop-in mods D11, task 1.7), as a
 * title runs them through xbox_enhance_init.
 *
 * A third-party entry (xbox_mod_register_origins) with no config entry is
 * not inited: with a descriptor whose enable defaults on, with one whose
 * enable is LIVE while the menu is on (a game's own mod would be inited
 * dormant there), and with no descriptor. mods.<id> = true starts it and
 * the token prints name*, including an ENUM, LIVE enable that defaults off
 * with no enable line in the config: the setting is taken as its first
 * choice that is not the default, source "switch". An enable line set off
 * wins over mods.<id> = true, and so do an env row set off and a switch
 * that follows display.aspect. mods.<id> = false prints none. A table
 * with no origins, or origins all zero, starts and prints the same, byte
 * for byte. That this is what API 13 printed rests on the suites that
 * pass unchanged under v14 (mod_hook, mod_demo, enhance_mod, and
 * mod_status and mod_desc, whose only edit is the version number): they
 * register no origins and pin the start's lines and the token. Runs in
 * its working directory, where it writes
 * config/config.toml, and writes config.default.toml beside the
 * executable.
 */
#include "enhance.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_input.h"
#include "enhance_menu.h"
#include "input_backend.h"
#include "input_names.h"
#include "mod.h"
#include "xbr_mods.h"
#include "hud_anchor.h"
#include "nv2a_backend_common.h"
#include "nv2a_overlay.h"
#include "nv2a_pb_state.h"
#include "recomp_env.h"
#include "recomp_exe_dir.h"
#include "xbox_memory_layout.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define MKDIR(p) _mkdir(p)
#define DUP _dup
#define DUP2 _dup2
#define CLOSE _close
#define OPEN_TRUNC(p) _open(p, _O_WRONLY | _O_CREAT | _O_TRUNC, 0644)
#else
#include <sys/wait.h>
#include <unistd.h>
#define MKDIR(p) mkdir(p, 0755)
#define DUP dup
#define DUP2 dup2
#define CLOSE close
#define OPEN_TRUNC(p) open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)
#endif

static int s_fail, s_checks;

#define CHECK(c) do { s_checks++; if (!(c)) { s_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
/* A line the start printed, or one it must not have. */
#define HAS(out, line) CHECK(strstr((out), (line)) != NULL)
#define LACKS(out, line) CHECK(strstr((out), (line)) == NULL)

/* ---- stubs for what the runtime would link ---------------------------- */

void xbox_PacingSetMode(int mode);
void xbox_PacingSetMode(int mode) { (void)mode; }
/* kernel_ramfs.c's switch, which this test does not link. */
void xbox_RamCacheEnable(int on);
void xbox_RamCacheEnable(int on) { (void)on; }
/* kernel_language.c's setter (enhance.c), which this test does not link. */
uint32_t xbox_SetLanguage(const char *code);
uint32_t xbox_SetLanguage(const char *code) { (void)code; return 1; }
/* kernel_path.c: no save root in this test, so a chain profile cannot
 * compose (shader_profile_req.c). */
int xbox_path_shader_cache(char *out, size_t n);
int xbox_path_shader_cache(char *out, size_t n) { (void)out; (void)n; return 0; }
int nv2a_overlay_arm(uint32_t layers, uint32_t out_h)
{
    (void)layers;
    (void)out_h;
    return -1;
}
void nv2a_overlay_set_stats(int on) { (void)on; }
float nv2a_overlay_set_ui_scale(float mul) { return mul; }
/* The display probe needs a window system. */
void enhance_display_start(void) {}
/* The outside-Steam warning reads the host environment. */
void enhance_display_steam_hint(void);
void enhance_display_steam_hint(void) {}
int nv2a_overlay_stats(void) { return 0; }
void nv2a_overlay_toast(const char *fmt, ...) { (void)fmt; }
void enhance_menu_start(void);
void enhance_menu_start(void) {}
/* The touch controls (enhance_touch.c) are not under test here. */
void enhance_touch_start(void);
void enhance_touch_start(void) {}
void enhance_tilt_start(void);
void enhance_tilt_start(void) {}
/* Nor are wheels and joysticks (enhance_joy.c). */
void enhance_joy_start(void);
void enhance_joy_start(void) {}
void enhance_prelaunch_start(void);
void enhance_prelaunch_start(void) {}
/* enhance_menu.c's item lookup for a mod's link setting: none here. */
struct enhance_item;
const struct enhance_item *enhance_menu_toolkit_item(const char *key);
const struct enhance_item *enhance_menu_toolkit_item(const char *key) { (void)key; return 0; }

/* Guest 0x1000..0x103F: the hooked calls' stacks live here; 0x1040 on,
 * the HUD test's vertices. */
static uint8_t s_guest[256];
ptrdiff_t xbox_GetMemoryOffset(void);
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)((uintptr_t)s_guest - 0x1000u); }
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

static uint64_t f_clock(void) { return 1000; }
static DWORD f_get_raw(DWORD p, InputRaw *raw, DWORD *packet, int extras)
{
    (void)p; (void)raw; (void)packet; (void)extras;
    return ERROR_DEVICE_NOT_CONNECTED;
}
static DWORD f_set(DWORD p, const XBOX_VIBRATION *v) { (void)p; (void)v; return ERROR_SUCCESS; }
static const xbox_input_backend k_fake = { NULL, f_get_raw, f_set, xbox_InputKbmPoll, f_clock, NULL, NULL, NULL,
    NULL, NULL, NULL };   /* no joysticks */
const xbox_input_backend xbox_input_host_backend = { NULL, f_get_raw, f_set, NULL, f_clock, NULL, NULL, NULL,
    NULL, NULL, NULL };   /* no joysticks */

/* ---- files, env and stderr --------------------------------------------- */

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

static const char *defaults_file(void)
{
    static char p[4096];
    snprintf(p, sizeof p, "%s/config.default.toml", recomp_exe_dir());
    return p;
}

static int s_saved_fd = -1;
static char s_cap[65536];

static void capture_begin(void)
{
    int fd;
    fflush(stderr);
    s_saved_fd = DUP(2);
    fd = OPEN_TRUNC("mod_origin_stderr.txt");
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
    f = fopen("mod_origin_stderr.txt", "rb");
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

/* A fresh title start with this user file and defaults file (NULL: none);
 * the startup lines are returned. */
static const char *start(const char *user, const char *defaults,
                         const struct xbox_mod *const *mods)
{
    xbox_mod_shutdown();
    xbox_InputSetBackend(&k_fake);
    if (user)
        write_file("config/config.toml", user);
    else
        remove("config/config.toml");
    if (defaults)
        write_file(defaults_file(), defaults);
    else
        remove(defaults_file());
    xbox_mod_register_table(mods);
    capture_begin();
    xbox_enhance_init(".", NULL);
    return capture_end();
}

/* The token line as the start or a frame printed it ("" when none). */
static const char *token_of(const char *out, char *buf, size_t n)
{
    const char *p = NULL, *q = out;
    size_t k = 0;
    while ((q = strstr(q, "[ENHANCE] mods=")) != NULL) {
        p = q;
        q++;
    }
    buf[0] = 0;
    if (!p)
        return buf;
    p += strlen("[ENHANCE] mods=");
    while (p[k] && p[k] != '\n' && k + 1 < n) {
        buf[k] = p[k];
        k++;
    }
    buf[k] = 0;
    return buf;
}

/* The guest registers, as xbox_memory_layout.c defines them (the hook
 * runner reads them). */
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_ebp, g_esp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top;

/* ---- the mods ------------------------------------------------------------ */

static int s_inits[4];
static void on_en(int on, void *u) { (void)on; (void)u; }
static int init_dflt(const struct xbox_mod_api *api) { (void)api; s_inits[0]++; return 0; }
static int init_live(const struct xbox_mod_api *api)
{
    api->on_enable(on_en, NULL);
    s_inits[1]++;
    return 0;
}
static int init_plain(const struct xbox_mod_api *api) { (void)api; s_inits[2]++; return 0; }
static int init_shuf(const struct xbox_mod_api *api)
{
    api->on_enable(on_en, NULL);
    s_inits[3]++;
    return 0;
}

/* Its enable on by default, applied at restart. */
static const struct xbox_mod_setting k_dflt_set[] = {
    { "enabled", NULL, NULL, NULL, "Enabled", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE_RESTART, XBOX_SET_ENABLE, 1, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_dflt_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Default on", NULL, NULL, NULL,
    k_dflt_set, 1, NULL, 0
};
static const struct xbox_mod k_dflt = { "dflt", init_dflt, NULL, &k_dflt_desc, 0, NULL };

/* Its enable off by default and live: the menu could turn it on. */
static const struct xbox_mod_setting k_live_set[] = {
    { "enabled", NULL, NULL, NULL, "Enabled", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_live_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Live", NULL, NULL, NULL,
    k_live_set, 1, NULL, 0
};
static const struct xbox_mod k_live = { "livem", init_live, NULL, &k_live_desc, 0, NULL };

/* No descriptor (v2). */
static const struct xbox_mod k_plain = { "plain", init_plain, NULL, NULL, 0, NULL };

/* demo_shuffle's shape: an ENUM enable, LIVE, default off. */
static const char *const k_modes[] = { "off", "shuffle", "fixed", NULL };
static const struct xbox_mod_setting k_shuf_set[] = {
    { "mode", NULL, NULL, NULL, "Mode", NULL, NULL,
      XBOX_SET_ENUM, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, k_modes },
};
static const struct xbox_mod_desc k_shuf_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Shuffle", NULL, NULL, NULL,
    k_shuf_set, 1, NULL, 0
};
static const struct xbox_mod k_shuf = { "shuf", init_shuf, NULL, &k_shuf_desc, 0, NULL };

/* An enable bound to an env row (any row of the table will do here). */
static const struct xbox_mod_setting k_envm_set[] = {
    { "enabled", NULL, "RECOMP_HEAP_RECLAIM", NULL, "Enabled", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE_RESTART, XBOX_SET_ENABLE, 0, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_envm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Env", NULL, NULL, NULL,
    k_envm_set, 1, NULL, 0
};
static const struct xbox_mod k_envm = { "envm", init_dflt, NULL, &k_envm_desc, 0, NULL };

/* An enable that follows display.aspect: off at 4:3. */
static const char *const k_offon[] = { "off", "on", NULL };
static const struct xbox_mod_setting k_aspm_set[] = {
    { "enable", NULL, NULL, NULL, "Enabled", NULL, NULL, XBOX_SET_ENUM,
      ENHANCE_LIVE, XBOX_SET_ENABLE | XBOX_SET_FOLLOWS_ASPECT, 1, 0, 0, 0, k_offon },
};
static const struct xbox_mod_desc k_aspm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Aspect", NULL, NULL, NULL,
    k_aspm_set, 1, NULL, 0
};
static const struct xbox_mod k_aspm = { "aspm", init_live, NULL, &k_aspm_desc, 0, NULL };

/* A start with these origins (NULL: none given). */
static const char *start_o(const char *user, const struct xbox_mod *const *mods,
                           const unsigned char *third)
{
    memset(s_inits, 0, sizeof s_inits);
    xbox_mod_register_origins(third);
    return start(user, NULL, mods);
}

/* ---- 1. a third-party mod with no config entry --------------------------- */

static void test_not_inited(void)
{
    static const struct xbox_mod *const mods[] = { &k_dflt, &k_live, &k_plain, NULL };
    static const unsigned char third[] = { 1, 1, 1 };
    static const unsigned char own[] = { 0, 0, 0 };
    const char *out;
    char tok[256];

    out = start_o(NULL, mods, third);
    CHECK(s_inits[0] == 0 && s_inits[1] == 0 && s_inits[2] == 0);
    for (int i = 0; i < 3; i++) {
        CHECK(xbox_mod_third_party(i) == 1);
        CHECK(xbox_mod_state(i) == XBOX_MOD_OFF);
        CHECK(!strcmp(xbox_mod_init_outcome(i), "no"));
        CHECK(xbox_mod_enabled(i) == 0);
    }
    CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
    HAS(out, "[MOD] dflt: off (mods.dflt)\n");
    HAS(out, "[MOD] plain: off (mods.plain)\n");
    /* The switch line says what holds it off. */
    HAS(out, "[ENHANCE] mods.dflt.enabled=off (held off by mods.dflt)\n");
    /* No switch, so its enable keeps its own default: not "switch". */
    CHECK(!strcmp(xbox_mod_setting_source(0, 0), "default"));

    /* The menu on: a game's own live mod would be inited dormant, so the
     * menu can turn it on; a third-party one is not inited at all. */
    out = start_o("[menu]\nenabled = true\n", mods, own);
    CHECK(s_inits[1] == 1);
    CHECK(!strcmp(xbox_mod_init_outcome(1), "dormant"));
    out = start_o("[menu]\nenabled = true\n", mods, third);
    CHECK(s_inits[0] == 0 && s_inits[1] == 0 && s_inits[2] == 0);
    CHECK(!strcmp(xbox_mod_init_outcome(1), "no"));
    CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
}

/* ---- 2. mods.<id> = true ------------------------------------------------ */

static void test_switched_on(void)
{
    static const struct xbox_mod *const mods[] = { &k_dflt, &k_plain, &k_shuf, NULL };
    static const unsigned char third[] = { 1, 1, 1 };
    static const unsigned char mixed[] = { 0, 0, 1 };
    const char *out;
    char tok[256];

    out = start_o("[mods]\ndflt = true\nplain = true\nshuf = true\n", mods, third);
    CHECK(s_inits[0] == 1 && s_inits[2] == 1 && s_inits[3] == 1);
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON && xbox_mod_state(1) == XBOX_MOD_ON
          && xbox_mod_state(2) == XBOX_MOD_ON);
    CHECK(strcmp(token_of(out, tok, sizeof tok), "dflt*,plain*,shuf*") == 0);
    /* The ENUM enable, default off and set by no row: its first choice
     * that is not the default, from the switch. */
    CHECK(xbox_mod_setting_value(2, 0) == 1);
    CHECK(!strcmp(xbox_mod_setting_source(2, 0), "switch"));
    CHECK(xbox_mod_enabled(2) == 1);
    HAS(out, "[ENHANCE] mods.shuf.mode=shuffle\n");
    /* An enable already on by default keeps its own source. */
    CHECK(!strcmp(xbox_mod_setting_source(0, 0), "default"));
    HAS(out, "[ENHANCE] mods.dflt.enabled=on\n");

    /* Only shuf on: the other two stay out. */
    out = start_o("[mods]\nshuf = true\n", mods, third);
    CHECK(s_inits[0] == 0 && s_inits[2] == 0 && s_inits[3] == 1);
    CHECK(strcmp(token_of(out, tok, sizeof tok), "shuf*") == 0);

    /* Beside the game's own mods: only the third-party one is marked. */
    out = start_o("[mods]\nshuf = true\n", mods, mixed);
    CHECK(s_inits[0] == 1 && s_inits[2] == 1 && s_inits[3] == 1);
    CHECK(strcmp(token_of(out, tok, sizeof tok), "dflt,plain,shuf*") == 0);
    CHECK(xbox_mod_third_party(0) == 0 && xbox_mod_third_party(2) == 1);
}

/* ---- 3. an enable line wins; off is none ----------------------------------- */

static void test_enable_wins(void)
{
    static const struct xbox_mod *const mods[] = { &k_dflt, &k_shuf, NULL };
    static const unsigned char third[] = { 1, 1 };
    const char *out;
    char tok[256];

    /* Both set off by their own rows: the switch does not override. */
    out = start_o("[mods]\ndflt = true\nshuf = true\n\"dflt.enabled\" = false\n"
                  "\"shuf.mode\" = \"off\"\n", mods, third);
    CHECK(s_inits[0] == 0 && s_inits[3] == 0);
    CHECK(!strcmp(xbox_mod_setting_source(0, 0), "user"));
    CHECK(!strcmp(xbox_mod_setting_source(1, 0), "user"));
    CHECK(xbox_mod_setting_value(1, 0) == 0);
    CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
    HAS(out, "[ENHANCE] mods.shuf.mode=off\n");

    /* An enable row that picks a choice is kept as written. */
    out = start_o("[mods]\nshuf = true\n\"shuf.mode\" = \"fixed\"\n", mods, third);
    CHECK(s_inits[3] == 1);
    CHECK(xbox_mod_setting_value(1, 0) == 2);
    CHECK(!strcmp(xbox_mod_setting_source(1, 0), "user"));
    CHECK(strcmp(token_of(out, tok, sizeof tok), "shuf*") == 0);

    /* Off: none, and the switch is not applied. */
    out = start_o("[mods]\ndflt = false\nshuf = false\n", mods, third);
    CHECK(s_inits[0] == 0 && s_inits[3] == 0);
    CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
    CHECK(!strcmp(xbox_mod_setting_source(1, 0), "default"));

    /* An env row set off wins over the switch, and one set on does not
     * start a mod whose key is not set. */
    {
        static const struct xbox_mod *const em[] = { &k_envm, &k_aspm, NULL };
        static const unsigned char t2[] = { 1, 1 };
        recomp_env_set(RENV_HEAP_RECLAIM, "0");
        out = start_o("[mods]\nenvm = true\naspm = true\n", em, t2);
        CHECK(s_inits[0] == 0);
        CHECK(!strcmp(xbox_mod_setting_source(0, 0), "env"));
        CHECK(xbox_mod_setting_value(0, 0) == 0);
        /* display.aspect at 4:3 holds the other off: not "switch". */
        CHECK(s_inits[1] == 0);
        CHECK(!strcmp(xbox_mod_setting_source(1, 0), "aspect"));
        CHECK(xbox_mod_setting_value(1, 0) == 0);
        CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
        recomp_env_set(RENV_HEAP_RECLAIM, "1");
        out = start_o(NULL, em, t2);
        CHECK(s_inits[0] == 0);
        CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
        recomp_env_set(RENV_HEAP_RECLAIM, NULL);
    }

    /* An enable row set on with no mods.<id>: still off, the key decides
     * whether a third-party mod is inited at all. */
    out = start_o("[mods]\n\"dflt.enabled\" = true\n", mods, third);
    CHECK(s_inits[0] == 0);
    CHECK(strcmp(token_of(out, tok, sizeof tok), "none") == 0);
}

/* ---- 4. no origins: API 13 ------------------------------------------------ */

static void test_no_origins(void)
{
    static const struct xbox_mod *const mods[] = { &k_dflt, &k_live, &k_plain, &k_shuf, NULL };
    static const unsigned char zero[] = { 0, 0, 0, 0 };
    static const unsigned char third[] = { 1, 1, 1, 1 };
    static char a[65536], b[65536];
    const char *cfgs[] = {
        NULL,
        "[menu]\nenabled = true\n",
        "[mods]\nplain = false\n\"shuf.mode\" = \"fixed\"\n",
    };
    char tok[256];

    for (size_t c = 0; c < sizeof cfgs / sizeof cfgs[0]; c++) {
        const char *out = start_o(cfgs[c], mods, NULL);
        snprintf(a, sizeof a, "%s", out);
        LACKS(token_of(a, tok, sizeof tok), "*");
        out = start_o(cfgs[c], mods, zero);
        snprintf(b, sizeof b, "%s", out);
        CHECK(!strcmp(a, b));
        for (int i = 0; i < 4; i++)
            CHECK(xbox_mod_third_party(i) == 0);
    }
    /* As API 13: mods.<id> defaults to true, so the defaults decide. */
    {
        const char *out = start_o(NULL, mods, NULL);
        CHECK(s_inits[0] == 1 && s_inits[2] == 1);
        CHECK(s_inits[1] == 0 && s_inits[3] == 0);  /* off by their enable */
        CHECK(strcmp(token_of(out, tok, sizeof tok), "dflt,plain") == 0);
        LACKS(out, "off (mods.");
        CHECK(!strcmp(xbox_mod_setting_source(3, 0), "default"));
    }
    /* Origins given then cleared: back to API 13. */
    start_o(NULL, mods, third);
    CHECK(s_inits[0] == 0);
    {
        const char *out = start_o(NULL, mods, NULL);
        CHECK(s_inits[0] == 1 && s_inits[2] == 1);
        CHECK(strcmp(token_of(out, tok, sizeof tok), "dflt,plain") == 0);
    }
}

/* ---- 5. the merge's bound ------------------------------------------------ */

/* xbox_mod_register_merged counts only built entries (accessor not NULL)
 * against the toolkit's 64, and past it keeps the first 64 in merged
 * order, as a long table is cut, rather than refusing them all. */
static const void *get_plain(void) { return &k_plain; }
static const void *get_none(void) { return NULL; }

static void test_merged_limit(void)
{
    static char ids[80][8];
    static struct xbr_mod_entry own[80];
    static const struct xbr_mod_entry gen[] = { { 1000, "zz", get_plain, 1 } };
    for (int i = 0; i < 80; i++) {
        snprintf(ids[i], sizeof ids[i], "m%02d", i);
        own[i].order = i;
        own[i].id = ids[i];
        own[i].get = i % 5 == 4 ? get_none : get_plain;     /* 16 not built */
        own[i].third = 0;
    }
    /* 64 built of 80: all registered, the package after them. */
    CHECK(xbox_mod_register_merged(own, 80, NULL, 0) == 64);
    /* 64 + 1 built: the first 64 in order; the package, last, left out. */
    CHECK(xbox_mod_register_merged(own, 80, gen, 1) == 64);
    /* Bad arguments register nothing. */
    CHECK(xbox_mod_register_merged(NULL, 3, NULL, 0) == -1);
    CHECK(xbox_mod_register_merged(own, -1, NULL, 0) == -1);
    xbox_mod_register_table(NULL);
    xbox_mod_register_origins(NULL);
}

int main(void)
{
    MKDIR("config");
    xbox_InputSetBackend(&k_fake);
    test_not_inited();
    test_switched_on();
    test_enable_wins();
    test_no_origins();
    test_merged_limit();
    xbox_mod_register_origins(NULL);
    xbox_mod_shutdown();
    remove("config/config.toml");
    printf("mod_origin: %d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
