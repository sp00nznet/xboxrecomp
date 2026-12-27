/* The fixture package beta (tests/mods_cmake): an on_frame that reports to
 * the game, and its __FILE__, which the built binary must hold only as
 * the prefix map rewrote it. */
#ifndef XBOXRECOMP_ENHANCE
#error "a package source compiled without the enhancements layer"
#endif
#include "mod.h"
#include "fixture_game.h"
#if !defined(BETA_DEF)
#error "beta's define did not reach its source"
#endif
#ifdef ALPHA_DEF
#error "alpha's define reached beta's source"
#endif

static void frame(void *user)
{
    (void)user;
    fixture_frame("beta");
}

static int init(const struct xbox_mod_api *api)
{
    fixture_file("beta", __FILE__);
    return api->on_frame(frame, NULL) ? 0 : 1;
}

static const struct xbox_mod k_mod = { "beta", init, NULL, NULL, 0, NULL };

const void *beta_mod(void);
const void *beta_mod(void)
{
    return &k_mod;
}
