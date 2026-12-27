/*
 * The fixture game's main (tests/mods_cmake): the glue a game keeps (D6).
 * It registers the generated table, starts the layer, and calls the frame
 * entry itself, as a game's pad-poll wrapper does, so a package's on_frame
 * runs whether or not any other package is in the build set.
 *
 * Built once per build set; each target says what it expects:
 *   EXPECT       "alpha*,beta*": the registered mods in order, * for a
 *                third-party one (xbox_mod_third_party);
 *   EXPECT_FILES 1 when every package's __FILE__ must read "mods/..." or
 *                "mods-gen/..." (xboxrecomp_mods()'s prefix maps), with no
 *                absolute path left;
 *   MERGE        1 for a game in the port (D15) that keeps hand-written
 *                mods beside the packages: it merges them through
 *                xbr_mods_register_with(), after an xbr_mods_register()
 *                whose origins would mark the wrong entries, and turns on
 *                only beta, so alpha (third-party, no key) stays off.
 * Runs in its own working directory, where it writes config/config.toml:
 * every third-party package of the fixture is switched on there (mod API
 * 14 leaves them off otherwise).
 */
#include "enhance.h"
#include "mod.h"
#include "xbr_mods.h"   /* XBR_HAVE_MOD_TABLE: xboxrecomp_mods() compiled a table */
#include "fixture_game.h"
#include "game_stubs.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0755)
#endif

#ifndef XBR_HAVE_MOD_TABLE
#error "xboxrecomp_mods() did not define XBR_HAVE_MOD_TABLE"
#endif
#ifndef EXPECT
#error "the target gives EXPECT"
#endif
#ifndef EXPECT_FILES
#define EXPECT_FILES 0
#endif
#ifndef MERGE
#define MERGE 0
#endif

static int s_fail;
#define CHECK(c) do { if (!(c)) { s_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define MAXP 16
static struct { const char *id; int frames; const char *file; } s_pk[MAXP];
static int s_npk;

static int pk(const char *id)
{
    for (int i = 0; i < s_npk; i++)
        if (!strcmp(s_pk[i].id, id))
            return i;
    if (s_npk == MAXP)
        return 0;
    s_pk[s_npk].id = id;
    return s_npk++;
}

void fixture_frame(const char *id) { s_pk[pk(id)].frames++; }
void fixture_file(const char *id, const char *file) { s_pk[pk(id)].file = file; }

#if MERGE
/* The game's own mods, as the port keeps them until each is a package:
 * entries with an order among the generated ones'. hand2 is not built for
 * this release; hand0 says third = 1, which the merge ignores; the game
 * still lists beta, which is now a package: the package's entry is kept
 * (third-party, at its own order) and the game's dropped with a log line.
 * hand0 ties beta's order: (order, id) puts beta first. */
static void hand_frame(void *user) { fixture_frame((const char *)user); }
static int hand1_init(const struct xbox_mod_api *api)
{
    return api->on_frame(hand_frame, (void *)"hand1") ? 0 : 1;
}
static int hand0_init(const struct xbox_mod_api *api)
{
    return api->on_frame(hand_frame, (void *)"hand0") ? 0 : 1;
}
static const struct xbox_mod k_hand1 = { "hand1", hand1_init, NULL, NULL, 0, NULL };
static const struct xbox_mod k_hand0 = { "hand0", hand0_init, NULL, NULL, 0, NULL };
static const void *hand1_mod(void) { return &k_hand1; }
static const void *hand0_mod(void) { return &k_hand0; }
static const void *hand2_mod(void) { return NULL; }
static const struct xbr_mod_entry k_own[] = {
    { 5, "beta", hand1_mod, 0 },
    { 15, "hand1", hand1_mod, 0 },
    { 30, "hand0", hand0_mod, 1 },
    { 40, "hand2", hand2_mod, 0 },
};
#endif

/* The game's frame entry (D6): called from the pad poll, once a frame. */
static void game_mod_frame(void)
{
    xbox_mod_frame();
}

int main(void)
{
    const struct xbr_mod_entry *e = NULL;
    char got[512] = "";
    size_t len = 0;
    int n, ne;
    FILE *f;

    MKDIR("config");
    f = fopen("config/config.toml", "wb");
    if (!f)
        return 2;
    fputs(MERGE ? "[mods]\nbeta = true\n" : "[mods]\nalpha = true\nbeta = true\nn9 = true\n", f);
    fclose(f);

    xbox_InputSetBackend(&game_stubs_backend);
#ifdef XBR_HAVE_MOD_TABLE
    xbr_mods_register();
#endif
#if MERGE
    CHECK(xbr_mods_register_with(k_own, 4) == 4);
#endif
    xbox_enhance_init(".", NULL);
    for (int k = 0; k < 3; k++)
        game_mod_frame();

    n = xbox_mod_count();
    for (int i = 0; i < n; i++)
        len += (size_t)snprintf(got + len, sizeof got - len, "%s%s%s", i ? "," : "",
                                xbox_mod_name(i), xbox_mod_third_party(i) ? "*" : "");
    printf("registered: %s\n", n ? got : "(none)");
    CHECK(!strcmp(got, EXPECT));

    /* The entries the game could merge (D15): in order, and those whose
     * accessor gives a mod are the registered ones with their origins. */
    ne = MERGE ? 0 : xbr_mods_entries(&e);
    CHECK(MERGE || ne >= n);
    CHECK(MERGE || (ne ? e != NULL : e == NULL));
    for (int i = 0, k = 0; i < ne; i++) {
        CHECK(i == 0 || e[i - 1].order <= e[i].order);
        if (!e[i].get())
            continue;
        CHECK(k < n && !strcmp(e[i].id, xbox_mod_name(k)));
        CHECK(k < n && e[i].third == xbox_mod_third_party(k));
        k++;
    }

#if MERGE
    /* Every mod ran but alpha, third-party with no mods.alpha. */
    CHECK(s_npk == n - 1);
    for (int i = 0; i < s_npk; i++)
        CHECK(strcmp(s_pk[i].id, "alpha") != 0);
#else
    /* Every registered package ran its on_frame once per game frame. */
    CHECK(s_npk == n);
#endif
    for (int i = 0; i < s_npk; i++) {
        printf("  %s: %d frames, __FILE__ %s\n", s_pk[i].id, s_pk[i].frames,
               s_pk[i].file ? s_pk[i].file : "?");
        CHECK(s_pk[i].frames == 3);
        if (EXPECT_FILES && strncmp(s_pk[i].id, "hand", 4))
            CHECK(s_pk[i].file && !strncmp(s_pk[i].file, "mods/", 5));
    }
    xbox_mod_shutdown();
    printf("%s\n", s_fail ? "FAILED" : "ok");
    return s_fail ? 1 : 0;
}
