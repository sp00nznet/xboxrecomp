/*
 * placement_delta.c - see placement_delta.h.
 */
#include "placement_delta.h"

#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_cfg.h"

uint32_t pd_fnv1a32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = 0x811C9DC5u;
    while (len--) {
        h ^= *p++;
        h *= 0x01000193u;
    }
    return h;
}

static void seterr(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static void warn(struct pd_delta *d, const char *fmt, ...)
{
    va_list ap;
    if (d->n_warn < PD_MAX_WARN) {
        va_start(ap, fmt);
        vsnprintf(d->warn[d->n_warn], sizeof d->warn[0], fmt, ap);
        va_end(ap);
    }
    d->n_warn++;
}

static void refuse(struct pd_row *r, const char *fmt, ...)
{
    va_list ap;
    if (r->state == PD_ST_REFUSED)
        return;     /* the first reason is the one to fix first */
    r->state = PD_ST_REFUSED;
    va_start(ap, fmt);
    vsnprintf(r->why, sizeof r->why, fmt, ap);
    va_end(ap);
}

/* ---- parse ---------------------------------------------------------------- */

/* "fnv1a32:9c1e22d0" -> the hash. Exactly eight hex digits, the form
 * xbr extract delta-check takes, so both sides read the same strings;
 * parsed by hand, since strtoul would also take a sign, a 0x and
 * leading spaces. */
static int parse_check(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    int i;
    if (!s || strncmp(s, "fnv1a32:", 8) || strlen(s) != 16)
        return 0;
    for (i = 8; i < 16; i++) {
        int c = (unsigned char)s[i];
        if (!isxdigit(c))
            return 0;
        v = v << 4 | (uint32_t)(isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
    }
    *out = v;
    return 1;
}

/* Three numbers that fit a guest f32. recomp_cfg reads inf and nan, and a
 * double past FLT_MAX becomes inf as a float: either would land in a
 * record (and, for live sets, in the object or the teleport), so a typo
 * is refused here, never written. */
static int get_vec3(const recomp_cfg *c, const char *key, float out[3])
{
    size_t i;
    if (recomp_cfg_array_len(c, key) != 3)
        return 0;
    for (i = 0; i < 3; i++) {
        recomp_cfg_type t = recomp_cfg_array_type(c, key, i);
        double v;
        if (t != RCFG_FLOAT && t != RCFG_INT)
            return 0;
        v = recomp_cfg_array_float(c, key, i, 0.0);
        if (!isfinite(v) || fabs(v) > FLT_MAX)
            return 0;
        out[i] = (float)v;
    }
    return 1;
}

static int get_u32(const recomp_cfg *c, const char *key, uint32_t *out)
{
    long long v;
    if (recomp_cfg_type_of(c, key) != RCFG_INT)
        return 0;
    v = recomp_cfg_int(c, key, -1);
    if (v < 0 || v > 0xFFFFFFFFll)
        return 0;
    *out = (uint32_t)v;
    return 1;
}

static const char *const k_top[] = {
    "format", "version", "game", "release", "stage", "stage_index", "auto_restart",
    "focus.pos", NULL
};
static const char *const k_edit[] = {
    "set", "entry", "index", "check", "pos", "rot", "remove", "add",
    "from_entry", "from_index", "from_check", NULL
};

static int in_list(const char *const *l, const char *k)
{
    for (; *l; l++)
        if (!strcmp(*l, k))
            return 1;
    return 0;
}

static void copy_str(char *dst, size_t cap, const char *s)
{
    snprintf(dst, cap, "%s", s ? s : "");
}

static void parse_row(const recomp_cfg *c, size_t n, struct pd_row *r)
{
    char k[64];
    const char *s;
    int has_remove, has_add;

#define KEY(name) (snprintf(k, sizeof k, "edit.%zu." name, n), k)
    memset(r, 0, sizeof *r);
    r->set_ix = -1;
    r->line = recomp_cfg_line(c, KEY("set"));
    copy_str(r->set, sizeof r->set, recomp_cfg_string(c, KEY("set"), ""));
    if (!r->set[0]) {
        /* No set: the row's line is wherever its first key is. */
        if (!r->line)
            r->line = recomp_cfg_line(c, KEY("entry"));
        refuse(r, "no set");
    }
    has_remove = recomp_cfg_bool(c, KEY("remove"), 0);
    s = recomp_cfg_string(c, KEY("add"), NULL);
    has_add = s != NULL;
    if (has_add)
        copy_str(r->add_id, sizeof r->add_id, s);
    r->has_pos = get_vec3(c, KEY("pos"), r->pos);
    r->has_rot = get_vec3(c, KEY("rot"), r->rot);
    if (!r->has_pos && recomp_cfg_type_of(c, KEY("pos")) != RCFG_NONE)
        refuse(r, "pos is not 3 finite numbers");
    if (!r->has_rot && recomp_cfg_type_of(c, KEY("rot")) != RCFG_NONE)
        refuse(r, "rot is not 3 finite numbers");
    if (!get_u32(c, KEY("entry"), &r->entry))
        refuse(r, "no entry (a non-negative integer)");
    if (has_remove && has_add) {
        refuse(r, "both remove and add");
        return;
    }
    if (has_add) {
        r->kind = PD_ADD;
        if (!r->add_id[0])
            refuse(r, "add needs an id");
        if (!get_u32(c, KEY("from_entry"), &r->from_entry)
            || !get_u32(c, KEY("from_index"), &r->from_index))
            refuse(r, "add needs from_entry and from_index");
        if (!parse_check(recomp_cfg_string(c, KEY("from_check"), NULL), &r->from_check))
            refuse(r, "add needs from_check = \"fnv1a32:<hex>\"");
        return;
    }
    r->kind = has_remove ? PD_REMOVE : PD_MOVE;
    if (!get_u32(c, KEY("index"), &r->index))
        refuse(r, "no index (a non-negative integer)");
    r->has_check = parse_check(recomp_cfg_string(c, KEY("check"), NULL), &r->check);
    if (!r->has_check)
        refuse(r, "no check = \"fnv1a32:<hex>\"");
    if (r->kind == PD_MOVE && !r->has_pos && !r->has_rot)
        refuse(r, "a move with neither pos nor rot");
#undef KEY
}

int pd_parse(const char *text, const char *name, struct pd_delta *d,
             char *err, size_t errlen)
{
    recomp_cfg *c;
    size_t i, n;

    memset(d, 0, sizeof *d);
    d->stage_index = -1;
    c = recomp_cfg_load_string_aot(text ? text : "", name, err, errlen);
    if (!c)
        return -1;
    copy_str(d->format, sizeof d->format, recomp_cfg_string(c, "format", ""));
    if (strcmp(d->format, PD_FORMAT)) {
        seterr(err, errlen, "%s: format is \"%s\", not \"" PD_FORMAT "\"", name, d->format);
        recomp_cfg_free(c);
        return -1;
    }
    d->version = recomp_cfg_int(c, "version", 0);
    if (d->version < 1 || d->version > PD_VERSION) {
        seterr(err, errlen, "%s: version %lld (this build reads version %d)", name,
               d->version, PD_VERSION);
        recomp_cfg_free(c);
        return -1;
    }
    copy_str(d->game, sizeof d->game, recomp_cfg_string(c, "game", ""));
    copy_str(d->release, sizeof d->release, recomp_cfg_string(c, "release", ""));
    copy_str(d->stage, sizeof d->stage, recomp_cfg_string(c, "stage", ""));
    d->stage_index = recomp_cfg_int(c, "stage_index", -1);
    d->auto_restart = recomp_cfg_bool(c, "auto_restart", 0);
    d->has_focus = get_vec3(c, "focus.pos", d->focus);
    if (!d->has_focus && recomp_cfg_type_of(c, "focus.pos") != RCFG_NONE)
        warn(d, "line %d: focus.pos is not 3 finite numbers, no focus",
             recomp_cfg_line(c, "focus.pos"));

    for (i = 0; i < recomp_cfg_count(c); i++) {
        const char *k = recomp_cfg_key_at(c, i);
        if (!strncmp(k, "edit.", 5)) {
            const char *dot = strchr(k + 5, '.');
            if (dot && in_list(k_edit, dot + 1))
                continue;
        } else if (in_list(k_top, k)) {
            continue;
        }
        warn(d, "line %d: unknown key %s", recomp_cfg_line(c, k), k);
    }

    n = recomp_cfg_table_count(c, "edit");
    if (n) {
        d->rows = (struct pd_row *)calloc(n, sizeof *d->rows);
        if (!d->rows) {
            seterr(err, errlen, "%s: out of memory", name);
            recomp_cfg_free(c);
            return -1;
        }
    }
    for (i = 0; i < n; i++)
        parse_row(c, i, &d->rows[i]);
    d->n_rows = n;
    recomp_cfg_free(c);
    return 0;
}

void pd_free(struct pd_delta *d)
{
    free(d->rows);
    d->rows = NULL;
    d->n_rows = 0;
}

/* ---- validate ------------------------------------------------------------- */

static int rd32(const struct pd_mem *m, uint32_t va, uint32_t *out)
{
    uint8_t *p = m->ptr(m->ctx, va, 4);
    if (!p)
        return 0;
    memcpy(out, p, 4);
    return 1;
}

static int wr32(const struct pd_mem *m, uint32_t va, uint32_t v)
{
    uint8_t *p = m->ptr(m->ctx, va, 4);
    if (!p)
        return 0;
    memcpy(p, &v, 4);
    return 1;
}

/* The header of an entry: 1 with *count and *recs, 0 when the slot or its
 * header cannot be read. A null slot is an empty entry. */
static int entry_hdr(const struct pd_set *s, const struct pd_mem *m, uint32_t entry,
                     uint32_t *hdr, uint32_t *count, uint32_t *recs)
{
    *hdr = *count = *recs = 0;
    if (entry >= s->n_entries || !rd32(m, s->table_va + entry * 4u, hdr))
        return 0;
    if (!*hdr)
        return 1;
    if (!rd32(m, *hdr, count) || !rd32(m, *hdr + 4, recs))
        return 0;
    /* A count past what 32 bits of bytes hold is not a table. */
    if (*count && (*count > UINT32_MAX / s->stride
                   || !m->ptr(m->ctx, *recs, *count * s->stride)))
        return 0;
    return 1;
}

uint32_t pd_record_va(const struct pd_set *s, const struct pd_mem *m,
                      uint32_t entry, uint32_t index)
{
    uint32_t hdr, count, recs;
    if (!entry_hdr(s, m, entry, &hdr, &count, &recs) || index >= count)
        return 0;
    return recs + index * s->stride;
}

static int find_set(const struct pd_set *sets, size_t n, const char *name)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!strcmp(sets[i].name, name))
            return (int)i;
    return -1;
}

static int check_record(struct pd_row *r, const struct pd_set *s, const struct pd_mem *m,
                        uint32_t entry, uint32_t index, uint32_t want, const char *what)
{
    uint32_t hdr, count, recs, va, h;
    const uint8_t *p;
    if (entry >= s->n_entries) {
        refuse(r, "%s entry %u is past the table (%u entries)", what, entry, s->n_entries);
        return 0;
    }
    if (!entry_hdr(s, m, entry, &hdr, &count, &recs)) {
        refuse(r, "%s entry %u cannot be read", what, entry);
        return 0;
    }
    if (index >= count) {
        refuse(r, "%s index %u: entry %u holds %u records", what, index, entry, count);
        return 0;
    }
    va = recs + index * s->stride;
    if (!(p = m->ptr(m->ctx, va, s->stride))) {
        refuse(r, "%s record %u/%u cannot be read", what, entry, index);
        return 0;
    }
    h = pd_fnv1a32(p, s->stride);
    if (h != want) {
        refuse(r, "%s record hashes fnv1a32:%08x, the file says %08x", what, h, want);
        return 0;
    }
    r->record_va = va;
    return 1;
}

/* a and b count against one cap: the same set, or one nonzero pool. */
static int same_pool(const struct pd_set *a, const struct pd_set *b)
{
    return a == b || (a->pool && a->pool == b->pool);
}

int pd_validate(struct pd_delta *d, const char *game, const char *release,
                const struct pd_set *sets, size_t n_sets, const struct pd_mem *m,
                char *err, size_t errlen)
{
    size_t i, k;
    int bad = 0;
    const char *whole = NULL;
    char why[128];

    if (game && strcmp(d->game, game)) {
        snprintf(why, sizeof why, "for game \"%s\", this is %s", d->game, game);
        whole = why;
    } else if (release && strcmp(d->release, release)) {
        snprintf(why, sizeof why, "for release \"%s\", this is %s", d->release, release);
        whole = why;
    }
    if (whole) {
        seterr(err, errlen, "%s", whole);
        for (i = 0; i < d->n_rows; i++)
            refuse(&d->rows[i], "the file is refused: %s", whole);
        return -1;
    }

    for (i = 0; i < d->n_rows; i++) {
        struct pd_row *r = &d->rows[i];
        const struct pd_set *s;
        if (r->state == PD_ST_REFUSED)
            continue;
        r->state = PD_ST_OK;
        r->set_ix = find_set(sets, n_sets, r->set);
        if (r->set_ix < 0) {
            refuse(r, "unknown set \"%s\"", r->set);
            continue;
        }
        s = &sets[r->set_ix];
        if (s->stride > PD_MAX_STRIDE || s->pos_at + 12 > s->stride
            || s->rot_at + 12 > s->stride) {
            refuse(r, "set %s: a layout this reader cannot write", s->name);
            continue;
        }
        if (r->kind == PD_ADD) {
            uint32_t hdr, count, recs;
            if (s->no_adds) {
                refuse(r, "adds to set %s are refused in this build", s->name);
                continue;
            }
            if (r->entry >= s->n_entries || !entry_hdr(s, m, r->entry, &hdr, &count, &recs)) {
                refuse(r, "entry %u cannot be read", r->entry);
                continue;
            }
            check_record(r, s, m, r->from_entry, r->from_index, r->from_check, "from");
        } else {
            check_record(r, s, m, r->entry, r->index, r->check, "the");
        }
        if (r->state == PD_ST_REFUSED)
            continue;
        /* A row that repeats an earlier row's key (or add id) is the one
         * refused: the earlier one is what the file meant first. */
        for (k = 0; k < i; k++) {
            const struct pd_row *o = &d->rows[k];
            if (o->state == PD_ST_REFUSED || o->set_ix != r->set_ix)
                continue;
            if (r->kind == PD_ADD && o->kind == PD_ADD && !strcmp(o->add_id, r->add_id)) {
                refuse(r, "add id \"%s\" repeats line %d", r->add_id, o->line);
                break;
            }
            if (r->kind != PD_ADD && o->kind != PD_ADD && o->entry == r->entry
                && o->index == r->index) {
                refuse(r, "%s %u/%u repeats line %d", r->set, r->entry, r->index, o->line);
                break;
            }
        }
    }

    /* Caps: an entry's count after its removes and adds, summed over the
     * sets of its pool (the same entry of each: one stage loads them
     * together) against the smallest cap among them. Over the cap, every
     * add of the pool's entry is refused (which of them to keep is the
     * editor's call, not this reader's). */
    for (i = 0; i < d->n_rows; i++) {
        struct pd_row *r = &d->rows[i];
        const struct pd_set *s;
        uint32_t cap = 0;
        long long n = 0;
        size_t x;
        if (r->kind != PD_ADD || r->state == PD_ST_REFUSED)
            continue;
        s = &sets[r->set_ix];
        for (x = 0; x < n_sets; x++) {
            uint32_t hdr, count, recs;
            if (!same_pool(s, &sets[x]))
                continue;
            if (sets[x].cap && (!cap || sets[x].cap < cap))
                cap = sets[x].cap;
            if (entry_hdr(&sets[x], m, r->entry, &hdr, &count, &recs))
                n += count;
        }
        if (!cap)
            continue;
        for (k = 0; k < d->n_rows; k++) {
            const struct pd_row *o = &d->rows[k];
            if (o->state == PD_ST_REFUSED || o->entry != r->entry
                || !same_pool(s, &sets[o->set_ix]))
                continue;
            if (o->kind == PD_ADD)
                n++;
            else if (o->kind == PD_REMOVE)
                n--;
        }
        if (n > (long long)cap)
            for (k = 0; k < d->n_rows; k++) {
                struct pd_row *o = &d->rows[k];
                if (o->kind == PD_ADD && o->state != PD_ST_REFUSED && o->entry == r->entry
                    && same_pool(s, &sets[o->set_ix])) {
                    if (s->pool)
                        refuse(o, "pool %u entry %u would hold %lld records, the cap is %u",
                               s->pool, r->entry, n, cap);
                    else
                        refuse(o, "%s entry %u would hold %lld records, the cap is %u",
                               s->name, r->entry, n, cap);
                }
            }
    }
    for (i = 0; i < d->n_rows; i++)
        bad += d->rows[i].state == PD_ST_REFUSED;
    return bad;
}

/* ---- apply and revert ----------------------------------------------------- */

static int journal(struct pd_journal *j, const struct pd_mem *m, uint32_t va, uint32_t len)
{
    size_t i;
    uint8_t *p;
    for (i = 0; i < j->n; i++)
        if (j->e[i].va == va && j->e[i].len >= len)
            return 1;   /* the first write's bytes are the ones to restore */
    if (len > PD_MAX_STRIDE || !(p = m->ptr(m->ctx, va, len)))
        return 0;
    if (j->n == j->cap) {
        size_t cap = j->cap ? j->cap * 2 : 64;
        struct pd_jent *e = (struct pd_jent *)realloc(j->e, cap * sizeof *e);
        if (!e)
            return 0;
        j->e = e;
        j->cap = cap;
    }
    j->e[j->n].va = va;
    j->e[j->n].len = len;
    memcpy(j->e[j->n].old, p, len);
    j->n++;
    return 1;
}

int pd_journal_write(struct pd_journal *j, const struct pd_mem *m, uint32_t va,
                     const void *src, uint32_t len)
{
    uint8_t *p;
    if (!journal(j, m, va, len) || !(p = m->ptr(m->ctx, va, len)))
        return 0;
    memcpy(p, src, len);
    return 1;
}

static void put_pose(uint8_t *rec, const struct pd_set *s, const struct pd_row *r)
{
    if (r->has_pos)
        memcpy(rec + s->pos_at, r->pos, 12);
    if (r->has_rot)
        memcpy(rec + s->rot_at, r->rot, 12);
}

static int is_full(unsigned flags, const struct pd_set *s, const struct pd_row *r)
{
    return !(flags & PD_APPLY_LIVE) || (r->kind == PD_MOVE && s->live);
}

/* Copy one entry into the arena with its removes and adds; 1 when done. */
static int copy_entry(struct pd_delta *d, const struct pd_set *sets, int set_ix,
                      uint32_t entry, const struct pd_mem *m, struct pd_arena *a,
                      struct pd_journal *j, char *why, size_t whylen)
{
    const struct pd_set *s = &sets[set_ix];
    uint32_t hdr, count, recs, n = 0, adds = 0, need, base, out, i;
    size_t k;
    uint8_t *dst;

    if (!entry_hdr(s, m, entry, &hdr, &count, &recs)) {
        snprintf(why, whylen, "entry %u cannot be read", entry);
        return 0;
    }
    for (k = 0; k < d->n_rows; k++) {
        const struct pd_row *r = &d->rows[k];
        if (r->state == PD_ST_OK && r->set_ix == set_ix && r->entry == entry
            && r->kind == PD_ADD)
            adds++;
    }
    n = count + adds;
    if (n < count || n > (UINT32_MAX - 8) / s->stride) {
        snprintf(why, whylen, "entry %u would hold %u + %u records", entry, count, adds);
        return 0;
    }
    need = 8 + n * s->stride;
    base = (a->used + 15u) & ~15u;
    if (base > a->size || need > a->size - base) {
        snprintf(why, whylen, "the arena is full (%u of %u bytes; entry %u needs %u)",
                 a->used, a->size, entry, need);
        return 0;
    }
    if (!(dst = m->ptr(m->ctx, a->va + base, need))) {
        snprintf(why, whylen, "the arena cannot be written");
        return 0;
    }
    if (!journal(j, m, s->table_va + entry * 4u, 4)) {
        snprintf(why, whylen, "the journal is full");
        return 0;
    }
    out = 0;
    for (i = 0; i < count; i++) {
        int removed = 0;
        for (k = 0; k < d->n_rows; k++) {
            const struct pd_row *r = &d->rows[k];
            if (r->state == PD_ST_OK && r->set_ix == set_ix && r->entry == entry
                && r->kind == PD_REMOVE && r->index == i)
                removed = 1;
        }
        if (removed)
            continue;
        memcpy(dst + 8 + out * s->stride, m->ptr(m->ctx, recs + i * s->stride, s->stride),
               s->stride);
        out++;
    }
    for (k = 0; k < d->n_rows; k++) {
        const struct pd_row *r = &d->rows[k];
        uint8_t *rec;
        if (r->state != PD_ST_OK || r->set_ix != set_ix || r->entry != entry
            || r->kind != PD_ADD)
            continue;
        rec = dst + 8 + out * s->stride;
        /* The source after this file's moves: an add of a moved record
         * starts from where the move put it, then takes its own pose. */
        memcpy(rec, m->ptr(m->ctx, r->record_va, s->stride), s->stride);
        put_pose(rec, s, r);
        out++;
    }
    memcpy(dst, &out, 4);
    i = a->va + base + 8;
    memcpy(dst + 4, &i, 4);
    wr32(m, s->table_va + entry * 4u, a->va + base);
    a->used = base + need;
    return 1;
}

int pd_apply(struct pd_delta *d, const struct pd_set *sets, size_t n_sets,
             const struct pd_mem *m, struct pd_arena *a, struct pd_journal *j,
             unsigned flags)
{
    size_t i, k;
    int done = 0;
    (void)n_sets;

    /* Moves first, in place: a copied entry then carries them. */
    for (i = 0; i < d->n_rows; i++) {
        struct pd_row *r = &d->rows[i];
        const struct pd_set *s;
        uint8_t *rec;
        if (r->state != PD_ST_OK || r->kind != PD_MOVE)
            continue;
        s = &sets[r->set_ix];
        if (!is_full(flags, s, r))
            continue;
        if (!journal(j, m, r->record_va, s->stride)
            || !(rec = m->ptr(m->ctx, r->record_va, s->stride))) {
            refuse(r, "the journal is full");
            continue;
        }
        put_pose(rec, s, r);
        r->state = PD_ST_APPLIED;
        done++;
    }
    if (!(flags & PD_APPLY_LIVE)) {
        for (i = 0; i < d->n_rows; i++) {
            struct pd_row *r = &d->rows[i];
            char why[96];
            int first = 1;
            if (r->state != PD_ST_OK || r->kind == PD_MOVE)
                continue;
            for (k = 0; k < i; k++) {
                const struct pd_row *o = &d->rows[k];
                if (o->kind != PD_MOVE && o->set_ix == r->set_ix && o->entry == r->entry
                    && o->state != PD_ST_REFUSED)
                    first = 0;
            }
            if (!first)
                continue;   /* its entry was handled with an earlier row */
            if (copy_entry(d, sets, r->set_ix, r->entry, m, a, j, why, sizeof why)) {
                for (k = i; k < d->n_rows; k++) {
                    struct pd_row *o = &d->rows[k];
                    if (o->state == PD_ST_OK && o->kind != PD_MOVE && o->set_ix == r->set_ix
                        && o->entry == r->entry) {
                        o->state = PD_ST_APPLIED;
                        done++;
                    }
                }
            } else {
                for (k = i; k < d->n_rows; k++) {
                    struct pd_row *o = &d->rows[k];
                    if (o->state == PD_ST_OK && o->kind != PD_MOVE && o->set_ix == r->set_ix
                        && o->entry == r->entry)
                        refuse(o, "%s", why);
                }
            }
        }
    }
    for (i = 0; i < d->n_rows; i++)
        if (d->rows[i].state == PD_ST_OK)
            d->rows[i].state = PD_ST_PENDING;
    return done;
}

size_t pd_revert(struct pd_journal *j, const struct pd_mem *m)
{
    size_t n = j->n;
    while (j->n) {
        struct pd_jent *e = &j->e[--j->n];
        uint8_t *p = m->ptr(m->ctx, e->va, e->len);
        if (p)
            memcpy(p, e->old, e->len);
    }
    return n;
}

void pd_journal_free(struct pd_journal *j)
{
    free(j->e);
    j->e = NULL;
    j->n = j->cap = 0;
}
