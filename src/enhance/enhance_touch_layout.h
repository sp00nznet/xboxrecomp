/*
 * enhance_touch_layout.h - saved touch layouts (openspec
 * touch-layout-editor D3, D4): one file each in
 * <user dir>/touch-layouts/<slug>.toml, written whole by the in-game
 * editor.
 *
 * The file is a full list, never a diff, so a game update that moves its
 * default never moves a player's controls:
 *
 *   version = 1
 *   name = "Racing thumbs"
 *
 *   [[control]]
 *   input = "face"
 *   at = [0.87, 0.35]
 *   size = 140
 *   buttons = ["a", "b", "x"]        # face only; all four when absent
 *
 * Names and slugs follow the shader profiles' rules (shader_profile.h).
 * Every call here runs on the menu's thread (or the init thread before
 * it starts). docs/runtime/config.md, "Touch controls", has the format.
 */
#ifndef ENHANCE_TOUCH_LAYOUT_H
#define ENHANCE_TOUCH_LAYOUT_H

#include <stddef.h>

#include "shader_profile.h"
#include "touch_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TOUCH_LAYOUT_VERSION  1
#define TOUCH_LAYOUT_NAME_MAX SHADER_PROFILE_NAME_MAX
#define TOUCH_LAYOUT_LIST_MAX 64
/* A layout file is a few kilobytes; anything far past that is no layout. */
#define TOUCH_LAYOUT_FILE_MAX (256u * 1024u)

enum {
    TOUCH_LAYOUT_OK = 0,
    TOUCH_LAYOUT_NEWER,     /* version above 1: read as far as it goes, never written */
    TOUCH_LAYOUT_BROKEN,    /* does not parse, or no control survived: never loaded or written */
};

struct touch_layout_file {
    char name[TOUCH_LAYOUT_NAME_MAX + 1];
    char slug[TOUCH_LAYOUT_NAME_MAX + 1];
    int state;                              /* TOUCH_LAYOUT_* */
    struct xbox_touch_layout_def def;       /* labels empty: the caller fills them */
};

struct touch_layout_entry {
    char name[TOUCH_LAYOUT_NAME_MAX + 1];
    char slug[TOUCH_LAYOUT_NAME_MAX + 1];
    int state;
};

/* Parse a layout's text. file names it in the log lines; slug is its stem
 * (the name when the text has none). Each refused control is skipped with
 * "[TOUCH] <file>:<line>: <why>", the rest still load; past 32 controls
 * the first 32 are taken, with one line. A layout without a menu button
 * gets one at the built-in place, with a line: with no pad and no
 * keyboard it is the only way back into the menu. Returns the state, also
 * in out->state; err says why a BROKEN one is. */
int touch_layout_parse(const char *text, const char *file, const char *slug,
                       struct touch_layout_file *out, char *err, size_t errlen);

/* The file's text for def under name, the same bytes for the same def
 * (positions to 1/1000, sizes in whole points). The length written, or 0
 * when cap is too small. */
size_t touch_layout_serialise(const struct xbox_touch_layout_def *def, const char *name,
                              char *out, size_t cap);

/* <user dir>/touch-layouts; 0 under RECOMP_CONFIG=none or before init. */
int touch_layout_dir(char *out, size_t cap);
void touch_layout_path(const char *dir, const char *slug, char *out, size_t cap);

/* Read and parse <dir>/<slug>.toml. The state, or -1 when the file
 * cannot be read (err set). */
int touch_layout_load(const char *dir, const char *slug, struct touch_layout_file *out,
                      char *err, size_t errlen);

/* Write def under name to <dir>/<slug>.toml through fb_write_atomic, the
 * folder made first. A slug whose file is BROKEN or NEWER is refused, so
 * the editor never writes over what it cannot read whole. 0 or -1 (err
 * set). */
int touch_layout_save(const char *dir, const char *slug, const char *name,
                      const struct xbox_touch_layout_def *def, char *err, size_t errlen);

/* Up to cap layouts in dir, sorted by name (case folded), then slug. */
int touch_layout_list(const char *dir, struct touch_layout_entry *out, int cap);

/* A free slug for name among the files in dir (shader_profile_slug_free). */
void touch_layout_slug_free(const char *dir, const char *name, char *out, size_t cap);

/* The first "Layout N" (N from 1) whose name and slug are both free. */
void touch_layout_free_name(const char *dir, char *out, size_t cap);

/* Give the layout at slug a new name: the file is written again under
 * name's free slug, then the old one removed. new_slug gets the slug it
 * lives at now (the same one when name's slug is the old one). 0 or -1. */
int touch_layout_rename(const char *dir, const char *slug, const char *name, char *new_slug,
                        size_t cap, char *err, size_t errlen);
int touch_layout_delete(const char *dir, const char *slug, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_TOUCH_LAYOUT_H */
