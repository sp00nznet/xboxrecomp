/*
 * placement_delta (src/enhance/placement_delta.c) on a made-up memory
 * image: two sets ("enemy", stride 0x5C, cap 4; "item", stride 0x28, live,
 * no cap; a third for the pool case), a table of four slots each, headers and records of patterned
 * bytes, and an arena. No game data.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "placement_delta.h"

static int s_fail;
#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            s_fail = 1;                                                          \
        }                                                                        \
    } while (0)

#define BASE 0x10000u
#define SIZE 0x8000u
#define T_EN 0x10000u      /* enemy table: 4 slots */
#define T_IT 0x10010u      /* item table: 4 slots */
#define H_EN1 0x10100u     /* enemy entry 1: 3 records */
#define R_EN1 0x10110u
#define H_IT1 0x10400u     /* item entry 1: 2 records */
#define R_IT1 0x10410u
#define T_GEM 0x10020u     /* the pool test's third table: 4 slots */
#define H_GEM1 0x10500u
#define R_GEM1 0x10510u
#define ARENA 0x14000u

static uint8_t s_img[SIZE];
static uint32_t s_arena_size = 0x400;

static uint8_t *mem_ptr(void *ctx, uint32_t va, uint32_t len)
{
    (void)ctx;
    if (va < BASE || len > SIZE || va - BASE > SIZE - len)
        return NULL;
    return s_img + (va - BASE);
}
static const struct pd_mem k_mem = { mem_ptr, NULL };

static const struct pd_set k_sets[] = {
    { "enemy", T_EN, 4, 0x5C, 4, 0x14, 4, 0, 0, 0 },
    { "item", T_IT, 4, 0x28, 4, 0x14, 0, 1, 0, 0 },
};

static void w32(uint32_t va, uint32_t v) { memcpy(mem_ptr(NULL, va, 4), &v, 4); }
static uint32_t r32(uint32_t va)
{
    uint32_t v;
    memcpy(&v, mem_ptr(NULL, va, 4), 4);
    return v;
}
static float rf(uint32_t va)
{
    float v;
    memcpy(&v, mem_ptr(NULL, va, 4), 4);
    return v;
}

static void build_image(void)
{
    uint32_t i, b;
    memset(s_img, 0xEE, sizeof s_img);
    for (i = 0; i < 4; i++) {
        w32(T_EN + i * 4, 0);
        w32(T_IT + i * 4, 0);
    }
    w32(T_EN + 4, H_EN1);
    w32(H_EN1, 3);
    w32(H_EN1 + 4, R_EN1);
    for (i = 0; i < 3 * 0x5C; i++)
        s_img[R_EN1 - BASE + i] = (uint8_t)(i * 7 + 1);
    w32(T_IT + 4, H_IT1);
    w32(H_IT1, 2);
    w32(H_IT1 + 4, R_IT1);
    for (b = 0; b < 2 * 0x28; b++)
        s_img[R_IT1 - BASE + b] = (uint8_t)(b * 13 + 5);
}

/* The image equals ref outside the arena (copies stay there after a
 * revert, unreferenced: the caller reuses the arena at the next load). */
static int same_outside_arena(const uint8_t *ref)
{
    uint32_t lo = ARENA - BASE, hi = lo + 0x400;
    return !memcmp(s_img, ref, lo) && !memcmp(s_img + hi, ref + hi, SIZE - hi);
}

static uint32_t hash_of(uint32_t va, uint32_t len) { return pd_fnv1a32(mem_ptr(NULL, va, len), len); }

static char *fmt_delta(const char *body)
{
    static char buf[8192];
    snprintf(buf, sizeof buf,
             "format = \"xbr-placement-delta\"\nversion = 1\ngame = \"test\"\n"
             "release = \"r1\"\nstage = \"S1\"\nstage_index = 1\n"
             "[focus]\npos = [1.0, 2.0, 3.0]\n%s",
             body);
    return buf;
}

static int load(struct pd_delta *d, const char *body)
{
    char err[256] = "";
    int rc = pd_parse(fmt_delta(body), "test.toml", d, err, sizeof err);
    if (rc)
        fprintf(stderr, "parse: %s\n", err);
    return rc;
}

static void test_fnv(void)
{
    /* The published FNV-1a 32 vectors. */
    CHECK(pd_fnv1a32("", 0) == 0x811C9DC5u);
    CHECK(pd_fnv1a32("a", 1) == 0xE40C292Cu);
    CHECK(pd_fnv1a32("foobar", 6) == 0xBF9CF968u);
}

static void test_cases(void)
{
    static uint8_t orig[SIZE], after[SIZE];
    char body[4096], err[256];
    struct pd_delta d;
    struct pd_journal j = { 0 };
    struct pd_arena a = { ARENA, 0, 0 };
    uint32_t h0, h1, h2, hi0, hdr;
    int n;

    a.size = s_arena_size;
    build_image();
    memcpy(orig, s_img, SIZE);
    h0 = hash_of(R_EN1, 0x5C);
    h1 = hash_of(R_EN1 + 0x5C, 0x5C);
    h2 = hash_of(R_EN1 + 0xB8, 0x5C);
    hi0 = hash_of(R_IT1, 0x28);

    /* move enemy 1/0, remove enemy 1/2, add a clone of 1/1, move item 1/0,
     * an unknown key, and a row with a bad hash. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "pos = [10.0, 20.0, 30.0]\nrot = [0.5, 1.5, 2.5]\nhint = \"x\"\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 2\ncheck = \"fnv1a32:%08x\"\n"
             "remove = true\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nadd = \"e1\"\nfrom_entry = 1\n"
             "from_index = 1\nfrom_check = \"fnv1a32:%08x\"\npos = [7.0, 8.0, 9.0]\n"
             "[[edit]]\nset = \"item\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "pos = [-1.0, -2.0, -3.0]\n"
             "[[edit]]\nset = \"item\"\nentry = 1\nindex = 1\ncheck = \"fnv1a32:deadbeef\"\n"
             "pos = [0.0, 0.0, 0.0]\n",
             h0, h2, h1, hi0);
    CHECK(load(&d, body) == 0);
    CHECK(d.n_rows == 5);
    CHECK(d.has_focus && d.focus[2] == 3.0f);
    CHECK(d.stage_index == 1 && !strcmp(d.stage, "S1"));
    CHECK(d.n_warn == 1 && strstr(d.warn[0], "hint"));
    n = pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err);
    CHECK(n == 1);
    CHECK(d.rows[4].state == PD_ST_REFUSED && strstr(d.rows[4].why, "hashes"));

    /* Live: only the item move (a live set) applies; the enemy rows wait. */
    n = pd_apply(&d, k_sets, 2, &k_mem, &a, &j, PD_APPLY_LIVE);
    CHECK(n == 1);
    CHECK(d.rows[3].state == PD_ST_APPLIED);
    CHECK(d.rows[0].state == PD_ST_PENDING && d.rows[1].state == PD_ST_PENDING);
    CHECK(rf(R_IT1 + 4) == -1.0f && rf(R_IT1 + 12) == -3.0f);
    CHECK(r32(T_EN + 4) == H_EN1);
    pd_revert(&j, &k_mem);
    CHECK(!memcmp(s_img, orig, SIZE));

    /* Full: the enemy entry is copied, 1/2 dropped, the clone at the end. */
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 1);
    n = pd_apply(&d, k_sets, 2, &k_mem, &a, &j, 0);
    CHECK(n == 4);
    CHECK(rf(R_EN1 + 4) == 10.0f && rf(R_EN1 + 0x14) == 0.5f && rf(R_EN1 + 0x1C) == 2.5f);
    hdr = r32(T_EN + 4);
    CHECK(hdr >= ARENA && hdr < ARENA + a.size);
    CHECK(r32(hdr) == 3);
    CHECK(r32(hdr + 4) == hdr + 8);
    /* record 0 is the moved one, record 1 the original 1, record 2 the
     * clone of 1 with its own pos and 1's rotation. */
    CHECK(!memcmp(mem_ptr(NULL, hdr + 8, 0x5C), mem_ptr(NULL, R_EN1, 0x5C), 0x5C));
    CHECK(!memcmp(mem_ptr(NULL, hdr + 8 + 0x5C, 0x5C), orig + (R_EN1 + 0x5C - BASE), 0x5C));
    CHECK(rf(hdr + 8 + 0xB8 + 4) == 7.0f);
    CHECK(!memcmp(mem_ptr(NULL, hdr + 8 + 0xB8 + 0x10, 0x5C - 0x10),
                  orig + (R_EN1 + 0x5C + 0x10 - BASE), 0x5C - 0x10));
    CHECK(!memcmp(mem_ptr(NULL, hdr + 8 + 0xB8, 4), orig + (R_EN1 + 0x5C - BASE), 4));
    /* The original records are where they were (live objects point at them). */
    CHECK(!memcmp(mem_ptr(NULL, R_EN1 + 0x5C, 0xB8), orig + (R_EN1 + 0x5C - BASE), 0xB8));
    CHECK(rf(R_IT1 + 4) == -1.0f);

    /* Revert: byte for byte, outside the arena. */
    CHECK(pd_revert(&j, &k_mem) > 0);
    CHECK(j.n == 0);
    CHECK(!memcmp(s_img, orig, ARENA - BASE));
    CHECK(!memcmp(s_img + (ARENA - BASE) + a.size, orig + (ARENA - BASE) + a.size,
                  SIZE - (ARENA - BASE) - a.size));

    /* Reapply after revert: the same bytes. */
    a.used = 0;
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 1);
    pd_apply(&d, k_sets, 2, &k_mem, &a, &j, 0);
    memcpy(after, s_img, SIZE);
    pd_revert(&j, &k_mem);
    a.used = 0;
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 1);
    pd_apply(&d, k_sets, 2, &k_mem, &a, &j, 0);
    CHECK(!memcmp(s_img, after, SIZE));
    pd_revert(&j, &k_mem);
    a.used = 0;

    /* A wrong release (or game) refuses the file whole. */
    CHECK(pd_validate(&d, "test", "r2", k_sets, 2, &k_mem, err, sizeof err) == -1);
    CHECK(strstr(err, "r1") != NULL);
    CHECK(d.rows[0].state == PD_ST_REFUSED && d.rows[3].state == PD_ST_REFUSED);
    CHECK(pd_validate(&d, "other", NULL, k_sets, 2, &k_mem, err, sizeof err) == -1);
    pd_free(&d);

    /* The cap: entry 1 holds 3, the cap is 4, two adds take it to 5. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"enemy\"\nentry = 1\nadd = \"a\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nadd = \"b\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nadd = \"b\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\n",
             h0, h0, h0);
    CHECK(load(&d, body) == 0);
    n = pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err);
    CHECK(n == 3);
    CHECK(strstr(d.rows[2].why, "repeats") != NULL);
    CHECK(strstr(d.rows[0].why, "cap") != NULL);
    pd_free(&d);

    /* A full arena refuses the entry's rows; nothing is written. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "remove = true\n",
             h0);
    CHECK(load(&d, body) == 0);
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 0);
    a.size = 0x40;
    CHECK(pd_apply(&d, k_sets, 2, &k_mem, &a, &j, 0) == 0);
    CHECK(d.rows[0].state == PD_ST_REFUSED && strstr(d.rows[0].why, "arena"));
    CHECK(same_outside_arena(orig));
    a.size = s_arena_size;
    pd_free(&d);

    /* An add into an empty entry (a null slot) gets a header of its own. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"item\"\nentry = 3\nadd = \"c\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\npos = [4.0, 5.0, 6.0]\n",
             hi0);
    CHECK(load(&d, body) == 0);
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 0);
    CHECK(pd_apply(&d, k_sets, 2, &k_mem, &a, &j, 0) == 1);
    hdr = r32(T_IT + 12);
    CHECK(hdr && r32(hdr) == 1 && rf(r32(hdr + 4) + 4) == 4.0f);
    pd_revert(&j, &k_mem);
    a.used = 0;
    CHECK(r32(T_IT + 12) == 0);
    pd_free(&d);

    /* Rows that do not say enough, and an unknown set or an index past the entry. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 0\npos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "[[edit]]\nset = \"boss\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "pos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 9\ncheck = \"fnv1a32:%08x\"\n"
             "pos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"enemy\"\nentry = 7\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "pos = [1.0, 2.0]\n",
             h0, h0, h0, h0);
    CHECK(load(&d, body) == 0);
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 5);
    CHECK(strstr(d.rows[0].why, "check") != NULL);
    CHECK(strstr(d.rows[1].why, "neither") != NULL);
    CHECK(strstr(d.rows[2].why, "unknown set") != NULL);
    CHECK(strstr(d.rows[3].why, "holds") != NULL);
    CHECK(strstr(d.rows[4].why, "pos") != NULL);
    pd_free(&d);
    CHECK(same_outside_arena(orig));

    /* A row with no set refuses alone; a check that strtoul would take
     * (a sign, a 0x, a space, nine digits) is no check. */
    snprintf(body, sizeof body,
             "[[edit]]\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\npos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:+1\"\n"
             "pos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 1\ncheck = \"fnv1a32:0x1\"\n"
             "pos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"enemy\"\nentry = 1\nindex = 2\ncheck = \"fnv1a32: 1\"\n"
             "pos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"item\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:0%08x\"\n"
             "pos = [1.0, 1.0, 1.0]\n"
             "[[edit]]\nset = \"item\"\nentry = 1\nindex = 1\ncheck = \"fnv1a32:%08X\"\n"
             "pos = [1.0, 1.0, 1.0]\n",
             h0, hi0, hash_of(R_IT1 + 0x28, 0x28));
    CHECK(load(&d, body) == 0);
    CHECK(d.n_rows == 6);
    CHECK(d.rows[0].state == PD_ST_REFUSED && strstr(d.rows[0].why, "no set"));
    CHECK(d.rows[0].line > 0);
    CHECK(strstr(d.rows[1].why, "check") && strstr(d.rows[2].why, "check")
          && strstr(d.rows[3].why, "check") && strstr(d.rows[4].why, "check"));
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 5);
    CHECK(d.rows[5].state == PD_ST_OK);   /* upper-case hex is hex */
    pd_free(&d);

    /* pd_journal_write: the caller's own write, undone by pd_revert. */
    {
        float v = 42.0f;
        CHECK(pd_journal_write(&j, &k_mem, R_IT1 + 4, &v, 4));
        CHECK(rf(R_IT1 + 4) == 42.0f);
        CHECK(!pd_journal_write(&j, &k_mem, BASE + SIZE, &v, 4));
        pd_revert(&j, &k_mem);
        CHECK(same_outside_arena(orig));
    }
    pd_journal_free(&j);
}

/* A pool: "item" and "gem" share entry 1's store, cap 3. Item 1 holds 2
 * and gem 1 holds 1, so one add to either is past the cap; a remove in
 * the other set makes room. */
static void test_pool(void)
{
    static const struct pd_set sets[] = {
        { "enemy", T_EN, 4, 0x5C, 4, 0x14, 4, 0, 0, 0 },
        { "item", T_IT, 4, 0x28, 4, 0x14, 3, 1, 0, 1 },
        { "gem", T_GEM, 4, 0x28, 4, 0x14, 8, 1, 0, 1 },
    };
    char body[2048], err[256];
    struct pd_delta d;
    uint32_t hi0, hg0;

    build_image();
    for (hi0 = 0; hi0 < 4; hi0++)
        w32(T_GEM + hi0 * 4, 0);
    w32(T_GEM + 4, H_GEM1);
    w32(H_GEM1, 1);
    w32(H_GEM1 + 4, R_GEM1);
    memset(mem_ptr(NULL, R_GEM1, 0x28), 0x5A, 0x28);
    hi0 = hash_of(R_IT1, 0x28);
    hg0 = hash_of(R_GEM1, 0x28);

    snprintf(body, sizeof body,
             "[[edit]]\nset = \"gem\"\nentry = 1\nadd = \"g\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\n",
             hg0);
    CHECK(load(&d, body) == 0);
    CHECK(pd_validate(&d, "test", "r1", sets, 3, &k_mem, err, sizeof err) == 1);
    CHECK(strstr(d.rows[0].why, "pool 1") && strstr(d.rows[0].why, "cap is 3"));
    pd_free(&d);

    snprintf(body, sizeof body,
             "[[edit]]\nset = \"gem\"\nentry = 1\nadd = \"g\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\n"
             "[[edit]]\nset = \"item\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:%08x\"\n"
             "remove = true\n",
             hg0, hi0);
    CHECK(load(&d, body) == 0);
    CHECK(pd_validate(&d, "test", "r1", sets, 3, &k_mem, err, sizeof err) == 0);
    pd_free(&d);

    /* Another entry of the pool counts alone: entry 2 is empty. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"item\"\nentry = 2\nadd = \"i\"\nfrom_entry = 1\n"
             "from_index = 0\nfrom_check = \"fnv1a32:%08x\"\n",
             hi0);
    CHECK(load(&d, body) == 0);
    CHECK(pd_validate(&d, "test", "r1", sets, 3, &k_mem, err, sizeof err) == 0);
    pd_free(&d);
}

static void test_refused_files(void)
{
    struct pd_delta d;
    char err[256];
    CHECK(pd_parse("format = \"xbr-placement-delta\"\nversion = 2\n", "v2.toml", &d, err,
                   sizeof err) == -1);
    CHECK(strstr(err, "version 2") != NULL);
    CHECK(pd_parse("format = \"other\"\nversion = 1\n", "o.toml", &d, err, sizeof err) == -1);
    /* An [[edit]] with no set is a refused row, not a refused file. */
    CHECK(pd_parse("format = \"xbr-placement-delta\"\nversion = 1\n[[edit]]\nentry = 1\n",
                   "noset.toml", &d, err, sizeof err) == 0);
    CHECK(d.n_rows == 1 && d.rows[0].state == PD_ST_REFUSED);
    pd_free(&d);
    CHECK(pd_parse("format = \"xbr-placement-delta\"\nversion = 1\nx = {a = 1}\n", "bad.toml",
                   &d, err, sizeof err) == -1);
    /* No rows is a valid file: the stock stage, focus only. */
    CHECK(pd_parse("format = \"xbr-placement-delta\"\nversion = 1\n[focus]\npos = [1, 2, 3]\n",
                   "f.toml", &d, err, sizeof err) == 0);
    CHECK(d.n_rows == 0 && d.has_focus && d.focus[1] == 2.0f);
    pd_free(&d);
}

/* What the Godot plugin writes: toml_lite.dump's output, verbatim (Godot
 * 4.7.2, xboxrecomp-cli's xbr_placements addon), for this test's image: a
 * move with pos and rot (a -0.0 among them), a rot-only move, a remove, an
 * item move with a value String.num rounds to 0.0, an add, focus and
 * auto_restart. Every row must parse and validate, with no warning, so the
 * two sides of the format agree on the file the editor saves. */
static const char k_plugin_delta[] =
    "format = \"xbr-placement-delta\"\n"
    "version = 1\n"
    "game = \"test\"\n"
    "release = \"r1\"\n"
    "stage = \"S1\"\n"
    "stage_index = 1\n"
    "auto_restart = true\n"
    "\n"
    "[focus]\n"
    "pos = [12.5, -3.0, 0.000001]\n"
    "\n"
    "[[edit]]\n"
    "set = \"enemy\"\n"
    "entry = 1\n"
    "index = 0\n"
    "check = \"fnv1a32:4b8745ed\"\n"
    "pos = [486.0, -202.0, -895.0]\n"
    "rot = [-0.0, -0.25, 3.141593]\n"
    "\n"
    "[[edit]]\n"
    "set = \"enemy\"\n"
    "entry = 1\n"
    "index = 1\n"
    "check = \"fnv1a32:09b055ed\"\n"
    "rot = [0.0, 4.712389, 0.0]\n"
    "\n"
    "[[edit]]\n"
    "set = \"enemy\"\n"
    "entry = 1\n"
    "index = 2\n"
    "check = \"fnv1a32:b161874d\"\n"
    "remove = true\n"
    "\n"
    "[[edit]]\n"
    "set = \"item\"\n"
    "entry = 1\n"
    "index = 0\n"
    "check = \"fnv1a32:2bdce42d\"\n"
    "pos = [100000.0, 0.0, -0.5]\n"
    "\n"
    "[[edit]]\n"
    "set = \"item\"\n"
    "entry = 1\n"
    "add = \"a1\"\n"
    "from_entry = 1\n"
    "from_index = 1\n"
    "from_check = \"fnv1a32:c4bceabd\"\n"
    "pos = [1.0, 2.0, 3.0]\n"
    "rot = [0.0, 0.0, 0.0]\n";

static void test_plugin_output(void)
{
    struct pd_delta d;
    char err[256] = "";
    size_t i;

    build_image();
    /* The fixture's checks are this image's records. */
    CHECK(hash_of(R_EN1, 0x5C) == 0x4b8745edu);
    CHECK(hash_of(R_IT1 + 0x28, 0x28) == 0xc4bceabdu);
    CHECK(pd_parse(k_plugin_delta, "plugin.toml", &d, err, sizeof err) == 0);
    CHECK(d.n_warn == 0);
    CHECK(d.n_rows == 5 && d.auto_restart && d.has_focus && d.focus[0] == 12.5f);
    CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 0);
    for (i = 0; i < d.n_rows; i++)
        CHECK(d.rows[i].state != PD_ST_REFUSED);
    CHECK(d.rows[0].kind == PD_MOVE && d.rows[0].has_pos && d.rows[0].has_rot);
    CHECK(d.rows[1].kind == PD_MOVE && !d.rows[1].has_pos && d.rows[1].has_rot);
    CHECK(d.rows[2].kind == PD_REMOVE);
    CHECK(d.rows[4].kind == PD_ADD && !strcmp(d.rows[4].add_id, "a1"));
    pd_free(&d);
}

/* A typed value the guest's f32 cannot hold refuses its row (nan, inf, or
 * a finite double past FLT_MAX, which the cast would make inf); a bad
 * focus drops the focus with a warning. A check is exactly 8 hex digits. */
static void test_bad_numbers(void)
{
    static const char *const bad[] = {
        "pos = [nan, 0.0, 0.0]\n", "pos = [0.0, inf, 0.0]\n", "pos = [0.0, 0.0, -inf]\n",
        "pos = [1e39, 0.0, 0.0]\n", "rot = [0.0, -1e39, 0.0]\n", "rot = [nan, 0.0, 0.0]\n",
    };
    static const char *const bad_check[] = {
        "fnv1a32:4b8745e", "fnv1a32:+b8745ed", "fnv1a32:4b8745edd", "fnv1a32:-4b8745e",
        "fnv1a32: b8745ed",
    };
    struct pd_delta d;
    char body[512], err[256];
    size_t i;

    build_image();
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        snprintf(body, sizeof body,
                 "[[edit]]\nset = \"item\"\nentry = 1\nindex = 0\n"
                 "check = \"fnv1a32:2bdce42d\"\n%s", bad[i]);
        CHECK(load(&d, body) == 0);
        CHECK(d.rows[0].state == PD_ST_REFUSED && strstr(d.rows[0].why, "finite"));
        CHECK(pd_validate(&d, "test", "r1", k_sets, 2, &k_mem, err, sizeof err) == 1);
        pd_free(&d);
    }
    CHECK(pd_parse("format = \"xbr-placement-delta\"\nversion = 1\n[focus]\n"
                   "pos = [0.0, 1e39, 0.0]\n", "f.toml", &d, err, sizeof err) == 0);
    CHECK(!d.has_focus && d.n_warn == 1 && strstr(d.warn[0], "focus.pos"));
    pd_free(&d);
    CHECK(pd_parse("format = \"xbr-placement-delta\"\nversion = 1\n[focus]\n"
                   "pos = [nan, 0.0, 0.0]\n", "f.toml", &d, err, sizeof err) == 0);
    CHECK(!d.has_focus && d.n_warn == 1);
    pd_free(&d);
    for (i = 0; i < sizeof bad_check / sizeof bad_check[0]; i++) {
        snprintf(body, sizeof body,
                 "[[edit]]\nset = \"item\"\nentry = 1\nindex = 0\ncheck = \"%s\"\n"
                 "pos = [1.0, 2.0, 3.0]\n", bad_check[i]);
        CHECK(load(&d, body) == 0);
        CHECK(d.rows[0].state == PD_ST_REFUSED && strstr(d.rows[0].why, "check"));
        pd_free(&d);
    }
    /* The largest f32 itself is taken. */
    snprintf(body, sizeof body,
             "[[edit]]\nset = \"item\"\nentry = 1\nindex = 0\ncheck = \"fnv1a32:2bdce42d\"\n"
             "pos = [3.4028234663852886e38, 0.0, 0.0]\n");
    CHECK(load(&d, body) == 0);
    CHECK(d.rows[0].state != PD_ST_REFUSED && d.rows[0].has_pos);
    pd_free(&d);
}

int main(void)
{
    test_fnv();
    test_cases();
    test_refused_files();
    test_pool();
    test_plugin_output();
    test_bad_numbers();
    if (s_fail)
        return 1;
    printf("placement_delta: ok\n");
    return 0;
}
