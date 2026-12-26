/*
 * enhance_prelaunch_rows.c - the launch page's rows and its decision
 * (enhance_prelaunch.h), pure: no menu, no config, no window, so the
 * ctest (tests/enhance_prelaunch) links this file alone.
 */
#include "enhance_prelaunch.h"

#include <stddef.h>
#include <string.h>

#include "pb_backend.h"

/* The settings a player changes first, by what they are about. A key the
 * menu has no row for in this run (system.language in a game that names
 * no languages) is passed over by the page. */
static const struct enhance_prelaunch_row k_rows[] = {
    { NULL, "Picture", ENHANCE_PL_HEADER },
    { "render.scale", NULL, 0 },
    { "display.aspect", NULL, 0 },
    { "present.filter", NULL, 0 },
    { "render.aniso", NULL, 0 },
    { "render.ao", NULL, 0 },
    { "present.fullscreen", NULL, ENHANCE_PL_DESKTOP },
    { NULL, "On screen", ENHANCE_PL_HEADER },
    { "overlay.stats", NULL, 0 },
    { "overlay.ui_scale", NULL, 0 },
    { NULL, "Touch controls", ENHANCE_PL_HEADER | ENHANCE_PL_TOUCH },
    { "touch.controls", NULL, ENHANCE_PL_TOUCH },
    { "touch.opacity", NULL, ENHANCE_PL_TOUCH },
    { "touch.scale", NULL, ENHANCE_PL_TOUCH },
    { NULL, "Sound", ENHANCE_PL_HEADER },
    { "audio.volume", NULL, 0 },
    { NULL, "Game", ENHANCE_PL_HEADER | ENHANCE_PL_GAME },
    { NULL, NULL, 0 }
};

const struct enhance_prelaunch_row *enhance_prelaunch_rows(void)
{
    return k_rows;
}

/* The host options a backend may not draw, by the key that turns them on
 * (pb_backend.h's caps). */
static const struct { const char *key; unsigned cap; } k_caps[] = {
    { "render.scale", PB_CAP_SCALE },       { "display.aspect", PB_CAP_ASPECT },
    { "render.aniso", PB_CAP_ANISO },       { "render.snap_2d", PB_CAP_SNAP_2D },
    { "display.overscan", PB_CAP_OVERSCAN }, { "render.ao", PB_CAP_AO },
    { "render.ao_strength", PB_CAP_AO },    { "render.ao_radius", PB_CAP_AO },
    { "textures.pack", PB_CAP_PACK },       { "textures.session", PB_CAP_PACK },
    { "textures.art", PB_CAP_PACK },        { "textures.font", PB_CAP_PACK },
    { "textures.text", PB_CAP_PACK },       { "textures.world", PB_CAP_PACK },
    { "textures.detile", PB_CAP_DETILE },
};

unsigned enhance_key_cap(const char *key)
{
    for (size_t i = 0; key && i < sizeof k_caps / sizeof k_caps[0]; i++)
        if (!strcmp(key, k_caps[i].key))
            return k_caps[i].cap;
    return 0;
}

const char *enhance_backend_ignores(const char *key, unsigned caps, const char *backend)
{
    unsigned c = enhance_key_cap(key);
    if (!c || (caps & c) == c)
        return NULL;
    if (backend && !strcmp(backend, "gles"))
        return "Not on this renderer yet: OpenGL ES does not draw it; Metal and Direct3D 11 do";
    return "The CPU renderer does not draw it; Metal and Direct3D 11 do";
}

enum enhance_pl_state enhance_prelaunch_row_state(const struct enhance_prelaunch_row *r,
                                                  unsigned caps, int mobile, int touch)
{
    if (!r)
        return ENHANCE_PL_HOST;
    if ((r->flags & ENHANCE_PL_DESKTOP) && mobile)
        return ENHANCE_PL_HOST;
    if ((r->flags & ENHANCE_PL_TOUCH) && !touch)
        return ENHANCE_PL_HOST;
    if (r->key && enhance_backend_ignores(r->key, caps, NULL))
        return ENHANCE_PL_BACKEND;
    return ENHANCE_PL_SHOWN;
}

/* Measured on the test phone (Mali-G57, gles-backend 7.1, BLiNX 1 rd12):
 * 1x holds full speed, Hor+ 16:9 costs about 14%, and 2x with 16:9 does
 * not hold it. Only for the OpenGL ES renderer: an iPhone or iPad draws
 * with Metal, which these numbers do not describe. */
const char *enhance_prelaunch_hint(const char *key, const char *backend)
{
    if (!key || !backend || strcmp(backend, "gles"))
        return NULL;
    if (!strcmp(key, "render.scale"))
        return "On a phone 1x is the one to pick: 2x draws four times the pixels, and 2x with "
               "16:9 is too slow on a mid-range phone";
    if (!strcmp(key, "display.aspect"))
        return "On a phone 16:9 costs about a seventh more GPU time than 4:3 on a mid-range "
               "phone; keep 1x with it";
    return NULL;
}

int enhance_prelaunch_host_default(int android, int ios)
{
    return android || ios;
}

int enhance_prelaunch_first(int seen, int player)
{
    return !seen && !player;
}

int enhance_prelaunch_decide(int show, int menu, int saves, const char **why)
{
    if (why)
        *why = NULL;
    if (!show)
        return 0;
    if (!menu) {
        if (why)
            *why = "prelaunch.show=on but the menu is off (menu.enabled): no launch page";
        return 0;
    }
    if (!saves) {
        /* Under RECOMP_CONFIG=none nothing it sets could be kept, its own
         * switch included: the page would show at every launch. */
        if (why)
            *why = "prelaunch.show=on but RECOMP_CONFIG=none saves nothing: no launch page";
        return 0;
    }
    return 1;
}
