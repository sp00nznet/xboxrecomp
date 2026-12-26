/* tests/mods_cmake/sub: a game with the enhancements layer off. Its glue
 * calls the generated table only under XBR_HAVE_MOD_TABLE: with the layer
 * off xboxrecomp_mods() compiles no table, so xbr_mods_register() does not
 * exist and an unguarded call would not link. */
#include "recomp_env.h"
#include "xbr_mods.h"

#ifdef XBR_HAVE_MOD_TABLE
#error "xboxrecomp_mods() defined XBR_HAVE_MOD_TABLE with the layer off"
#endif

int main(void)
{
#ifdef XBR_HAVE_MOD_TABLE
    xbr_mods_register();
#endif
    recomp_env_init();
    return 0;
}
