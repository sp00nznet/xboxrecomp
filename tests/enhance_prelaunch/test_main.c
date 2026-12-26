/*
 * enhance_prelaunch - the launch page's rows by caps and host, and its
 * decision (src/enhance/enhance_prelaunch_rows.c).
 */
#include <stdio.h>
#include <string.h>

#include "enhance_prelaunch.h"
#include "pb_backend.h"

static int s_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); s_fail = 1; } } while (0)

static const struct enhance_prelaunch_row *row(const char *key)
{
    for (const struct enhance_prelaunch_row *r = enhance_prelaunch_rows(); r->key || r->label;
         r++)
        if (r->key && !strcmp(r->key, key))
            return r;
    return NULL;
}

static enum enhance_pl_state st(const char *key, unsigned caps, int mobile, int touch)
{
    return enhance_prelaunch_row_state(row(key), caps, mobile, touch);
}

int main(void)
{
    const char *why;
    unsigned gles_today = 0, gles_71 = PB_CAP_SCALE | PB_CAP_ASPECT;
    /* The host's default: on on a phone or tablet, off on a desktop. */
    CHECK(enhance_prelaunch_host_default(1, 0) && enhance_prelaunch_host_default(0, 1));
    CHECK(!enhance_prelaunch_host_default(0, 0));
    /* The phone cost hints are the OpenGL ES renderer's: none on Metal
     * (an iPhone or iPad), Direct3D 11 or the CPU path. */
    CHECK(enhance_prelaunch_hint("render.scale", "gles")
          && !enhance_prelaunch_hint("render.scale", "metal"));
    CHECK(enhance_prelaunch_hint("display.aspect", "gles")
          && !enhance_prelaunch_hint("audio.volume", "gles"));
    CHECK(!enhance_prelaunch_hint("render.scale", "cpu") && !enhance_prelaunch_hint("render.scale", NULL));

    /* Every key the table names is a row; the table ends. */
    CHECK(row("render.scale") && row("display.aspect") && row("present.filter"));
    CHECK(row("overlay.stats") && row("audio.volume") && row("touch.controls"));
    CHECK(!row("prelaunch.show"));   /* the page adds its own switch last */

    /* Metal and D3D11: every picture row on a desktop. */
    CHECK(st("render.scale", PB_CAP_ALL, 0, 0) == ENHANCE_PL_SHOWN);
    CHECK(st("display.aspect", PB_CAP_ALL, 0, 0) == ENHANCE_PL_SHOWN);
    CHECK(st("render.ao", PB_CAP_ALL, 0, 0) == ENHANCE_PL_SHOWN);
    CHECK(st("present.fullscreen", PB_CAP_ALL, 0, 0) == ENHANCE_PL_SHOWN);
    /* No touch screen: the touch group is not for this host. */
    CHECK(st("touch.opacity", PB_CAP_ALL, 0, 0) == ENHANCE_PL_HOST);

    /* GLES today on a phone: scale, aspect, aniso and AO are named, not
     * offered; the filter, stats, volume and touch rows show; fullscreen
     * is a desktop window's. */
    CHECK(st("render.scale", gles_today, 1, 1) == ENHANCE_PL_BACKEND);
    CHECK(st("display.aspect", gles_today, 1, 1) == ENHANCE_PL_BACKEND);
    CHECK(st("render.aniso", gles_today, 1, 1) == ENHANCE_PL_BACKEND);
    CHECK(st("render.ao", gles_today, 1, 1) == ENHANCE_PL_BACKEND);
    CHECK(st("present.filter", gles_today, 1, 1) == ENHANCE_PL_SHOWN);
    CHECK(st("overlay.stats", gles_today, 1, 1) == ENHANCE_PL_SHOWN);
    CHECK(st("audio.volume", gles_today, 1, 1) == ENHANCE_PL_SHOWN);
    CHECK(st("touch.scale", gles_today, 1, 1) == ENHANCE_PL_SHOWN);
    CHECK(st("present.fullscreen", gles_today, 1, 1) == ENHANCE_PL_HOST);

    /* GLES once task 7.1 sets its bits: scale and aspect show, by the
     * caps alone; AO still waits. */
    CHECK(st("render.scale", gles_71, 1, 1) == ENHANCE_PL_SHOWN);
    CHECK(st("display.aspect", gles_71, 1, 1) == ENHANCE_PL_SHOWN);
    CHECK(st("render.ao", gles_71, 1, 1) == ENHANCE_PL_BACKEND);

    /* The reason by key, worded for the backend; a key every backend
     * honours has none. */
    CHECK(enhance_key_cap("render.scale") == PB_CAP_SCALE);
    CHECK(enhance_key_cap("textures.world") == PB_CAP_PACK);
    CHECK(enhance_key_cap("audio.volume") == 0 && enhance_key_cap(NULL) == 0);
    CHECK(enhance_backend_ignores("audio.volume", 0, "gles") == NULL);
    CHECK(enhance_backend_ignores("render.scale", PB_CAP_ALL, "metal") == NULL);
    why = enhance_backend_ignores("render.scale", 0, "gles");
    CHECK(why && strstr(why, "OpenGL ES"));
    why = enhance_backend_ignores("render.ao_radius", 0, "cpu");
    CHECK(why && strstr(why, "CPU"));

    /* Headers show; a NULL row is no row. */
    CHECK(enhance_prelaunch_row_state(enhance_prelaunch_rows(), 0, 1, 0) == ENHANCE_PL_SHOWN);
    CHECK(enhance_prelaunch_row_state(NULL, PB_CAP_ALL, 0, 1) == ENHANCE_PL_HOST);

    /* The decision: off says nothing (stock); on with the menu shows;
     * on without the menu says why. */
    CHECK(!enhance_prelaunch_decide(0, 1, 1, &why) && why == NULL);
    CHECK(!enhance_prelaunch_decide(0, 0, 0, &why) && why == NULL);
    CHECK(enhance_prelaunch_decide(1, 1, 1, &why) && why == NULL);
    CHECK(!enhance_prelaunch_decide(1, 0, 1, &why) && why && strstr(why, "menu.enabled"));
    /* RECOMP_CONFIG=none: nothing could be kept, so no page. */
    CHECK(!enhance_prelaunch_decide(1, 1, 0, &why) && why && strstr(why, "RECOMP_CONFIG=none"));
    CHECK(enhance_prelaunch_decide(1, 1, 1, NULL));

    /* The first launch turns the switch off; after it (the marker), or
     * when the player's own file turned it on, it stays as it is. */
    CHECK(enhance_prelaunch_first(0, 0));
    CHECK(!enhance_prelaunch_first(1, 0));
    CHECK(!enhance_prelaunch_first(0, 1) && !enhance_prelaunch_first(1, 1));

    printf("enhance_prelaunch: %s\n", s_fail ? "FAIL" : "ok");
    return s_fail;
}
