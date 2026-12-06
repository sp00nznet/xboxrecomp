/*
 * enhance_prelaunch.c - the launch page's run (enhance_prelaunch.h): the
 * key, the window's hook and the loop that steps the menu before the
 * guest starts. The rows and the decision are enhance_prelaunch_rows.c.
 */
#include "enhance_prelaunch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_menu.h"
#include "host_mobile.h"
#include "host_pad.h"
#include "kernel_language.h"
#include "recomp_env.h"
#include "recomp_exit_hook.h"

#define LOGP "[ENHANCE] "
#define STEP_MS 16u     /* the menu's step, as a 60 Hz flip tick would run it */
/* How long the page waits for the menu's lock, which the overlay's rebake
 * can hold a moment at boot: a single try could lose and skip the first
 * launch's page. */
#define LOCK_WAIT_MS 500u

static int s_wanted;
static char s_lang[16];     /* system.language as xbox_enhance_init told the kernel */

int enhance_prelaunch_wanted(void)
{
    return s_wanted;
}

static void nap_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { 0, (long)ms * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

/* The keys the guest reads at boot that the page can still change: they
 * were read by xbox_enhance_init, before the page. system.language is
 * told to the kernel, which the title asks once it runs. The others a
 * start reads (display.aspect, present.surface, a mod's switch without
 * on_enable) were taken by the window or the mods' inits already: the
 * menu marks them "applies at restart" here as in the game. */
static void apply_boot_keys(void)
{
    const char *lang = enhance_cfg_string("system.language", "en");
    if (strcmp(lang, s_lang)) {
        xbox_SetLanguage(lang);
        fprintf(stderr, LOGP "prelaunch: system.language=%s\n", lang);
    }
}

/* RECOMP_DEBUG=prelaunch_at=ms[,key=value...][,start|cancel]. */
struct script {
    uint64_t ms;
    char text[512];
};

static void script_parse(struct script *sc)
{
    const char *e = recomp_env(RENV_PRELAUNCH_AT);
    char *end;
    memset(sc, 0, sizeof *sc);
    if (!e || !*e)
        return;
    sc->ms = strtoull(e, &end, 10);
    if (!sc->ms)
        sc->ms = 1;
    snprintf(sc->text, sizeof sc->text, "%s", *end == ',' ? end + 1 : "");
}

static void script_run(struct script *sc)
{
    int start = 1;
    char *tok = sc->text, *next;
    for (; tok && *tok; tok = next) {
        char *eq;
        next = strchr(tok, ',');
        if (next)
            *next++ = 0;
        eq = strchr(tok, '=');
        if (!strcmp(tok, "start") || !strcmp(tok, "cancel")) {
            start = tok[0] == 's';
            continue;
        }
        if (!eq) {
            fprintf(stderr, LOGP "prelaunch_at: '%s' is no key=value, start or cancel\n", tok);
            continue;
        }
        *eq = 0;
        if (!enhance_menu_prelaunch_set(tok, eq + 1))
            fprintf(stderr, LOGP "prelaunch_at: %s has no row that takes %s here\n", tok,
                    eq + 1);
    }
    fprintf(stderr, LOGP "prelaunch_at: %s\n", start ? "Start game" : "Cancel");
    {
        uint64_t t = xbox_InputNowMs();
        int rc;
        while ((rc = enhance_menu_prelaunch_finish(start)) == -2
               && xbox_InputNowMs() - t < LOCK_WAIT_MS)
            nap_ms(10);
        if (rc == -2)
            fprintf(stderr, LOGP "prelaunch_at: the menu stayed busy for %u ms; the page stays\n",
                    LOCK_WAIT_MS);
        else if (rc < 0)
            fprintf(stderr, LOGP "prelaunch_at: Start game's save failed; the game starts\n");
    }
}

void enhance_prelaunch_run(const char *unsupported)
{
    struct script at;
    uint64_t t0, now;
    int saved, rc;
    if (!s_wanted)
        return;
    if (unsupported) {
        fprintf(stderr, LOGP "prelaunch: no launch page (%s)\n", unsupported);
        return;
    }
    script_parse(&at);
    t0 = now = xbox_InputNowMs();
    while ((rc = enhance_menu_prelaunch_begin(now)) < 0 && now - t0 < LOCK_WAIT_MS) {
        nap_ms(10);
        now = xbox_InputNowMs();
    }
    if (rc <= 0) {
        fprintf(stderr, LOGP "prelaunch: the menu could not open (%s); the game starts\n",
                rc < 0 ? "busy for 500 ms" : "not armed");
        return;
    }
    fprintf(stderr, LOGP "prelaunch: launch page up, the guest waits\n");
    fflush(stderr);
    /* The flip tick's step, which reads the pads and keys and runs the
     * menu's hook while nothing polls (enhance_actions_tick): no title
     * polls yet and no flip ticks, so this thread is the menu's. */
    while (enhance_menu_prelaunch_running()) {
        enhance_actions_tick();
        if (at.ms && xbox_InputNowMs() - t0 >= at.ms) {
            script_run(&at);
            at.ms = 0;
        }
        nap_ms(STEP_MS);
    }
    saved = enhance_menu_prelaunch_end();
    apply_boot_keys();
    now = xbox_InputNowMs();
    fprintf(stderr, LOGP "prelaunch: closed after %.1f s (%s); the game starts\n",
            (double)(now - t0) / 1000.0, saved ? "saved" : "nothing saved");
    fflush(stderr);
}

void enhance_prelaunch_start(void)
{
    const char *why;
    int show;
    /* On by default where the page is the app's settings screen: a phone
     * or tablet player (Android, iOS, iPadOS) has no launcher and no config
     * file at hand. A game that set its own default keeps it. */
    if (enhance_prelaunch_host_default(XBOX_HOST_ANDROID, XBOX_HOST_IOS)
        && !enhance_cfg_code_default("prelaunch.show"))
        enhance_cfg_set_code_default("prelaunch.show", "true");
    show = enhance_cfg_bool("prelaunch.show", 0);
    /* Read here too, so a file that holds the marker is no unused key
     * when the page does not run. */
    (void)enhance_cfg_bool("prelaunch.seen", 0);
    s_wanted = enhance_prelaunch_decide(show, enhance_actions_keyed("menu.enabled"),
                                        enhance_cfg_user_path() != NULL, &why);
    if (why) {
        fprintf(stderr, LOGP "%s\n", why);
        return;
    }
    if (!show)
        return;     /* stock: no line */
    snprintf(s_lang, sizeof s_lang, "%s", enhance_cfg_string("system.language", "en"));
#ifdef _WIN32
    /* The Win32 window runs the title on its own thread with no hook. */
    fprintf(stderr, LOGP "prelaunch.show=on ignored on Windows: no launch page there yet\n");
    s_wanted = 0;
    return;
#else
    recomp_prelaunch_set(enhance_prelaunch_run);
    fprintf(stderr, LOGP "prelaunch.show=on: the launch page opens before the game\n");
#endif
}
