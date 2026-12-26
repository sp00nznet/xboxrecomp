/*
 * host_mobile.h - which mobile host this build is for, by meaning.
 *
 *   XBOX_HOST_IOS      iOS and iPadOS (TARGET_OS_IPHONE)
 *   XBOX_HOST_ANDROID  Android (__ANDROID__)
 *   XBOX_HOST_MOBILE   either: an app the system starts, sends to the
 *                      background and ends; no window close, no exit(0)
 *
 * Each is 0 or 1, so `#if XBOX_HOST_MOBILE` reads as what it means. Desktop
 * hosts get all three 0 and compile exactly what they did before.
 */
#ifndef HOST_MOBILE_H
#define HOST_MOBILE_H

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#define XBOX_HOST_IOS 1
#else
#define XBOX_HOST_IOS 0
#endif

#if defined(__ANDROID__)
#define XBOX_HOST_ANDROID 1
#else
#define XBOX_HOST_ANDROID 0
#endif

#define XBOX_HOST_MOBILE (XBOX_HOST_IOS || XBOX_HOST_ANDROID)

#endif /* HOST_MOBILE_H */
