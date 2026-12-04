/*
 * host_lifecycle.h - the app leaving the screen and coming back (iOS,
 * Android).
 *
 * iOS sends an app to the background on Home, the app switcher or a call,
 * gives it a few seconds, then freezes every thread. While it is in the
 * background it must not submit GPU work: a command buffer committed there
 * fails (kIOGPUCommandBufferCallbackErrorBackgroundExecutionNotPermitted),
 * and the system may end an app that keeps at it. The audio device keeps
 * nothing useful running either.
 *
 * The presenter calls xbox_HostSuspend from SDL's WILL_ENTER_BACKGROUND
 * watch (inside the UIKit callback, on the main thread) and xbox_HostResume
 * from DID_ENTER_FOREGROUND. SDL raises WILL_ENTER_BACKGROUND on
 * resign-active, not only on the move to the background: Control Center,
 * Notification Center, the app-switcher peek or a call banner also gate
 * the GPU and pause the audio while the app stays on screen, and the
 * guest runs on until it blocks on the walker. That is intended: the game
 * pauses whenever the player is looking at the system, as a console
 * game does under its guide. The hooks run inside SDL's event watch, so
 * another thread's SDL_PushEvent may wait for them, at most the suspend
 * deadline below. Suspend closes the gate, runs each hook with a
 * deadline (the presenter and the Metal executor wait for their in-flight
 * command buffers, the audio device pauses) and notes the time; resume
 * opens the gate, runs the hooks again and logs how long the app was away.
 * Guest threads are not stopped: iOS freezes them. The vblank schedule is
 * not rebased: a gap over 100 ms restarts it once (kernel_pacing.h).
 *
 * Android raises the same SDL events from onPause and onResume, and the
 * same watch calls Suspend and Resume. Android does not freeze the
 * process, though: its threads run on with the window's surface gone. So
 * there the guest's present and the kernel's timer loops also wait at
 * xbox_HostGate, which stops the frames and the vblank and timer DPCs.
 * Guest threads are not stopped: one blocked on the walker or a vblank
 * waits, but one in a timed wait or a spin keeps running in the background.
 *
 * Plain C, so the SDL and Metal files register hooks and nothing else in
 * the toolkit sees UIKit or SDL. Nothing calls Suspend off iOS and
 * Android, so the gate never closes there and every host keeps its stock
 * behaviour.
 */
#ifndef XBOX_HOST_LIFECYCLE_H
#define XBOX_HOST_LIFECYCLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A hook: suspend 1 on the way out, 0 on the way back. On the way out it
 * may wait for its work until deadline_ns (xbox_HostNowNs's clock), never
 * longer. Called on the thread that calls Suspend or Resume. */
typedef void (*xbox_host_hook)(int suspend, uint64_t deadline_ns);

/* How long Suspend lets its hooks wait in all: iOS allows a few seconds
 * for the whole transition, and a GPU frame is milliseconds. */
#define XBOX_HOST_SUSPEND_WAIT_NS  500000000ull

/* Registers fn once (a second call with the same fn does nothing). Hooks
 * run in registration order on Suspend and in reverse on Resume. Returns 0
 * when the table is full. Any thread. */
int  xbox_HostLifecycleHook(xbox_host_hook fn);

/* Closes the gate and runs the hooks. A second Suspend before a Resume
 * does nothing. */
void xbox_HostSuspend(void);

/* Opens the gate, wakes every thread waiting in xbox_HostGate, runs the
 * hooks. Does nothing unless suspended. */
void xbox_HostResume(void);

/* 1 between Suspend and Resume. One relaxed load: callable per frame. */
int  xbox_HostSuspended(void);

/* For a thread about to submit GPU work: returns at once while the app is
 * in the foreground, else blocks until Resume. */
void xbox_HostGate(void);

/* The gate for a thread whose commits a suspend hook waits for through
 * *in_flight: adds one to *in_flight, then returns while the app is in the
 * foreground; if Suspend has begun, takes the one back, waits at the gate
 * and tries again. Counting before the check (both seq_cst) closes the
 * race a check-then-count leaves: a hook reading *in_flight (seq_cst)
 * after Suspend either sees this commit or this thread sees the gate
 * closed. The caller takes the one back when the work completes. */
void xbox_HostGateCount(int *in_flight);

/* How many Suspend/Resume rounds have completed, and the last time away
 * in ns. For the log and the ctest. */
unsigned xbox_HostResumes(void);
uint64_t xbox_HostLastAwayNs(void);

/* SDL_EVENT_LOW_MEMORY: one [MEM] line with the figures now. */
void xbox_HostLowMemory(void);

/* SDL_EVENT_TERMINATING: the [MEM] exit line and every buffered log out,
 * before the system ends the process. */
void xbox_HostTerminating(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_HOST_LIFECYCLE_H */
