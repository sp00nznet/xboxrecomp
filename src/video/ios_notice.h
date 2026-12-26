/*
 * ios_notice.h - text the host shows over the game on iOS and iPadOS, in
 * UIKit views over SDL's window, so it needs no font of its own and reads
 * the same whatever the backend draws.
 *
 *   BANNER  a line near the bottom of the safe area, over the game: the
 *           "Connect a game controller" notice (fb_present_sdl.c).
 *   SCREEN  the whole window, black, the text centred: the first-run
 *           screen (src/platform/ios_host.m).
 *
 * Main thread only (UIKit's rule; SDL's window loop and SDL_RunApp's entry
 * both run there). NULL text takes the view away. Nothing on other hosts.
 */
#ifndef XBOX_IOS_NOTICE_H
#define XBOX_IOS_NOTICE_H

#ifdef __cplusplus
extern "C" {
#endif

struct SDL_Window;

enum xbox_ios_notice_kind { XBOX_IOS_NOTICE_BANNER, XBOX_IOS_NOTICE_SCREEN };

void xbox_IosNotice(struct SDL_Window *win, enum xbox_ios_notice_kind kind, const char *utf8);

/* Puts SDL's UIWindow and its root view back at the scene's size when they
 * differ, and returns 1 when it did. Going to the background, iPadOS
 * snapshots the app for the switcher at other sizes (portrait too), and
 * SDL's window could come back at the snapshot's size: the game drawn in a
 * portrait rectangle in the corner of a landscape screen. Called each pass
 * of the window loop; the comparison is cheap. */
int xbox_IosWindowFit(struct SDL_Window *win);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_IOS_NOTICE_H */
