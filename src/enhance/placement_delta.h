/*
 * placement_delta.h - a stage's placement edits, as a delta file over the
 * title's own placement tables in guest memory.
 *
 * A title keeps what a stage spawns at load in tables of u32 pointers, one
 * slot per entry (a stage index, plus a layer), each to a header
 * { u32 count, u32 records_va } and its records, fixed-size, with a
 * position (3 f32) and a rotation (3 f32 radians) at known offsets. A
 * delta file names records by (set, entry, index) and moves, removes or
 * adds (clones) them. The format, "xbr-placement-delta" version 1, is
 * TOML (docs/runtime/placement-delta.md):
 *
 *   format = "xbr-placement-delta"
 *   version = 1
 *   game = "blinx2"
 *   release = "7-1"
 *   stage = "M21"
 *   stage_index = 5
 *   [focus]
 *   pos = [x, y, z]
 *   [[edit]]  set, entry, index, check = "fnv1a32:<hex>", pos, rot
 *             | remove = true
 *             | add = "<id>", from_entry, from_index, from_check, pos, rot
 *
 * check is the FNV-1a 32 of the record's stride bytes as the export saw
 * them: a row whose record no longer hashes the same (another dump, a
 * stale export) is refused alone. A file for another game or release, or
 * a newer version, is refused whole. Unknown keys are warnings.
 *
 * This file knows no title: the caller gives the sets (pd_set) and a view
 * of guest memory (pd_mem). Every write goes through a journal that keeps
 * the bytes it replaced, so pd_revert puts the tables back byte for byte.
 * An entry whose record count changes is copied into a caller-given arena
 * (header, then records) and its table slot repointed; the original
 * records stay where they were, so objects that point at them stay valid.
 * C11, no globals.
 */
#ifndef PLACEMENT_DELTA_H
#define PLACEMENT_DELTA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PD_FORMAT "xbr-placement-delta"
#define PD_VERSION 1
#define PD_MAX_STRIDE 128

uint32_t pd_fnv1a32(const void *data, size_t len);

/* A placement set: the title's table and its record layout. */
struct pd_set {
    const char *name;           /* "enemy", as the export names it */
    uint32_t table_va;          /* u32 slots, one per entry, to headers */
    uint32_t n_entries;         /* slots in the table */
    uint32_t stride, pos_at, rot_at;
    uint32_t cap;               /* most records one entry may hold after adds; 0: none */
    int live;                   /* moves may be applied while the stage runs */
    int no_adds;                /* adds refused (the caller cannot prove them safe) */
    uint32_t pool;              /* nonzero: sets of one pool spawn into one store and
                                 * count together against the smallest cap of the
                                 * pool, entry by entry (a stage loads the same entry
                                 * of each); 0: the set alone */
};

/* Guest memory: ptr returns where [va, va+len) lives, or NULL when any of
 * it is outside what may be read and written. */
struct pd_mem {
    uint8_t *(*ptr)(void *ctx, uint32_t va, uint32_t len);
    void *ctx;
};

enum pd_kind { PD_MOVE, PD_REMOVE, PD_ADD };
enum pd_state {
    PD_ST_OK = 0,       /* valid, not applied */
    PD_ST_APPLIED,
    PD_ST_PENDING,      /* valid, waits for a full apply (a stage load) */
    PD_ST_REFUSED
};

struct pd_row {
    int kind;
    char set[24];
    int set_ix;                 /* into the caller's sets, after pd_validate */
    uint32_t entry, index;
    uint32_t check;
    int has_check;
    char add_id[32];
    uint32_t from_entry, from_index, from_check;
    int has_pos, has_rot;
    float pos[3], rot[3];
    int line;                   /* the [[edit]]'s line in the file */
    int state;
    char why[96];               /* for a refused row */
    uint32_t record_va;         /* the record moved or removed (or the add's source) */
};

#define PD_MAX_WARN 8

struct pd_delta {
    char format[32];
    long long version;
    char game[32], release[32], stage[32];
    long long stage_index;      /* -1 when not given */
    int auto_restart;
    int has_focus;
    float focus[3];
    struct pd_row *rows;
    size_t n_rows;
    int n_warn;                 /* every warning; the first PD_MAX_WARN kept */
    char warn[PD_MAX_WARN][128];
};

/* Parse a delta's text. 0 on success; -1 when it is not a delta at all (a
 * TOML error, the wrong format, a newer version), with err set and *d
 * empty. Rows that parse but are malformed (no set, no check, a move with
 * neither pos nor rot, both remove and add) come back refused, each with
 * its reason. */
int pd_parse(const char *text, const char *name, struct pd_delta *d,
             char *err, size_t errlen);
void pd_free(struct pd_delta *d);

/* Check the file against the title (game and release; NULL skips one) and
 * each row against the sets and guest memory: the set is known, the entry
 * and index exist, the record hashes to check (the source's to
 * from_check, for an add), no row repeats another's (set, entry, index) or
 * add id, adds are allowed and stay within the set's cap (or its pool's). -1 with err when
 * the file is refused whole (every row is then refused); else the number
 * of rows refused. Call it on unpatched memory (after pd_revert). */
int pd_validate(struct pd_delta *d, const char *game, const char *release,
                const struct pd_set *sets, size_t n_sets, const struct pd_mem *m,
                char *err, size_t errlen);

/* The bytes each write replaced, newest last. */
struct pd_jent {
    uint32_t va, len;
    uint8_t old[PD_MAX_STRIDE];
};
struct pd_journal {
    struct pd_jent *e;
    size_t n, cap;
};

/* Journal [va, va+len) then write src there: a caller's own write (a
 * twin record, a slot it repoints again) that pd_revert then undoes with
 * the rest. A va already journalled keeps its first bytes. 1 on success. */
int pd_journal_write(struct pd_journal *j, const struct pd_mem *m, uint32_t va,
                     const void *src, uint32_t len);

/* Mod-owned guest memory for the copied entries. pd_revert does not free
 * it: the caller sets used back to 0 once nothing points into it (the
 * next stage load). */
struct pd_arena {
    uint32_t va, size, used;
};

#define PD_APPLY_LIVE 1u        /* moves in live sets only; the rest PENDING */

/* Apply the rows pd_validate left valid. Moves write pos and rot in the
 * record (journalled whole, once). An entry with removes or adds is copied
 * into the arena, the moves already in it, removes dropped and adds
 * cloned from their source at the end, and its table slot repointed
 * (journalled); an arena too small refuses that entry's rows. With
 * PD_APPLY_LIVE only moves in sets marked live are applied and every other
 * valid row becomes PENDING. Returns the rows applied. */
int pd_apply(struct pd_delta *d, const struct pd_set *sets, size_t n_sets,
             const struct pd_mem *m, struct pd_arena *a, struct pd_journal *j,
             unsigned flags);

/* Write back every journalled byte, newest first, and empty the journal.
 * Returns the writes undone. */
size_t pd_revert(struct pd_journal *j, const struct pd_mem *m);
void pd_journal_free(struct pd_journal *j);

/* The record a row points at, as pd_validate found it (0: none). */
uint32_t pd_record_va(const struct pd_set *s, const struct pd_mem *m,
                      uint32_t entry, uint32_t index);

#ifdef __cplusplus
}
#endif

#endif /* PLACEMENT_DELTA_H */
