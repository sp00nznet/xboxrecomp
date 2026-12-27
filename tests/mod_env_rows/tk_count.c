/* tests/mod_env_rows: the env table's size as a toolkit TU sees it. */
#include "recomp_env.h"

int tk_renv_count(void);
int tk_renv_count(void)
{
    return (int)RENV_COUNT;
}
