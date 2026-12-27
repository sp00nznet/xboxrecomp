/*
 * enhance_touch_layout.c - saved touch layouts (enhance_touch_layout.h;
 * openspec touch-layout-editor D3, D4).
 *
 * The editor owns these files: they are parsed whole and written whole,
 * so a comment or an unknown key a player adds by hand is not kept (the
 * header says so). The directory scan is this file's own: the shader
 * profiles' is private to shader_profile.c.
 */
#include "enhance_touch_layout.h"
#include "file_browser.h"
#include "enhance_cfg.h"
#include "recomp_cfg.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#endif

#define LOGP "[TOUCH] "
#define PATH_CAP 1024

static void seterr(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

/* ── the file's text ───────────────────────────────────────────────── */

static void skip(const char *file, const recomp_cfg *f, const char *key, const char *why)
{
    int line = recomp_cfg_line(f, key);
    if (line > 0)
        fprintf(stderr, LOGP "%s:%d: %s\n", file, line, why);
    else
        fprintf(stderr, LOGP "%s: %s: %s\n", file, key, why);
}

static int number(const recomp_cfg *f, const char *key, size_t i, double *out)
{
    recomp_cfg_type t = recomp_cfg_array_type(f, key, i);
    if (t != RCFG_INT && t != RCFG_FLOAT)
        return 0;
    *out = recomp_cfg_array_float(f, key, i, 0);
    return 1;
}

/* One [[control]]: 1 taken into c, 0 refused (logged). */
static int read_control(const recomp_cfg *f, const char *file, size_t n,
                        struct xbox_touch_ctl *c)
{
    char k[64], why[96];
    const char *name;
    double x, y;
    int input;

    memset(c, 0, sizeof *c);
    snprintf(k, sizeof k, "control.%zu.input", n);
    name = recomp_cfg_type_of(f, k) == RCFG_STRING ? recomp_cfg_string(f, k, NULL) : NULL;
    input = name ? xbox_TouchInputFromName(name) : -1;
    if (input < 0) {
        snprintf(why, sizeof why, "unknown input '%s': control skipped", name ? name : "");
        skip(file, f, recomp_cfg_type_of(f, k) == RCFG_NONE ? "control" : k, why);
        return 0;
    }
    c->input = (uint8_t)input;
    c->face = input == XBOX_TOUCH_IN_FACE ? 0xF : 0;

    snprintf(k, sizeof k, "control.%zu.at", n);
    if (recomp_cfg_type_of(f, k) != RCFG_ARRAY || recomp_cfg_array_len(f, k) != 2
        || !number(f, k, 0, &x) || !number(f, k, 1, &y) || !(x >= 0 && x <= 1)
        || !(y >= 0 && y <= 1)) {
        skip(file, f, k, "want at = [x, y] in 0..1: control skipped");
        return 0;
    }
    c->x = xbox_TouchQuantPos((float)x);
    c->y = xbox_TouchQuantPos((float)y);

    snprintf(k, sizeof k, "control.%zu.size", n);
    if (recomp_cfg_type_of(f, k) == RCFG_NONE) {
        c->size = xbox_TouchInputDefaultSize(input);
    } else {
        recomp_cfg_type t = recomp_cfg_type_of(f, k);
        double s = t == RCFG_INT || t == RCFG_FLOAT ? recomp_cfg_float(f, k, -1) : -1;
        if (!(s >= XBOX_TOUCH_SIZE_MIN && s <= XBOX_TOUCH_SIZE_MAX)) {
            skip(file, f, k, "want size in 24..400: control skipped");
            return 0;
        }
        c->size = xbox_TouchQuantSize((float)s);
    }

    snprintf(k, sizeof k, "control.%zu.action", n);
    if (recomp_cfg_type_of(f, k) != RCFG_NONE) {
        const char *a = recomp_cfg_string(f, k, NULL);
        if (input != XBOX_TOUCH_IN_ACTION) {
            skip(file, f, k, "action on an input that is no action: control skipped");
            return 0;
        }
        if (!a || !*a || strlen(a) >= sizeof c->action) {
            skip(file, f, k, "want an action's name: control skipped");
            return 0;
        }
        snprintf(c->action, sizeof c->action, "%s", a);
    } else if (input == XBOX_TOUCH_IN_ACTION) {
        snprintf(k, sizeof k, "control.%zu.input", n);
        skip(file, f, k, "an action needs action = \"<name>\": control skipped");
        return 0;
    }

    snprintf(k, sizeof k, "control.%zu.buttons", n);
    if (recomp_cfg_type_of(f, k) != RCFG_NONE) {
        size_t m = recomp_cfg_array_len(f, k);
        unsigned mask = 0;
        if (input != XBOX_TOUCH_IN_FACE || recomp_cfg_type_of(f, k) != RCFG_ARRAY) {
            skip(file, f, k, "buttons on an input that is no face: control skipped");
            return 0;
        }
        for (size_t i = 0; i < m; i++) {
            const char *b = recomp_cfg_array_string(f, k, i, NULL);
            int in = b ? xbox_TouchInputFromName(b) : -1;
            if (in < XBOX_TOUCH_IN_A || in > XBOX_TOUCH_IN_Y) {
                skip(file, f, k, "want buttons from \"a\", \"b\", \"x\", \"y\": control skipped");
                return 0;
            }
            mask |= 1u << (in - XBOX_TOUCH_IN_A);
        }
        if (!mask) {
            skip(file, f, k, "a face with no buttons: control skipped");
            return 0;
        }
        c->face = (uint8_t)mask;
    }
    return 1;
}

int touch_layout_parse(const char *text, const char *file, const char *slug,
                       struct touch_layout_file *out, char *err, size_t errlen)
{
    recomp_cfg *f;
    const char *name;
    size_t n, i;
    long long ver;
    int items = 0, menus = 0;

    memset(out, 0, sizeof *out);
    snprintf(out->slug, sizeof out->slug, "%s", slug ? slug : "");
    snprintf(out->name, sizeof out->name, "%s", slug ? slug : "");
    out->state = TOUCH_LAYOUT_BROKEN;
    f = recomp_cfg_load_string_aot(text ? text : "", file, err, errlen);
    if (!f)
        return out->state;
    ver = recomp_cfg_type_of(f, "version") == RCFG_INT ? recomp_cfg_int(f, "version", 1) : 1;
    name = recomp_cfg_type_of(f, "name") == RCFG_STRING ? recomp_cfg_string(f, "name", NULL) : NULL;
    if (name && shader_profile_name_ok(name))
        snprintf(out->name, sizeof out->name, "%s", name);
    n = recomp_cfg_table_count(f, "control");
    for (i = 0; i < n; i++) {
        struct xbox_touch_ctl c;
        if (out->def.n == XBOX_TOUCH_CTL_MAX) {
            fprintf(stderr, LOGP "%s: %zu controls: the first %d taken\n", file, n,
                    XBOX_TOUCH_CTL_MAX);
            break;
        }
        if (!read_control(f, file, i, &c))
            continue;
        if (items + xbox_TouchCtlItems(&c) > XBOX_TOUCH_ITEMS_MAX) {
            char k[64];
            snprintf(k, sizeof k, "control.%zu.input", i);
            skip(file, f, k, "past 48 drawn buttons: control skipped");
            continue;
        }
        items += xbox_TouchCtlItems(&c);
        menus += c.input == XBOX_TOUCH_IN_MENU;
        out->def.c[out->def.n++] = c;
    }
    recomp_cfg_free(f);
    if (!out->def.n) {
        seterr(err, errlen, "%s: no control", file);
        return out->state;
    }
    /* With no pad and no keyboard the menu button is the only way into
     * the menu (D8), so a hand-written file without one gets it back. */
    if (!menus) {
        struct xbox_touch_layout_def d;
        int m;
        xbox_TouchLayoutDefault(&d);
        m = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_MENU);
        if (out->def.n == XBOX_TOUCH_CTL_MAX)
            out->def.n--;
        out->def.c[out->def.n++] = d.c[m];
        fprintf(stderr, LOGP "%s: no menu button: one added at its usual place\n", file);
    }
    out->state = ver > TOUCH_LAYOUT_VERSION ? TOUCH_LAYOUT_NEWER : TOUCH_LAYOUT_OK;
    return out->state;
}

/* x to 1/1000 with at least one decimal: 0.6, 0.125, 1.0. The same float
 * always prints the same bytes. */
static void put_pos(char *out, size_t cap, float v)
{
    int m = (int)lroundf(xbox_TouchQuantPos(v) * 1000.0f), frac = m % 1000;
    char d[4];
    int len = 3;
    snprintf(d, sizeof d, "%03d", frac);
    while (len > 1 && d[len - 1] == '0')
        len--;
    snprintf(out, cap, "%d.%.*s", m / 1000, len, d);
}

size_t touch_layout_serialise(const struct xbox_touch_layout_def *def, const char *name,
                              char *out, size_t cap)
{
    static const char *const k_face[4] = { "a", "b", "x", "y" };
    char q[2 * TOUCH_LAYOUT_NAME_MAX + 8];
    size_t len = 0;
    int ok = 1;

#define PUT(...)                                                                  \
    do {                                                                          \
        int w_ = snprintf(out + len, len < cap ? cap - len : 0, __VA_ARGS__);     \
        if (w_ < 0 || len + (size_t)w_ >= cap)                                    \
            ok = 0;                                                               \
        else                                                                      \
            len += (size_t)w_;                                                    \
    } while (0)

    if (!out || !cap || !recomp_cfg_quote(name ? name : "", q, sizeof q))
        return 0;
    PUT("# Touch layout, written by the in-game editor. Positions are 0..1 of the\n"
        "# screen's safe area, sizes in points (docs/runtime/config.md). The editor\n"
        "# writes this file whole: comments and other keys are not kept.\n"
        "version = %d\nname = %s\n", TOUCH_LAYOUT_VERSION, q);
    for (int i = 0; ok && i < def->n; i++) {
        const struct xbox_touch_ctl *c = &def->c[i];
        char x[16], y[16];
        put_pos(x, sizeof x, c->x);
        put_pos(y, sizeof y, c->y);
        PUT("\n[[control]]\ninput = \"%s\"\n", xbox_TouchInputName(c->input));
        if (c->input == XBOX_TOUCH_IN_ACTION) {
            char a[2 * XBOX_TOUCH_ACTION_LEN + 8];
            if (!recomp_cfg_quote(c->action, a, sizeof a))
                return 0;
            PUT("action = %s\n", a);
        }
        PUT("at = [%s, %s]\nsize = %d\n", x, y, (int)lroundf(c->size));
        if (c->input == XBOX_TOUCH_IN_FACE && (c->face & 0xF) != 0xF) {
            int first = 1;
            PUT("buttons = [");
            for (int b = 0; b < 4; b++)
                if (c->face & (1u << b)) {
                    PUT("%s\"%s\"", first ? "" : ", ", k_face[b]);
                    first = 0;
                }
            PUT("]\n");
        }
    }
#undef PUT
    return ok ? len : 0;
}

/* ── the folder ─────────────────────────────────────────────────────── */

int touch_layout_dir(char *out, size_t cap)
{
    char dir[PATH_CAP];
    if (!enhance_cfg_user_dir(dir, sizeof dir))
        return 0;
    snprintf(out, cap, "%s/touch-layouts", dir);
    return 1;
}

void touch_layout_path(const char *dir, const char *slug, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s.toml", dir, slug);
}

int touch_layout_load(const char *dir, const char *slug, struct touch_layout_file *out,
                      char *err, size_t errlen)
{
    char path[PATH_CAP];
    char *text = NULL;
    size_t len = 0;
    int st;
    touch_layout_path(dir, slug, path, sizeof path);
    if (!shader_profile_slug_ok(slug) || !file_exists(path)
        || fb_read_file(path, TOUCH_LAYOUT_FILE_MAX, &text, &len) != FB_OK) {
        seterr(err, errlen, "cannot read %s", path);
        memset(out, 0, sizeof *out);
        return -1;
    }
    st = touch_layout_parse(text, path, slug, out, err, errlen);
    free(text);
    return st;
}

int touch_layout_save(const char *dir, const char *slug, const char *name,
                      const struct xbox_touch_layout_def *def, char *err, size_t errlen)
{
    char path[PATH_CAP];
    char *text;
    size_t len;
    int rc;
    if (!shader_profile_slug_ok(slug) || !shader_profile_name_ok(name)) {
        seterr(err, errlen, "\"%s\" is not a layout name", name ? name : "");
        return -1;
    }
    touch_layout_path(dir, slug, path, sizeof path);
    if (file_exists(path)) {
        static struct touch_layout_file old;    /* menu thread only */
        if (touch_layout_load(dir, slug, &old, NULL, 0) != TOUCH_LAYOUT_OK) {
            seterr(err, errlen, "%s is not one this build writes", path);
            return -1;
        }
    }
    if (fb_mkdirs(dir) != FB_OK) {
        seterr(err, errlen, "cannot make %s", dir);
        return -1;
    }
    /* 32 controls at about 110 bytes each, with room to spare. */
    len = 16384;
    text = malloc(len);
    if (!text) {
        seterr(err, errlen, "out of memory");
        return -1;
    }
    len = touch_layout_serialise(def, name, text, len);
    rc = len ? fb_write_atomic(path, text, len) : FB_E_IO;
    free(text);
    if (rc != FB_OK) {
        seterr(err, errlen, "cannot write %s", path);
        return -1;
    }
    return 0;
}

/* The stems of the *.toml files in dir that are slugs. A heap array of
 * heap strings; the count. */
static int stems_in(const char *dir, char ***out)
{
    char **v = NULL;
    int n = 0, cap = 0;
#ifdef _WIN32
    char pat[PATH_CAP];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s/*.toml", dir);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const char *nm = fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
#else
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        {
            const char *nm = de->d_name;
            char full[PATH_CAP];
            snprintf(full, sizeof full, "%s/%s", dir, nm);
            if (!file_exists(full))
                continue;
#endif
            size_t l = strlen(nm);
            char stem[TOUCH_LAYOUT_NAME_MAX + 1];
            if (l <= 5 || strcmp(nm + l - 5, ".toml") || l - 5 >= sizeof stem)
                continue;
            memcpy(stem, nm, l - 5);
            stem[l - 5] = 0;
            if (!shader_profile_slug_ok(stem))
                continue;
            if (n == cap) {
                char **nv = realloc(v, (size_t)(cap = cap ? cap * 2 : 16) * sizeof *v);
                if (!nv)
                    break;
                v = nv;
            }
            v[n] = malloc(l - 4);
            if (!v[n])
                break;
            memcpy(v[n++], stem, l - 4);
#ifdef _WIN32
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
        }
    }
    if (d)
        closedir(d);
#endif
    *out = v;
    return n;
}

static void stems_free(char **v, int n)
{
    for (int i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

static int fold_cmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z')
            x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z')
            y += 'a' - 'A';
        if (x != y || !x)
            return x - y;
    }
}

static int entry_cmp(const void *a, const void *b)
{
    const struct touch_layout_entry *x = a, *y = b;
    int c = fold_cmp(x->name, y->name);
    return c ? c : strcmp(x->slug, y->slug);
}

int touch_layout_list(const char *dir, struct touch_layout_entry *out, int cap)
{
    static struct touch_layout_file f;  /* menu thread only: 7 KB off the stack */
    char **nm;
    int n = stems_in(dir, &nm), m = 0;
    struct touch_layout_entry *all = n ? calloc((size_t)n, sizeof *all) : NULL;
    for (int i = 0; all && i < n; i++) {
        struct touch_layout_entry *e = &all[m++];
        int st = touch_layout_load(dir, nm[i], &f, NULL, 0);
        snprintf(e->slug, sizeof e->slug, "%s", nm[i]);
        snprintf(e->name, sizeof e->name, "%s", st < 0 ? nm[i] : f.name);
        e->state = st < 0 ? TOUCH_LAYOUT_BROKEN : st;
    }
    stems_free(nm, n);
    if (!all)
        return 0;
    qsort(all, (size_t)m, sizeof *all, entry_cmp);
    if (m > cap)
        m = cap;
    if (m > 0)
        memcpy(out, all, (size_t)m * sizeof *all);
    free(all);
    return m;
}

void touch_layout_slug_free(const char *dir, const char *name, char *out, size_t cap)
{
    char **nm;
    int n = stems_in(dir, &nm);
    shader_profile_slug_free(name, (const char *const *)nm, n, out, cap);
    stems_free(nm, n);
}

void touch_layout_free_name(const char *dir, char *out, size_t cap)
{
    static struct touch_layout_entry e[TOUCH_LAYOUT_LIST_MAX];
    char **nm;
    int n = touch_layout_list(dir, e, TOUCH_LAYOUT_LIST_MAX), ns = stems_in(dir, &nm);
    for (int k = 1;; k++) {
        char name[32], slug[40];
        int taken = 0;
        snprintf(name, sizeof name, "Layout %d", k);
        snprintf(slug, sizeof slug, "layout-%d", k);
        for (int i = 0; i < n && !taken; i++)
            taken = !fold_cmp(e[i].name, name);
        for (int i = 0; i < ns && !taken; i++)
            taken = !strcmp(nm[i], slug);
        if (!taken) {
            snprintf(out, cap, "%s", name);
            break;
        }
    }
    stems_free(nm, ns);
}

int touch_layout_rename(const char *dir, const char *slug, const char *name, char *new_slug,
                        size_t cap, char *err, size_t errlen)
{
    static struct touch_layout_file f;  /* menu thread only */
    char want[TOUCH_LAYOUT_NAME_MAX + 1], to[TOUCH_LAYOUT_NAME_MAX + 1];
    if (!shader_profile_name_ok(name)) {
        seterr(err, errlen, "\"%s\" is not a layout name", name ? name : "");
        return -1;
    }
    if (touch_layout_load(dir, slug, &f, err, errlen) != TOUCH_LAYOUT_OK) {
        if (err && !*err)
            seterr(err, errlen, "%s is not one this build writes", slug);
        return -1;
    }
    /* The file keeps its slug when the new name makes the same one. */
    if (shader_profile_slug(name, want, sizeof want) && !strcmp(want, slug))
        snprintf(to, sizeof to, "%s", slug);
    else
        touch_layout_slug_free(dir, name, to, sizeof to);
    if (touch_layout_save(dir, to, name, &f.def, err, errlen) < 0)
        return -1;
    if (strcmp(to, slug) && touch_layout_delete(dir, slug, err, errlen) < 0)
        return -1;
    snprintf(new_slug, cap, "%s", to);
    return 0;
}

int touch_layout_delete(const char *dir, const char *slug, char *err, size_t errlen)
{
    char path[PATH_CAP];
    if (!shader_profile_slug_ok(slug)) {
        seterr(err, errlen, "\"%s\" is not a layout file", slug ? slug : "");
        return -1;
    }
    touch_layout_path(dir, slug, path, sizeof path);
    if (remove(path) != 0) {
        seterr(err, errlen, "cannot remove %s", path);
        return -1;
    }
    return 0;
}
