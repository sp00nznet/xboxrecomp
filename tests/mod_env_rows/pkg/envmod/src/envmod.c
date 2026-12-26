/* The fixture package envmod (tests/mod_env_rows): one setting bound to its
 * own env row, RECOMP_ENVMOD_SPEED, which reaches the table through
 * recomp_env_mods.h (drop-in mods D7). mod.c refuses a descriptor whose
 * env row it cannot find, so a running envmod means the toolkit's TUs saw
 * the row. */
#include "enhance_menu.h"   /* ENHANCE_LIVE */
#include "mod.h"

#ifndef RECOMP_ENV_HAVE_MOD_KEYS
#error "xboxrecomp_mods() did not define RECOMP_ENV_HAVE_MOD_KEYS on recomp_env"
#endif

static const struct xbox_mod_setting k_set[] = {
    { "speed", NULL, "RECOMP_ENVMOD_SPEED", NULL, "Speed", NULL, NULL,
      XBOX_SET_FLOAT, ENHANCE_LIVE, 0, 1.0, 0.5, 4.0, 0, NULL },
};
static const struct xbox_mod_desc k_desc = {
    XBOX_MOD_DESC_VERSION, sizeof(struct xbox_mod_desc), "Env rows", NULL, NULL, NULL,
    k_set, 1, NULL, 0
};

static int init(const struct xbox_mod_api *api)
{
    (void)api;
    return 0;
}

static const struct xbox_mod k_mod = { "envmod", init, NULL, &k_desc, 0, NULL };

const void *envmod_mod(void);
const void *envmod_mod(void)
{
    return &k_mod;
}
