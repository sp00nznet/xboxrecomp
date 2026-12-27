/*
 * touch_layout - saved touch layouts (enhance_touch_layout.c) and the
 * active layout, Done's save and the migration (enhance_touch.c). Cat
 * openspec touch-layout-editor D3, D4, D13. One case per run:
 *   touch_layout_test file|folder|active|migrate|none
 * Everything is written under "tl work" in the current directory, and
 * config.default.toml beside the executable.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <unistd.h>
#define make_dir(p) mkdir(p, 0755)
#endif

#include "enhance_cfg.h"
#include "enhance_touch.h"
#include "enhance_touch_layout.h"
#include "recomp_cfg.h"
#include "recomp_env.h"
#include "recomp_exe_dir.h"
#include "touch.h"
#include "touch_edit.h"
#include "nv2a_overlay.h"

static int s_fail, s_checks;

#define CHECK(c)                                                                     \
    do {                                                                             \
        s_checks++;                                                                  \
        if (!(c)) {                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);             \
            s_fail = 1;                                                              \
        }                                                                            \
    } while (0)

#define WORK "tl work"
#define ROOT WORK "/r\xc3\xa9"
#define LAYDIR ROOT "/config/touch-layouts"

/* ---- stubs: the actions, the overlay and touch.c's published config ---- */

static struct xbox_touch_config s_pub;
static int s_pubs;
static char s_toast[160];

int enhance_action_find(const char *name)
{
    if (!name)
        return -1;
    if (!strcmp(name, "freecam.toggle"))
        return 1;
    if (!strcmp(name, "overlay.stats"))
        return 2;
    return -1;
}
const char *enhance_action_label(int id)
{
    return id == 1 ? "Free camera on and off" : id == 2 ? "Stats" : NULL;
}
int enhance_action_touch(int id, int down)
{
    (void)id;
    (void)down;
    return 0;
}
void enhance_actions_request_menu(const char *via)
{
    (void)via;
}
int nv2a_overlay_layer_armed(enum nv2a_overlay_layer l)
{
    (void)l;
    return 1;
}
int nv2a_overlay_arm(uint32_t mask, uint32_t lines)
{
    (void)mask;
    (void)lines;
    return 0;
}
void nv2a_overlay_toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_toast, sizeof s_toast, fmt, ap);
    va_end(ap);
}
void xbox_TouchConfigDefaults(struct xbox_touch_config *c)
{
    memset(c, 0, sizeof *c);
    c->mode = XBOX_TOUCH_MODE_ON;
    c->enabled = 1;
    c->opacity = 0.5f;
    c->scale = 1.0f;
    xbox_TouchLayoutDefault(&c->layout);
}
void xbox_TouchSetConfig(const struct xbox_touch_config *c)
{
    s_pub = *c;
    s_pubs++;
}
void xbox_TouchSetMenuFn(void (*fn)(void))
{
    (void)fn;
}
void xbox_TouchSetActionFn(void (*fn)(const char *, int))
{
    (void)fn;
}
int xbox_TouchModeResolve(int mode)
{
    return mode != XBOX_TOUCH_MODE_OFF;
}
float xbox_TouchClampOpacity(double v, int *clamped)
{
    *clamped = 0;
    return (float)v;
}
float xbox_TouchClampScale(double v, int *clamped)
{
    *clamped = 0;
    return (float)v;
}
const char *xbox_TouchModeName(int mode)
{
    return mode == XBOX_TOUCH_MODE_OFF ? "off" : mode == XBOX_TOUCH_MODE_ON ? "on" : "auto";
}
int xbox_TouchModeFromName(const char *name)
{
    return !strcmp(name, "off") ? XBOX_TOUCH_MODE_OFF : !strcmp(name, "on") ? XBOX_TOUCH_MODE_ON
                                                                           : XBOX_TOUCH_MODE_AUTO;
}
/* touch.c's names are the inputs' for the legacy controls. */
const char *xbox_TouchTargetName(int target)
{
    return target >= 0 && target < XBOX_TOUCH_TARGETS
               ? xbox_TouchInputName(xbox_TouchTargetInput(target))
               : NULL;
}
int xbox_TouchTargetFromName(const char *name)
{
    for (int t = 0; name && t < XBOX_TOUCH_TARGETS; t++)
        if (!strcmp(name, xbox_TouchTargetName(t)))
            return t;
    return -1;
}
int xbox_TouchState(void)
{
    return XBOX_TOUCH_VIS_SHOWN;
}

/* ---- files ---- */

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "FAIL cannot write %s\n", path);
        s_fail = 1;
        return;
    }
    fputs(text, f);
    fclose(f);
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long n;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n)
        n = 0;
    b[n] = 0;
    fclose(f);
    return b;
}

/* key's value in the file at path, as a string ("" when absent, "?" when
 * not a string): the patch may write it under a [touch] table. */
static const char *key_in(const char *path, const char *key)
{
    static char v[256];
    recomp_cfg *f = recomp_cfg_load_file(path, NULL, 0);
    snprintf(v, sizeof v, "%s",
             !f || recomp_cfg_type_of(f, key) == RCFG_NONE ? ""
             : recomp_cfg_type_of(f, key) == RCFG_STRING ? recomp_cfg_string(f, key, "") : "?");
    recomp_cfg_free(f);
    return v;
}

/* Whether the file at path holds a touch.layout.* or touch.hide key. */
static int has_legacy(const char *path)
{
    recomp_cfg *f = recomp_cfg_load_file(path, NULL, 0);
    int n = 0;
    for (size_t k = 0; f && k < recomp_cfg_count(f); k++) {
        const char *key = recomp_cfg_key_at(f, k);
        n += !strncmp(key, "touch.layout.", 13) || !strcmp(key, "touch.hide");
    }
    recomp_cfg_free(f);
    return n;
}

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void clear_dir(const char *dir)
{
    /* The names these cases write; the folder itself stays. */
    static const char *const k[] = { "racing.toml", "racing-2.toml", "layout-1.toml",
                                     "layout-2.toml", "thumbs.toml", "broken.toml",
                                     "newer.toml", "empty.toml", "big.toml", "racing-copy.toml",
                                     "default-copy.toml", "my-thumbs.toml", "mine.toml",
                                     "mine-2.toml", NULL };
    char p[512];
    for (int i = 0; k[i]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, k[i]);
        remove(p);
    }
}

static void fresh(void)
{
    char p[600];
    make_dir(WORK);
    make_dir(ROOT);
    make_dir(ROOT "/config");
    make_dir(ROOT "/TITLE");
    remove(LAYDIR);          /* a file left by the failed-write case */
    make_dir(LAYDIR);
    clear_dir(LAYDIR);
    remove(ROOT "/config/config.toml");
    remove(ROOT "/TITLE/config.toml");
    snprintf(p, sizeof p, "%s/config.default.toml", recomp_exe_dir());
    remove(p);
    recomp_env_set(RENV_CONFIG, NULL);
    recomp_env_set(RENV_TOUCH_LAYOUT, NULL);
    s_toast[0] = 0;
}

static void defaults_file(const char *text)
{
    char p[600];
    snprintf(p, sizeof p, "%s/config.default.toml", recomp_exe_dir());
    write_file(p, text);
}

/* ---- the file ---- */

static const char k_racing[] =
    "# Touch layout, written by the in-game editor. Positions are 0..1 of the\n"
    "# screen's safe area, sizes in points (docs/runtime/config.md). The editor\n"
    "# writes this file whole: comments and other keys are not kept.\n"
    "version = 1\n"
    "name = \"Racing \\\"thumbs\\\"\"\n"
    "\n"
    "[[control]]\n"
    "input = \"left_stick\"\n"
    "at = [0.14, 0.6]\n"
    "size = 170\n"
    "\n"
    "[[control]]\n"
    "input = \"face\"\n"
    "at = [0.87, 0.35]\n"
    "size = 140\n"
    "buttons = [\"a\", \"b\", \"x\"]\n"
    "\n"
    "[[control]]\n"
    "input = \"action\"\n"
    "action = \"freecam.toggle\"\n"
    "at = [0.5, 0.2]\n"
    "size = 56\n"
    "\n"
    "[[control]]\n"
    "input = \"menu\"\n"
    "at = [0.0, 1.0]\n"
    "size = 44\n"
    "\n"
    "[[control]]\n"
    "input = \"right_trigger\"\n"
    "at = [0.125, 0.007]\n"
    "size = 70\n";

static void case_file(void)
{
    static struct touch_layout_file f, g;
    static char out[16384];
    char err[256];
    size_t n;

    /* Parse, then the serialiser gives the same bytes back. */
    CHECK(touch_layout_parse(k_racing, "racing.toml", "racing", &f, err, sizeof err)
          == TOUCH_LAYOUT_OK);
    CHECK(!strcmp(f.name, "Racing \"thumbs\"") && f.def.n == 5);
    CHECK(f.def.c[1].input == XBOX_TOUCH_IN_FACE && f.def.c[1].face == 0x7);
    CHECK(f.def.c[2].input == XBOX_TOUCH_IN_ACTION && !strcmp(f.def.c[2].action, "freecam.toggle")
          && !f.def.c[2].label[0]);
    n = touch_layout_serialise(&f.def, f.name, out, sizeof out);
    CHECK(n == strlen(k_racing) && !strcmp(out, k_racing));
    if (strcmp(out, k_racing))
        fprintf(stderr, "--- got\n%s--- want\n%s", out, k_racing);
    CHECK(touch_layout_serialise(&f.def, f.name, out, 64) == 0);
    /* An all-four face writes no buttons; size absent is the default. */
    CHECK(touch_layout_parse("[[control]]\ninput = \"face\"\nat = [0.5, 0.5]\n"
                             "[[control]]\ninput = \"menu\"\nat = [0.5, 0.1]\n",
                             "f.toml", "f", &g, err, sizeof err) == TOUCH_LAYOUT_OK);
    CHECK(g.def.c[0].face == 0xF && g.def.c[0].size == 170 && !strcmp(g.name, "f"));
    n = touch_layout_serialise(&g.def, "F", out, sizeof out);
    CHECK(n && !strstr(out, "buttons"));

    /* Each refusal skips its control; the rest loads. */
    CHECK(touch_layout_parse("version = 1\nname = \"R\"\n"
                             "[[control]]\ninput = \"nope\"\nat = [0.5, 0.5]\n"
                             "[[control]]\ninput = \"start\"\nat = [1.5, 0.5]\n"
                             "[[control]]\ninput = \"start\"\nat = [0.5]\n"
                             "[[control]]\ninput = \"start\"\nat = [0.5, 0.5]\nsize = 401\n"
                             "[[control]]\ninput = \"start\"\nat = [0.5, 0.5]\nsize = 23\n"
                             "[[control]]\ninput = \"start\"\nat = [0.5, 0.5]\naction = \"x.y\"\n"
                             "[[control]]\ninput = \"action\"\nat = [0.5, 0.5]\n"
                             "[[control]]\ninput = \"start\"\nat = [0.5, 0.5]\nbuttons = [\"a\"]\n"
                             "[[control]]\ninput = \"face\"\nat = [0.5, 0.5]\nbuttons = [\"q\"]\n"
                             "[[control]]\ninput = \"face\"\nat = [0.5, 0.5]\nbuttons = []\n"
                             "[[control]]\ninput = \"back\"\nat = [0.25, 0.5]\nsize = 24\n",
                             "r.toml", "r", &f, err, sizeof err) == TOUCH_LAYOUT_OK);
    /* back, and the menu button put back. */
    CHECK(f.def.n == 2 && f.def.c[0].input == XBOX_TOUCH_IN_BACK
          && f.def.c[1].input == XBOX_TOUCH_IN_MENU);

    /* Broken: no parse, or nothing survived; newer: read, marked. */
    CHECK(touch_layout_parse("[[control]\n", "b.toml", "b", &f, err, sizeof err)
          == TOUCH_LAYOUT_BROKEN && f.state == TOUCH_LAYOUT_BROKEN);
    CHECK(touch_layout_parse("name = \"x\"\n[[control]]\ninput = \"nope\"\n", "b.toml", "b", &f,
                             err, sizeof err) == TOUCH_LAYOUT_BROKEN);
    CHECK(touch_layout_parse("version = 2\n[[control]]\ninput = \"menu\"\nat = [0.5, 0.5]\n"
                             "wobble = 3\n",
                             "n.toml", "n", &f, err, sizeof err) == TOUCH_LAYOUT_NEWER
          && f.def.n == 1);

    /* Past 32 controls the first 32; past 48 items a cluster is skipped. */
    {
        char *big = malloc(65536);
        size_t len = 0;
        for (int i = 0; i < 40; i++)
            len += (size_t)snprintf(big + len, 65536 - len,
                                    "[[control]]\ninput = \"menu\"\nat = [0.5, 0.5]\n");
        CHECK(touch_layout_parse(big, "big.toml", "big", &f, err, sizeof err) == TOUCH_LAYOUT_OK
              && f.def.n == 32);
        len = 0;
        for (int i = 0; i < 13; i++)
            len += (size_t)snprintf(big + len, 65536 - len,
                                    "[[control]]\ninput = \"face\"\nat = [0.5, 0.5]\n");
        CHECK(touch_layout_parse(big, "big.toml", "big", &f, err, sizeof err) == TOUCH_LAYOUT_OK
              && f.def.n == 12 + 1 && xbox_TouchLayoutItems(&f.def) == 49);
        free(big);
    }
}

/* ---- the folder ---- */

static void case_folder(void)
{
    static struct touch_layout_file f;
    struct touch_layout_entry e[8];
    char err[256], dir[512], name[64], slug[64];
    int n;

    fresh();
    CHECK(!touch_layout_dir(dir, sizeof dir));     /* before init */
    CHECK(enhance_cfg_init(ROOT, NULL) >= 0);
    CHECK(touch_layout_dir(dir, sizeof dir) && !strcmp(dir, LAYDIR));
    CHECK(touch_layout_parse(k_racing, "x", "x", &f, err, sizeof err) == TOUCH_LAYOUT_OK);

    /* Save into a folder that is not there yet. */
    remove(LAYDIR);
    rmdir(LAYDIR);
    CHECK(touch_layout_save(LAYDIR, "racing", "Racing", &f.def, err, sizeof err) == 0);
    {
        char *t = read_file(LAYDIR "/racing.toml");
        CHECK(t && strstr(t, "name = \"Racing\"\n"));
        free(t);
    }
    CHECK(touch_layout_save(LAYDIR, "Bad Slug", "Racing", &f.def, err, sizeof err) < 0);
    write_file(LAYDIR "/broken.toml", "[[control]\n");
    write_file(LAYDIR "/newer.toml", "version = 9\nname = \"Zed\"\n[[control]]\n"
                                     "input = \"menu\"\nat = [0.5, 0.5]\n");
    write_file(LAYDIR "/Not A Slug.toml", "version = 1\n");
    /* Never written over: broken and newer. */
    CHECK(touch_layout_save(LAYDIR, "broken", "B", &f.def, err, sizeof err) < 0);
    CHECK(touch_layout_save(LAYDIR, "newer", "N", &f.def, err, sizeof err) < 0);
    {
        char *t = read_file(LAYDIR "/broken.toml");
        CHECK(t && !strcmp(t, "[[control]\n"));
        free(t);
    }

    n = touch_layout_list(LAYDIR, e, 8);
    CHECK(n == 3);
    CHECK(n == 3 && !strcmp(e[0].slug, "broken") && e[0].state == TOUCH_LAYOUT_BROKEN
          && !strcmp(e[1].name, "Racing") && e[1].state == TOUCH_LAYOUT_OK
          && !strcmp(e[2].name, "Zed") && e[2].state == TOUCH_LAYOUT_NEWER);
    remove(LAYDIR "/Not A Slug.toml");

    /* Free names and slugs. */
    touch_layout_free_name(LAYDIR, name, sizeof name);
    CHECK(!strcmp(name, "Layout 1"));
    CHECK(touch_layout_save(LAYDIR, "layout-1", "Layout 1", &f.def, err, sizeof err) == 0);
    touch_layout_free_name(LAYDIR, name, sizeof name);
    CHECK(!strcmp(name, "Layout 2"));
    touch_layout_slug_free(LAYDIR, "Racing", slug, sizeof slug);
    CHECK(!strcmp(slug, "racing-2"));

    /* Rename: a new slug, the old file gone; the same slug kept. */
    CHECK(touch_layout_rename(LAYDIR, "racing", "Thumbs", slug, sizeof slug, err, sizeof err) == 0
          && !strcmp(slug, "thumbs") && !exists(LAYDIR "/racing.toml")
          && exists(LAYDIR "/thumbs.toml"));
    CHECK(touch_layout_rename(LAYDIR, "thumbs", "THUMBS", slug, sizeof slug, err, sizeof err) == 0
          && !strcmp(slug, "thumbs"));
    CHECK(touch_layout_load(LAYDIR, "thumbs", &f, err, sizeof err) == TOUCH_LAYOUT_OK
          && !strcmp(f.name, "THUMBS"));
    CHECK(touch_layout_rename(LAYDIR, "thumbs", "\x01", slug, sizeof slug, err, sizeof err) < 0);
    CHECK(touch_layout_rename(LAYDIR, "broken", "Fixed", slug, sizeof slug, err, sizeof err) < 0);
    CHECK(touch_layout_delete(LAYDIR, "thumbs", err, sizeof err) == 0
          && !exists(LAYDIR "/thumbs.toml"));
    CHECK(touch_layout_delete(LAYDIR, "thumbs", err, sizeof err) < 0);
    CHECK(touch_layout_delete(LAYDIR, "../x", err, sizeof err) < 0);
    enhance_cfg_shutdown();
}

/* ---- the active layout ---- */

static int row_of(const struct enhance_touch_layout_row *r, int n, const char *slug)
{
    for (int i = 0; i < n; i++)
        if (r[i].kind == ENHANCE_TOUCH_LAY_SAVED && !strcmp(r[i].slug, slug))
            return i;
    return -1;
}

static void case_active(void)
{
    struct enhance_touch_layout_row r[16];
    struct xbox_touch_layout_def d;
    char msg[160];
    int n, i;

    /* A slug with no file: the default layout, the key kept. */
    fresh();
    defaults_file("touch.layout.start = [0.6, 0.1]\n");
    write_file(ROOT "/config/config.toml", "touch.active_layout = \"gone\"\n");
    CHECK(enhance_cfg_init(ROOT, NULL) >= 0);
    enhance_touch_start();
    CHECK(!strcmp(enhance_touch_active_name(), "Default"));
    xbox_TouchLayoutDefault(&d);
    d.c[xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_START)].x = 0.6f;
    d.c[xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_START)].y = 0.1f;
    CHECK(xbox_TouchLayoutEqual(&s_pub.layout, &d));
    CHECK(!strcmp(key_in(ROOT "/config/config.toml", "touch.active_layout"), "gone"));

    /* A saved one: in force with its labels filled; listed and marked. */
    write_file(LAYDIR "/racing.toml", k_racing);
    enhance_cfg_init(ROOT, NULL);
    enhance_cfg_patch(enhance_cfg_user_path(), (const char *[]){ "touch.active_layout" },
                      (const char *[]){ "\"racing\"" }, 1, msg, sizeof msg);
    enhance_touch_start();
    CHECK(!strcmp(enhance_touch_active_name(), "Racing \"thumbs\"") && s_pub.layout.n == 5);
    /* "Free camera on and off" cut at a word to fit 15 bytes. */
    CHECK(!strcmp(s_pub.layout.c[2].label, "Free camera on"));
    n = enhance_touch_layouts(r, 16);
    CHECK(n == 2 && r[0].kind == ENHANCE_TOUCH_LAY_DEFAULT && !r[0].active && r[1].active);

    /* Load Default: the key removed, the default in force. */
    CHECK(enhance_touch_load(&r[0], msg, sizeof msg) == 0 && xbox_TouchLayoutEqual(&s_pub.layout, &d));
    CHECK(!*key_in(ROOT "/config/config.toml", "touch.active_layout"));
    /* Duplicate the Default; load it; rename it while active; delete it. */
    CHECK(enhance_touch_duplicate(&r[0], msg, sizeof msg) == 0);
    n = enhance_touch_layouts(r, 16);
    i = row_of(r, n, "default-copy");
    CHECK(i >= 0 && !strcmp(r[i].name, "Default copy"));
    CHECK(i >= 0 && enhance_touch_load(&r[i], msg, sizeof msg) == 0);
    CHECK(!strcmp(enhance_touch_active_name(), "Default copy"));
    CHECK(i >= 0 && enhance_touch_rename(&r[i], "My thumbs", msg, sizeof msg) == 0);
    CHECK(!strcmp(key_in(ROOT "/config/config.toml", "touch.active_layout"), "my-thumbs"));
    n = enhance_touch_layouts(r, 16);
    i = row_of(r, n, "my-thumbs");
    CHECK(i >= 0 && r[i].active && !strcmp(enhance_touch_active_name(), "My thumbs"));
    CHECK(enhance_touch_rename(&r[0], "X", msg, sizeof msg) < 0);   /* Default */
    CHECK(i >= 0 && enhance_touch_delete(&r[i], msg, sizeof msg) == 0);
    CHECK(!strcmp(enhance_touch_active_name(), "Default"));
    CHECK(!*key_in(ROOT "/config/config.toml", "touch.active_layout"));

    /* The env forces it: Load refuses. */
    recomp_env_set(RENV_TOUCH_LAYOUT, "racing");
    enhance_cfg_init(ROOT, NULL);
    enhance_touch_start();
    CHECK(enhance_touch_layout_forced() && !strcmp(enhance_touch_active_name(), "Racing \"thumbs\""));
    n = enhance_touch_layouts(r, 16);
    CHECK(enhance_touch_load(&r[0], msg, sizeof msg) < 0 && !strcmp(msg, "Set by RECOMP_TOUCH_LAYOUT"));
    recomp_env_set(RENV_TOUCH_LAYOUT, NULL);
    enhance_cfg_shutdown();
}

/* Done through the editor's glue, as the menu's poll sees it: the window
 * thread's sync is run here by hand. */
static void done_with(const struct xbox_touch_layout_def *work)
{
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    struct xbox_touch_editor *e;
    struct xbox_touch_rect t;
    CHECK(enhance_touch_edit_begin() == 0);
    xbox_TouchEditSync(&a, 0);
    e = xbox_TouchEditor();
    e->work = *work;
    t = xbox_touch_edit_tool(e, XBOX_TOUCH_TB_DONE);
    xbox_touch_edit_down(e, 1, t.x, t.y);
    xbox_touch_edit_up(e, 1, t.x, t.y);
    xbox_TouchEditSync(&a, 0);
    CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_END);
    xbox_TouchEditSync(&a, 0);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE);
}

static void case_migrate(void)
{
    struct xbox_touch_layout_def w;
    char *t;

    /* Custom from both user files: listed, in force, and Done saves it as
     * Layout 1, sets the key and moves the keys out of each file. */
    fresh();
    defaults_file("touch.layout.back = [0.4, 0.1]\n");
    write_file(ROOT "/config/config.toml",
               "# mine\nrender.scale = 2\ntouch.layout.start = [0.6, 0.1, 60]\n"
               "touch.hide = [\"white\"]\n");
    write_file(ROOT "/TITLE/config.toml", "touch.layout.black = [0.8, 0.2]\n");
    CHECK(enhance_cfg_init(ROOT, "TITLE") >= 0);
    enhance_touch_start();
    CHECK(!strcmp(enhance_touch_active_name(), "Custom (config.toml)"));
    CHECK(xbox_TouchLayoutFind(&s_pub.layout, XBOX_TOUCH_IN_WHITE) < 0);
    {
        struct enhance_touch_layout_row r[4];
        CHECK(enhance_touch_layouts(r, 4) == 2 && r[1].kind == ENHANCE_TOUCH_LAY_CUSTOM && r[1].active);
    }
    w = s_pub.layout;
    w.c[0].size = 160;
    done_with(&w);
    CHECK(!strcmp(enhance_touch_active_name(), "Layout 1") && exists(LAYDIR "/layout-1.toml"));
    CHECK(strstr(s_toast, "Saved as Layout 1") != NULL);
    /* The title file is the user path here: it holds the key now. */
    CHECK(!has_legacy(ROOT "/TITLE/config.toml") && !has_legacy(ROOT "/config/config.toml"));
    CHECK(!strcmp(key_in(ROOT "/TITLE/config.toml", "touch.active_layout"), "layout-1"));
    t = read_file(ROOT "/config/config.toml");
    CHECK(t && strstr(t, "render.scale = 2") && strstr(t, "# mine"));
    free(t);
    /* A second Done overwrites Layout 1. */
    w.c[0].size = 150;
    done_with(&w);
    CHECK(!strcmp(enhance_touch_active_name(), "Layout 1") && !exists(LAYDIR "/layout-2.toml"));
    {
        static struct touch_layout_file f;
        CHECK(touch_layout_load(LAYDIR, "layout-1", &f, NULL, 0) == TOUCH_LAYOUT_OK
              && f.def.c[0].size == 150);
    }
    /* With a saved layout active, legacy keys are ignored, not migrated. */
    write_file(ROOT "/config/config.toml", "touch.layout.start = [0.6, 0.1]\n");
    enhance_cfg_init(ROOT, "TITLE");
    enhance_touch_start();
    CHECK(!strcmp(enhance_touch_active_name(), "Layout 1"));
    CHECK(has_legacy(ROOT "/config/config.toml") == 1);

    /* A failed write keeps the keys: the folder's place is a file. */
    fresh();
    remove(LAYDIR);
    rmdir(LAYDIR);
    write_file(LAYDIR, "not a folder\n");
    write_file(ROOT "/config/config.toml", "touch.layout.start = [0.6, 0.1]\n");
    CHECK(enhance_cfg_init(ROOT, NULL) >= 0);
    enhance_touch_start();
    {
        struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
        struct xbox_touch_editor *e;
        struct xbox_touch_rect r;
        CHECK(enhance_touch_edit_begin() == 0);
        xbox_TouchEditSync(&a, 0);
        e = xbox_TouchEditor();
        e->work.c[0].size = 100;
        r = xbox_touch_edit_tool(e, XBOX_TOUCH_TB_DONE);
        xbox_touch_edit_down(e, 1, r.x, r.y);
        xbox_touch_edit_up(e, 1, r.x, r.y);
        xbox_TouchEditSync(&a, 0);
        CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_NONE && enhance_touch_editing());
        CHECK(strstr(s_toast, "Could not save") != NULL);
        xbox_TouchEditSync(&a, 0);
        CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT);
        enhance_touch_edit_cancel();
        xbox_TouchEditSync(&a, 0);
        /* Cancel with a change asks; the bar's Discard (DONE) closes. */
        enhance_touch_edit_command(XBOX_TOUCH_EC_DONE, 0, 0);
        xbox_TouchEditSync(&a, 0);
        CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_END);
        xbox_TouchEditSync(&a, 0);
    }
    CHECK(has_legacy(ROOT "/config/config.toml") == 1
          && !*key_in(ROOT "/config/config.toml", "touch.active_layout"));
    remove(LAYDIR);
    enhance_cfg_shutdown();
}

/* RECOMP_CONFIG=none: nothing listed but Default, Done applies for the
 * run only. */
static void case_none(void)
{
    struct enhance_touch_layout_row r[4];
    struct xbox_touch_layout_def w;
    fresh();
    recomp_env_set(RENV_CONFIG, "none");
    enhance_cfg_init(ROOT, NULL);
    enhance_touch_start();
    CHECK(!enhance_touch_layouts_ok() && enhance_touch_layouts(r, 4) == 1);
    w = s_pub.layout;
    w.c[0].size = 120;
    done_with(&w);
    CHECK(s_pub.layout.c[0].size == 120 && !strcmp(s_toast, "Not saved: no config folder"));
    CHECK(!exists(ROOT "/config/config.toml") && !exists(LAYDIR "/layout-1.toml"));
    recomp_env_set(RENV_CONFIG, NULL);
    enhance_cfg_shutdown();
}

/* Save as new while the ring is full: the Replace and its fallback RESUME
 * are both refused, so the editor stays AWAY (no drawing, no finger, and
 * CANCEL ignored). The poll owes the RESUME and sends it once the window
 * drains the ring; after that Cancel closes the edit. */
static void case_resume(void)
{
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    struct xbox_touch_edit_cmdv c;
    struct xbox_touch_editor *e;
    struct xbox_touch_rect t;
    char msg[128];
    int pushed = 0;
    fresh();
    CHECK(enhance_cfg_init(ROOT, NULL) >= 0);
    enhance_touch_start();
    CHECK(enhance_touch_edit_begin() == 0);
    xbox_TouchEditSync(&a, 0);
    e = xbox_TouchEditor();
    t = xbox_touch_edit_tool(e, XBOX_TOUCH_TB_LAYOUTS);
    xbox_touch_edit_down(e, 1, t.x, t.y);
    xbox_touch_edit_up(e, 1, t.x, t.y);
    xbox_TouchEditSync(&a, 0);
    CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_LAYOUTS);
    CHECK(e->state == XBOX_TOUCH_EDIT_AWAY);
    /* REBASE leaves the editor AWAY: work and base are the same here. */
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_REBASE;
    while (xbox_TouchEditCommand(&c) == 0 && pushed < 100)
        pushed++;
    CHECK(pushed < 100);
    CHECK(enhance_touch_save_as_new("Mine", msg, sizeof msg) == 0);
    CHECK(exists(LAYDIR "/mine.toml") && !strcmp(enhance_touch_active_name(), "Mine"));
    xbox_TouchEditSync(&a, 0);
    CHECK(e->state == XBOX_TOUCH_EDIT_AWAY);   /* both refused: still away */
    CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_NONE);
    xbox_TouchEditSync(&a, 0);
    CHECK(e->state == XBOX_TOUCH_EDIT_EDIT);   /* the owed RESUME landed */
    CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_NONE);
    xbox_TouchEditSync(&a, 0);
    CHECK(e->state == XBOX_TOUCH_EDIT_EDIT);   /* sent once, not every frame */
    enhance_touch_edit_cancel();
    xbox_TouchEditSync(&a, 0);
    CHECK(enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_END && !enhance_touch_editing());
    xbox_TouchEditSync(&a, 0);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE);
    enhance_cfg_shutdown();
}

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "file"))
        case_file();
    else if (!strcmp(c, "folder"))
        case_folder();
    else if (!strcmp(c, "active"))
        case_active();
    else if (!strcmp(c, "migrate"))
        case_migrate();
    else if (!strcmp(c, "none"))
        case_none();
    else if (!strcmp(c, "resume"))
        case_resume();
    else {
        fprintf(stderr, "usage: touch_layout_test file|folder|active|migrate|none|resume\n");
        return 2;
    }
    printf("touch_layout %s: %d checks, %s\n", c, s_checks, s_fail ? "FAIL" : "ok");
    return s_fail;
}
