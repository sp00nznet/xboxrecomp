/* The fixture game's side of tests/mods_cmake's packages: each package's
 * on_frame reports here, and its init where its __FILE__ points. */
#ifndef FIXTURE_GAME_H
#define FIXTURE_GAME_H

void fixture_frame(const char *id);
void fixture_file(const char *id, const char *file);

#endif
