/*
 * mod_hook_cost: ns per call of a hook slot (drop-in mods task 1.10), the
 * number behind "a slot costs one load and a predicted branch while no mod
 * hooks it" (recomp_hook.h) and the per-call cost a package's hooks add.
 *
 * Four ways into one small lifted body (cost_gen.c): a direct call; a slot
 * no mod hooked; a slot hooked by a mod inited dormant (its enable off and
 * live, the menu on), whose chain runs and finds the mod off; and a slot
 * hooked by a running mod with an empty pre and post. Each is timed over
 * many calls, best of several rounds, and printed. The test never fails on
 * a number: the host and its load decide those. It fails only when a hook
 * runs where it should not, or not where it should.
 */
#include "enhance.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_input.h"
#include "enhance_menu.h"
#include "input_backend.h"
#include "input_names.h"
#include "mod.h"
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
    fd = OPEN_TRUNC("mod_hook_cost_stderr.txt");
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
    f = fopen("mod_hook_cost_stderr.txt", "rb");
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

#include "cost_gen.h"
#include "recomp_hook_mod.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* The guest registers, as xbox_memory_layout.c defines them. */
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_ebp, g_esp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top;

/* ---- the two mods ---------------------------------------------------------- */

static volatile uint32_t s_pre, s_post;
static void empty_pre(struct xbox_mod_call *c, void *u) { (void)c; (void)u; s_pre++; }
static void empty_post(struct xbox_mod_call *c, void *u) { (void)c; (void)u; s_post++; }
static void on_en(int on, void *u) { (void)on; (void)u; }

static int dorm_init(const struct xbox_mod_api *api)
{
    api->on_enable(on_en, NULL);
    return api->hook(COST_VA_DORMANT, empty_pre, empty_post, 0, NULL) ? 0 : 1;
}
static const struct xbox_mod_setting k_dorm_set[] = {
    { "enabled", NULL, NULL, NULL, "Enabled", NULL, NULL,
      XBOX_SET_BOOL, ENHANCE_LIVE, XBOX_SET_ENABLE, 0, 0, 0, 0, NULL },
};
static const struct xbox_mod_desc k_dorm_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Dormant", NULL, NULL, NULL,
    k_dorm_set, 1, NULL, 0
};
static const struct xbox_mod k_dorm = { "dorm", dorm_init, NULL, &k_dorm_desc,
                                        XBOX_MOD_NEED_HOOK, NULL };

static int run_init(const struct xbox_mod_api *api)
{
    return api->hook(COST_VA_RUNNING, empty_pre, empty_post, 0, NULL) ? 0 : 1;
}
static const struct xbox_mod k_run = { "run", run_init, NULL, NULL, XBOX_MOD_NEED_HOOK, NULL };

/* ---- the clock --------------------------------------------------------------- */

static double now_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e9 / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
#endif
}

#define CALLS 2000000u
#define ROUNDS 7

/* Best of ROUNDS rounds of CALLS calls, in ns per call. The best round is
 * the one least disturbed by the rest of the machine. */
static double time_it(void (*fn)(void))
{
    double best = 0;
    for (int r = 0; r < ROUNDS; r++) {
        double t0 = now_ns(), dt;
        for (uint32_t k = 0; k < CALLS; k++)
            fn();
        dt = (now_ns() - t0) / CALLS;
        if (r == 0 || dt < best)
            best = dt;
    }
    return best;
}

int main(void)
{
    static const struct xbox_mod *const mods[] = { &k_dorm, &k_run, NULL };
    static const struct { const char *what; void (*fn)(void); } k_ways[] = {
        { "direct call", cost_direct },
        { "slot, no hook", cost_slot_none },
        { "slot, dormant hook", cost_slot_dormant },
        { "slot, running empty hook", cost_slot_running },
    };
    double ns[4];
    const char *out;
    char tok[256];

    MKDIR("config");
    xbox_InputSetBackend(&k_fake);
    g_esp = 0x1038;
    out = start("[menu]\nenabled = true\n", NULL, mods);
    CHECK(!strcmp(xbox_mod_init_outcome(0), "dormant"));
    CHECK(!strcmp(xbox_mod_init_outcome(1), "yes"));
    CHECK(strcmp(token_of(out, tok, sizeof tok), "run") == 0);
    /* Wiring: which calls reach a hook. */
    CHECK(cost_slots[0].chain == NULL);
    CHECK(cost_slots[1].chain != NULL && cost_slots[2].chain != NULL);
    s_pre = s_post = 0;
    cost_counter = 0;
    cost_direct();
    cost_slot_none();
    cost_slot_dormant();
    CHECK(s_pre == 0 && s_post == 0 && cost_counter == 3);
    cost_slot_running();
    CHECK(s_pre == 1 && s_post == 1 && cost_counter == 4);

    for (int w = 0; w < 4; w++)
        ns[w] = time_it(k_ways[w].fn);
    printf("mod_hook_cost: ns per call, best of %d rounds of %u calls\n", ROUNDS, CALLS);
    for (int w = 0; w < 4; w++)
        printf("  %-26s %7.2f ns  (+%.2f over a direct call)\n", k_ways[w].what, ns[w],
               ns[w] - ns[0]);
    /* Every timed call reached the body; only the running hook ran. */
    CHECK(cost_counter == 4 + 4u * ROUNDS * CALLS);
    CHECK(s_pre == 1 + ROUNDS * CALLS && s_post == s_pre);

    xbox_mod_shutdown();
    remove("config/config.toml");
    printf("mod_hook_cost: %d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
