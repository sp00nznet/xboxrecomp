/* game_stubs.c's fake input backend: a fixture game sets it before
 * xbox_enhance_init, as tests/mod_hook does. */
#ifndef GAME_STUBS_H
#define GAME_STUBS_H

#include "input_backend.h"

extern const xbox_input_backend game_stubs_backend;

#endif
