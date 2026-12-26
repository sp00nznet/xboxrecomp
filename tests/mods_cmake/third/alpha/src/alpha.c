/* The fixture package alpha (tests/mods_cmake): an on_frame that reports to
 * the game, and its __FILE__, which the built binary must hold only as
 * the prefix map rewrote it. */
#ifndef XBOXRECOMP_ENHANCE
#error "a package source compiled without the enhancements layer"
#endif
#include "mod.h"
#include "fixture_game.h"
#include "alpha_cfg.h"     /* its own include dir */
#if !defined(ALPHA_DEF) || ALPHA_DEF != 7
#error "alpha's define did not reach its source"
#endif
#ifdef BETA_DEF
#error "beta's define reached alpha's source"
#endif
#if ALPHA_CFG != 3
#error "alpha_cfg.h is not alpha's"
#endif

static void frame(void *user)
{
    (void)user;
    fixture_frame("alpha");
}

static int init(const struct xbox_mod_api *api)
{
    fixture_file("alpha", __FILE__);
    return api->on_frame(frame, NULL) ? 0 : 1;
}

static const struct xbox_mod k_mod = { "alpha", init, NULL, NULL, 0, NULL };

const void *alpha_mod(void);
const void *alpha_mod(void)
{
    return &k_mod;
}
