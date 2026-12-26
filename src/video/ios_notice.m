/*
 * ios_notice.m - see ios_notice.h. Compiled with ARC (src/video/CMakeLists.txt).
 */
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE

#import <UIKit/UIKit.h>
#include <SDL3/SDL.h>
#include <stdio.h>

#include "ios_notice.h"

/* One view of each kind, found again by its tag. */
static const NSInteger k_tag[] = { 0x58425201, 0x58425202 };

static UIView *root_view(SDL_Window *win)
{
    UIWindow *w = (__bridge UIWindow *)SDL_GetPointerProperty(
        SDL_GetWindowProperties(win), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);

    return w ? (w.rootViewController.view ?: w) : nil;
}

static UILabel *make_label(NSString *text, CGFloat size, UIFontWeight weight)
{
    UILabel *l = [[UILabel alloc] init];

    l.text = text;
    l.font = [UIFont systemFontOfSize:size weight:weight];
    l.textColor = UIColor.whiteColor;
    l.numberOfLines = 0;
    l.textAlignment = NSTextAlignmentCenter;
    l.translatesAutoresizingMaskIntoConstraints = NO;
    return l;
}

static UIView *make_banner(UIView *root, NSString *text)
{
    UIView *box = [[UIView alloc] init];
    UILabel *l = make_label(text, 22, UIFontWeightSemibold);
    UILayoutGuide *safe = root.safeAreaLayoutGuide;

    box.backgroundColor = [UIColor colorWithWhite:0 alpha:0.72];
    box.layer.cornerRadius = 14;
    box.userInteractionEnabled = NO;
    box.translatesAutoresizingMaskIntoConstraints = NO;
    [box addSubview:l];
    [root addSubview:box];
    [NSLayoutConstraint activateConstraints:@[
        [l.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:28],
        [l.trailingAnchor constraintEqualToAnchor:box.trailingAnchor constant:-28],
        [l.topAnchor constraintEqualToAnchor:box.topAnchor constant:14],
        [l.bottomAnchor constraintEqualToAnchor:box.bottomAnchor constant:-14],
        [box.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [box.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-48],
        [box.widthAnchor constraintLessThanOrEqualToAnchor:safe.widthAnchor constant:-48],
    ]];
    return box;
}

static UIView *make_screen(UIView *root, NSString *text)
{
    UIView *bg = [[UIView alloc] init];
    UILabel *l = make_label(text, 20, UIFontWeightRegular);
    UILayoutGuide *safe = root.safeAreaLayoutGuide;

    bg.backgroundColor = UIColor.blackColor;
    /* Taps go to SDL's view below (the first-run loop rechecks on one). */
    bg.userInteractionEnabled = NO;
    bg.translatesAutoresizingMaskIntoConstraints = NO;
    [bg addSubview:l];
    [root addSubview:bg];
    [NSLayoutConstraint activateConstraints:@[
        [bg.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
        [bg.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
        [bg.topAnchor constraintEqualToAnchor:root.topAnchor],
        [bg.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
        [l.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [l.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor],
        [l.widthAnchor constraintLessThanOrEqualToAnchor:safe.widthAnchor constant:-96],
        [l.widthAnchor constraintLessThanOrEqualToConstant:760],
    ]];
    return bg;
}

void xbox_IosNotice(struct SDL_Window *win, enum xbox_ios_notice_kind kind, const char *utf8)
{
    UIView *root = win ? root_view(win) : nil;
    UIView *old;
    NSString *text;

    if (!root)
        return;
    old = [root viewWithTag:k_tag[kind]];
    [old removeFromSuperview];
    if (!utf8 || !(text = [NSString stringWithUTF8String:utf8]))
        return;
    old = kind == XBOX_IOS_NOTICE_SCREEN ? make_screen(root, text) : make_banner(root, text);
    old.tag = k_tag[kind];
    /* Over the CAMetalLayer's view, which SDL adds to the same root. */
    [root bringSubviewToFront:old];
}

int xbox_IosWindowFit(struct SDL_Window *win)
{
    /* Each refit, the first 8 in full, then a count every 600th: a fight
     * with UIKit that never settles stays visible in the log. */
    static unsigned long refits;

    /* C on the main thread inside SDL's launch call: the run loop's own
     * pool never drains while the game runs, so ours takes what UIKit's
     * getters autorelease, every pass. */
    @autoreleasepool {
        UIWindow *w = win ? (__bridge UIWindow *)SDL_GetPointerProperty(
            SDL_GetWindowProperties(win), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL) : nil;
        UIView *root;
        CGRect want;

        if (!w || !w.windowScene)
            return 0;
        /* Only while the scene is up: in the background it is the
         * snapshots' size the system is asking for. */
        if (w.windowScene.activationState != UISceneActivationStateForegroundActive)
            return 0;
        want = w.windowScene.coordinateSpace.bounds;
        root = w.rootViewController.view;
        if (CGRectEqualToRect(w.bounds, want)
            && (!root || CGSizeEqualToSize(root.bounds.size, want.size)))
            return 0;
        refits++;
        if (refits <= 8)
            fprintf(stderr, "[IOS] window refit: window %.0fx%.0f, view %.0fx%.0f,"
                    " scene %.0fx%.0f (points)\n",
                    w.bounds.size.width, w.bounds.size.height,
                    root ? root.bounds.size.width : 0.0,
                    root ? root.bounds.size.height : 0.0,
                    want.size.width, want.size.height);
        else if (refits % 600 == 0)
            fprintf(stderr, "[IOS] window refit: %lu so far, the window or its"
                    " view keeps leaving the scene's size\n", refits);
        /* Both, each time: on the iPad the window came back at the scene's
         * size with only SDL's root view left in portrait (970x1408 in a
         * 1408x970 window), and autoresizing moves the view only when the
         * window's own size changes. SDL's pixel size reads the view's
         * bounds, and its layout pass sends the resize. */
        if (!CGRectEqualToRect(w.frame, want))
            w.frame = want;
        if (root) {
            /* The size only: SDL moves the view's origin up for the
             * on-screen keyboard (updateKeyboard), and that stays. */
            CGRect f = root.frame;

            f.size = w.bounds.size;
            root.frame = f;
            [root setNeedsLayout];
            [root layoutIfNeeded];
        }
        return 1;
    }
}

#endif /* TARGET_OS_IPHONE */
