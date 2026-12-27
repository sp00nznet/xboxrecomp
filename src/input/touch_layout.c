/**
 * xbox_input touch layout -- the controls as a list (touch_layout.h), the
 * old touch.layout / touch.hide keys turned into one, and the resolution of
 * a list against the window's safe area (touch.h). Pure.
 */
#include "touch.h"
#include "touch_layout.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ── names, kinds and the built-in list (D2) ─────────────────────────── */

static const char *const k_in_names[XBOX_TOUCH_IN_COUNT] = {
    "left_stick", "right_stick", "dpad", "face", "a", "b", "x", "y", "black", "white",
    "left_trigger", "right_trigger", "back", "start", "left_thumb", "right_thumb", "menu",
    "tilt_centre", "action",
};

/* The legacy target of each input (touch.h's controls, then A to Y), and
 * back: the old keys and the draw's glyph table speak targets. */
static const signed char k_in_target[XBOX_TOUCH_IN_COUNT] = {
    [XBOX_TOUCH_IN_LEFT_STICK] = XBOX_TOUCH_LEFT_STICK,
    [XBOX_TOUCH_IN_RIGHT_STICK] = XBOX_TOUCH_RIGHT_STICK,
    [XBOX_TOUCH_IN_DPAD] = XBOX_TOUCH_DPAD,
    [XBOX_TOUCH_IN_FACE] = XBOX_TOUCH_FACE,
    [XBOX_TOUCH_IN_A] = XBOX_TOUCH_A, [XBOX_TOUCH_IN_B] = XBOX_TOUCH_B,
    [XBOX_TOUCH_IN_X] = XBOX_TOUCH_X, [XBOX_TOUCH_IN_Y] = XBOX_TOUCH_Y,
    [XBOX_TOUCH_IN_BLACK] = XBOX_TOUCH_BLACK, [XBOX_TOUCH_IN_WHITE] = XBOX_TOUCH_WHITE,
    [XBOX_TOUCH_IN_LEFT_TRIGGER] = XBOX_TOUCH_LEFT_TRIGGER,
    [XBOX_TOUCH_IN_RIGHT_TRIGGER] = XBOX_TOUCH_RIGHT_TRIGGER,
    [XBOX_TOUCH_IN_BACK] = XBOX_TOUCH_BACK, [XBOX_TOUCH_IN_START] = XBOX_TOUCH_START,
    [XBOX_TOUCH_IN_LEFT_THUMB] = XBOX_TOUCH_LEFT_THUMB,
    [XBOX_TOUCH_IN_RIGHT_THUMB] = XBOX_TOUCH_RIGHT_THUMB,
    [XBOX_TOUCH_IN_MENU] = XBOX_TOUCH_MENU,
    [XBOX_TOUCH_IN_TILT_CENTRE] = XBOX_TOUCH_TILT_CENTRE,
    [XBOX_TOUCH_IN_ACTION] = -1,
};

/* Landscape, normalised to the safe area, sizes in points: a starting
 * point the device tests tune (tests/input_touch checks no two overlap at
 * the reference safe areas). White sits on the left and Black on the
 * right, where the fork's map puts them (White = left shoulder, Black =
 * right, pad_map.h), so a player who knows a modern pad finds them where
 * the shoulders are. In the old control order, which is the draw order
 * the overlay's pinned lists were taken with. */
static const struct { uint8_t input; float x, y, size; } k_default[] = {
    { XBOX_TOUCH_IN_LEFT_STICK,    0.12f, 0.58f, 150 },
    { XBOX_TOUCH_IN_RIGHT_STICK,   0.70f, 0.80f, 120 },
    { XBOX_TOUCH_IN_DPAD,          0.30f, 0.80f, 120 },
    { XBOX_TOUCH_IN_FACE,          0.88f, 0.50f, 170 },
    { XBOX_TOUCH_IN_BLACK,         0.82f, 0.12f, 56 },
    { XBOX_TOUCH_IN_WHITE,         0.18f, 0.12f, 56 },
    { XBOX_TOUCH_IN_LEFT_TRIGGER,  0.06f, 0.12f, 70 },
    { XBOX_TOUCH_IN_RIGHT_TRIGGER, 0.94f, 0.12f, 70 },
    { XBOX_TOUCH_IN_BACK,          0.42f, 0.08f, 48 },
    { XBOX_TOUCH_IN_START,         0.58f, 0.08f, 48 },
    { XBOX_TOUCH_IN_LEFT_THUMB,    0.05f, 0.90f, 48 },
    { XBOX_TOUCH_IN_RIGHT_THUMB,   0.95f, 0.90f, 48 },
    { XBOX_TOUCH_IN_MENU,          0.50f, 0.08f, 44 },
    /* Only while tilt steering is on (openspec tilt-steering D9):
     * between White and Back, clear of both at the reference areas. */
    { XBOX_TOUCH_IN_TILT_CENTRE,   0.30f, 0.08f, 56 },
};
#define N_DEFAULT ((int)(sizeof k_default / sizeof k_default[0]))

/* A face button's diameter and its centre's offset, in the cluster's side:
 * a diamond of four 0.38 buttons whose outer edges touch the side. */
#define FACE_BTN 0.38f
#define FACE_OFF 0.31f
#define ZONE 1.25f              /* the hit zone over the drawn circle */
#define ZONE_STICK 1.5f

const char *xbox_TouchInputName(int input)
{
    return input >= 0 && input < XBOX_TOUCH_IN_COUNT ? k_in_names[input] : NULL;
}

int xbox_TouchInputFromName(const char *name)
{
    if (!name)
        return -1;
    for (int i = 0; i < XBOX_TOUCH_IN_COUNT; i++)
        if (!strcmp(name, k_in_names[i]))
            return i;
    return -1;
}

int xbox_TouchInputTarget(int input)
{
    return input >= 0 && input < XBOX_TOUCH_IN_COUNT ? k_in_target[input] : -1;
}

int xbox_TouchTargetInput(int target)
{
    for (int i = 0; i < XBOX_TOUCH_IN_COUNT; i++)
        if (k_in_target[i] == target && target >= 0)
            return i;
    return -1;
}

int xbox_TouchInputKind(int input)
{
    switch (input) {
    case XBOX_TOUCH_IN_LEFT_STICK:
    case XBOX_TOUCH_IN_RIGHT_STICK:
        return XBOX_TOUCH_KIND_STICK;
    case XBOX_TOUCH_IN_DPAD:
        return XBOX_TOUCH_KIND_DPAD;
    case XBOX_TOUCH_IN_FACE:
        return XBOX_TOUCH_KIND_CLUSTER;
    case XBOX_TOUCH_IN_LEFT_TRIGGER:
    case XBOX_TOUCH_IN_RIGHT_TRIGGER:
    case XBOX_TOUCH_IN_BLACK:
    case XBOX_TOUCH_IN_WHITE:
    case XBOX_TOUCH_IN_TILT_CENTRE:
    case XBOX_TOUCH_IN_ACTION:
        return XBOX_TOUCH_KIND_PILL;
    default:
        return XBOX_TOUCH_KIND_BUTTON;
    }
}

float xbox_TouchInputDefaultSize(int input)
{
    if (input >= XBOX_TOUCH_IN_A && input <= XBOX_TOUCH_IN_Y)
        return XBOX_TOUCH_FACE_SIZE;
    if (input == XBOX_TOUCH_IN_ACTION)
        return XBOX_TOUCH_ACTION_SIZE;
    for (int i = 0; i < N_DEFAULT; i++)
        if (k_default[i].input == input)
            return k_default[i].size;
    return 48;
}

void xbox_TouchLayoutDefault(struct xbox_touch_layout_def *d)
{
    memset(d, 0, sizeof *d);
    for (int i = 0; i < N_DEFAULT; i++) {
        struct xbox_touch_ctl *c = &d->c[d->n++];
        c->input = k_default[i].input;
        c->face = c->input == XBOX_TOUCH_IN_FACE ? 0xF : 0;
        c->x = k_default[i].x;
        c->y = k_default[i].y;
        c->size = k_default[i].size;
    }
}

void xbox_TouchDefaultPlace(int control, float *x, float *y, float *size)
{
    int in = xbox_TouchTargetInput(control);
    *x = *y = 0.5f;
    *size = 48;
    for (int i = 0; in >= 0 && i < N_DEFAULT; i++)
        if (k_default[i].input == in) {
            *x = k_default[i].x;
            *y = k_default[i].y;
            *size = k_default[i].size;
        }
}

/* ── the operations (D2) ─────────────────────────────────────────────── */

static int popcount4(unsigned m)
{
    return (int)(m & 1u) + (int)((m >> 1) & 1u) + (int)((m >> 2) & 1u) + (int)((m >> 3) & 1u);
}

int xbox_TouchCtlItems(const struct xbox_touch_ctl *c)
{
    return c->input == XBOX_TOUCH_IN_FACE ? popcount4(c->face) : 1;
}

int xbox_TouchLayoutItems(const struct xbox_touch_layout_def *d)
{
    int n = 0;
    for (int i = 0; i < d->n; i++)
        n += xbox_TouchCtlItems(&d->c[i]);
    return n;
}

float xbox_TouchQuantPos(float v)
{
    float q = floorf(v * 1000.0f + 0.5f) / 1000.0f;
    return q < 0 ? 0 : q > 1 ? 1 : q;
}

float xbox_TouchQuantSize(float v)
{
    return floorf(v + 0.5f);
}

static float area_scale(const struct xbox_touch_area *a)
{
    return a && a->scale > 0 ? a->scale : 1.0f;
}

float xbox_TouchLayoutSizeMax(const struct xbox_touch_area *a)
{
    float m = XBOX_TOUCH_SIZE_MAX;
    if (a && a->sw > 0 && a->sh > 0) {
        /* Whole points that never clamp again once scaled: floor, not
         * round. */
        float lim = floorf((a->sw < a->sh ? a->sw : a->sh) * XBOX_TOUCH_SIZE_AREA
                           / area_scale(a));
        if (lim < m)
            m = lim;
    }
    return m < XBOX_TOUCH_SIZE_MIN ? XBOX_TOUCH_SIZE_MIN : m;
}

/* The centre held so the resolved control stays inside the area, as the
 * resolution holds it, then stored in 0..1. */
static void hold_inside(struct xbox_touch_ctl *c, float x, float y,
                        const struct xbox_touch_area *a)
{
    if (a && a->sw > 0 && a->sh > 0) {
        float lim = (a->sw < a->sh ? a->sw : a->sh) * XBOX_TOUCH_SIZE_AREA;
        float r = c->size * area_scale(a);
        float px = a->sx + x * a->sw, py = a->sy + y * a->sh;
        r = (r > lim ? lim : r) * 0.5f;
        px = a->sw < 2 * r ? a->sx + a->sw * 0.5f : px < a->sx + r ? a->sx + r
           : px > a->sx + a->sw - r ? a->sx + a->sw - r : px;
        py = a->sh < 2 * r ? a->sy + a->sh * 0.5f : py < a->sy + r ? a->sy + r
           : py > a->sy + a->sh - r ? a->sy + a->sh - r : py;
        x = (px - a->sx) / a->sw;
        y = (py - a->sy) / a->sh;
    }
    c->x = xbox_TouchQuantPos(x);
    c->y = xbox_TouchQuantPos(y);
}

static float size_clamp(float size, const struct xbox_touch_area *a)
{
    float hi = xbox_TouchLayoutSizeMax(a);
    size = xbox_TouchQuantSize(size);
    return size < XBOX_TOUCH_SIZE_MIN ? XBOX_TOUCH_SIZE_MIN : size > hi ? hi : size;
}

int xbox_TouchLayoutAdd(struct xbox_touch_layout_def *d, int input, const char *action,
                        const char *label, float x, float y, const struct xbox_touch_area *a)
{
    struct xbox_touch_ctl *c;
    if (input < 0 || input >= XBOX_TOUCH_IN_COUNT || d->n >= XBOX_TOUCH_CTL_MAX)
        return -1;
    if (xbox_TouchLayoutItems(d) + (input == XBOX_TOUCH_IN_FACE ? 4 : 1) > XBOX_TOUCH_ITEMS_MAX)
        return -1;
    c = &d->c[d->n];
    memset(c, 0, sizeof *c);
    c->input = (uint8_t)input;
    c->face = input == XBOX_TOUCH_IN_FACE ? 0xF : 0;
    if (input == XBOX_TOUCH_IN_ACTION) {
        snprintf(c->action, sizeof c->action, "%s", action ? action : "");
        snprintf(c->label, sizeof c->label, "%s", label ? label : "");
    }
    c->size = size_clamp(xbox_TouchInputDefaultSize(input), a);
    hold_inside(c, x, y, a);
    return d->n++;
}

int xbox_TouchLayoutCanRemove(const struct xbox_touch_layout_def *d, int i)
{
    int menus = 0;
    if (i < 0 || i >= d->n)
        return 0;
    if (d->c[i].input != XBOX_TOUCH_IN_MENU)
        return 1;
    for (int k = 0; k < d->n; k++)
        menus += d->c[k].input == XBOX_TOUCH_IN_MENU;
    return menus > 1;
}

int xbox_TouchLayoutRemove(struct xbox_touch_layout_def *d, int i)
{
    if (!xbox_TouchLayoutCanRemove(d, i))
        return -1;
    memmove(&d->c[i], &d->c[i + 1], (size_t)(d->n - i - 1) * sizeof d->c[0]);
    d->n--;
    memset(&d->c[d->n], 0, sizeof d->c[0]);
    return i;
}

int xbox_TouchLayoutMove(struct xbox_touch_layout_def *d, int i, float x, float y,
                         const struct xbox_touch_area *a)
{
    if (i < 0 || i >= d->n)
        return -1;
    hold_inside(&d->c[i], x, y, a);
    return i;
}

int xbox_TouchLayoutResize(struct xbox_touch_layout_def *d, int i, float size,
                           const struct xbox_touch_area *a)
{
    if (i < 0 || i >= d->n)
        return -1;
    d->c[i].size = size_clamp(size, a);
    hold_inside(&d->c[i], d->c[i].x, d->c[i].y, a);
    return i;
}

int xbox_TouchLayoutSetFace(struct xbox_touch_layout_def *d, int i, unsigned mask)
{
    if (i < 0 || i >= d->n || d->c[i].input != XBOX_TOUCH_IN_FACE)
        return -1;
    mask &= 0xFu;
    if (!mask) {
        xbox_TouchLayoutRemove(d, i);
        return -2;
    }
    d->c[i].face = (uint8_t)mask;
    return i;
}

int xbox_TouchLayoutEqual(const struct xbox_touch_layout_def *a,
                          const struct xbox_touch_layout_def *b)
{
    if (a->n != b->n)
        return 0;
    for (int i = 0; i < a->n; i++) {
        const struct xbox_touch_ctl *p = &a->c[i], *q = &b->c[i];
        if (p->input != q->input || p->face != q->face || p->x != q->x || p->y != q->y
            || p->size != q->size)
            return 0;
        if (p->input == XBOX_TOUCH_IN_ACTION && strcmp(p->action, q->action))
            return 0;
    }
    return 1;
}

void xbox_TouchLayoutQuantise(struct xbox_touch_layout_def *d)
{
    for (int i = 0; i < d->n; i++) {
        struct xbox_touch_ctl *c = &d->c[i];
        c->x = xbox_TouchQuantPos(c->x);
        c->y = xbox_TouchQuantPos(c->y);
        c->size = xbox_TouchQuantSize(c->size);
        c->face = (uint8_t)(c->input == XBOX_TOUCH_IN_FACE ? c->face & 0xFu : 0);
    }
}

int xbox_TouchLayoutFind(const struct xbox_touch_layout_def *d, int input)
{
    for (int i = 0; i < d->n; i++)
        if (d->c[i].input == input)
            return i;
    return -1;
}

/* ── the old keys (D3): touch.layout.<control> and touch.hide ─────────── */

int xbox_TouchParsePlace(struct xbox_touch_layout_def *d, const char *control, const double *v,
                         int n, char *err, size_t errlen)
{
    int t = xbox_TouchTargetFromName(control), i;
    if (t < 0 || t >= XBOX_TOUCH_COUNT) {
        snprintf(err, errlen, "unknown control '%s'", control ? control : "");
        return -1;
    }
    if (n != 2 && n != 3) {
        snprintf(err, errlen, "%s: want [x, y] or [x, y, size], got %d number%s", control, n,
                 n == 1 ? "" : "s");
        return -1;
    }
    if (!(v[0] >= 0.0 && v[0] <= 1.0) || !(v[1] >= 0.0 && v[1] <= 1.0)) {
        snprintf(err, errlen, "%s: x and y must be 0..1 (of the safe area)", control);
        return -1;
    }
    if (n == 3 && !(v[2] >= XBOX_TOUCH_SIZE_MIN && v[2] <= XBOX_TOUCH_SIZE_MAX)) {
        snprintf(err, errlen, "%s: size must be %d..%d points", control, (int)XBOX_TOUCH_SIZE_MIN,
                 (int)XBOX_TOUCH_SIZE_MAX);
        return -1;
    }
    /* The old keys name one control each: the first that plays it. One
     * hidden before (touch.hide) is gone, and so is its place. */
    i = xbox_TouchLayoutFind(d, xbox_TouchTargetInput(t));
    if (i < 0)
        return 0;
    d->c[i].x = xbox_TouchQuantPos((float)v[0]);
    d->c[i].y = xbox_TouchQuantPos((float)v[1]);
    /* [x, y] keeps the size the control had: the built-in one. */
    if (n == 3)
        d->c[i].size = xbox_TouchQuantSize((float)v[2]);
    return 0;
}

int xbox_TouchParseHide(struct xbox_touch_layout_def *d, const char *name, char *err,
                        size_t errlen)
{
    int t = xbox_TouchTargetFromName(name), in, i;
    if (t < 0) {
        snprintf(err, errlen, "hide: unknown control '%s'", name ? name : "");
        return -1;
    }
    /* With no pad and no keyboard the button is the one way into the
     * menu a player can find (Back+L3 held is the other). */
    if (t == XBOX_TOUCH_MENU) {
        snprintf(err, errlen, "hide: 'menu' stays, the touch player's only way into the menu");
        return -1;
    }
    in = xbox_TouchTargetInput(t);
    if (in >= XBOX_TOUCH_IN_A && in <= XBOX_TOUCH_IN_Y) {
        /* One face button: out of the cluster's mask; the last one takes
         * the cluster with it, as hiding every button left nothing. */
        i = xbox_TouchLayoutFind(d, XBOX_TOUCH_IN_FACE);
        if (i >= 0)
            xbox_TouchLayoutSetFace(d, i, d->c[i].face & ~(1u << (in - XBOX_TOUCH_IN_A)));
        return 0;
    }
    i = xbox_TouchLayoutFind(d, in);
    if (i >= 0)
        xbox_TouchLayoutRemove(d, i);
    return 0;
}

/* ── the resolution (D2) ─────────────────────────────────────────────── */

static void place(struct xbox_touch_item *it, float x, float y, float size, float lim, float sx,
                  float sy, float sw, float sh)
{
    float r;
    if (size > lim)
        size = lim;
    r = size * 0.5f;
    it->x = sx + x * sw;
    it->y = sy + y * sh;
    /* The whole control inside the area; one larger than the area (a
     * tiny window) sits at its middle. */
    it->x = sw < 2 * r ? sx + sw * 0.5f : it->x < sx + r ? sx + r
          : it->x > sx + sw - r ? sx + sw - r : it->x;
    it->y = sh < 2 * r ? sy + sh * 0.5f : it->y < sy + r ? sy + r
          : it->y > sy + sh - r ? sy + sh - r : it->y;
    it->r = r;
}

void xbox_TouchLayoutResolveDef(const struct xbox_touch_config *c,
                                const struct xbox_touch_layout_def *d, float sx, float sy,
                                float sw, float sh, struct xbox_touch_layout *out)
{
    static struct xbox_touch_layout_def k_builtin;
    static int k_builtin_ok;
    float lim = (sw < sh ? sw : sh) * XBOX_TOUCH_SIZE_AREA;
    float scale = c ? c->scale : XBOX_TOUCH_SCALE_DEF;
    int tilt = c && c->tilt;

    if (!d) {
        if (!k_builtin_ok) {
            xbox_TouchLayoutDefault(&k_builtin);
            k_builtin_ok = 1;
        }
        d = &k_builtin;
    }
    memset(out, 0, sizeof *out);
    out->sx = sx;
    out->sy = sy;
    out->sw = sw;
    out->sh = sh;
    for (int k = 0; k < XBOX_TOUCH_CTL_MAX; k++)
        out->ctl_item[k] = -1;
    /* One item per control, in its order (a FACE as its CLUSTER, never
     * drawn or hit in play) ... */
    for (int k = 0; k < d->n && out->n < XBOX_TOUCH_LAYOUT_ITEMS; k++) {
        const struct xbox_touch_ctl *ctl = &d->c[k];
        struct xbox_touch_item *it = &out->it[out->n];
        if (ctl->input >= XBOX_TOUCH_IN_COUNT)
            continue;
        place(it, ctl->x, ctl->y, ctl->size * scale, lim, sx, sy, sw, sh);
        it->kind = xbox_TouchInputKind(ctl->input);
        it->ctl = k;
        it->input = ctl->input;
        it->target = xbox_TouchInputTarget(ctl->input);
        it->shown = 1;
        if (ctl->input == XBOX_TOUCH_IN_TILT_CENTRE && !tilt)
            it->shown = 0;
        /* An action this run does not have: kept for the file, not shown. */
        if (ctl->input == XBOX_TOUCH_IN_ACTION && !ctl->label[0])
            it->shown = 0;
        if (ctl->input == XBOX_TOUCH_IN_FACE && !(ctl->face & 0xFu))
            it->shown = 0;
        out->ctl_item[k] = (signed char)out->n++;
    }
    /* ... then each cluster's shown buttons, after every control: the order
     * the fixed table drew them in, so the default pad's draw list is the
     * same bytes. Y at the top, B right, X left, A at the bottom. */
    for (int k = 0; k < d->n; k++) {
        static const float k_dir[4][2] = { { 0, 1 }, { 1, 0 }, { -1, 0 }, { 0, -1 } };
        const struct xbox_touch_item *f;
        float side;
        if (d->c[k].input != XBOX_TOUCH_IN_FACE || out->ctl_item[k] < 0)
            continue;
        f = &out->it[out->ctl_item[k]];
        side = 2 * f->r;
        for (int i = 0; i < 4 && out->n < XBOX_TOUCH_LAYOUT_ITEMS; i++) {
            struct xbox_touch_item *it;
            if (!(d->c[k].face & (1u << i)))
                continue;
            it = &out->it[out->n++];
            it->x = f->x + k_dir[i][0] * FACE_OFF * side;
            it->y = f->y + k_dir[i][1] * FACE_OFF * side;
            it->r = FACE_BTN * side * 0.5f;
            it->kind = XBOX_TOUCH_KIND_BUTTON;
            it->ctl = k;
            it->input = XBOX_TOUCH_IN_A + i;
            it->target = XBOX_TOUCH_A + i;
            it->in_cluster = 1;
            it->shown = f->shown;
        }
    }
}

void xbox_TouchLayoutResolve(const struct xbox_touch_config *c, float sx, float sy, float sw,
                             float sh, struct xbox_touch_layout *out)
{
    xbox_TouchLayoutResolveDef(c, c ? &c->layout : NULL, sx, sy, sw, sh, out);
}

int xbox_TouchLayoutItemOf(const struct xbox_touch_layout *l, int target)
{
    for (int i = 0; i < l->n; i++)
        if (l->it[i].target == target)
            return i;
    return -1;
}

float xbox_TouchZone(const struct xbox_touch_item *it)
{
    return it->r * (it->kind == XBOX_TOUCH_KIND_STICK ? ZONE_STICK : ZONE);
}

int xbox_TouchInZone(const struct xbox_touch_item *it, float x, float y, float *score)
{
    float dx = x - it->x, dy = y - it->y, z = xbox_TouchZone(it);
    float d = sqrtf(dx * dx + dy * dy);
    if (!it->shown || it->kind == XBOX_TOUCH_KIND_CLUSTER || z <= 0 || d > z)
        return 0;
    *score = d / z;
    return 1;
}

int xbox_TouchHit(const struct xbox_touch_layout *l, float x, float y)
{
    int best = -1;
    float best_s = 2.0f, s;
    for (int i = 0; i < l->n; i++)
        if (xbox_TouchInZone(&l->it[i], x, y, &s) && s < best_s) {
            best = i;
            best_s = s;
        }
    return best;
}
