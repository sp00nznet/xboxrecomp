/*
 * xbr_mods.h - the generated mod table's entry and its two functions
 * (drop-in mods D5).
 *
 * The CLI writes <out>/mods/xbr_mods.c from the build set (or a game keeps
 * a tracked mods/xbr_mods.builtin.c for builds that skip the CLI), and
 * xboxrecomp_mods() (cmake/xboxrecomp_mods.cmake) compiles it into the
 * game. This header is the one definition the generated file and a game's
 * hand-written merge share, so it needs neither the enhancements layer nor
 * mod.h.
 *
 * With XBOXRECOMP_ENHANCE off xboxrecomp_mods() compiles no table, so the
 * two functions do not exist: the game calls them only under
 * XBR_HAVE_MOD_TABLE, which xboxrecomp_mods() defines on its target when it
 * adds the table (or under RECOMP_ENV_HAVE_ENHANCE_KEYS, as D5's call site
 * does):
 *
 *   #ifdef XBR_HAVE_MOD_TABLE
 *       xbr_mods_register();
 *   #endif
 *       xbox_enhance_init(".", NULL);
 *
 * A game whose every mod is a package calls xbr_mods_register() before
 * xbox_enhance_init. One that still has hand-written mods (the port, D15)
 * lists them as entries of its own and calls xbr_mods_register_with(own,
 * n) instead: the toolkit keeps only the last table given, so the two must
 * be one table, in (order, id) order, and its origins must match it index
 * for index. Merging by hand and calling xbox_mod_register_table loses
 * that: register_table leaves the origins as they were (none, so every
 * third-party package runs by default; or an earlier xbr_mods_register()'s,
 * which then mark the wrong entries).
 */
#ifndef XBR_MODS_H
#define XBR_MODS_H

#ifdef __cplusplus
extern "C" {
#endif

struct xbr_mod_entry {
    int order;                  /* the manifest's [build] order; ties by id */
    const char *id;             /* the package id, the mod's name */
    /* The package's accessor: its struct xbox_mod, or NULL when it is not
     * built for this release (the entry is then skipped). */
    const void *(*get)(void);
    int third;                  /* 1 for a third-party package, 0 for a built-in */
};

/* The generated entries in (order, id) order into *out; returns the count
 * (0 with *out NULL for an empty build set). */
int xbr_mods_entries(const struct xbr_mod_entry **out);

/* Registers the entries whose accessor gives a mod, with their origins
 * (mod API 14; skipped below it), as the title's table. Before
 * xbox_enhance_init. */
void xbr_mods_register(void);

/* The toolkit's merge (mod.c, mod API 14): own (the game's hand-written
 * mods, as entries; their third is ignored and taken as 0) and gen (the
 * generated ones) into one table in (order, id) order, equal keys in the
 * order given, own first. Registers it together with its origins,
 * replacing any table and origins given before. Entries whose accessor
 * gives NULL are skipped; an own entry with the id of a built package is
 * dropped (the package is kept) with one log line; past the toolkit's 64
 * mods the rest are left out, one log line each, as a long table is.
 * Returns the mods registered, or -1 (nothing registered) for a bad
 * argument. Before xbox_enhance_init. */
int xbox_mod_register_merged(const struct xbr_mod_entry *own, int n_own,
                             const struct xbr_mod_entry *gen, int n_gen);

#ifdef XBR_HAVE_MOD_TABLE
/* The game's own entries merged with this build's generated ones and
 * registered with their origins: the way to keep hand-written mods beside
 * packages. */
static inline int xbr_mods_register_with(const struct xbr_mod_entry *own, int n_own)
{
    const struct xbr_mod_entry *gen = NULL;
    int n_gen = xbr_mods_entries(&gen);
    return xbox_mod_register_merged(own, n_own, gen, n_gen);
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* XBR_MODS_H */
