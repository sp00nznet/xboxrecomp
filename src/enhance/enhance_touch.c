/*
 * enhance_touch.c - [touch] into the touch controls (enhance_touch.h; cat
 * openspec touch-controls D3, D7, D9, and touch-layout-editor D3, D6,
 * D7).
 *
 * The config is built once at init and published to src/input (touch.h),
 * which the window's thread and the input core read; the menu's rows and
 * the layout editor build a new one and publish it again. Nothing here
 * runs per frame but enhance_touch_edit_poll while an edit is open.
 *
 * Three layouts can be in force: the game's Default (the built-in list
 * with config.default.toml's touch.layout and touch.hide keys), Custom
 * (the same keys in a user file, over Default, as before the editor) and
 * a saved file named by touch.active_layout.
 */
#include "enhance_touch.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_touch_layout.h"
#include "recomp_cfg.h"
#include "touch.h"
#include "touch_edit.h"
#include "nv2a_overlay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOGP "[TOUCH] "
#define USER_FILES 2        /* enhance_cfg_file 0 (title) and 1 (config.toml) */
#define DEFAULTS_FILE 2

static const char *const k_controls[] = { "auto", "on", "off", NULL };

/* The config in force: the one writer is the init thread, then the menu's
 * (under its lock); src/input keeps its own published copy. */
static struct xbox_touch_config s_cfg;
static int s_have;

/* The layouts (D3). s_custom is meaningful while s_has_custom. */
static struct xbox_touch_layout_def s_deflt, s_custom;
static int s_has_custom;
static int s_kind = ENHANCE_TOUCH_LAY_DEFAULT;
static char s_slug[TOUCH_LAYOUT_NAME_MAX + 1], s_name[TOUCH_LAYOUT_NAME_MAX + 1];

/* The edit (D6): what the editor was given as saved (base), and the work
 * of its last Layouts or Add result, for the menu's dialogs. */
static int s_editing;
static struct xbox_touch_layout_def s_ed_base, s_ed_work;
/* A RESUME the full ring refused: the editor sits AWAY, drawing nothing,
 * taking no finger and ignoring CANCEL, until one lands. The poll sends
 * it again each frame. */
static int s_resume_owed;

/* The rows may be read before the start (a test's menu): the defaults. */
static void have(void)
{
    if (!s_have) {
        xbox_TouchConfigDefaults(&s_cfg);
        xbox_TouchLayoutDefault(&s_deflt);
        s_have = 1;
    }
}

static void menu_button(void)
{
    enhance_actions_request_menu("touch");
}

/* The window thread, on a press and a release of an action button. The
 * name is looked up each time: a press is rare, and a mod turned on or
 * off since the publish is then seen at once. */
static void action_button(const char *name, int down)
{
    enhance_action_touch(enhance_action_find(name), down);
}

static void refuse(const recomp_cfg *f, const char *key, const char *why)
{
    int line = f ? recomp_cfg_line(f, key) : 0;
    if (line > 0)
        fprintf(stderr, LOGP "config error: %s:%d: %s\n", recomp_cfg_name(f), line, why);
    else
        fprintf(stderr, LOGP "config error: %s: %s\n", key, why);
}

static int legacy_key(const char *key)
{
    return key && (!strncmp(key, "touch.layout.", 13) || !strcmp(key, "touch.hide"));
}

/* touch.layout.<control> from files lo..2: the highest file whose entry is
 * good wins, so a player's bad entry leaves the game's (or the code's)
 * place in force. Logs refusals only when log is set (each file is read
 * twice: for Default, then for Custom). */
static int read_place(struct xbox_touch_layout_def *d, int control, int lo, int log)
{
    char key[64], err[160];
    snprintf(key, sizeof key, "touch.layout.%s", xbox_TouchTargetName(control));
    if (!enhance_cfg_lookup(key))
        return 0;
    for (int i = lo; i < 3; i++) {
        const recomp_cfg *f = enhance_cfg_file(i);
        double v[3];
        size_t n;
        if (!f || recomp_cfg_type_of(f, key) == RCFG_NONE)
            continue;
        n = recomp_cfg_array_len(f, key);
        if (recomp_cfg_type_of(f, key) != RCFG_ARRAY || n > 3) {
            if (log)
                refuse(f, key, "want [x, y] or [x, y, size]");
            continue;
        }
        for (size_t k = 0; k < n; k++) {
            recomp_cfg_type t = recomp_cfg_array_type(f, key, k);
            v[k] = t == RCFG_INT || t == RCFG_FLOAT ? recomp_cfg_array_float(f, key, k, 0) : -1;
        }
        if (xbox_TouchParsePlace(d, xbox_TouchTargetName(control), v, (int)n, err, sizeof err) == 0)
            return 1;
        if (log)
            refuse(f, key, err);
    }
    return 0;
}

/* A touch.layout key that names no control (a typo) is refused, not left
 * as a silent no-op. */
static void unknown_places(void)
{
    static const char pre[] = "touch.layout.";
    for (int i = 0; i < 3; i++) {
        const recomp_cfg *f = enhance_cfg_file(i);
        size_t n = f ? recomp_cfg_count(f) : 0;
        for (size_t k = 0; k < n; k++) {
            const char *key = recomp_cfg_key_at(f, k);
            int t;
            if (!key || strncmp(key, pre, sizeof pre - 1))
                continue;
            t = xbox_TouchTargetFromName(key + sizeof pre - 1);
            if (t < 0 || t >= XBOX_TOUCH_COUNT) {
                char why[96];
                snprintf(why, sizeof why, "unknown control '%s'", key + sizeof pre - 1);
                refuse(f, key, why);
            }
        }
    }
}

/* touch.hide from the highest of files lo..2 that holds it. */
static void read_hide(struct xbox_touch_layout_def *d, int lo, int log)
{
    const recomp_cfg *f = NULL;
    size_t n;
    char err[160];
    for (int i = lo; i < 3 && !f; i++)
        if (enhance_cfg_file(i) && recomp_cfg_type_of(enhance_cfg_file(i), "touch.hide") != RCFG_NONE)
            f = enhance_cfg_file(i);
    if (!f)
        return;
    (void)enhance_cfg_lookup("touch.hide");
    if (recomp_cfg_type_of(f, "touch.hide") != RCFG_ARRAY) {
        if (log)
            refuse(f, "touch.hide", "want an array of control names");
        return;
    }
    n = recomp_cfg_array_len(f, "touch.hide");
    for (size_t i = 0; i < n; i++) {
        const char *name = recomp_cfg_array_string(f, "touch.hide", i, NULL);
        if ((!name || xbox_TouchParseHide(d, name, err, sizeof err) < 0) && log)
            refuse(f, "touch.hide", name ? err : "want control names (strings)");
    }
}

/* The legacy keys over the built-in list, from files lo..2; the number of
 * controls moved. */
static int legacy_def(struct xbox_touch_layout_def *d, int lo, int log)
{
    int moved = 0;
    xbox_TouchLayoutDefault(d);
    read_hide(d, lo, log);
    for (int t = 0; t < XBOX_TOUCH_COUNT; t++)
        moved += read_place(d, t, lo, log);
    return moved;
}

/* Whether user file i holds a legacy key. */
static int file_has_legacy(int i)
{
    const recomp_cfg *f = enhance_cfg_file(i);
    size_t n = f ? recomp_cfg_count(f) : 0;
    for (size_t k = 0; k < n; k++)
        if (legacy_key(recomp_cfg_key_at(f, k)))
            return 1;
    return 0;
}

/* An action's label for its button: the action's own, cut at a word to
 * fit 15 bytes. Empty when the run has no such action: the button is then
 * not drawn (touch.h). */
static void fill_labels(struct xbox_touch_layout_def *d)
{
    for (int i = 0; i < d->n; i++) {
        struct xbox_touch_ctl *c = &d->c[i];
        const char *l;
        size_t n;
        if (c->input != XBOX_TOUCH_IN_ACTION)
            continue;
        l = enhance_action_label(enhance_action_find(c->action));
        c->label[0] = 0;
        if (!l)
            continue;
        n = strlen(l);
        if (n >= sizeof c->label) {
            n = sizeof c->label - 1;
            while (n > 0 && l[n] != ' ')
                n--;
            if (!n)
                n = sizeof c->label - 1;
            while (n > 0 && ((unsigned char)l[n] & 0xC0) == 0x80)
                n--;   /* never half a UTF-8 character */
        }
        memcpy(c->label, l, n);
        c->label[n] = 0;
    }
}

static void publish(const struct xbox_touch_layout_def *d)
{
    s_cfg.layout = *d;
    fill_labels(&s_cfg.layout);
    xbox_TouchSetConfig(&s_cfg);
}

static void arm(void)
{
    if (!s_cfg.enabled || nv2a_overlay_layer_armed(NV2A_OVL_TOUCH))
        return;
    /* 1080 lines, as the other arms: the atlas follows the display. */
    if (nv2a_overlay_arm(1u << NV2A_OVL_TOUCH, 1080) < 0)
        fprintf(stderr, LOGP "the overlay did not arm; the controller notice stays\n");
}

static void set_builtin(void)
{
    s_kind = s_has_custom ? ENHANCE_TOUCH_LAY_CUSTOM : ENHANCE_TOUCH_LAY_DEFAULT;
    s_slug[0] = 0;
    snprintf(s_name, sizeof s_name, "%s",
             s_has_custom ? "Custom (config.toml)" : "Default");
}

/* touch.active_layout: the def it names, or the built-in one. */
static const struct xbox_touch_layout_def *read_active(void)
{
    static struct touch_layout_file f;
    const char *slug = enhance_cfg_string("touch.active_layout", "");
    char dir[1024];

    set_builtin();
    if (!slug || !*slug)
        return s_has_custom ? &s_custom : &s_deflt;
    if (!touch_layout_dir(dir, sizeof dir) || touch_layout_load(dir, slug, &f, NULL, 0) < 0
        || f.state == TOUCH_LAYOUT_BROKEN) {
        /* The key stays, so a restored file comes back. */
        fprintf(stderr, LOGP "layout '%s' not found: the %s layout\n", slug,
                s_has_custom ? "touch.layout keys'" : "default");
        return s_has_custom ? &s_custom : &s_deflt;
    }
    for (int i = 0; i < USER_FILES; i++)
        if (file_has_legacy(i))
            fprintf(stderr, LOGP "touch.layout.* in %s ignored: layout '%s' is active\n",
                    recomp_cfg_name(enhance_cfg_file(i)), slug);
    s_kind = ENHANCE_TOUCH_LAY_SAVED;
    snprintf(s_slug, sizeof s_slug, "%s", slug);
    snprintf(s_name, sizeof s_name, "%s", f.name);
    return &f.def;
}

void enhance_touch_start(void)
{
    double v;
    int clamped, moved;
    const struct xbox_touch_layout_def *d;

    xbox_TouchConfigDefaults(&s_cfg);
    s_have = 1;
    s_cfg.mode = enhance_cfg_choice("touch.controls", k_controls, XBOX_TOUCH_MODE_AUTO);
    s_cfg.enabled = xbox_TouchModeResolve(s_cfg.mode);
    v = enhance_cfg_float("touch.opacity", XBOX_TOUCH_OPACITY_DEF);
    s_cfg.opacity = xbox_TouchClampOpacity(v, &clamped);
    if (clamped)
        fprintf(stderr, LOGP "touch.opacity=%g held to %g (0.1..1.0)\n", v, s_cfg.opacity);
    v = enhance_cfg_float("touch.scale", XBOX_TOUCH_SCALE_DEF);
    s_cfg.scale = xbox_TouchClampScale(v, &clamped);
    if (clamped)
        fprintf(stderr, LOGP "touch.scale=%g held to %g (0.5..2.0)\n", v, s_cfg.scale);
    /* Default from the defaults file alone, quietly: its refusals are
     * logged once, with the user files' below. */
    legacy_def(&s_deflt, DEFAULTS_FILE, 0);
    s_has_custom = file_has_legacy(0) || file_has_legacy(1);
    moved = legacy_def(&s_custom, 0, 1);
    unknown_places();
    enhance_cfg_mark_read_prefix("touch.layout");
    d = read_active();
    xbox_TouchSetMenuFn(menu_button);
    xbox_TouchSetActionFn(action_button);
    arm();
    publish(d);
    /* Said when on or set, so a desktop's stock start line stays as it was. */
    if (s_cfg.enabled || enhance_cfg_source_of("touch.controls") != ENHANCE_SRC_DEFAULT
        || s_kind != ENHANCE_TOUCH_LAY_DEFAULT)
        fprintf(stderr, LOGP "touch.controls=%s (%s): opacity %.2f, scale %.2f, %d controls"
                " (%s)%s\n", xbox_TouchModeName(s_cfg.mode), s_cfg.enabled ? "on" : "off",
                s_cfg.opacity, s_cfg.scale, s_cfg.layout.n, s_name,
                s_kind == ENHANCE_TOUCH_LAY_CUSTOM && moved ? ", from touch.layout keys" : "");
}

void enhance_touch_set(const char *key, const char *value)
{
    int clamped;
    if (!key || !value)
        return;
    have();
    if (!strcmp(key, "touch.controls")) {
        int m = xbox_TouchModeFromName(value);
        if (m < 0)
            return;
        s_cfg.mode = m;
        s_cfg.enabled = xbox_TouchModeResolve(m);
        /* On from the menu: the menu runs, so the atlas has the symbols. */
        arm();
    } else if (!strcmp(key, "touch.opacity")) {
        s_cfg.opacity = xbox_TouchClampOpacity(atof(value), &clamped);
    } else if (!strcmp(key, "touch.scale")) {
        s_cfg.scale = xbox_TouchClampScale(atof(value), &clamped);
    } else {
        return;
    }
    xbox_TouchSetConfig(&s_cfg);
}

void enhance_touch_set_tilt(int on)
{
    have();
    if (s_cfg.tilt == !!on)
        return;
    s_cfg.tilt = !!on;
    xbox_TouchSetConfig(&s_cfg);
}

const char *enhance_touch_get(const char *key, char *buf, size_t n)
{
    if (!key)
        return NULL;
    have();
    if (!strcmp(key, "touch.controls"))
        snprintf(buf, n, "%s", xbox_TouchModeName(s_cfg.mode));
    else if (!strcmp(key, "touch.opacity"))
        snprintf(buf, n, "%g", (double)s_cfg.opacity);
    else if (!strcmp(key, "touch.scale"))
        snprintf(buf, n, "%g", (double)s_cfg.scale);
    else if (!strcmp(key, "touch.active_layout"))
        snprintf(buf, n, "%s", s_name[0] ? s_name : "Default");
    else
        return NULL;
    return buf;
}

/* ── the layouts (D3, D11) ─────────────────────────────────────────── */

int enhance_touch_layouts_ok(void)
{
    char dir[1024];
    return touch_layout_dir(dir, sizeof dir);
}

int enhance_touch_layout_forced(void)
{
    return enhance_cfg_source_of("touch.active_layout") == ENHANCE_SRC_ENV;
}

const char *enhance_touch_active_name(void)
{
    have();
    return s_name[0] ? s_name : "Default";
}

int enhance_touch_layouts(struct enhance_touch_layout_row *out, int cap)
{
    static struct touch_layout_entry e[TOUCH_LAYOUT_LIST_MAX];
    char dir[1024];
    int n = 0, m;
    have();
    if (cap <= 0)
        return 0;
    memset(&out[n], 0, sizeof out[n]);
    out[n].kind = ENHANCE_TOUCH_LAY_DEFAULT;
    snprintf(out[n].name, sizeof out[n].name, "Default");
    out[n].active = s_kind == ENHANCE_TOUCH_LAY_DEFAULT;
    n++;
    if (s_has_custom && n < cap) {
        memset(&out[n], 0, sizeof out[n]);
        out[n].kind = ENHANCE_TOUCH_LAY_CUSTOM;
        snprintf(out[n].name, sizeof out[n].name, "Custom (config.toml)");
        out[n].active = s_kind == ENHANCE_TOUCH_LAY_CUSTOM;
        n++;
    }
    if (!touch_layout_dir(dir, sizeof dir))
        return n;
    m = touch_layout_list(dir, e, TOUCH_LAYOUT_LIST_MAX);
    for (int i = 0; i < m && n < cap; i++, n++) {
        memset(&out[n], 0, sizeof out[n]);
        out[n].kind = ENHANCE_TOUCH_LAY_SAVED;
        out[n].state = e[i].state;
        snprintf(out[n].name, sizeof out[n].name, "%s", e[i].name);
        snprintf(out[n].slug, sizeof out[n].slug, "%s", e[i].slug);
        out[n].active = s_kind == ENHANCE_TOUCH_LAY_SAVED && !strcmp(s_slug, e[i].slug);
    }
    return n;
}

/* A row's def: 0, or -1 for a broken or missing file. */
static int row_def(const struct enhance_touch_layout_row *r, struct xbox_touch_layout_def *d,
                   char *name, size_t nn)
{
    static struct touch_layout_file f;
    char dir[1024];
    if (r->kind == ENHANCE_TOUCH_LAY_DEFAULT) {
        *d = s_deflt;
    } else if (r->kind == ENHANCE_TOUCH_LAY_CUSTOM) {
        *d = s_custom;
    } else {
        if (!touch_layout_dir(dir, sizeof dir) || touch_layout_load(dir, r->slug, &f, NULL, 0) < 0
            || f.state == TOUCH_LAYOUT_BROKEN)
            return -1;
        *d = f.def;
    }
    /* Labels now, not only at publish: the editor is handed this def, and
     * an action button with no label is neither drawn nor hit there. */
    fill_labels(d);
    if (name)
        snprintf(name, nn, "%s", r->name);
    return 0;
}

/* touch.active_layout in the user file: slug, or removed for "" (D3,
 * differences only). Not a menu slot: it is written at once. */
static int set_active_key(const char *slug, char *msg, size_t n)
{
    const char *path = enhance_cfg_user_path();
    const char *key = "touch.active_layout";
    char val[2 * TOUCH_LAYOUT_NAME_MAX + 8], err[256];
    const char *v = NULL;
    if (!path)
        return 0;
    if (slug && *slug) {
        if (!recomp_cfg_quote(slug, val, sizeof val))
            return -1;
        v = val;
    }
    if (enhance_cfg_patch(path, &key, &v, 1, err, sizeof err) != 0) {
        fprintf(stderr, LOGP "cannot set touch.active_layout: %s\n", err);
        snprintf(msg, n, "Could not save the active layout");
        return -1;
    }
    return 0;
}

/* Custom's keys out of the user files, now that a file holds them (D3). */
static void migrate(const char *name)
{
    for (int i = 0; i < USER_FILES; i++) {
        const recomp_cfg *f = enhance_cfg_file(i);
        const char *keys[64], *vals[64];
        char path[1024], err[256];
        size_t n = 0, cnt = f ? recomp_cfg_count(f) : 0;
        if (!f)
            continue;
        for (size_t k = 0; k < cnt && n < 64; k++) {
            const char *key = recomp_cfg_key_at(f, k);
            if (legacy_key(key)) {
                keys[n] = key;
                vals[n++] = NULL;
            }
        }
        if (!n)
            continue;
        /* The patch swaps f's copy: the key strings must outlive it. */
        {
            char kbuf[64][64];
            for (size_t k = 0; k < n; k++) {
                snprintf(kbuf[k], sizeof kbuf[k], "%s", keys[k]);
                keys[k] = kbuf[k];
            }
            snprintf(path, sizeof path, "%s", recomp_cfg_name(f));
            if (enhance_cfg_patch(path, keys, vals, n, err, sizeof err) != 0)
                fprintf(stderr, LOGP "migration of %s failed (the keys stay): %s\n", path, err);
            else
                fprintf(stderr, LOGP "migrated %zu touch.layout/hide keys from %s into layout"
                        " '%s'\n", n, path, name);
        }
    }
    s_has_custom = file_has_legacy(0) || file_has_legacy(1);
}

static void make_active(int kind, const char *slug, const char *name)
{
    s_kind = kind;
    snprintf(s_slug, sizeof s_slug, "%s", slug ? slug : "");
    snprintf(s_name, sizeof s_name, "%s", name);
}

int enhance_touch_load(const struct enhance_touch_layout_row *r, char *msg, size_t n)
{
    struct xbox_touch_layout_def d;
    char name[TOUCH_LAYOUT_NAME_MAX + 1];
    have();
    if (enhance_touch_layout_forced()) {
        snprintf(msg, n, "Set by RECOMP_TOUCH_LAYOUT");
        return -1;
    }
    if ((r->kind == ENHANCE_TOUCH_LAY_SAVED && r->state != TOUCH_LAYOUT_OK
         && r->state != TOUCH_LAYOUT_NEWER)
        || row_def(r, &d, name, sizeof name) < 0) {
        snprintf(msg, n, "%s cannot be read", r->name);
        return -1;
    }
    if (s_editing) {
        /* The editor is AWAY on the Layouts view: it edits this one now.
         * The Replace goes first: refused, nothing has moved, and Done
         * cannot write the old layout's work into this one's file. */
        if (xbox_TouchEditReplace(&d, &d) < 0) {
            snprintf(msg, n, "The editor is busy; try again");
            return -1;
        }
        s_ed_base = s_ed_work = d;
        make_active(r->kind, r->slug, name);
        if (set_active_key(r->kind == ENHANCE_TOUCH_LAY_SAVED ? r->slug : "", msg, n) < 0) {
            /* The editor holds it already: in force for this run only. */
            snprintf(msg, n, "Loaded %s (not kept for the next start)", name);
            return 0;
        }
        snprintf(msg, n, "Loaded %s", name);
        return 0;
    }
    if (set_active_key(r->kind == ENHANCE_TOUCH_LAY_SAVED ? r->slug : "", msg, n) < 0)
        return -1;
    make_active(r->kind, r->slug, name);
    publish(&d);
    snprintf(msg, n, "Loaded %s", name);
    return 0;
}

/* Write def as a new layout under name (a free slug); 0 with slug set. */
static int save_new(const struct xbox_touch_layout_def *d, const char *name, char *slug,
                    size_t sn, char *msg, size_t n)
{
    char dir[1024], err[256];
    if (!touch_layout_dir(dir, sizeof dir)) {
        snprintf(msg, n, "Layouts need a config folder");
        return -1;
    }
    if (!shader_profile_name_ok(name)) {
        snprintf(msg, n, "Not a layout name");
        return -1;
    }
    touch_layout_slug_free(dir, name, slug, sn);
    if (touch_layout_save(dir, slug, name, d, err, sizeof err) < 0) {
        fprintf(stderr, LOGP "%s\n", err);
        snprintf(msg, n, "Could not save %s", name);
        return -1;
    }
    return 0;
}

int enhance_touch_duplicate(const struct enhance_touch_layout_row *r, char *msg, size_t n)
{
    struct xbox_touch_layout_def d;
    char name[TOUCH_LAYOUT_NAME_MAX + 1], slug[TOUCH_LAYOUT_NAME_MAX + 1];
    have();
    if (row_def(r, &d, NULL, 0) < 0) {
        snprintf(msg, n, "%s cannot be read", r->name);
        return -1;
    }
    /* "<name> copy", cut to fit at a character boundary. */
    {
        size_t l = strlen(r->name), room = TOUCH_LAYOUT_NAME_MAX - 5;
        if (l > room) {
            l = room;
            while (l > 0 && ((unsigned char)r->name[l] & 0xC0) == 0x80)
                l--;
        }
        snprintf(name, sizeof name, "%.*s copy", (int)l, r->name);
    }
    if (save_new(&d, name, slug, sizeof slug, msg, n) < 0)
        return -1;
    snprintf(msg, n, "Saved %s", name);
    return 0;
}

int enhance_touch_rename(const struct enhance_touch_layout_row *r, const char *name, char *msg,
                         size_t n)
{
    char dir[1024], err[256], slug[TOUCH_LAYOUT_NAME_MAX + 1];
    if (r->kind != ENHANCE_TOUCH_LAY_SAVED || !touch_layout_dir(dir, sizeof dir)) {
        snprintf(msg, n, "Only saved layouts can be renamed");
        return -1;
    }
    if (touch_layout_rename(dir, r->slug, name, slug, sizeof slug, err, sizeof err) < 0) {
        fprintf(stderr, LOGP "%s\n", err);
        snprintf(msg, n, "Could not rename %s", r->name);
        return -1;
    }
    if (s_kind == ENHANCE_TOUCH_LAY_SAVED && !strcmp(s_slug, r->slug)) {
        int kept = !strcmp(slug, r->slug) || set_active_key(slug, msg, n) == 0;
        make_active(ENHANCE_TOUCH_LAY_SAVED, slug, name);
        if (!kept) {
            /* The old slug's file is gone: the next start falls back to
             * the built-in layout until it is loaded again. */
            snprintf(msg, n, "Renamed to %s (load it again to keep it active)", name);
            return 0;
        }
    }
    snprintf(msg, n, "Renamed to %s", name);
    return 0;
}

int enhance_touch_delete(const struct enhance_touch_layout_row *r, char *msg, size_t n)
{
    char dir[1024], err[256];
    if (r->kind != ENHANCE_TOUCH_LAY_SAVED || !touch_layout_dir(dir, sizeof dir)) {
        snprintf(msg, n, "Only saved layouts can be deleted");
        return -1;
    }
    if (touch_layout_delete(dir, r->slug, err, sizeof err) < 0) {
        fprintf(stderr, LOGP "%s\n", err);
        snprintf(msg, n, "Could not delete %s", r->name);
        return -1;
    }
    /* The active one gone: the game's layout (or Custom) is in force. */
    if (s_kind == ENHANCE_TOUCH_LAY_SAVED && !strcmp(s_slug, r->slug)) {
        set_active_key("", msg, n);
        set_builtin();
        if (s_editing)
            s_ed_base = s_has_custom ? s_custom : s_deflt;
        else
            publish(s_has_custom ? &s_custom : &s_deflt);
    }
    snprintf(msg, n, "Deleted %s", r->name);
    return 0;
}

/* ── the editor (D6) ──────────────────────────────────────────────── */

int enhance_touch_editable(const char **why)
{
    const char *w = NULL;
    have();
    if (xbox_TouchState() == XBOX_TOUCH_VIS_OFF || !s_cfg.enabled)
        w = "Turn Touch controls on";
    else if (!nv2a_overlay_layer_armed(NV2A_OVL_TOUCH))
        w = "The touch overlay is not running";
    if (why)
        *why = w;
    return !w;
}

int enhance_touch_edit_begin(void)
{
    have();
    if (s_editing || !enhance_touch_editable(NULL))
        return -1;
    s_ed_base = s_ed_work = s_cfg.layout;
    if (xbox_TouchEditBegin(&s_cfg.layout, &s_cfg.layout, &s_deflt) < 0)
        return -1;
    s_editing = 1;
    s_resume_owed = 0;
    fprintf(stderr, LOGP "editing layout '%s'\n", s_name);
    return 0;
}

int enhance_touch_editing(void)
{
    return s_editing;
}

static void command(int cmd)
{
    struct xbox_touch_edit_cmdv c;
    memset(&c, 0, sizeof c);
    c.cmd = cmd;
    /* Sixteen slots, emptied every window frame: a full ring is a stalled
     * window, and the command would be stale by the time it ran. */
    if (xbox_TouchEditCommand(&c) < 0)
        fprintf(stderr, LOGP "editor command %d dropped: the ring is full\n", cmd);
}

/* RESUME, owed to the poll when the ring is full. */
static void resume(void)
{
    struct xbox_touch_edit_cmdv c;
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_RESUME;
    s_resume_owed = xbox_TouchEditCommand(&c) < 0;
}

void enhance_touch_edit_command(int cmd, int dx, int dy)
{
    struct xbox_touch_edit_cmdv c;
    if (!s_editing)
        return;
    memset(&c, 0, sizeof c);
    c.cmd = cmd;
    c.dx = dx;
    c.dy = dy;
    (void)xbox_TouchEditCommand(&c);
}

int enhance_touch_edit_add(int input, const char *action)
{
    struct xbox_touch_edit_cmdv c;
    if (!s_editing)
        return -1;
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_ADD;
    c.input = input;
    if (input == XBOX_TOUCH_IN_ACTION) {
        const char *l = enhance_action_label(enhance_action_find(action));
        struct xbox_touch_layout_def one;
        if (!action || !*action)
            return -1;
        snprintf(c.action, sizeof c.action, "%s", action);
        /* The label as fill_labels cuts it. */
        memset(&one, 0, sizeof one);
        one.n = 1;
        one.c[0].input = XBOX_TOUCH_IN_ACTION;
        snprintf(one.c[0].action, sizeof one.c[0].action, "%s", action);
        fill_labels(&one);
        snprintf(c.label, sizeof c.label, "%s", l ? one.c[0].label : "");
    }
    return xbox_TouchEditCommand(&c);
}

void enhance_touch_edit_resume(void)
{
    if (s_editing)
        resume();
}

int enhance_touch_edit_unsaved(void)
{
    return s_editing && !xbox_TouchLayoutEqual(&s_ed_work, &s_ed_base);
}

const char *enhance_touch_edit_name(void)
{
    return enhance_touch_active_name();
}

int enhance_touch_save_as_new(const char *name, char *msg, size_t n)
{
    char slug[TOUCH_LAYOUT_NAME_MAX + 1];
    int was_custom = s_kind == ENHANCE_TOUCH_LAY_CUSTOM, kept;
    have();
    if (!s_editing)
        return -1;
    if (save_new(&s_ed_work, name, slug, sizeof slug, msg, n) < 0)
        return -1;
    kept = set_active_key(slug, msg, n) == 0;
    if (kept && was_custom)
        migrate(name);
    make_active(ENHANCE_TOUCH_LAY_SAVED, slug, name);
    s_ed_base = s_ed_work;
    /* The editor goes on with this one, now saved. Refused (a full ring),
     * it still has the same work; RESUME brings it back from AWAY, or it
     * would draw nothing and take no finger. The same full ring may refuse
     * that too: the poll then sends it until it lands. Its base is the old
     * one, so Done saves again over this file, which is the same work. */
    if (xbox_TouchEditReplace(&s_ed_work, &s_ed_work) < 0)
        resume();
    if (kept)
        snprintf(msg, n, "Saved %s", name);
    else
        snprintf(msg, n, "Saved %s (not kept as active for the next start)", name);
    return 0;
}

/* Done (D11): overwrite a saved layout, or save Default's or Custom's
 * edit as "Layout N". 0 with msg the toast, -1 with msg the error. */
static int save_done(const struct xbox_touch_layout_def *d, char *msg, size_t n)
{
    char dir[1024], err[256], name[TOUCH_LAYOUT_NAME_MAX + 1], slug[TOUCH_LAYOUT_NAME_MAX + 1];
    char old[TOUCH_LAYOUT_NAME_MAX + 1] = "";
    int was_custom = s_kind == ENHANCE_TOUCH_LAY_CUSTOM, kept;
    if (!touch_layout_dir(dir, sizeof dir)) {
        publish(d);
        snprintf(msg, n, "Not saved: no config folder");
        return 0;
    }
    if (s_kind == ENHANCE_TOUCH_LAY_SAVED) {
        if (touch_layout_save(dir, s_slug, s_name, d, err, sizeof err) == 0) {
            publish(d);
            snprintf(msg, n, "Saved %s", s_name);
            return 0;
        }
        /* A newer build's file, or an I/O error: the work goes to a new
         * layout rather than being lost, and the toast says why. */
        fprintf(stderr, LOGP "could not update '%s': %s\n", s_name, err);
        snprintf(old, sizeof old, "%s", s_name);
    }
    touch_layout_free_name(dir, name, sizeof name);
    if (save_new(d, name, slug, sizeof slug, msg, n) < 0)
        return -1;
    kept = set_active_key(slug, msg, n) == 0;
    if (kept && was_custom)
        migrate(name);
    make_active(ENHANCE_TOUCH_LAY_SAVED, slug, name);
    publish(d);
    if (old[0])
        snprintf(msg, n, "Could not update %s; saved as %s", old, name);
    else if (!kept)
        snprintf(msg, n, "Saved as %s (not kept as active for the next start)", name);
    else
        snprintf(msg, n, "Saved as %s \xC2\xB7 rename it under Layouts", name);
    return 0;
}

/* The edit ends with nothing to save: the base is what plays. Load, Save
 * as new and Delete inside the editor move the base without a publish, and
 * a Done with no change or a Cancel must still put that one in force. */
static void close_edit(void)
{
    s_editing = 0;
    if (!xbox_TouchLayoutEqual(&s_ed_base, &s_cfg.layout))
        publish(&s_ed_base);
}

int enhance_touch_edit_poll(void)
{
    struct xbox_touch_layout_def d;
    char msg[128];
    int r;
    if (!s_editing)
        return ENHANCE_TOUCH_EDIT_NONE;
    if (s_resume_owed)
        resume();
    r = xbox_TouchEditResult(&d);
    switch (r) {
    case XBOX_TOUCH_ER_SAVE:
        if (save_done(&d, msg, sizeof msg) < 0) {
            nv2a_overlay_toast("%s", msg);
            resume();
            return ENHANCE_TOUCH_EDIT_NONE;
        }
        nv2a_overlay_toast("%s", msg);
        command(XBOX_TOUCH_EC_REBASE);
        command(XBOX_TOUCH_EC_END);
        s_editing = 0;
        return ENHANCE_TOUCH_EDIT_END;
    case XBOX_TOUCH_ER_CLOSE:
        command(XBOX_TOUCH_EC_END);
        close_edit();
        return ENHANCE_TOUCH_EDIT_END;
    case XBOX_TOUCH_ER_ADD:
        return ENHANCE_TOUCH_EDIT_ADD;
    case XBOX_TOUCH_ER_LAYOUTS:
        s_ed_work = d;
        return ENHANCE_TOUCH_EDIT_LAYOUTS;
    case XBOX_TOUCH_ER_FULL:
        nv2a_overlay_toast("The layout is full (32 controls, 48 buttons)");
        return ENHANCE_TOUCH_EDIT_NONE;
    default:
        break;
    }
    /* Turned off, or the window let the edit go (touch OFF mid-edit). */
    if (xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE) {
        close_edit();
        return ENHANCE_TOUCH_EDIT_END;
    }
    return ENHANCE_TOUCH_EDIT_NONE;
}

void enhance_touch_edit_cancel(void)
{
    if (s_editing)
        command(XBOX_TOUCH_EC_CANCEL);
}
