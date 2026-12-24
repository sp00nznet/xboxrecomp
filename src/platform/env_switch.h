/*
 * env_switch.h - one way to read an on/off RECOMP_* variable.
 *
 * Off when unset, empty or starting with '0' (cmd's `set X=0 && game` leaves a
 * space after the 0); on for anything else. For switches that are off by
 * default. Not for a variable that carries an address, a path or a hex number.
 */
#ifndef XBOXRECOMP_ENV_SWITCH_H
#define XBOXRECOMP_ENV_SWITCH_H

#include <stdlib.h>

static inline int xbox_EnvOn(const char *name)
{
    const char *e = getenv(name);
    return e && *e && *e != '0';
}

#endif
