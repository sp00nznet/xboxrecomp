/*
 * nv2a_overlay.c - the overlay's layers: arming, the triple buffers, the
 * visible mask, placement, toasts and image slots (nv2a_overlay.h, R2,
 * R7).
 *
 * Every hand-over between threads is one atomic word: a layer's "ready"
 * slot index with its fresh bit, the visible mask, the placement packed
 * into 64 bits, the toast ring's head and each entry's sequence. Nothing
 * here takes a lock the presenting thread could wait on.
 */
#include "nv2a_overlay_int.h"
#include "nv2a_stats.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FRESH 4u

/* Per-layer room. The menu's is the largest page of R4 with room to
 * spare; the strip and the toasts are a few dozen quads. Three indices a
 * vertex: a rounded rect's fan and feather ring take about 4.5, a glyph
 * quad 1.5. */
static const uint32_t s_cap_vtx[NV2A_OVL_COUNT] = {
    [NV2A_OVL_STATS] = 2048, [NV2A_OVL_STATUS] = 4096, [NV2A_OVL_PADREC] = 2048,
    /* Up to 48 controls' items and the layout editor's chrome
     * (touch-layout-editor D10), each a fill and feathered rings of up to
     * 68 points: the smallest multiple of 4096 that holds the overlay
     * ctest's worst case at 2160 lines uncut. Indices are 16-bit, so it
     * stays at most 61440. */
    [NV2A_OVL_TOUCH] = 61440,
    [NV2A_OVL_TOAST] = 2048,
    [NV2A_OVL_MENU] = 16384, [NV2A_OVL_CURSOR] = 64,
};
/* Indices a vertex the room holds: three, as a glyph quad and a fan
 * take fewer; the touch layer's rings take 4.5, so its room is five. */
static const uint32_t s_idx_per_vtx[NV2A_OVL_COUNT] = {
    [NV2A_OVL_STATS] = 3, [NV2A_OVL_STATUS] = 3, [NV2A_OVL_PADREC] = 3,
    [NV2A_OVL_TOUCH] = 5,
    [NV2A_OVL_TOAST] = 3,
    [NV2A_OVL_MENU] = 3, [NV2A_OVL_CURSOR] = 3,
};
static const uint32_t s_cap_cmd[NV2A_OVL_COUNT] = {
    [NV2A_OVL_STATS] = 16, [NV2A_OVL_STATUS] = 32, [NV2A_OVL_PADREC] = 16,
    [NV2A_OVL_TOUCH] = 4,
    [NV2A_OVL_TOAST] = 16,
    [NV2A_OVL_MENU] = 256, [NV2A_OVL_CURSOR] = 2,
};
static const char *const s_layer_name[NV2A_OVL_COUNT] = {
    [NV2A_OVL_STATS] = "stats", [NV2A_OVL_STATUS] = "status", [NV2A_OVL_PADREC] = "padrec",
    [NV2A_OVL_TOUCH] = "touch",
    [NV2A_OVL_TOAST] = "toast",
    [NV2A_OVL_MENU] = "menu", [NV2A_OVL_CURSOR] = "cursor",
};

struct slot {
    struct nv2a_ovl_vtx *vtx;
    uint16_t *idx;
    struct nv2a_ovl_cmd *cmd;
    struct nv2a_ovl_list list;
};

struct layer {
    struct slot s[3];
    unsigned ready;                 /* atomic: slot | FRESH */
    unsigned back;                  /* the writer's */
    unsigned front;                 /* the reader's */
    struct nv2a_ovl_build build;
    mu_Context *ctx;
    uint64_t gen;
    uint32_t ui_w, ui_h;
    int armed;                      /* atomic: release once the slots exist */
    int cut_logged;
};

static struct layer s_layer[NV2A_OVL_COUNT];
static int s_armed;                 /* atomic */
static uint32_t s_visible;          /* atomic */
static uint64_t s_epoch;            /* atomic: moves at publishes and visibility */
static uint64_t s_place;            /* atomic: x, y, w, h as 16 bits each */
/* The view (nv2a_overlay_set_view): the output's rect in the window as 16
 * bits each, and the output's size as 32 bits each, under a seqlock so a
 * reader never pairs one resize's rect with another's size. */
static uint32_t s_view_seq;
static uint64_t s_view_rect, s_view_out;
static const char *s_presenter;     /* atomic */
static int s_stats_on;              /* atomic */
static nv2a_ovl_net_line_fn s_net_fn;   /* atomic: netplay's connection line */
static int s_menu_lock;             /* atomic */
static int s_published;             /* atomic: a layer published a list */
static void (*s_wake)(void);        /* atomic: the presenter's wake */

uint64_t nv2a_ovl_now_ns(void)
{
    struct timespec ts;
#if defined(_WIN32)
    timespec_get(&ts, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* A layer can be armed after the presenter started (nv2a_overlay_set_stats,
 * 3C's menu): the acquire pairs with arm_layer's release, so a reader that
 * sees the layer armed also sees its slots. */
static int layer_armed(enum nv2a_overlay_layer l)
{
    return __atomic_load_n(&s_layer[l].armed, __ATOMIC_ACQUIRE);
}

static void wake(void)
{
    void (*fn)(void) = __atomic_load_n(&s_wake, __ATOMIC_ACQUIRE);
    if (fn)
        fn();
}

/* What the overlay draws moved: a presenter that redraws only on change
 * (the SDL loop, asleep up to 100 ms) is woken, so a menu edit shows
 * while the guest sits in a loading pause. */
static void bump(void)
{
    __atomic_add_fetch(&s_epoch, 1, __ATOMIC_RELEASE);
    wake();
}

static void show(enum nv2a_overlay_layer l, int on)
{
    uint32_t bit = 1u << l, old;
    old = on ? __atomic_fetch_or(&s_visible, bit, __ATOMIC_RELEASE)
             : __atomic_fetch_and(&s_visible, ~bit, __ATOMIC_RELEASE);
    if (!(old & bit) != !on)
        bump();
}

/* ── Arming ── */

static int arm_layer(enum nv2a_overlay_layer l)
{
    struct layer *y = &s_layer[l];
    uint32_t nv = s_cap_vtx[l], ni = nv * s_idx_per_vtx[l], nc = s_cap_cmd[l];
    int i;
    for (i = 0; i < 3; i++) {
        y->s[i].vtx = malloc(nv * sizeof *y->s[i].vtx);
        y->s[i].idx = malloc(ni * sizeof *y->s[i].idx);
        y->s[i].cmd = malloc(nc * sizeof *y->s[i].cmd);
        if (!y->s[i].vtx || !y->s[i].idx || !y->s[i].cmd)
            return -1;
        memset(&y->s[i].list, 0, sizeof y->s[i].list);
    }
    y->ctx = nv2a_ovl_ui_new();
    if (!y->ctx)
        return -1;
    y->back = 0;
    y->ready = 1;
    y->front = 2;
    y->build.cap_vtx = nv;
    y->build.cap_idx = ni;
    y->build.cap_cmd = nc;
    __atomic_store_n(&y->armed, 1, __ATOMIC_RELEASE);
    return 0;
}

int nv2a_overlay_display_ready(void)
{
    if (!nv2a_ovl_display_reprobe() || !__atomic_load_n(&s_armed, __ATOMIC_ACQUIRE))
        return 0;   /* nothing new, or the first arm bakes with it */
    if (__atomic_load_n(&s_published, __ATOMIC_ACQUIRE)) {
        /* A writer may be composing from the atlas: the presenter's poll
         * bakes again between frames. */
        nv2a_overlay_rebake();
        return 1;
    }
    /* The arms bake for 1080 output lines (enhance's); the symbols stay as
     * they were. A failed bake (out of memory) falls back as an arm's. */
    if (nv2a_ovl_font_bake(1080, nv2a_ovl_font_symbols()) < 0 && nv2a_ovl_font_bake(1080, 0) < 0) {
        fprintf(stderr, OVL_LOGP "display: atlas bake failed; no overlay text\n");
        return 0;
    }
    return 1;
}

static void free_layer(struct layer *y)
{
    int i;
    for (i = 0; i < 3; i++) {
        free(y->s[i].vtx);
        free(y->s[i].idx);
        free(y->s[i].cmd);
    }
    free(y->ctx);
    memset(y, 0, sizeof *y);
}

int nv2a_overlay_arm(uint32_t layers, uint32_t out_h)
{
    /* The menu's prompts and the touch controls' pad glyphs both need the
     * symbol faces in the atlas. */
    int l, added = 0, menu = (layers & (1u << NV2A_OVL_MENU | 1u << NV2A_OVL_TOUCH)) != 0;
    if (!__atomic_load_n(&s_armed, __ATOMIC_ACQUIRE)) {
        if (nv2a_ovl_font_bake(out_h, menu) < 0)
            return -1;
    } else if (menu && !nv2a_ovl_font_symbols()) {
        /* enhance.c arms the strip and the toasts, then the menu, on the
         * init thread: nothing has drawn from the text-only atlas yet, so
         * it is baked again with the symbols. Once a list is out, a
         * presenter or writer may hold the old one, and the menu's
         * prompts write the controls' names instead. */
        if (__atomic_load_n(&s_published, __ATOMIC_ACQUIRE))
            fprintf(stderr, OVL_LOGP "menu: armed after a layer drew; prompts show names\n");
        else if (nv2a_ovl_font_bake(out_h, 1) < 0 && nv2a_ovl_font_bake(out_h, 0) < 0)
            return -1;
    }
    for (l = 0; l < NV2A_OVL_COUNT; l++) {
        if (!(layers & (1u << l)) || layer_armed((enum nv2a_overlay_layer)l))
            continue;
        if (arm_layer((enum nv2a_overlay_layer)l) < 0) {
            free_layer(&s_layer[l]);
            fprintf(stderr, OVL_LOGP "%s: out of memory; the layer stays off\n",
                    s_layer_name[l]);
            if (!__atomic_load_n(&s_armed, __ATOMIC_ACQUIRE) && !added)
                nv2a_ovl_font_free();
            return -1;
        }
        added++;
    }
    if (!__atomic_load_n(&s_armed, __ATOMIC_ACQUIRE)) {
        char names[64] = "";
        for (l = 0; l < NV2A_OVL_COUNT; l++)
            if (s_layer[l].armed) {
                strcat(names, " ");
                strcat(names, s_layer_name[l]);
            }
        fprintf(stderr, OVL_LOGP "armed:%s\n", names);
    }
    __atomic_store_n(&s_armed, 1, __ATOMIC_RELEASE);
    return 0;
}

int nv2a_overlay_armed(void)
{
    return __atomic_load_n(&s_armed, __ATOMIC_ACQUIRE);
}

int nv2a_overlay_layer_armed(enum nv2a_overlay_layer l)
{
    return (unsigned)l < NV2A_OVL_COUNT && layer_armed(l);
}

void nv2a_overlay_set_stats(int on)
{
    if (!nv2a_overlay_armed())
        return;
    if (on && !layer_armed(NV2A_OVL_STATS) && nv2a_overlay_arm(1u << NV2A_OVL_STATS, 1080) < 0)
        return;
    __atomic_store_n(&s_stats_on, !!on, __ATOMIC_RELAXED);
    nv2a_stats_use(NV2A_STATS_STRIP, on);
    /* The connection line shares the layer: it stays up alone. */
    show(NV2A_OVL_STATS, on || __atomic_load_n(&s_net_fn, __ATOMIC_ACQUIRE));
}

void nv2a_overlay_set_net(nv2a_ovl_net_line_fn fn)
{
    if (!nv2a_overlay_armed())
        return;
    if (fn && !layer_armed(NV2A_OVL_STATS) && nv2a_overlay_arm(1u << NV2A_OVL_STATS, 1080) < 0)
        return;
    __atomic_store_n(&s_net_fn, fn, __ATOMIC_RELEASE);
    show(NV2A_OVL_STATS, fn || __atomic_load_n(&s_stats_on, __ATOMIC_RELAXED));
}

/* Written by the window's title setters on the main thread before the
 * guest starts (the XBE load, the game's own title), read by the menu's
 * draw later: the last byte is never written, so the text always ends. */
static char s_game[128];

void nv2a_overlay_set_game(const char *utf8)
{
    size_t n = utf8 ? strlen(utf8) : 0;
    if (n >= sizeof s_game) {
        n = sizeof s_game - 1;
        /* Not inside a UTF-8 sequence: back to its lead byte. */
        while (n > 0 && ((unsigned char)utf8[n] & 0xC0) == 0x80)
            n--;
    }
    if (n)
        memcpy(s_game, utf8, n);
    s_game[n] = 0;
}

const char *nv2a_overlay_game(void)
{
    return s_game;
}

int nv2a_overlay_stats(void)
{
    return __atomic_load_n(&s_stats_on, __ATOMIC_RELAXED);
}

/* ── Placement, presenter ── */

void nv2a_overlay_set_wake(void (*fn)(void))
{
    __atomic_store_n(&s_wake, fn, __ATOMIC_RELEASE);
}

void nv2a_overlay_set_placement(int x, int y, int w, int h)
{
    uint64_t v = (uint64_t)(uint16_t)x | (uint64_t)(uint16_t)y << 16
               | (uint64_t)(uint16_t)w << 32 | (uint64_t)(uint16_t)h << 48;
    __atomic_store_n(&s_place, v, __ATOMIC_RELAXED);
}

void nv2a_overlay_placement(int *x, int *y, int *w, int *h)
{
    uint64_t v = __atomic_load_n(&s_place, __ATOMIC_RELAXED);
    *x = (int16_t)(v & 0xffff);
    *y = (int16_t)((v >> 16) & 0xffff);
    *w = (int)((v >> 32) & 0xffff);
    *h = (int)((v >> 48) & 0xffff);
}

void nv2a_overlay_set_view(int vx, int vy, int vw, int vh, int ow, int oh)
{
    uint64_t r, o;
    uint32_t q;
    if (vw <= 0 || vh <= 0 || ow <= 0 || oh <= 0)
        vx = vy = vw = vh = ow = oh = 0;
    r = (uint64_t)(uint16_t)vx | (uint64_t)(uint16_t)vy << 16
      | (uint64_t)(uint16_t)vw << 32 | (uint64_t)(uint16_t)vh << 48;
    o = (uint64_t)(uint32_t)ow | (uint64_t)(uint32_t)oh << 32;
    /* Every present calls this: the common case stores nothing. */
    if (__atomic_load_n(&s_view_rect, __ATOMIC_RELAXED) == r
        && __atomic_load_n(&s_view_out, __ATOMIC_RELAXED) == o)
        return;
    q = __atomic_load_n(&s_view_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&s_view_seq, q + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&s_view_rect, r, __ATOMIC_RELAXED);
    __atomic_store_n(&s_view_out, o, __ATOMIC_RELAXED);
    __atomic_store_n(&s_view_seq, q + 2, __ATOMIC_RELEASE);
}

/* 0 when the window and the output are one (no view published). */
static int view_get(int v[6])
{
    uint64_t r, o;
    uint32_t a, b;
    do {
        a = __atomic_load_n(&s_view_seq, __ATOMIC_ACQUIRE);
        r = __atomic_load_n(&s_view_rect, __ATOMIC_RELAXED);
        o = __atomic_load_n(&s_view_out, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        b = __atomic_load_n(&s_view_seq, __ATOMIC_RELAXED);
    } while ((a & 1u) || a != b);
    v[0] = (int16_t)(r & 0xffff);
    v[1] = (int16_t)((r >> 16) & 0xffff);
    v[2] = (int)((r >> 32) & 0xffff);
    v[3] = (int)((r >> 48) & 0xffff);
    v[4] = (int)(uint32_t)o;
    v[5] = (int)(uint32_t)(o >> 32);
    return v[2] > 0 && v[3] > 0 && v[4] > 0 && v[5] > 0;
}

float nv2a_ovl_view_ratio(void)
{
    int v[6];
    return view_get(v) ? (float)v[5] / (float)v[3] : 1.0f;
}

/* Rounds toward minus infinity, so a pixel just outside the view's left
 * or top edge lands outside the output too (C's division would give 0). */
static int floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    return (int)(q - ((a % b) != 0 && ((a < 0) != (b < 0))));
}

void nv2a_overlay_to_output(int *x, int *y)
{
    int v[6];
    if (!view_get(v))
        return;
    /* The output pixel whose square holds the window pixel's centre. */
    *x = floor_div(((int64_t)(*x - v[0]) * 2 + 1) * v[4], (int64_t)v[2] * 2);
    *y = floor_div(((int64_t)(*y - v[1]) * 2 + 1) * v[5], (int64_t)v[3] * 2);
}

void nv2a_overlay_to_window(int *x, int *y)
{
    int v[6];
    if (!view_get(v))
        return;
    *x = v[0] + floor_div((int64_t)*x * v[2], v[4]);
    *y = v[1] + floor_div((int64_t)*y * v[3], v[5]);
}

void nv2a_overlay_view_fit(int ww, int wh, int ow, int oh, int r[4])
{
    r[0] = r[1] = 0;
    r[2] = ww;
    r[3] = wh;
    if (ww <= 0 || wh <= 0 || ow <= 0 || oh <= 0)
        return;
    /* Compared as ww/ow against wh/oh without a division. */
    if ((int64_t)ww * oh > (int64_t)wh * ow) {
        r[2] = (int)(((int64_t)ow * wh * 2 + oh) / ((int64_t)oh * 2));
        r[0] = (ww - r[2]) / 2;
    } else {
        r[3] = (int)(((int64_t)oh * ww * 2 + ow) / ((int64_t)ow * 2));
        r[1] = (wh - r[3]) / 2;
    }
}

/* a * n / d rounded up (up = 1) or down, for d > 0. */
static int64_t scale_round(int64_t a, int64_t n, int64_t d, int up)
{
    int64_t p = a * n, q = p / d;
    if (p % d != 0 && ((p < 0) != up))
        q += up ? 1 : -1;
    return q;
}

void nv2a_overlay_safe_place(const int sa[4], int ww, int wh, int wpw, int wph, const int v[4],
                             int dw, int dh, int r[4])
{
    int vx = 0, vy = 0, vw = wpw, vh = wph;
    int64_t e[4];
    r[0] = r[1] = 0;
    r[2] = dw;
    r[3] = dh;
    if (!sa || ww <= 0 || wh <= 0 || wpw <= 0 || wph <= 0 || dw <= 0 || dh <= 0)
        return;
    if (sa[0] <= 0 && sa[1] <= 0 && sa[0] + sa[2] >= ww && sa[1] + sa[3] >= wh)
        return;
    if (v && v[2] > 0 && v[3] > 0) {
        vx = v[0];
        vy = v[1];
        vw = v[2];
        vh = v[3];
    }
    /* Points to window pixels to output pixels, each edge rounded inward
     * so no pixel of the placement is outside the safe area. */
    e[0] = scale_round(scale_round(sa[0], wpw, ww, 1) - vx, dw, vw, 1);
    e[1] = scale_round(scale_round(sa[1], wph, wh, 1) - vy, dh, vh, 1);
    e[2] = scale_round(scale_round((int64_t)sa[0] + sa[2], wpw, ww, 0) - vx, dw, vw, 0);
    e[3] = scale_round(scale_round((int64_t)sa[1] + sa[3], wph, wh, 0) - vy, dh, vh, 0);
    e[0] = e[0] < 0 ? 0 : e[0];
    e[1] = e[1] < 0 ? 0 : e[1];
    e[2] = e[2] > dw ? dw : e[2];
    e[3] = e[3] > dh ? dh : e[3];
    /* A safe area that leaves nothing (a mid-rotation report) keeps the
     * whole output for this present rather than an empty menu. */
    if (e[2] - e[0] <= 0 || e[3] - e[1] <= 0)
        return;
    r[0] = (int)e[0];
    r[1] = (int)e[1];
    r[2] = (int)(e[2] - e[0]);
    r[3] = (int)(e[3] - e[1]);
}

void nv2a_overlay_set_presenter(const char *name)
{
    __atomic_store_n(&s_presenter, name, __ATOMIC_RELAXED);
}

const char *nv2a_overlay_presenter(void)
{
    return __atomic_load_n(&s_presenter, __ATOMIC_RELAXED);
}

/* ── Writer side ── */

struct nv2a_ovl_build *nv2a_overlay_build_begin(enum nv2a_overlay_layer l,
                                                uint32_t out_w, uint32_t out_h)
{
    struct layer *y = &s_layer[l];
    struct slot *s;
    if (!layer_armed(l))
        return NULL;
    s = &y->s[y->back];
    y->build.vtx = s->vtx;
    y->build.idx = s->idx;
    y->build.cmd = s->cmd;
    y->build.nvtx = y->build.nidx = y->build.ncmd = 0;
    y->build.out_w = out_w;
    y->build.out_h = out_h;
    y->build.cut = 0;
    y->build.dirty_lo = 0;
    y->build.dirty_hi = UINT32_MAX;
    return &y->build;
}

void nv2a_overlay_build_publish(enum nv2a_overlay_layer l, uint32_t sum)
{
    struct layer *y = &s_layer[l];
    struct slot *s;
    const struct nv2a_ovl_atlas *a;
    if (!layer_armed(l))
        return;
    s = &y->s[y->back];
    a = nv2a_ovl_font_atlas();
    s->list.vtx = s->vtx;
    s->list.idx = s->idx;
    s->list.cmd = s->cmd;
    s->list.nvtx = y->build.nvtx;
    s->list.nidx = y->build.nidx;
    s->list.ncmd = y->build.ncmd;
    s->list.out_w = y->build.out_w;
    s->list.out_h = y->build.out_h;
    s->list.layer = (uint32_t)l;
    s->list.gen = ++y->gen;
    s->list.atlas_gen = a ? a->gen : 0;
    s->list.sum = sum;
    s->list.dirty_lo = y->build.dirty_lo < y->build.nvtx ? y->build.dirty_lo : y->build.nvtx;
    s->list.dirty_hi = y->build.dirty_hi < y->build.nvtx ? y->build.dirty_hi : y->build.nvtx;
    if (s->list.dirty_hi < s->list.dirty_lo)
        s->list.dirty_hi = s->list.dirty_lo;
    __atomic_store_n(&s_published, 1, __ATOMIC_RELEASE);
    if (y->build.cut && !y->cut_logged) {
        y->cut_logged = 1;
        fprintf(stderr, OVL_LOGP "%s: the page did not fit (%u vertices, %u commands);"
                " the rest is cut\n", s_layer_name[l], y->build.cap_vtx, y->build.cap_cmd);
    }
    y->back = __atomic_exchange_n(&y->ready, y->back | FRESH, __ATOMIC_ACQ_REL) & 3u;
    show(l, 1);
    bump();
}

mu_Context *nv2a_overlay_ui_begin(enum nv2a_overlay_layer l)
{
    struct layer *y = &s_layer[l];
    int px, py, w, h;
    mu_Rect r;
    if (!layer_armed(l))
        return NULL;
    nv2a_overlay_placement(&px, &py, &w, &h);
    if (w <= 0 || h <= 0)
        w = 1920, h = 1080;   /* before the first present: the bake's size */
    y->ui_w = (uint32_t)w;
    y->ui_h = (uint32_t)h;
    r = mu_rect(0, 0, w, h);
    mu_begin(y->ctx);
    /* One window over the whole placement: microui needs a root
     * container, and every page draws in output pixels inside it. */
    mu_get_container(y->ctx, "ovl")->rect = r;
    mu_begin_window_ex(y->ctx, "ovl", r,
                       MU_OPT_NOFRAME | MU_OPT_NOTITLE | MU_OPT_NORESIZE | MU_OPT_NOSCROLL
                           | MU_OPT_NOINTERACT | MU_OPT_NOCLOSE);
    return y->ctx;
}

void nv2a_overlay_ui_publish(enum nv2a_overlay_layer l)
{
    struct layer *y = &s_layer[l];
    struct nv2a_ovl_build *b;
    if (!layer_armed(l))
        return;
    mu_end_window(y->ctx);
    mu_end(y->ctx);
    b = nv2a_overlay_build_begin(l, y->ui_w, y->ui_h);
    nv2a_ovl_convert(y->ctx, b);
    nv2a_overlay_build_publish(l, nv2a_overlay_list_sum(b->vtx, b->nvtx, b->idx, b->nidx,
                                                        b->cmd, b->ncmd));
}

void nv2a_overlay_hide(enum nv2a_overlay_layer l)
{
    show(l, 0);
}

int nv2a_overlay_menu_trylock(void)
{
    return !__atomic_exchange_n(&s_menu_lock, 1, __ATOMIC_ACQUIRE);
}

void nv2a_overlay_menu_unlock(void)
{
    __atomic_store_n(&s_menu_lock, 0, __ATOMIC_RELEASE);
}

mu_Context *nv2a_ovl_ctx(enum nv2a_overlay_layer l)
{
    return s_layer[l].ctx;
}

/* ── Reader side ── */

uint32_t nv2a_overlay_visible(void)
{
    return __atomic_load_n(&s_visible, __ATOMIC_RELAXED);
}

int nv2a_overlay_wants_output(uint32_t visible)
{
    return (visible & (1u << NV2A_OVL_MENU)) != 0;
}

int nv2a_overlay_hold_output(uint32_t visible, double now_ms, double *until)
{
    if (nv2a_overlay_wants_output(visible)) {
        *until = now_ms + NV2A_OVL_HOLD_MS;
        return 1;
    }
    return *until > 0 && now_ms < *until;
}

const struct nv2a_ovl_list *nv2a_overlay_acquire(enum nv2a_overlay_layer l)
{
    struct layer *y = &s_layer[l];
    if (!(nv2a_overlay_visible() & (1u << l)) || !layer_armed(l))
        return NULL;
    if (__atomic_load_n(&y->ready, __ATOMIC_ACQUIRE) & FRESH)
        y->front = __atomic_exchange_n(&y->ready, y->front, __ATOMIC_ACQ_REL) & 3u;
    return y->s[y->front].list.gen ? &y->s[y->front].list : NULL;
}

int nv2a_overlay_lists(const struct nv2a_ovl_list *out[NV2A_OVL_COUNT])
{
    const struct nv2a_ovl_atlas *a = nv2a_ovl_font_atlas();
    int l, n = 0;
    for (l = 0; l < NV2A_OVL_COUNT; l++) {
        const struct nv2a_ovl_list *p = nv2a_overlay_acquire((enum nv2a_overlay_layer)l);
        /* A list composed before a rebake holds the old atlas's texture
         * coordinates: it is left out until its writer composes again. */
        if (p && p->nidx && (!a || !p->atlas_gen || p->atlas_gen == a->gen))
            out[n++] = p;
    }
    return n;
}

uint64_t nv2a_overlay_atlas_gen(void)
{
    const struct nv2a_ovl_atlas *a = nv2a_ovl_font_atlas();
    return a ? a->gen : 0;
}

const struct nv2a_ovl_atlas *nv2a_overlay_atlas(void)
{
    return nv2a_ovl_font_atlas();
}

/* ── Toasts ── */

#define TOASTS 8
#define TOAST_LEN 96
#define TOAST_SHOWN 3
#define TOAST_MS 2000u

static struct { unsigned seq; unsigned ms; char text[TOAST_LEN]; } s_toast[TOASTS];
static unsigned s_toast_head;       /* atomic: pushes so far */

/* The presenting thread's: what it has drained and what it shows. */
static unsigned s_toast_read;
static struct { char text[TOAST_LEN]; uint64_t t0; unsigned ms; } s_shown[TOAST_SHOWN];
static int s_nshown;
static void (*s_toast_hook)(const char *line);   /* the ctest's */
static void (*s_toast_mid)(void);                /* the ctest's */

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 0)))
#endif
static void toast_push(unsigned ms, int log, const char *fmt, va_list ap)
{
    char line[TOAST_LEN];
    unsigned n, k;
    vsnprintf(line, sizeof line, fmt, ap);
    if (log)
        fprintf(stderr, "[TOAST] %s\n", line);
    if (!nv2a_overlay_armed() || !layer_armed(NV2A_OVL_TOAST))
        return;
    /* A seqlock per entry: odd while written, so a reader that sees the
     * sequence move under its copy drops the entry instead of a torn line. */
    n = __atomic_fetch_add(&s_toast_head, 1, __ATOMIC_RELAXED);
    k = n % TOASTS;
    if (s_toast_mid)
        s_toast_mid();
    __atomic_store_n(&s_toast[k].seq, 2 * n + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memcpy(s_toast[k].text, line, sizeof line);
    s_toast[k].ms = ms;
    __atomic_store_n(&s_toast[k].seq, 2 * n + 2, __ATOMIC_RELEASE);
    show(NV2A_OVL_TOAST, 1);
    wake();                         /* already visible: the drain is due */
}

void nv2a_overlay_toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    toast_push(TOAST_MS, 1, fmt, ap);
    va_end(ap);
}

void nv2a_overlay_toast_for(unsigned ms, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    toast_push(ms ? ms : TOAST_MS, 1, fmt, ap);
    va_end(ap);
}

void nv2a_overlay_toast_again_for(unsigned ms, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    toast_push(ms ? ms : TOAST_MS, 0, fmt, ap);
    va_end(ap);
}

/* New toasts into the shown stack; returns 1 when it changed. */
static int toast_drain(uint64_t now_ms)
{
    unsigned head = __atomic_load_n(&s_toast_head, __ATOMIC_ACQUIRE);
    int changed = 0, i;
    if (head - s_toast_read > TOASTS)
        s_toast_read = head - TOASTS;
    for (; s_toast_read != head; s_toast_read++) {
        unsigned n = s_toast_read, k = n % TOASTS, seq, ms;
        int d;
        char text[TOAST_LEN];
        seq = __atomic_load_n(&s_toast[k].seq, __ATOMIC_ACQUIRE);
        /* The head moves before the entry is written: an entry behind its
         * sequence is still being written (or not begun), so stop and take
         * it at the next poll; one ahead was lapped by a newer push. */
        d = (int)(seq - (2 * n + 2));
        if (d < 0)
            break;
        if (d > 0)
            continue;
        memcpy(text, s_toast[k].text, sizeof text);
        ms = s_toast[k].ms;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        /* The sequence only grows: a change under the copy is a lap. */
        if (__atomic_load_n(&s_toast[k].seq, __ATOMIC_RELAXED) != seq)
            continue;
        text[TOAST_LEN - 1] = 0;
        if (s_toast_hook)
            s_toast_hook(text);
        /* The same line still up is kept up, not stacked twice: a note
         * re-pushed while its cause lasts (netplay's waiting toast). */
        for (i = 0; i < s_nshown && strcmp(s_shown[i].text, text); i++)
            ;
        if (i < s_nshown) {
            s_shown[i].ms = ms ? ms : TOAST_MS;
            s_shown[i].t0 = now_ms;
            continue;
        }
        if (s_nshown == TOAST_SHOWN) {
            memmove(&s_shown[0], &s_shown[1], sizeof s_shown[0] * (TOAST_SHOWN - 1));
            s_nshown--;
        }
        memcpy(s_shown[s_nshown].text, text, sizeof text);
        s_shown[s_nshown].ms = ms ? ms : TOAST_MS;
        s_shown[s_nshown++].t0 = now_ms;
        changed = 1;
    }
    for (i = 0; i < s_nshown;) {
        if (now_ms - s_shown[i].t0 >= s_shown[i].ms) {
            memmove(&s_shown[i], &s_shown[i + 1], sizeof s_shown[0] * (size_t)(s_nshown - i - 1));
            s_nshown--;
            changed = 1;
        } else {
            i++;
        }
    }
    return changed;
}

/* ── Image slots ── */

static struct img {
    uint32_t *px[3];
    uint32_t cap;                   /* texels per buffer */
    struct nv2a_ovl_image im[3];
    unsigned ready, back, front;
    uint64_t gen;
} s_img[NV2A_OVL_IMAGES];

int nv2a_overlay_image_set(uint16_t tex, const uint32_t *rgba, int w, int h)
{
    struct img *m;
    uint32_t n = (uint32_t)w * (uint32_t)h;
    int i;
    if (!nv2a_overlay_armed() || tex < 1 || tex > NV2A_OVL_IMAGES || w <= 0 || h <= 0)
        return -1;
    m = &s_img[tex - 1];
    if (!m->cap) {
        for (i = 0; i < 3; i++) {
            m->px[i] = malloc((size_t)n * 4);
            if (!m->px[i]) {
                while (i--)
                    free(m->px[i]);
                return -1;
            }
        }
        m->cap = n;
        m->back = 0;
        m->ready = 1;
        m->front = 2;
    } else if (n > m->cap) {
        fprintf(stderr, OVL_LOGP "image %u: %dx%d is larger than the slot; refused\n", tex, w, h);
        return -1;
    }
    memcpy(m->px[m->back], rgba, (size_t)n * 4);
    m->im[m->back].px = m->px[m->back];
    m->im[m->back].w = (uint32_t)w;
    m->im[m->back].h = (uint32_t)h;
    m->im[m->back].gen = ++m->gen;
    m->back = __atomic_exchange_n(&m->ready, m->back | FRESH, __ATOMIC_ACQ_REL) & 3u;
    bump();
    return 0;
}

const struct nv2a_ovl_image *nv2a_overlay_image(uint16_t tex)
{
    struct img *m;
    if (tex < 1 || tex > NV2A_OVL_IMAGES)
        return NULL;
    m = &s_img[tex - 1];
    if (!__atomic_load_n(&m->cap, __ATOMIC_RELAXED))
        return NULL;
    if (__atomic_load_n(&m->ready, __ATOMIC_ACQUIRE) & FRESH)
        m->front = __atomic_exchange_n(&m->ready, m->front, __ATOMIC_ACQ_REL) & 3u;
    return m->im[m->front].gen ? &m->im[m->front] : NULL;
}

/* ── The presenting thread's tick ── */

static uint64_t s_stats_t;          /* when the strip was last composed */
static uint32_t s_stats_w, s_stats_h, s_toast_w, s_toast_h;

static int s_rebake;                /* atomic: nv2a_overlay_rebake asked */

void nv2a_overlay_rebake(void)
{
    __atomic_store_n(&s_rebake, 1, __ATOMIC_RELEASE);
    wake();
}

/* The atlas baked again at the scale now set, on the presenting thread
 * between frames: the strip and the toasts compose here, and the menu's
 * and the mod status's writers hold the menu's lock while they read the
 * atlas, so none reads it mid-bake. A lock held now waits for the next
 * poll. Every list then composes again (nv2a_overlay_lists leaves out
 * the old ones). */
static void rebake_poll(void)
{
    int sym;
    if (!__atomic_load_n(&s_rebake, __ATOMIC_ACQUIRE) || !nv2a_overlay_armed()
        || !nv2a_overlay_menu_trylock())
        return;
    __atomic_store_n(&s_rebake, 0, __ATOMIC_RELAXED);
    sym = nv2a_ovl_font_symbols();
    if (nv2a_ovl_font_bake(1080, sym) < 0 && (!sym || nv2a_ovl_font_bake(1080, 0) < 0))
        fprintf(stderr, OVL_LOGP "rebake failed; no overlay text\n");
    nv2a_overlay_menu_unlock();
    s_stats_t = 0;
    s_toast_w = s_toast_h = 0;
    bump();
}

uint64_t nv2a_overlay_poll(uint64_t now_ms)
{
    uint32_t vis;
    int px, py, w, h;
    rebake_poll();
    vis = __atomic_load_n(&s_visible, __ATOMIC_ACQUIRE);
    nv2a_overlay_placement(&px, &py, &w, &h);
    if (vis && nv2a_overlay_armed() && w > 0 && h > 0) {
        /* The strip at 2 Hz, and at once after a resize. Netplay's
         * connection line goes under it, or alone in its corner. */
        if ((vis & (1u << NV2A_OVL_STATS)) && layer_armed(NV2A_OVL_STATS)
            && (now_ms - s_stats_t >= 500 || !s_stats_t || (uint32_t)w != s_stats_w
                || (uint32_t)h != s_stats_h)) {
            char line[160], net[160];
            int spike = 0, stats = __atomic_load_n(&s_stats_on, __ATOMIC_RELAXED), nq = -1;
            nv2a_ovl_net_line_fn fn = __atomic_load_n(&s_net_fn, __ATOMIC_ACQUIRE);
            if (fn)
                nq = fn(net, sizeof net);
            if (!stats && nq < 0) {
                /* The session's line cleared (an ended session) with the
                 * strip off: nothing left to draw. */
                show(NV2A_OVL_STATS, 0);
                /* The strip turned on between the read and the hide
                 * shows again, as a toast pushed mid-drain does. */
                if (__atomic_load_n(&s_stats_on, __ATOMIC_RELAXED))
                    show(NV2A_OVL_STATS, 1);
            } else {
                mu_Context *ctx;
                const char *pres = __atomic_load_n(&s_presenter, __ATOMIC_RELAXED);
                if (stats)
                    nv2a_ovl_stats_line(line, sizeof line, pres, &spike);
                ctx = nv2a_overlay_ui_begin(NV2A_OVL_STATS);
                nv2a_ovl_compose_strip(ctx, s_layer[NV2A_OVL_STATS].ui_w,
                                       s_layer[NV2A_OVL_STATS].ui_h, stats ? line : NULL, spike,
                                       nq >= 0 ? net : NULL, nq);
                nv2a_overlay_ui_publish(NV2A_OVL_STATS);
            }
            s_stats_t = now_ms ? now_ms : 1;
            s_stats_w = (uint32_t)w;
            s_stats_h = (uint32_t)h;
        }
        if ((vis & (1u << NV2A_OVL_TOAST)) && layer_armed(NV2A_OVL_TOAST)) {
            int changed = toast_drain(now_ms);
            if ((uint32_t)w != s_toast_w || (uint32_t)h != s_toast_h)
                changed = 1;
            if (!s_nshown && s_toast_read == __atomic_load_n(&s_toast_head, __ATOMIC_ACQUIRE)) {
                show(NV2A_OVL_TOAST, 0);
                /* A push between the drain and the hide shows again. */
                if (__atomic_load_n(&s_toast_head, __ATOMIC_ACQUIRE) != s_toast_read)
                    show(NV2A_OVL_TOAST, 1);
            } else if (changed) {
                const char *lines[TOAST_SHOWN];
                int i;
                mu_Context *ctx;
                for (i = 0; i < s_nshown; i++)
                    lines[i] = s_shown[i].text;
                ctx = nv2a_overlay_ui_begin(NV2A_OVL_TOAST);
                nv2a_ovl_compose_toasts(ctx, s_layer[NV2A_OVL_TOAST].ui_w,
                                        s_layer[NV2A_OVL_TOAST].ui_h, lines, s_nshown);
                nv2a_overlay_ui_publish(NV2A_OVL_TOAST);
                s_toast_w = (uint32_t)w;
                s_toast_h = (uint32_t)h;
            }
        }
    }
    return __atomic_load_n(&s_epoch, __ATOMIC_ACQUIRE)
           ^ ((uint64_t)__atomic_load_n(&s_visible, __ATOMIC_RELAXED) << 56);
}

/* ── Checksum, test reset ── */

static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
    const unsigned char *b = p;
    while (n--) {
        h ^= *b++;
        h *= 16777619u;
    }
    return h;
}

static int32_t q16(float v)
{
    return (int32_t)(v * 16.0f + (v < 0 ? -0.5f : 0.5f));
}

uint32_t nv2a_overlay_list_sum(const struct nv2a_ovl_vtx *vtx, uint32_t nvtx,
                               const uint16_t *idx, uint32_t nidx,
                               const struct nv2a_ovl_cmd *cmd, uint32_t ncmd)
{
    uint32_t h = 2166136261u, i;
    for (i = 0; i < nvtx; i++) {
        /* Positions and UVs at 1/16 px (UVs at 1/16 of a 4096 texel span),
         * so a last-bit float difference between compilers does not move
         * the sum. */
        int32_t q[5];
        q[0] = q16(vtx[i].x);
        q[1] = q16(vtx[i].y);
        q[2] = q16(vtx[i].u * 4096.0f);
        q[3] = q16(vtx[i].v * 4096.0f);
        q[4] = (int32_t)vtx[i].rgba;
        h = fnv(h, q, sizeof q);
    }
    h = fnv(h, idx, nidx * sizeof *idx);
    for (i = 0; i < ncmd; i++) {
        uint32_t c[5];
        c[0] = cmd[i].first;
        c[1] = cmd[i].count;
        c[2] = (uint32_t)(uint16_t)cmd[i].clip[0] | (uint32_t)(uint16_t)cmd[i].clip[1] << 16;
        c[3] = (uint32_t)(uint16_t)cmd[i].clip[2] | (uint32_t)(uint16_t)cmd[i].clip[3] << 16;
        c[4] = cmd[i].tex;
        h = fnv(h, c, sizeof c);
    }
    return h;
}

void nv2a_overlay_reset_for_test(void)
{
    int l, i;
    for (l = 0; l < NV2A_OVL_COUNT; l++)
        free_layer(&s_layer[l]);
    for (l = 0; l < NV2A_OVL_IMAGES; l++) {
        for (i = 0; i < 3; i++)
            free(s_img[l].px[i]);
        memset(&s_img[l], 0, sizeof s_img[l]);
    }
    nv2a_ovl_font_free();
    s_armed = 0;
    s_visible = 0;
    s_epoch = 0;
    s_place = 0;
    s_presenter = NULL;
    s_stats_on = 0;
    s_net_fn = NULL;
    s_menu_lock = 0;
    s_published = 0;
    s_game[0] = 0;
    nv2a_overlay_set_ui_scale(1.0f);
    nv2a_overlay_set_ui_fit(1);
    nv2a_overlay_set_display(NULL);
    nv2a_overlay_set_display_probe(NULL);
    s_wake = NULL;
    s_toast_head = 0;
    s_toast_read = 0;
    s_nshown = 0;
    s_toast_hook = NULL;
    s_toast_mid = NULL;
    memset(s_toast, 0, sizeof s_toast);
    s_stats_t = 0;
    s_stats_w = s_stats_h = s_toast_w = s_toast_h = 0;
    s_rebake = 0;
    nv2a_overlay_set_view(0, 0, 0, 0, 0, 0);
    nv2a_overlay_set_compositor(0, 0);
}

void nv2a_overlay_toast_hook_for_test(void (*seen)(const char *line), void (*mid_push)(void))
{
    s_toast_hook = seen;
    s_toast_mid = mid_push;
}
