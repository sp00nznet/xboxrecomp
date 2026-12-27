/*
 * mod_env_rows test (drop-in mods D7, task 1.13): a third-party package's
 * env row, added through xboxrecomp_mods(), is one table for the toolkit
 * and the game. The package (pkg/envmod) binds its setting to
 * RECOMP_ENVMOD_SPEED; mod.c accepts its descriptor only when env_id()
 * finds that row, and the row's value then wins over the default. Runs in
 * its working directory, where it writes config/config.toml.
 */
#include "enhance.h"
#include "mod.h"
#include "recomp_env.h"
#include "xbr_mods.h"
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

#ifndef RECOMP_ENV_HAVE_MOD_KEYS
#error "the game's TU does not see RECOMP_ENV_HAVE_MOD_KEYS"
#endif

int tk_renv_count(void);

static int s_fail, s_checks;
#define CHECK(c) do { s_checks++; if (!(c)) { s_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    FILE *f;

    /* One table: the toolkit's TU and this one count the same rows, and
     * the package's row comes after every toolkit and game row. */
    CHECK(tk_renv_count() == (int)RENV_COUNT);
    CHECK(RENV_ENVMOD_SPEED == RENV_COUNT - 1);
    CHECK(!strcmp(recomp_env_name(RENV_ENVMOD_SPEED), "RECOMP_ENVMOD_SPEED"));

    MKDIR("config");
    f = fopen("config/config.toml", "wb");
    if (!f)
        return 2;
    fputs("[mods]\nenvmod = true\n", f);
    fclose(f);
    recomp_env_set(RENV_ENVMOD_SPEED, "2.5");

    xbox_InputSetBackend(&game_stubs_backend);
    xbr_mods_register();
    xbox_enhance_init(".", NULL);
    CHECK(xbox_mod_count() == 1);
    CHECK(xbox_mod_third_party(0) == 1);
    /* Accepted (mod.c refuses "no env row" otherwise) and running. */
    CHECK(xbox_mod_state(0) == XBOX_MOD_ON);
    CHECK(!strcmp(xbox_mod_fail_reason(0), ""));
    CHECK(xbox_mod_setting_env(0, 0) && !strcmp(xbox_mod_setting_env(0, 0),
                                                "RECOMP_ENVMOD_SPEED"));
    CHECK(xbox_mod_setting_value(0, 0) == 2.5);
    CHECK(!strcmp(xbox_mod_setting_source(0, 0), "env"));
    xbox_mod_shutdown();
    recomp_env_set(RENV_ENVMOD_SPEED, NULL);
    remove("config/config.toml");
    printf("mod_env_rows: %d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
