/*
 * The deterministic guest scheduler (kernel_guest_det.c, RECOMP_DEBUG=
 * deterministic with the guest lock): the guest CPU is a token passed round
 * the guest threads in ring-slot order (creation order until an ended
 * thread's slot is reused), and the clock steps one vblank only
 * when every runnable thread gave the token up without getting anywhere.
 *
 * Each case drives the ring through its public calls, with host threads
 * started in a scrambled order and host sleeps between, so a result that
 * depended on the host's schedule would show:
 *  - off: the calls are no-ops and nobody is in the ring;
 *  - the order: three threads that yield in turn run strictly a, b, c, a,
 *    b, c..., in the order they were announced, not the order they started;
 *  - a vblank wait ends after exactly one step, and the clock moved once;
 *  - a timed wait (due) ends after the vblanks that reach it, and no more;
 *  - a busy thread (yields at new sites each time) is never idle, so the
 *    clock does not step under it;
 *  - a device that did work is a catch-up, not a step: a wait on what the
 *    device writes ends with no vblank;
 *  - a suspended thread is out of the ring until resumed;
 *  - the back-edge quantum: a loop polling at one edge, with no kernel
 *    call, lets the device run and ends;
 *  - a thread's end (PsTerminateSystemThread, ordinal 258) keeps the token
 *    until the thread parts, so what it publishes on the way out (the
 *    thread object's SignalState) is there at the next thread's first turn;
 *  - slots of ended threads are reused: 300 threads made one after another
 *    all get a place in the 256-slot ring;
 *  - a thread whose spawn failed (dropped) is never handed the token;
 *  - a thread leaving while every other one is suspended steps the clock
 *    until one is resumed, and hands it the token;
 *  - a thread made during that step does not get the parting thread's
 *    slot, which still holds the turn, so it does not run during the step;
 *  - when nothing resumes them, the parting thread's steps end after a
 *    minute of guest time and the turn is left empty;
 *  - a timed wait due less than 1 ms ahead is a ring wait that ends on the
 *    next step, not a host poll with the clock frozen;
 *  - the USB controller gets exactly one pass per vblank step, on the new
 *    time, and none between steps: the pads are read at one point a frame;
 *  - a compute loop whose quanta end at one edge with its registers moving
 *    is busy, and steps nothing, until DET_EDGE_MOVED quanta, then idle
 *    until the clock steps, and a long load there steps about once per
 *    DET_EDGE_BUSY quanta; one load, or two out of phase, at sites that
 *    never repeat steps the same; a poll there with its registers still is idle
 *    at its second quantum; two pollers that count as they poll, out of
 *    phase, still let the clock step; a poll around a delay loop, whose
 *    quanta end at the delay's edge but for one in 25 at the poll's,
 *    steps the clock (D24);
 *  - the APU's 25 frames of a step come in one grant (openspec det-sched):
 *    25 passes a step, all on the step's new time, after the USB pass,
 *    and the step waits for the last; an APU that leaves in the middle of
 *    a batch (its exit path: a done with frames left, then a remove)
 *    releases the step, and the clock goes on without it;
 *  - det_affinity=auto's CPU: one logical CPU from cpu 2 up, none for a
 *    one-CPU process; what det_affinity and det_spin come to: auto, off,
 *    a mask, a bad mask, RECOMP_GUEST_CPUS's core, no thread affinity,
 *    and spin dropped off Windows or with the ring on one CPU;
 *  - a hammer of six threads yielding round the ring with a device in it,
 *    once parking only and once spinning first (det_spin's path, forced on
 *    here since the key is Windows only): every turn in ring order, and no
 *    lost wake, and the spinning run did spin. tests/posix_ctest.sh runs it all again under TSan
 *    (guest_det_tsan).
 * A watchdog fails the test instead of hanging it.
 */
#include "kernel.h"
#include "guest_time.h"
#include "recomp_env.h"
#include "xbox_memory_layout.h"
#include "guest_det_device.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define GD_TSAN 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define GD_TSAN 1
#endif
#ifdef GD_TSAN
/* The compat CreateThread makes joinable pthreads that nothing joins (as
 * in guest_lock_wake): TSan calls each a leak, and on macOS any report
 * aborts at exit, so only races fail this build. */
const char *__tsan_default_options(void);
const char *__tsan_default_options(void) { return "report_thread_leaks=0"; }
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static DWORD WINAPI watchdog(LPVOID unused)
{
    (void)unused;
    Sleep(60000);
    fprintf(stderr, "guest_det: watchdog: a case hung\n");
    fflush(stderr);
    _Exit(1);
    return 0;
}

static void join(HANDLE t)
{
    WaitForSingleObject(t, 20000);
    CloseHandle(t);
}

/* ── A ring of guest threads ─────────────────────────────────────── */

#define OBJ(i) (0x80010000u + 0x100u * (uint32_t)(i))
#define MAXLOG 256

static char s_log[MAXLOG];
static volatile LONG s_nlog;

static void log_c(char c)
{
    LONG n = InterlockedIncrement(&s_nlog) - 1;
    if (n < MAXLOG - 1)
        s_log[n] = c;
}

typedef struct {
    int id;
    void (*body)(int id);
    int start_delay_ms;
} Guest;

static DWORD WINAPI guest_main(LPVOID p)
{
    Guest *g = (Guest *)p;

    Sleep(g->start_delay_ms);
    xbox_GuestDetBind(OBJ(g->id));
    xbox_GuestDetJoin();
    g->body(g->id);
    xbox_GuestDetPart();
    return 0;
}

/* The test's thread is the title's main: slot 0, joined first. It
 * announces the others (as the creator does at spawn) and lets them run
 * by blocking until done. */
static volatile LONG s_done;

static int all_done(void *ctx)
{
    return InterlockedCompareExchange(&s_done, 0, 0) == *(LONG *)ctx;
}

/* The ring as it is: a case that set up devices first calls this. */
static void run_ring_here(int n, void (*body)(int), const int *delays)
{
    Guest g[8];
    HANDLE t[8];
    LONG want = n;
    int i;

    memset(s_log, 0, sizeof s_log);
    s_nlog = 0;
    s_done = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    for (i = 0; i < n; i++) {
        g[i].id = i + 1;
        g[i].body = body;
        g[i].start_delay_ms = delays ? delays[i] : 0;
        xbox_GuestDetThreadNew(OBJ(i + 1));
    }
    for (i = 0; i < n; i++)
        t[i] = CreateThread(NULL, 0, guest_main, &g[i], 0, NULL);
    xbox_GuestDetBlock(all_done, &want, 0, 0x1000);
    xbox_GuestDetPart();
    for (i = 0; i < n; i++)
        join(t[i]);
}

static void run_ring(int n, void (*body)(int), const int *delays)
{
    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    run_ring_here(n, body, delays);
}

/* ── Cases ───────────────────────────────────────────────────────── */

static void off(void)
{
    long st, cu, pa;

    xbox_GuestTimeTestMode(0);
    xbox_GuestDetTestReset(0);
    check(!xbox_GuestDetOn(), "off: the mode is off");
    xbox_GuestDetThreadNew(OBJ(1));
    xbox_GuestDetBind(OBJ(1));
    check(!xbox_GuestDetThread(), "off: nobody is in the ring");
    check(xbox_GuestDetSuspend(OBJ(1), 1, NULL) == 0,
          "off: a suspend is left to the host");
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st == 0 && cu == 0 && pa == 0, "off: no steps, catch-ups or passes");
}

/* Busy: a new site every turn, so the yields are progress. */
static void body_order(int id)
{
    int k;

    for (k = 0; k < 4; k++) {
        log_c((char)('a' + id - 1));
        xbox_GuestDetYield(0x2000u + (uint32_t)(id * 16 + k));
    }
    InterlockedIncrement(&s_done);
}

static void order(void)
{
    static const int delays[3] = { 30, 0, 15 };   /* started c, b... */
    long st, cu, pa;

    run_ring(3, body_order, delays);
    s_log[s_nlog < MAXLOG ? s_nlog : MAXLOG - 1] = 0;
    check(strcmp(s_log, "abcabcabcabc") == 0,
          "order: the ring runs in creation order, not start order");
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st == 0, "busy: threads that get somewhere never step the clock");
}

static uint64_t s_vb_before, s_vb_after;

static void body_vblank(int id)
{
    (void)id;
    s_vb_before = xbox_GuestTimeVblanks();
    xbox_GuestDetWaitVblank(s_vb_before, 0x3000);
    s_vb_after = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

static void vblank(void)
{
    long st, cu, pa;

    run_ring(1, body_vblank, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(s_vb_after == s_vb_before + 1 && st == 1,
          "vblank: a vblank wait ends after exactly one step");
}

static uint64_t s_due_vb;

static void body_due(int id)
{
    uint64_t due;

    (void)id;
    /* 50 ms: three 60 Hz periods (16.67 ms each) reach it. */
    due = xbox_GuestTimeDue(-50 * 10000LL);
    xbox_GuestDetBlock(NULL, NULL, due, 0x4000);
    s_due_vb = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

static void timed(void)
{
    run_ring(1, body_due, NULL);
    check(s_due_vb == 3, "timed: a 50 ms wait ends on the 3rd vblank");
}

/* A device thread as the nv2a walker: works while it has a job. */
static volatile LONG s_dev_job, s_dev_flag, s_dev_quit;

static DWORD WINAPI device_main(LPVOID p)
{
    (void)p;
    for (;;) {
        int worked = 0;
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_NV2A);
        if (InterlockedCompareExchange(&s_dev_quit, 0, 0)) {
            xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A, 0);
            return 0;
        }
        if (InterlockedExchange(&s_dev_job, 0)) {
            Sleep(5);                       /* host-timed work */
            InterlockedExchange(&s_dev_flag, 1);
            worked = 1;
        }
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A, worked);
    }
}

static int flag_set(void *ctx)
{
    (void)ctx;
    return InterlockedCompareExchange(&s_dev_flag, 0, 0) != 0;
}

static void body_device(int id)
{
    (void)id;
    InterlockedExchange(&s_dev_job, 1);
    xbox_GuestDetBlock(flag_set, NULL, 0, 0x5000);
    s_vb_after = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

/* The poll a lifted loop does with no kernel call: back edges only. */
static void body_poll(int id)
{
    (void)id;
    InterlockedExchange(&s_dev_job, 1);
    while (!flag_set(NULL))
        xbox_GuestDetBackEdge(0x6000, 0);
    s_vb_after = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

static void device_case(void (*body)(int), const char *what)
{
    HANDLE d;
    long st, cu, pa;

    s_dev_job = s_dev_flag = s_dev_quit = 0;
    /* run_ring resets the scheduler; the device registers after that, from
     * the ring's own first slot, so start it inside a wrapper. */
    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_NV2A);
    d = CreateThread(NULL, 0, device_main, NULL, 0, NULL);
    {
        Guest g = { 1, body, 0 };
        HANDLE t;
        LONG want = 1;

        memset(s_log, 0, sizeof s_log);
        s_nlog = 0;
        s_done = 0;
        xbox_GuestDetBind(OBJ(0));
        xbox_GuestDetJoin();
        xbox_GuestDetThreadNew(OBJ(1));
        t = CreateThread(NULL, 0, guest_main, &g, 0, NULL);
        xbox_GuestDetBlock(all_done, &want, 0, 0x1000);
        xbox_GuestDetPart();
        join(t);
    }
    xbox_GuestDetStats(&st, &cu, &pa);
    check(s_dev_flag && cu >= 1 && st == 0 && s_vb_after == 0, what);
    InterlockedExchange(&s_dev_quit, 1);
    /* One more grant to let it see quit: a catch-up round by hand. */
    {
        HANDLE w = d;
        xbox_GuestDetTestReset(1);
        xbox_GuestDetDeviceAdd(XBOX_DET_DEV_NV2A);
        xbox_GuestDetBind(OBJ(0));
        xbox_GuestDetJoin();
        xbox_GuestDetYield(0x7000);     /* alone and idle: a device round */
        xbox_GuestDetPart();
        join(w);
    }
}

/* A loop that waits for a time by reading the clock, with no kernel call
 * and its back edges spread over several sites (an inner loop of varying
 * length), so its quanta never end at one edge twice. */
static void body_clock_poll(int id)
{
    uint64_t due, n = 0;

    (void)id;
    due = xbox_GuestInterruptTime() + 2 * 166667;   /* two vblanks on */
    while (xbox_GuestInterruptTime() < due) {
        uint64_t k;
        for (k = 0; k < (n % 7) + 1; k++)
            xbox_GuestDetBackEdge(0x8000 + (uint32_t)k * 4, 0);
        xbox_GuestDetBackEdge(0x8100, 0);
        n++;
    }
    s_vb_after = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

static void clock_poll(void)
{
    long st, cu, pa;

    s_vb_after = 0;
    run_ring(1, body_clock_poll, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(s_vb_after >= 2 && st >= 2,
          "clock poll: a loop spinning on the clock sees it move");
}

static volatile LONG s_b_ran;

static void body_suspend(int id)
{
    if (id == 1) {
        /* Suspend b, then spin through turns: b must not run. */
        int k;
        xbox_GuestDetSuspend(OBJ(2), 1, NULL);
        for (k = 0; k < 6; k++) {
            log_c('a');
            xbox_GuestDetYield(0x8000u + (uint32_t)k);
        }
        xbox_GuestDetSuspend(OBJ(2), -1, NULL);
        xbox_GuestDetYield(0x8100);
        log_c('a');
    } else {
        log_c('b');
    }
    InterlockedIncrement(&s_done);
}

static void suspend(void)
{
    static const int delays[2] = { 0, 0 };

    run_ring(2, body_suspend, delays);
    s_log[s_nlog < MAXLOG ? s_nlog : MAXLOG - 1] = 0;
    /* b may run once at its join before a's first turn ends? No: a is
     * slot 1 and holds the token from the main's block until it yields,
     * and by then b is suspended. */
    check(strcmp(s_log, "aaaaaaba") == 0,
          "suspend: a suspended thread is out of the ring until resumed");
}

/* An ending thread, through the guest CPU calls the bridge makes: the
 * kernel call 258 is released, the end published after a host delay (the
 * old order let the next thread run in it), then the thread parts. A
 * watcher polls for the end with yields, as GetExitCodeThread loops do. */
static volatile LONG s_ended, s_end_held;

static DWORD WINAPI end_main(LPVOID p)
{
    (void)p;
    xbox_GuestDetBind(OBJ(1));
    xbox_GuestCpuJoin();
    log_c('a');
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 258);
    InterlockedExchange(&s_end_held, xbox_GuestCpuHeld());
    Sleep(30);
    InterlockedExchange(&s_ended, 1);
    InterlockedIncrement(&s_done);
    xbox_GuestCpuPart();
    return 0;
}

static DWORD WINAPI watch_main(LPVOID p)
{
    uint32_t k = 0;

    (void)p;
    xbox_GuestDetBind(OBJ(2));
    xbox_GuestDetJoin();
    while (!InterlockedCompareExchange(&s_ended, 0, 0) && k < 64) {
        log_c('w');
        xbox_GuestDetYield(0x5000u + k++);
    }
    log_c('E');
    InterlockedIncrement(&s_done);
    xbox_GuestDetPart();
    return 0;
}

static void thread_end(void)
{
    HANDLE t[2];
    LONG want = 2;

    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    memset(s_log, 0, sizeof s_log);
    s_nlog = 0;
    s_done = 0;
    s_ended = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    xbox_GuestDetThreadNew(OBJ(2));
    t[1] = CreateThread(NULL, 0, watch_main, NULL, 0, NULL);
    t[0] = CreateThread(NULL, 0, end_main, NULL, 0, NULL);
    xbox_GuestDetBlock(all_done, &want, 0, 0x1000);
    xbox_GuestDetPart();
    join(t[0]);
    join(t[1]);
    s_log[s_nlog < MAXLOG ? s_nlog : MAXLOG - 1] = 0;
    check(s_end_held == 1, "end: the ending thread keeps the token in 258");
    check(strcmp(s_log, "aE") == 0,
          "end: the next thread's first turn sees the end published");
}

/* Slot reuse: threads made one after another, each ending before the next
 * starts, as a title's loader threads are. */
static volatile LONG s_reuse_parted, s_reuse_bad;

static DWORD WINAPI reuse_main(LPVOID p)
{
    xbox_GuestDetBind((uint32_t)(uintptr_t)p);
    xbox_GuestDetJoin();
    if (!xbox_GuestDetThread())
        InterlockedIncrement(&s_reuse_bad);     /* no slot: outside the ring */
    xbox_GuestDetPart();
    InterlockedIncrement(&s_reuse_parted);
    return 0;
}

static int reuse_parted(void *ctx)
{
    return InterlockedCompareExchange(&s_reuse_parted, 0, 0) >= *(LONG *)ctx;
}

static void slot_reuse(void)
{
    LONG k;

    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    s_reuse_parted = s_reuse_bad = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    for (k = 0; k < 300; k++) {
        uint32_t obj = 0x80200000u + 0x100u * (uint32_t)k;
        LONG want = k + 1;
        HANDLE t;

        xbox_GuestDetThreadNew(obj);
        t = CreateThread(NULL, 0, reuse_main, (LPVOID)(uintptr_t)obj, 0, NULL);
        xbox_GuestDetBlock(reuse_parted, &want, 0, 0x6000);
        join(t);
    }
    xbox_GuestDetPart();
    check(s_reuse_parted == 300 && s_reuse_bad == 0,
          "reuse: 300 threads in turn each get a slot of the ring");
}

/* A dropped thread (its host thread never started) is not runnable: a
 * vblank wait steps and ends instead of passing the token to it. */
static void drop(void)
{
    uint64_t vb0;

    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    xbox_GuestDetThreadDrop(OBJ(1));
    vb0 = xbox_GuestTimeVblanks();
    xbox_GuestDetWaitVblank(vb0, 0x7000);
    check(xbox_GuestTimeVblanks() == vb0 + 1,
          "drop: a failed spawn's slot never takes the token");
    xbox_GuestDetPart();
}

/* The last runnable thread leaves while another is suspended: the parting
 * thread steps the clock (what resumes a thread runs on a step), and the
 * resumed thread gets the token. */
static volatile LONG s_res_ran;
static volatile uint64_t s_res_vb, s_res_vb0;

static DWORD WINAPI resumed_main(LPVOID p)
{
    (void)p;
    xbox_GuestDetBind(OBJ(1));
    xbox_GuestDetJoin();
    s_res_vb = xbox_GuestTimeVblanks();
    InterlockedExchange(&s_res_ran, 1);
    xbox_GuestDetPart();
    return 0;
}

static DWORD WINAPI resumer_main(LPVOID p)
{
    int k;

    (void)p;
    /* A timer DPC in the console's place: resumes after three steps. */
    for (k = 0; k < 10000 && xbox_GuestTimeVblanks() < s_res_vb0 + 3; k++)
        Sleep(1);
    xbox_GuestDetSuspend(OBJ(1), -1, NULL);
    return 0;
}

static void part_steps(void)
{
    HANDLE t[2];

    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    s_res_ran = 0;
    s_res_vb = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    s_res_vb0 = xbox_GuestTimeVblanks();
    xbox_GuestDetThreadNew(OBJ(1));
    xbox_GuestDetSuspend(OBJ(1), 1, NULL);
    t[0] = CreateThread(NULL, 0, resumed_main, NULL, 0, NULL);
    t[1] = CreateThread(NULL, 0, resumer_main, NULL, 0, NULL);
    xbox_GuestDetPart();
    join(t[0]);
    join(t[1]);
    check(s_res_ran && s_res_vb >= s_res_vb0 + 3,
          "part: the clock steps under suspended threads until a resume");
}

/* A thread made while the last runnable one parts: the parting thread's
 * slot is dead but still holds the turn while it steps with the lock
 * dropped. A device pass of that step (the GPU, in a DPC's place) makes a
 * thread; it must not get the parting slot, or it would find the turn its
 * own at its join and run during the step. */
static volatile LONG s_pr_quit, s_pr_made, s_pr_ran, s_pr_early;
static HANDLE s_pr_t2;

static DWORD WINAPI pr_new_main(LPVOID p)
{
    (void)p;
    xbox_GuestDetBind(OBJ(2));
    xbox_GuestDetJoin();
    InterlockedExchange(&s_pr_ran, 1);
    xbox_GuestDetSuspend(OBJ(1), -1, NULL);
    xbox_GuestDetPart();
    return 0;
}

static DWORD WINAPI pr_device_main(LPVOID p)
{
    (void)p;
    for (;;) {
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_NV2A);
        if (InterlockedCompareExchange(&s_pr_quit, 0, 0)) {
            xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A, 0);
            return 0;
        }
        if (!InterlockedExchange(&s_pr_made, 1)) {
            xbox_GuestDetThreadNew(OBJ(2));
            s_pr_t2 = CreateThread(NULL, 0, pr_new_main, NULL, 0, NULL);
            Sleep(100);                     /* the step still under way */
            InterlockedExchange(&s_pr_early,
                                InterlockedCompareExchange(&s_pr_ran, 0, 0));
        }
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A, 0);
    }
}

static void part_reuse(void)
{
    HANDLE d, t1;

    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    s_pr_quit = s_pr_made = s_pr_ran = s_pr_early = 0;
    s_res_ran = 0;
    s_pr_t2 = NULL;
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_NV2A);
    d = CreateThread(NULL, 0, pr_device_main, NULL, 0, NULL);
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    xbox_GuestDetSuspend(OBJ(1), 1, NULL);
    t1 = CreateThread(NULL, 0, resumed_main, NULL, 0, NULL);
    xbox_GuestDetPart();
    join(t1);
    if (s_pr_t2)
        join(s_pr_t2);
    InterlockedExchange(&s_pr_quit, 1);
    xbox_GuestDetDeviceRemove(XBOX_DET_DEV_NV2A);
    join(d);
    check(s_pr_made && !s_pr_early && s_pr_ran && s_res_ran,
          "part: a thread made during the parting step waits its turn");
}

/* The last runnable thread leaves and the suspended one is never resumed:
 * the parting thread stops stepping after a minute of guest time (3600
 * vblanks) and leaves the turn empty, instead of stepping for good (the
 * main thread's part at shutdown would hang there). */
static void part_bound(void)
{
    uint64_t vb0;
    long st, cu, pa;

    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    xbox_GuestDetSuspend(OBJ(1), 1, NULL);
    vb0 = xbox_GuestTimeVblanks();
    xbox_GuestDetPart();
    xbox_GuestDetStats(&st, &cu, &pa);
    check(xbox_GuestTimeVblanks() == vb0 + 3600 && st == 3600,
          "part: no resume to come, the parting steps end after a minute");
}

/* NtWaitForSingleObject with an absolute timeout 0.5 ms ahead: ms rounds
 * to 0 (a relative one rounds up to 1 ms), the due time does not. */
static NTSTATUS s_short_st;
static uint64_t s_short_vb0, s_short_vb;

static void body_short_due(int id)
{
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    LARGE_INTEGER to;

    (void)id;
    to.QuadPart = (LONGLONG)xbox_GuestSystemTimeCoarse() + 5000;
    s_short_vb0 = xbox_GuestTimeVblanks();
    s_short_st = xbox_NtWaitForSingleObject(ev, FALSE, &to);
    s_short_vb = xbox_GuestTimeVblanks();
    CloseHandle(ev);
    InterlockedIncrement(&s_done);
}

static void short_due(void)
{
    run_ring(1, body_short_due, NULL);
    check(s_short_st == STATUS_TIMEOUT && s_short_vb == s_short_vb0 + 1,
          "due: a wait due under 1 ms ahead ends on the next step");
}

/* The USB controller thread (ohci.c in the mode): one pass per grant, each
 * noting the vblank it saw. */
#define USB_MAX 16
static volatile LONG s_usb_quit, s_usb_n;
static uint64_t s_usb_vb[USB_MAX];

static DWORD WINAPI usb_main(LPVOID p)
{
    (void)p;
    for (;;) {
        LONG n;
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_OHCI);
        if (InterlockedCompareExchange(&s_usb_quit, 0, 0))
            return 0;
        n = InterlockedIncrement(&s_usb_n) - 1;
        if (n < USB_MAX)
            s_usb_vb[n] = xbox_GuestTimeVblanks();
        Sleep(2);                           /* host-timed work */
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_OHCI, 1);
    }
}

static uint64_t s_usb_vb0;

static void body_three_vblanks(int id)
{
    int k;

    (void)id;
    s_usb_vb0 = xbox_GuestTimeVblanks();
    for (k = 0; k < 3; k++)
        xbox_GuestDetWaitVblank(xbox_GuestTimeVblanks(), 0x8100);
    s_vb_after = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

static void usb_pass(void)
{
    HANDLE d;
    long st, cu, pa;
    int ok, k;
    LONG want = 1;
    Guest g = { 1, body_three_vblanks, 0 };
    HANDLE t;

    s_usb_quit = s_usb_n = 0;
    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_OHCI);
    d = CreateThread(NULL, 0, usb_main, NULL, 0, NULL);
    s_done = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    t = CreateThread(NULL, 0, guest_main, &g, 0, NULL);
    xbox_GuestDetBlock(all_done, &want, 0, 0x1000);
    xbox_GuestDetPart();
    join(t);
    xbox_GuestDetStats(&st, &cu, &pa);
    ok = st == 3 && s_usb_n == 3 && s_vb_after == s_usb_vb0 + 3;
    for (k = 0; ok && k < 3; k++)
        ok = s_usb_vb[k] == s_usb_vb0 + 1 + (uint64_t)k;
    check(ok, "usb: one controller pass per step, after the vblank");
    InterlockedExchange(&s_usb_quit, 1);
    xbox_GuestDetDeviceRemove(XBOX_DET_DEV_OHCI);   /* wakes it to quit */
    join(d);
}

/* D24: the back-edge idle test, then a ring with a compute loop in it. */
extern RECOMP_TLS uint32_t g_esi;

static void edge_idle(void)
{
    XboxDetEdge e;
    uint32_t r[7] = { 1, 2, 3, 4, 5, 6, 7 };
    unsigned k;
    long step = 0;
    int ok;

    memset(&e, 0, sizeof e);
    ok = !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step)          /* first: new site */
         && xbox_GuestDetEdgeIdle(&e, 0x9000, r, step)        /* still: a poll */
         && !xbox_GuestDetEdgeIdle(&e, 0x9004, r, step);      /* moved on */
    check(ok, "edge: the same edge with the same registers is idle");
    memset(&e, 0, sizeof e);
    ok = !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    for (k = 1; ok && k < DET_EDGE_MOVED; k++) {
        r[4]++;                                         /* esi, a cursor */
        ok = !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    }
    r[4]++;
    ok = ok && xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    check(ok, "edge: moving registers are busy until DET_EDGE_MOVED quanta");
    for (k = 0; ok && k < 3 * DET_EDGE_MOVED; k++) {
        r[4]++;
        ok = xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    }
    check(ok, "edge: past DET_EDGE_MOVED it stays idle while the edge repeats");
    ok = xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);          /* one still visit */
    r[4]++;
    ok = ok && xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    check(ok, "edge: a still visit keeps the sticky count");
    /* Counting is idle only until the clock steps: past it the site's
     * moving visits are busy (a hot loop in a long load), still ones idle. */
    step++;
    r[4]++;
    ok = !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    ok = ok && xbox_GuestDetEdgeIdle(&e, 0x9000, r, step) == 1;
    r[4]++;
    ok = ok && !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    check(ok, "edge: a counting site is busy again after the clock steps");
    r[4]++;
    ok = !xbox_GuestDetEdgeIdle(&e, 0x9008, r, step);
    r[4]++;
    ok = ok && !xbox_GuestDetEdgeIdle(&e, 0x9008, r, step);
    check(ok, "edge: a new edge starts the count again");
    /* Each recent site keeps its own record: a site that comes back with
     * the registers of its last visit is idle with others between. */
    memset(&e, 0, sizeof e);
    ok = !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    r[0]++;
    ok = ok && !xbox_GuestDetEdgeIdle(&e, 0x9004, r, step);
    r[0]--;
    ok = ok && xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    check(ok, "edge: a site keeps its record while another runs between");
    /* DET_EDGE_SITES newer sites push the oldest out. */
    for (k = 1; k <= DET_EDGE_SITES; k++)
        (void)xbox_GuestDetEdgeIdle(&e, 0x9000 + k * 0x10, r, step);
    ok = !xbox_GuestDetEdgeIdle(&e, 0x9000, r, step);
    check(ok, "edge: the least recently ended site leaves the cache");
}

static volatile LONG s_compute_quanta;

static void body_compute(int id)
{
    unsigned long k, n = (unsigned long)s_compute_quanta * 4096u;

    (void)id;
    for (k = 0; k < n; k++) {
        g_esi++;
        xbox_GuestDetBackEdge(0x9000, 0);
    }
    InterlockedIncrement(&s_done);
}

static void compute_loop(void)
{
    long st, cu, pa;

    s_compute_quanta = (LONG)DET_EDGE_MOVED - 1;
    run_ring(1, body_compute, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st == 0, "compute: a loop at one edge with moving registers steps nothing");
    /* A long load in one hot loop (a decompressor): one step at quantum
     * DET_EDGE_MOVED, then one per DET_EDGE_BUSY from the bound, counted
     * from the first quantum. Idle at every quantum past DET_EDGE_MOVED it
     * stepped 705 times here. */
    s_compute_quanta = 3 * (LONG)DET_EDGE_BUSY;
    run_ring(1, body_compute, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st >= 3 && st <= 5,
          "compute: a long single-loop load steps about once per DET_EDGE_BUSY quanta");
}

/* Two pollers that count as they poll, each at its own edge, reaching
 * DET_EDGE_MOVED at different turns (thread 1 after 10 quanta of other
 * work, thread 2 after 40). If the count started again at each verdict
 * they would never be idle in the same round and the clock would never
 * step; once past it each stays idle, so the steps come. The cap ends the
 * case when they do not. */
#define COUNT_POLL_CAP 2000

static void body_count_poll(int id)
{
    unsigned long k;
    int q, lead = id == 1 ? 10 : 40;
    long st, cu, pa;

    for (q = 0; q < lead; q++)
        for (k = 0; k < 4096u; k++) {
            g_esi++;
            xbox_GuestDetBackEdge(0x9100u + (uint32_t)id * 4u, 0);
        }
    for (q = 0; q < COUNT_POLL_CAP; q++) {
        xbox_GuestDetStats(&st, &cu, &pa);
        if (st >= 3)
            break;
        for (k = 0; k < 4096u; k++) {
            g_esi++;
            xbox_GuestDetBackEdge(0x9200u + (uint32_t)id * 4u, 0);
        }
    }
    InterlockedIncrement(&s_done);
}

static void count_pollers(void)
{
    long st, cu, pa;

    run_ring(2, body_count_poll, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st >= 3, "count poll: two counting pollers out of phase still step the clock");
}

/* BLiNX 1's boot wait (D24): a loop that polls the GPU and calls a delay
 * loop between polls. NESTED_INNER delay passes and one poll make a round
 * of NESTED_INNER + 1 edges, so a quantum ends at the poll's edge, with the
 * same registers each time, once in 25 and at the delay's edge, its count
 * moving, the rest. With one record per thread the two sites reset each
 * other and the clock never stepped. */
#define NESTED_INNER 399u

static volatile LONG s_nested_stepped;

static void body_nested(int id)
{
    unsigned long k;
    uint32_t n = NESTED_INNER;
    int q;
    long st, cu, pa;

    (void)id;
    for (q = 0; q < COUNT_POLL_CAP; q++) {
        xbox_GuestDetStats(&st, &cu, &pa);
        if (st >= 3) {
            s_nested_stepped = 1;       /* in the loop, not at the parting */
            break;
        }
        /* One quantum's edges; the rounds run on across quanta. */
        for (k = 0; k < 4096u; k++) {
            if (n > 0) {
                g_esi = n--;                            /* the delay count */
                xbox_GuestDetBackEdge(0x9300u, 0);
            } else {
                g_esi = 0x1234;                         /* GET, unchanged */
                xbox_GuestDetBackEdge(0x9304u, 0);
                n = NESTED_INNER;
            }
        }
    }
    InterlockedIncrement(&s_done);
}

static void nested_loops(void)
{
    long st, cu, pa;

    s_nested_stepped = 0;
    run_ring(1, body_nested, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(s_nested_stepped && st >= 3,
          "nested: a poll around a delay loop steps the clock");
}

/* Pollers whose registers stand still, in shapes the review of D24 found
 * (s_shape picks one); each must step the clock within the cap:
 * - 'w': a poll that waits each pass on an object already signaled, with
 *   a timeout. The wait gives nothing up, so it keeps the edge records.
 * - 'a': two threads, each ending its quanta in turn at two idle loops.
 *   A site change at an idle verdict is not progress.
 * - 'c': DET_EDGE_SITES + 1 loops in a cycle, more than the cache holds:
 *   every visit misses, and the DET_EDGE_BUSY bound makes it idle. */
static int s_shape;
static volatile LONG s_shape_stepped;

static int signaled(void *ctx)
{
    (void)ctx;
    return 1;
}

static void body_shape(int id)
{
    unsigned long k;
    unsigned nsites = s_shape == 'c' ? DET_EDGE_SITES + 1 : s_shape == 'a' ? 2 : 1;
    int q;
    long st, cu, pa;

    for (q = 0; q < COUNT_POLL_CAP; q++) {
        uint32_t site = 0x9400u + (uint32_t)id * 0x40u + (uint32_t)(q % nsites) * 4u;

        xbox_GuestDetStats(&st, &cu, &pa);
        if (st >= 3) {
            InterlockedExchange(&s_shape_stepped, 1);
            break;
        }
        if (s_shape == 'w')
            xbox_GuestDetBlock(signaled, NULL, xbox_GuestTimeDue(-50 * 10000LL),
                               DET_SITE_WAIT_ONE);
        for (k = 0; k < 4096u; k++) {
            g_esi = site;                       /* still at each site */
            xbox_GuestDetBackEdge(site, 0);
        }
    }
    InterlockedIncrement(&s_done);
}

static void shape_case(int shape, int threads, const char *what)
{
    long st, cu, pa;

    s_shape = shape;
    s_shape_stepped = 0;
    run_ring(threads, body_shape, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(s_shape_stepped && st >= 3, what);
}

/* A long load: guest work that never repeats (a new site and moving
 * registers each quantum) while nothing else runs. The bound must step the
 * clock (the virtual time a load takes), once per DET_EDGE_BUSY quanta, not
 * once per quantum after the first DET_EDGE_BUSY. */
#define LOAD_QUANTA (4u * DET_EDGE_BUSY)

static int s_load_threads;

/* With two threads, thread 2 polls with its registers still for two
 * quanta after its 30th: the still verdict starts its bound again, so it
 * reaches the bound about 30 turns after thread 1. */
#define LOAD_LEAD 30u

static void body_load(int id)
{
    unsigned long k;
    unsigned q;

    if (s_load_threads > 1 && id == 2)
        for (q = 0; q < LOAD_LEAD + 2; q++) {
            uint32_t site = q < LOAD_LEAD ? 0x30000u + q * 4u : 0x3F000u;

            for (k = 0; k < 4096u; k++) {
                g_esi = q < LOAD_LEAD ? (uint32_t)k : 0x1234u;
                xbox_GuestDetBackEdge(site, 0);
            }
        }
    for (q = 0; q < LOAD_QUANTA; q++) {
        uint32_t site = 0x20000u + (uint32_t)id * 0x100000u + q * 4u;

        for (k = 0; k < 4096u; k++) {
            g_esi = (uint32_t)k;                /* moving: never still */
            xbox_GuestDetBackEdge(site, 0);
        }
    }
    InterlockedIncrement(&s_done);
}

static void load_bound(void)
{
    long st, cu, pa;

    s_load_threads = 1;
    run_ring(1, body_load, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st >= (long)(LOAD_QUANTA / DET_EDGE_BUSY) - 1
              && st <= (long)(LOAD_QUANTA / DET_EDGE_BUSY) + 1,
          "bound: a long load steps once per DET_EDGE_BUSY quanta");
    /* Two loads out of phase: the first to reach the bound must stay idle
     * until the other does, or the two are never idle in the same round
     * and the clock never steps; idle at every quantum past it (faaf96d4),
     * they step about once per round. */
    s_load_threads = 2;
    run_ring(2, body_load, NULL);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st >= (long)(LOAD_QUANTA / DET_EDGE_BUSY) - 1
              && st <= (long)(LOAD_QUANTA / DET_EDGE_BUSY) + 1,
          "bound: two loads out of phase step once per DET_EDGE_BUSY quanta");
}

static void idle_shapes(void)
{
    shape_case('w', 1, "shapes: a poll through a signaled wait steps the clock");
    shape_case('a', 2, "shapes: two threads alternating idle loops step the clock");
    shape_case('c', 1, "shapes: more cycling loops than the cache steps the clock");
    load_bound();
}

/* ── The APU's frames in one grant a step (openspec det-sched) ───── */

#define APU_STEPS 3
#define APU_MAX (APU_STEPS * XBOX_DET_APU_FRAMES_PER_VBLANK + 8)
static volatile LONG s_apu_quit, s_apu_n, s_seq_n;
static uint64_t s_apu_vb[APU_MAX];
static char s_seq[APU_MAX + 16];

static void seq_c(char c)
{
    LONG n = InterlockedIncrement(&s_seq_n) - 1;
    if (n < (LONG)sizeof s_seq - 1)
        s_seq[n] = c;
}

static DWORD WINAPI apu_main(LPVOID p)
{
    (void)p;
    for (;;) {
        LONG n;
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_APU);
        if (InterlockedCompareExchange(&s_apu_quit, 0, 0))
            return 0;
        n = InterlockedIncrement(&s_apu_n) - 1;
        if (n < APU_MAX)
            s_apu_vb[n] = xbox_GuestTimeVblanks();
        seq_c('a');
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_APU, n % 7 == 0);
    }
}

static DWORD WINAPI usb_seq_main(LPVOID p)
{
    (void)p;
    for (;;) {
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_OHCI);
        if (InterlockedCompareExchange(&s_usb_quit, 0, 0))
            return 0;
        seq_c('u');
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_OHCI, 1);
    }
}

static void body_apu_steps(int id)
{
    int k;

    (void)id;
    s_usb_vb0 = xbox_GuestTimeVblanks();
    for (k = 0; k < APU_STEPS; k++) {
        xbox_GuestDetWaitVblank(xbox_GuestTimeVblanks(), 0x8200);
        /* The step waited for its last frame before the token came back. */
        seq_c('g');
    }
    s_vb_after = xbox_GuestTimeVblanks();
    InterlockedIncrement(&s_done);
}

static void apu_batch(void)
{
    HANDLE da, du, t;
    long st, cu, pa;
    int ok, k, i, n;
    LONG want = 1;
    Guest g = { 1, body_apu_steps, 0 };
    char exp[sizeof s_seq];

    s_apu_quit = s_apu_n = s_seq_n = 0;
    s_usb_quit = 0;
    memset(s_seq, 0, sizeof s_seq);
    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_OHCI);
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_APU);
    du = CreateThread(NULL, 0, usb_seq_main, NULL, 0, NULL);
    da = CreateThread(NULL, 0, apu_main, NULL, 0, NULL);
    s_done = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    t = CreateThread(NULL, 0, guest_main, &g, 0, NULL);
    xbox_GuestDetBlock(all_done, &want, 0, 0x1000);
    xbox_GuestDetPart();
    join(t);
    xbox_GuestDetStats(&st, &cu, &pa);
    ok = st == APU_STEPS && s_apu_n == APU_STEPS * XBOX_DET_APU_FRAMES_PER_VBLANK;
    for (k = 0; ok && k < APU_STEPS * XBOX_DET_APU_FRAMES_PER_VBLANK; k++)
        ok = s_apu_vb[k] == s_usb_vb0 + 1 + (uint64_t)(k / XBOX_DET_APU_FRAMES_PER_VBLANK);
    check(ok, "apu: 25 frames a step, all on the step's new time");
    for (n = 0, k = 0; k < APU_STEPS; k++) {
        exp[n++] = 'u';
        for (i = 0; i < XBOX_DET_APU_FRAMES_PER_VBLANK; i++)
            exp[n++] = 'a';
        exp[n++] = 'g';
    }
    exp[n] = 0;
    check(strcmp(s_seq, exp) == 0,
          "apu: after the USB pass, and the step waits for the last frame");
    InterlockedExchange(&s_apu_quit, 1);
    InterlockedExchange(&s_usb_quit, 1);
    xbox_GuestDetDeviceRemove(XBOX_DET_DEV_APU);
    xbox_GuestDetDeviceRemove(XBOX_DET_DEV_OHCI);
    join(da);
    join(du);
}

/* The APU leaves after a few frames of its first batch, as apu_core's
 * exit path does: a done with frames left (which signals nobody), then a
 * remove. The step must end, and the next ones run without it. */
#define APU_EXIT_AFTER 7
static volatile LONG s_apx_n;

static DWORD WINAPI apu_exit_main(LPVOID p)
{
    (void)p;
    for (;;) {
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_APU);
        if (InterlockedIncrement(&s_apx_n) == APU_EXIT_AFTER) {
            Sleep(5);                       /* the stepper is asleep by now */
            xbox_GuestDetDeviceDone(XBOX_DET_DEV_APU, 0);
            xbox_GuestDetDeviceRemove(XBOX_DET_DEV_APU);
            return 0;
        }
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_APU, 1);
    }
}

static void apu_exit(void)
{
    HANDLE da, t;
    long st, cu, pa;
    LONG want = 1;
    Guest g = { 1, body_three_vblanks, 0 };

    s_apx_n = 0;
    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_APU);
    da = CreateThread(NULL, 0, apu_exit_main, NULL, 0, NULL);
    s_done = 0;
    xbox_GuestDetBind(OBJ(0));
    xbox_GuestDetJoin();
    xbox_GuestDetThreadNew(OBJ(1));
    t = CreateThread(NULL, 0, guest_main, &g, 0, NULL);
    xbox_GuestDetBlock(all_done, &want, 0, 0x1000);
    xbox_GuestDetPart();
    join(t);
    join(da);
    xbox_GuestDetStats(&st, &cu, &pa);
    check(st == 3 && s_apx_n == APU_EXIT_AFTER && s_vb_after == s_usb_vb0 + 3,
          "apu: leaving mid-batch ends the step; the clock goes on");
}

/* ── det_affinity and det_spin ───────────────────────────────────── */

static int sched_is(const char *a, long spin, DWORD_PTR guest, DWORD_PTR proc,
                    int pin, int winspin, DWORD_PTR want_aff, unsigned long long want_spin)
{
    DWORD_PTR aff;
    unsigned long long ns;

    xbox_GuestDetTestSched(a, spin, guest, proc, pin, winspin, &aff, &ns);
    return aff == want_aff && ns == want_spin;
}

static void sched_keys(void)
{
    check(sched_is(NULL, 0, 0, 0xFF, 1, 0, 0x4, 0)
              && sched_is("auto", 0, 0, 0xFF, 1, 1, 0x4, 0),
          "keys: auto pins cpu 2 of eight");
    check(sched_is(NULL, 0, 0, 0xFF, 0, 0, 0, 0),
          "keys: auto pins nothing with no thread affinity (macOS)");
    check(sched_is(NULL, 0, 0x8, 0xFF, 1, 0, 0x8, 0),
          "keys: auto takes RECOMP_GUEST_CPUS's core");
    check(sched_is("off", 0, 0, 0xFF, 1, 0, 0, 0)
              && sched_is("0", 0, 0x8, 0xFF, 1, 0, 0, 0),
          "keys: off pins nothing");
    check(sched_is("0x30", 0, 0x8, 0xFF, 1, 0, 0x30, 0)
              && sched_is("16", 0, 0, 0xFF, 1, 0, 0x10, 0),
          "keys: a mask, hex or decimal, wins over RECOMP_GUEST_CPUS");
    check(sched_is("zz", 0, 0, 0xFF, 1, 0, 0x4, 0),
          "keys: a bad mask is auto");
    check(sched_is(NULL, 50, 0, 0xFF, 1, 0, 0x4, 0),
          "keys: det_spin is ignored off Windows");
    check(sched_is(NULL, 50, 0, 0xFF, 1, 1, 0, 50000),
          "keys: det_spin on Windows leaves auto unpinned");
    check(sched_is("0x4", 50, 0, 0xFF, 1, 1, 0x4, 0)
              && sched_is(NULL, 50, 0x8, 0xFF, 1, 1, 0x8, 0),
          "keys: det_spin is ignored with the ring on one CPU");
    check(sched_is("0xC", 50, 0, 0xFF, 1, 1, 0xC, 50000),
          "keys: det_spin with a mask of two CPUs spins");
}

/* ── det_affinity=auto's CPU ─────────────────────────────────────── */

static void cpu_pick(void)
{
    check(xbox_GuestDetCpuPick(0) == 0 && xbox_GuestDetCpuPick(1) == 0
              && xbox_GuestDetCpuPick(4) == 0,
          "affinity: none for an empty or one-CPU process");
    check(xbox_GuestDetCpuPick(0xFF) == 0x4,
          "affinity: cpu 2 of eight (the Deck), off core 0 either numbering");
    check(xbox_GuestDetCpuPick(0x3) == 0x2,
          "affinity: cpu 1 of two, not cpu 0");
    check(xbox_GuestDetCpuPick(0xF0) == 0x10,
          "affinity: the lowest the process may use from cpu 2 up");
    check(xbox_GuestDetCpuPick(0x9) == 0x8,
          "affinity: cpu 3 when cpus 1 and 2 are not the process's");
}

/* ── A hammer: six threads round the ring, a device in it ────────── */

/* Each thread runs HAM_TURNS turns, waiting for a vblank every fifth and
 * yielding at a new site otherwise; the device works at every third
 * catch-up. The log of (thread, vblank) at each turn depends only on the
 * ring, so every run writes the same one, parked or spinning, whatever
 * the host did between; and no two threads are ever inside at once. */
#define HAM_TURNS 200
#define HAM_LOG (6 * HAM_TURNS)
static volatile LONG s_ham_in, s_ham_bad, s_ham_quit, s_ham_dev, s_ham_n;
static uint32_t s_ham_log[HAM_LOG], s_ham_ref[HAM_LOG];
static LONG s_ham_ref_n;
static long s_ham_spun;

static DWORD WINAPI ham_device(LPVOID p)
{
    (void)p;
    for (;;) {
        xbox_GuestDetDeviceWait(XBOX_DET_DEV_NV2A);
        if (InterlockedCompareExchange(&s_ham_quit, 0, 0)) {
            xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A, 0);
            return 0;
        }
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A,
                                InterlockedIncrement(&s_ham_dev) % 3 == 0);
    }
}

static void body_hammer(int id)
{
    int k;

    for (k = 0; k < HAM_TURNS; k++) {
        LONG n;
        if (InterlockedIncrement(&s_ham_in) != 1)
            InterlockedIncrement(&s_ham_bad);
        n = InterlockedIncrement(&s_ham_n) - 1;
        if (n < HAM_LOG)
            s_ham_log[n] = (uint32_t)id | (uint32_t)xbox_GuestTimeVblanks() << 4;
        InterlockedDecrement(&s_ham_in);
        if (k % 5 == 4)
            xbox_GuestDetWaitVblank(xbox_GuestTimeVblanks(), 0x3000u + (uint32_t)id);
        else
            xbox_GuestDetYield(0x4000u + (uint32_t)(id * 1024 + k));
    }
    InterlockedIncrement(&s_done);
}

/* 1 when the run's log is the first run's (which it keeps). */
static int hammer(unsigned spin_us, long *steps, long *catchups)
{
    static const int delays[6] = { 5, 0, 3, 1, 4, 2 };
    HANDLE d;
    long pa;
    int same;

    s_ham_in = s_ham_bad = s_ham_quit = s_ham_dev = s_ham_n = 0;
    xbox_GuestTimeTestMode(1);
    xbox_GuestDetTestReset(1);
    xbox_GuestDetTestSpin(spin_us, 2);
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_NV2A);
    d = CreateThread(NULL, 0, ham_device, NULL, 0, NULL);
    run_ring_here(6, body_hammer, delays);
    xbox_GuestDetStats(steps, catchups, &pa);
    InterlockedExchange(&s_ham_quit, 1);
    xbox_GuestDetDeviceRemove(XBOX_DET_DEV_NV2A);
    join(d);
    s_ham_spun = xbox_GuestDetTestSpin(0, 2);
    if (!s_ham_ref_n) {
        s_ham_ref_n = s_ham_n;
        memcpy(s_ham_ref, s_ham_log, sizeof s_ham_ref);
        return 1;
    }
    same = s_ham_n == s_ham_ref_n && !memcmp(s_ham_ref, s_ham_log, sizeof s_ham_ref);
    return same;
}

static void spin_cases(void)
{
    long st = 0, cu = 0;
    int same;

    hammer(0, &st, &cu);
    check(s_ham_bad == 0 && s_ham_n == HAM_LOG && st > 0 && cu > 0,
          "hammer: six threads and a device, one inside at a time");
    same = hammer(0, &st, &cu);
    check(same && s_ham_bad == 0, "hammer: a second run, the same turns");
    xbox_GuestDetTestSpin(0, 2);              /* clears the hit count */
    same = hammer(50, &st, &cu);
    check(same && s_ham_bad == 0, "hammer, spinning first: the same turns");
    check(s_ham_spun > 0, "hammer, spinning first: spins saw their turn come");
}

int main(void)
{
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    printf("guest_det:\n");
    off();
    order();
    vblank();
    timed();
    device_case(body_device,
                "device: a wait on what the GPU writes ends on a catch-up");
    device_case(body_poll,
                "quantum: a back-edge poll lets the device run, no step");
    suspend();
    clock_poll();
    thread_end();
    slot_reuse();
    drop();
    part_steps();
    part_reuse();
    part_bound();
    short_due();
    usb_pass();
    edge_idle();
    compute_loop();
    count_pollers();
    nested_loops();
    idle_shapes();
    apu_batch();
    apu_exit();
    cpu_pick();
    sched_keys();
    spin_cases();
    xbox_GuestTimeTestMode(-1);
    printf("guest_det: %s (%d failures)\n", failures ? "FAIL" : "PASS",
           failures);
    return failures ? 1 : 0;
}
