/*
 * The Xbox memory model on a POSIX host -- written to fail.
 *
 * These are the properties a port has to satisfy, asserted before the port
 * exists so that "done" is defined by something other than opinion. On
 * arm64 macOS today every one of them fails, and each failure names a
 * distinct problem rather than one problem seen four times:
 *
 *   1. host page size    the code hardcodes 4096 in places; Apple Silicon
 *                        uses 16384, so a VirtualProtect over "one page"
 *                        silently covers four times what it means to
 *   2. base view         __PAGEZERO spans 0..4GB, so every candidate base in
 *                        try_bases[] is unmappable, and the "let the OS
 *                        choose" sentinel is never reached because the loop
 *                        condition terminates on it
 *   3. mirrors           28 views at 64MB intervals must alias the same
 *                        physical pages: the 26-bit address bus means
 *                        0x04070000 reads what 0x00070000 holds
 *   4. teardown          shutdown must release every view, or a second init
 *                        in one process fails on addresses it already owns
 *
 * Deliberately not asserted: the tiled aperture at 0xF0000000. Whether that
 * specific architectural alias survives relocation to a high host base is a
 * question about what guest code assumes, and guessing at it here would bake
 * in an answer nobody has established.
 */
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#if defined(__APPLE__) || defined(__ANDROID__)
#include "platform/win32_compat.h"
#endif

/* The hosts that hold the whole window with a second RAM backing to force:
 * Darwin's Mach memory entry (iOS refuses shm_open), Android's
 * ASharedMemory (a vendor policy may refuse memfd_create). */
#if defined(__APPLE__) || defined(__ANDROID__)
#define T_WINDOW_CASES 1
#if defined(__APPLE__)
#define T_FORCE_ALT(on) w32_filemap_force_mach(on)
#define T_BACKING(alt)  ((alt) ? "Mach memory entry" : "shm_open")
#define T_HOST          "darwin"
#define T_ALT_TAG(alt)  ((alt) ? "mach" : "shm")
#else
#define T_FORCE_ALT(on) w32_filemap_force_ashmem(on)
#define T_BACKING(alt)  ((alt) ? "ASharedMemory" : "memfd")
#define T_HOST          "android"
#define T_ALT_TAG(alt)  ((alt) ? "ashmem" : "memfd")
#endif
#endif


/* Supplied by recompiled game code in a real build. The memory model links
 * against them but never calls them here, and a standalone regression has no
 * recompiled title to provide them. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

static int failures = 0;

#if T_WINDOW_CASES
static void err_drain(void);
#endif

static void check(int ok, const char *what, const char *detail)
{
#if T_WINDOW_CASES
    /* What init said before this verdict, ahead of it in a merged log. */
    fflush(stderr);
    err_drain();
#endif
    printf("  %-44s %s%s%s\n", what, ok ? "PASS" : "FAIL",
           detail && !ok ? " -- " : "", detail && !ok ? detail : "");
    if (!ok) failures++;
}

/* Read one byte in a forked child.
 *
 * The obvious approaches both failed here. Catching SIGSEGV and recovering
 * with siglongjmp works until two unmapped mirrors fall next to each other,
 * at which point the recovery itself dies. Asking mach_vm_region first reports
 * some of these addresses as mapped when reading them still faults. A child
 * process cannot be wrong about it: if the read faults, the child dies and the
 * parent sees the signal, and the 27 other mirrors still get checked.
 *
 * Returns 1 and sets *out when the read succeeds, 0 when it faults.
 */
static int read_byte_in_child(const unsigned char *addr, unsigned char *out)
{
    int fd[2];
    if (pipe(fd) != 0) return 0;

    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return 0; }

    if (pid == 0) {
        close(fd[0]);
        unsigned char v = *addr;          /* faults here, or does not */
        ssize_t n = write(fd[1], &v, 1);
        _exit(n == 1 ? 0 : 1);
    }

    close(fd[1]);
    unsigned char v = 0;
    ssize_t got = read(fd[0], &v, 1);
    close(fd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    if (got == 1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        *out = v;
        return 1;
    }
    return 0;
}

#if T_WINDOW_CASES
/* Darwin holds the whole 4 GB guest window (ipados-port D1), with views from
 * shm_open or, as on iOS where the sandbox refuses it, Mach memory entries
 * (D2). The layout says which in one stderr line, so these cases read it. */

static char s_log[16384];

/* stderr goes to one unlinked temp file for the whole run (err_capture_start,
 * before the first init), and a case's log is the bytes written between
 * log_begin and log_end. Everything is copied on to the real stderr as it
 * arrives (err_drain), so a failing run still shows what init said.
 *
 * Swapping fd 2 per case with dup2 lost the log when several copies of the
 * test ran at once. Init starts the NV2A ack thread, whose first
 * act is an fprintf(stderr); on a loaded host it runs late, sometimes during
 * the dup2. Darwin's dup2 closes the old file before it installs the new one,
 * and a write on fd 2 in that gap fails with EBADF. That sets stderr's error
 * flag, and from then on Darwin's libc drops every formatted write to stderr
 * (fprintf returns -1 and writes nothing until clearerr) while constant
 * strings, which the compiler turns into fwrite, still get through. Every
 * later case then captured just "xbox_MemoryLayoutInit: complete": no
 * "held window" line and no "guest window held at" address, while the window
 * itself was held. No dup2 happens here once a thread can exist. */
static int s_real_err = -1;     /* the original stderr */
static off_t s_err_shown;       /* bytes of the temp file already copied */

static void err_capture_start(void)
{
    /* TMPDIR first: Android has no /tmp, and without the capture every
     * case that reads the log fails while init itself worked. */
    const char *base = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof path, "%s/memory_layout_posix.XXXXXX",
             base && *base ? base : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) {
        fprintf(stderr, "err_capture_start: mkstemp %s: %s (the log checks "
                "below cannot pass)\n", path, strerror(errno));
        return;
    }
    unlink(path);
    fflush(stderr);
    s_real_err = dup(2);
    dup2(fd, 2);
    close(fd);
}

/* Copy what reached the temp file since the last call to the real stderr.
 * pread leaves fd 2's offset, which the writers advance, alone. */
static void err_drain(void)
{
    char buf[4096];
    ssize_t got;
    if (s_real_err < 0) return;
    while ((got = pread(2, buf, sizeof buf, s_err_shown)) > 0) {
        if (write(s_real_err, buf, (size_t)got) != got) break;
        s_err_shown += got;
    }
}

static off_t log_begin(void)
{
    fflush(stderr);
    err_drain();
    return s_real_err < 0 ? -1 : lseek(2, 0, SEEK_CUR);
}

static void log_end(off_t start)
{
    s_log[0] = 0;
    if (start < 0) return;
    fflush(stderr);
    off_t len = lseek(2, 0, SEEK_CUR) - start;
    ssize_t got = pread(2, s_log, sizeof s_log - 1, start);
    s_log[got > 0 ? got : 0] = 0;
    err_drain();
    if (len >= (off_t)sizeof s_log)
        fprintf(stderr, "[log truncated at %zu bytes]\n", sizeof s_log - 1);
}

/* Guest VAs the layout maps, from xbox_memory_layout.c and kernel.h. */
#define T_CONTIG_BASE 0x80000000u
#define T_CONTIG_SIZE (64u << 20)
#define T_NV2A_BASE   0xFD000000u
#define T_FLASH_END   (0xFF000000u + (1u << 20))

/* The skip rule of the mirror loop: a mirror that would cover the contiguous
 * window or the device apertures is not mapped. */
static int mirror_skipped(uint64_t lo, uint64_t hi)
{
    return (lo < (uint64_t)T_CONTIG_BASE + T_CONTIG_SIZE && T_CONTIG_BASE < hi)
        || (lo < (uint64_t)T_FLASH_END && T_NV2A_BASE < hi);
}

static void window_cases(const unsigned char *xbe, size_t n, size_t map, int alt)
{
    char tag[48], what[128], d[160];
    snprintf(tag, sizeof tag, "%s %zu MB %s:", T_HOST, (map ? map : 64u << 20) >> 20,
             T_ALT_TAG(alt));
    T_FORCE_ALT(alt);
    xbox_SetMapSize(map);

    off_t saved = log_begin();
    BOOL ok = xbox_MemoryLayoutInit(xbe, n);
    log_end(saved);
    snprintf(what, sizeof what, "%s init succeeds", tag);
    check(ok, what, NULL);
    if (!ok) { T_FORCE_ALT(0); xbox_SetMapSize(0); return; }

    {
        char line[64];
        snprintf(line, sizeof line, "RAM backing: %s\n", T_BACKING(alt));
        snprintf(what, sizeof what, "%s the log names the RAM backing", tag);
        check(strstr(s_log, line) != NULL, what, line);
    }

    unsigned char *b = (unsigned char *)xbox_GetMemoryBase();
    size_t size = xbox_GetMappedSize();

    snprintf(what, sizeof what, "%s the log names the held 4 GB window", tag);
    check(strstr(s_log, "guest window reservation: held window") != NULL
              && strstr(s_log, "4096 MB held") != NULL,
          what, "no 'held window ... 4096 MB held' line");

    /* Held: a reservation inside the window but outside every view is
     * refused, because the span still owns it. */
    {
        void *probe = VirtualAlloc(b + 0xEC000000u, 0x10000, MEM_RESERVE,
                                   PAGE_READWRITE);
        snprintf(what, sizeof what, "%s an unused VA in the window is held", tag);
        check(probe == NULL, what, "guest 0xEC000000 was free to anyone");
        if (probe) VirtualFree(probe, 0, MEM_RELEASE);
    }

    /* The mirrors: every one the skip rule keeps aliases RAM, and the count
     * matches the layout's own line. */
    {
        const size_t probe = 0x70000;
        int want = 0, aliased = 0, wrong = 0;
        b[probe] = 0x3C;
        for (int m = 1; m <= XBOX_NUM_MIRRORS; m++) {
            uint64_t lo = (uint64_t)m * size, hi = lo + size;
            int skip = mirror_skipped(lo, hi);
            unsigned char got = 0;
            int alias = read_byte_in_child(b + lo + probe, &got) && got == 0x3C;
            if (!skip) want++;
            if (alias) aliased++;
            if (alias == skip) wrong++;
        }
        snprintf(d, sizeof d, "%d aliased, %d expected, %d off the skip list",
                 aliased, want, wrong);
        snprintf(what, sizeof what, "%s mirrors follow the skip list", tag);
        check(wrong == 0 && aliased == want, what, d);
        char line[64];
        snprintf(line, sizeof line, "RAM mirror: %d/%d views mapped", want,
                 XBOX_NUM_MIRRORS);
        snprintf(what, sizeof what, "%s the log reports %d/%d mirrors", tag,
                 want, XBOX_NUM_MIRRORS);
        check(strstr(s_log, line) != NULL, what, line);
    }

    /* The fixed windows at base + VA, and the tiled aperture still a view of
     * the contiguous window on either backing. */
    {
        const struct { uint32_t va; const char *what; } win[] = {
            { T_CONTIG_BASE, "contiguous window" },
            { 0xF0000000u,   "tiled aperture" },
            { T_NV2A_BASE,   "NV2A aperture" },
            { 0xFE800000u,   "MCPX aperture" },
            { 0xFF000000u,   "flash aperture" },
        };
        for (size_t i = 0; i < sizeof win / sizeof win[0]; i++) {
            unsigned char got = 0;
            snprintf(what, sizeof what, "%s the %s is at base + VA", tag,
                     win[i].what);
            check(read_byte_in_child(b + win[i].va, &got), what, "not mapped");
        }
        unsigned char got = 0;
        b[T_CONTIG_BASE + 0x1000] = 0xC3;
        snprintf(what, sizeof what, "%s the tiled aperture aliases contiguous", tag);
        check(read_byte_in_child(b + 0xF0000000u + 0x1000, &got) && got == 0xC3,
              what, "a write at 0x80001000 is not seen at 0xF0001000");
    }
    xbox_MemoryLayoutShutdown();

    /* A second init after shutdown gets the window back. */
    saved = log_begin();
    ok = xbox_MemoryLayoutInit(xbe, n);
    log_end(saved);
    snprintf(what, sizeof what, "%s init after shutdown holds the window", tag);
    check(ok && strstr(s_log, "held window") != NULL, what, NULL);
    if (ok) xbox_MemoryLayoutShutdown();

    /* An early window, reserved before init, is the one init uses. */
    saved = log_begin();
    BOOL early = xbox_MemoryReserveWindowEarly();
    ok = early && xbox_MemoryLayoutInit(xbe, n);
    log_end(saved);
    void *held = NULL;
    const char *at = strstr(s_log, "guest window held at ");
    if (at) sscanf(at + strlen("guest window held at "), "%p", &held);
    snprintf(what, sizeof what, "%s an early window is adopted", tag);
    snprintf(d, sizeof d, "early %p, base %p", held,
             ok ? xbox_GetMemoryBase() : NULL);
    check(ok && strstr(s_log, "early window adopted") != NULL
              && held && held == xbox_GetMemoryBase(),
          what, d);
    if (ok) xbox_MemoryLayoutShutdown();

    /* An early window that init never adopts (init failed or never ran) is
     * released at shutdown, not held for the rest of the process. msync on
     * a range with no mapping fails with ENOMEM; on a held one it succeeds,
     * whatever the protection. */
    saved = log_begin();
    early = xbox_MemoryReserveWindowEarly();
    log_end(saved);
    held = NULL;
    at = strstr(s_log, "guest window held at ");
    if (at) sscanf(at + strlen("guest window held at "), "%p", &held);
    long pg = sysconf(_SC_PAGESIZE);
    int was_held = held && msync(held, (size_t)pg, MS_ASYNC) == 0;
    int last_held = held && msync((char *)held + ((size_t)1 << 32) - (size_t)pg,
                                  (size_t)pg, MS_ASYNC) == 0;
    xbox_MemoryLayoutShutdown();
    errno = 0;
    int first_gone = held && msync(held, (size_t)pg, MS_ASYNC) != 0 && errno == ENOMEM;
    errno = 0;
    int last_gone = held && msync((char *)held + ((size_t)1 << 32) - (size_t)pg,
                                  (size_t)pg, MS_ASYNC) != 0 && errno == ENOMEM;
    snprintf(what, sizeof what, "%s an unadopted early window is released", tag);
    snprintf(d, sizeof d, "early %d at %p, held %d/%d, gone %d/%d", early, held,
             was_held, last_held, first_gone, last_gone);
    check(early && was_held && last_held && first_gone && last_gone, what, d);

    T_FORCE_ALT(0);
    xbox_SetMapSize(0);
}
#endif

/* Descriptors open in this process. */
static int open_fds(void)
{
    int n = 0;
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 4096) max = 4096;
    for (int fd = 0; fd < max; fd++)
        if (fcntl(fd, F_GETFD) != -1) n++;
    return n;
}

/* The model parses section layout from an XBE header; the synthetic one from
 * tools/conformance/mkxbe.py is enough to get through init.
 *
 * Reads the whole file, however big. A fixed buffer is what this used to do,
 * and a real title overran it: default.xbe is 4MB, the buffer was 1MB, and
 * fread stopped at the cap without saying so. Every section's raw data lives
 * past the first megabyte, so the loader copied nothing while still reporting
 * "Loaded 17/17 sections", and the kernel thunk table -- which sits at the
 * start of .rdata, 3.5MB in -- read back as zeroes. The truncation was
 * indistinguishable from a title that imports no kernel functions. */
static unsigned char *load_xbe(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len <= 0) { fclose(f); return NULL; }
    rewind(f);

    unsigned char *buf = malloc((size_t)len);
    if (!buf) { fclose(f); return NULL; }

    size_t n = fread(buf, 1, (size_t)len, f);
    fclose(f);

    /* A short read means the bytes the loader is about to be judged on are
     * not the bytes on disk. Refuse rather than test a truncated image. */
    if (n != (size_t)len) { free(buf); return NULL; }

    *out_len = n;
    return buf;
}

int main(int argc, char **argv)
{
    /* Unbuffered: these checks poke at mappings that may fault, and buffered
     * output is discarded when they do -- leaving a crash with no indication
     * of which check reached it. */
    setvbuf(stdout, NULL, _IONBF, 0);

    /* Audio defaults on where the host traps MMIO (arm64, x86-64 Linux), and the
     * MCPX aperture is left PROT_NONE for the trap. This test checks plain
     * mappings, so it runs without it. */
    recomp_env_set(RENV_AC97_READY, NULL);

    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t n = 0;
    unsigned char *xbe = load_xbe(path, &n);
    if (!xbe) {
        fprintf(stderr, "cannot read %s -- run: python3 tools/conformance/mkxbe.py\n",
                path);
        return 2;
    }
    printf("XBE %s: %zu bytes\n", path, n);

    long host_page = sysconf(_SC_PAGESIZE);
    printf("host page size %ld, %d mirrors expected\n\n",
           host_page, XBOX_NUM_MIRRORS);

    /* The page sizes the layout runs on: 4 KB everywhere, and on Android
     * nothing else (16 KB-page devices are refused, with one line). */
    check(xbox_MemoryPageSizeOk(4096, 1) && !xbox_MemoryPageSizeOk(16384, 1)
              && !xbox_MemoryPageSizeOk(65536, 1),
          "Android runs on 4 KB pages only", NULL);
    check(xbox_MemoryPageSizeOk(4096, 0) && xbox_MemoryPageSizeOk(16384, 0),
          "other hosts are not refused by page size", NULL);

#if T_WINDOW_CASES
    /* Before the first init, so before any thread the layout starts. */
    err_capture_start();
#endif

    /* 1. The model must come up at all. */
    BOOL ok = xbox_MemoryLayoutInit(xbe, n);
    check(ok, "xbox_MemoryLayoutInit succeeds",
          "base view unmappable: every try_bases[] entry is inside __PAGEZERO");
    if (!ok) {
        printf("\n%d failure(s); later checks need a live mapping.\n", failures);
        free(xbe);
        return 1;
    }

    void  *base = xbox_GetMemoryBase();
    size_t size = xbox_GetMappedSize();
    check(base != NULL, "base pointer is non-NULL", NULL);
    check(size > 0, "mapped size is non-zero", NULL);

    /* 2. Host page granularity, not the guest's 4 KB. */
    check(((uintptr_t)base % (uintptr_t)host_page) == 0,
          "base is aligned to the HOST page size",
          "aligned to 4096 but not to the host's larger page");
    check((size % (size_t)host_page) == 0,
          "mapped size is a whole number of host pages", NULL);

    /* 3. The wrap. Write through the base, read through each mirror: the
     *    26-bit bus means every mirror is the same physical memory. */
    unsigned char *p = (unsigned char *)base;
    const size_t probe = 0x70000;
    fprintf(stderr, "[base=%p size=0x%zx probe=0x%zx addr=%p]\n",
            base, size, probe, (void *)(p + probe));          /* the address the comment cites */
    if (probe < size) {
        p[probe] = 0x5A;
        int aliased = 0, checked = 0, unmapped = 0;
        for (int m = 1; m <= XBOX_NUM_MIRRORS; m++) {
            unsigned char *mp = p + (size_t)m * size + probe;
            checked++;
            /* Ask before touching. A mirror the layout could not place is not
             * mapped at all, and dereferencing it would abort this test with a
             * signal instead of reporting which mirrors are missing. */
            unsigned char got = 0;
            if (!read_byte_in_child(mp, &got)) { unmapped++; continue; }
            if (got == 0x5A) aliased++;
        }
        char detail[128];
        snprintf(detail, sizeof detail,
                 "%d of %d aliased, %d never mapped", aliased, checked, unmapped);
        check(aliased == checked, "every mirror aliases the base page", detail);

        /* And the other direction: a write through a mirror is visible at the
         * base, which is what a title's out-of-range write actually does. */
        unsigned char *m1 = p + size + probe;
        unsigned char ignored = 0;
        if (read_byte_in_child(m1, &ignored)) {
            *m1 = 0xA5;
            check(p[probe] == 0xA5, "a write through mirror 1 reaches the base",
                  "mirror is a separate copy, not an alias");
        } else {
            check(0, "a write through mirror 1 reaches the base",
                  "mirror 1 is not accessible");
        }
    } else {
        check(0, "mapped region covers the 0x70000 probe", "region too small");
    }

    /* 4. Teardown has to give the addresses back, or nothing can re-init. */
    xbox_MemoryLayoutShutdown();
    BOOL again = xbox_MemoryLayoutInit(xbe, n);
    check(again, "a second init after shutdown succeeds",
          "shutdown leaked views, so the addresses are still taken");

    /* Returning TRUE is not the property worth asserting. The apertures are
     * best-effort inside init, so a run that leaks them on shutdown still
     * reports success on the second init while having no contiguous window and
     * no device apertures at all -- initialised in name only. Check the memory
     * is really there. */
    if (again) {
        void *base2 = xbox_GetMemoryBase();
        check(base2 != NULL, "the second init produced a base", NULL);
        if (base2) {
            const struct { uint32_t va; const char *what; } apertures[] = {
                { 0x80000000u, "contiguous window at 0x80000000" },
                { 0xFD000000u, "NV2A aperture at 0xFD000000" },
                { 0xFE800000u, "MCPX aperture at 0xFE800000" },
                { 0xFF000000u, "flash aperture at 0xFF000000" },
                { 0xF0000000u, "tiled aperture at 0xF0000000" },
            };
            for (size_t i = 0; i < sizeof apertures / sizeof apertures[0]; i++) {
                /* host = guest + base: XBOX_MAP_START is 0, so the base
                 * pointer corresponds to guest address 0, not to
                 * XBOX_BASE_ADDRESS. Subtracting the latter probes 64 KB below
                 * each aperture, which is unmapped, and reads as a failure of
                 * the thing being tested rather than of the arithmetic. */
                unsigned char *p2 = (unsigned char *)base2 + (size_t)apertures[i].va;
                unsigned char got = 0;
                char what[96];
                snprintf(what, sizeof what, "re-init mapped the %s",
                         apertures[i].what);
                check(read_byte_in_child(p2, &got), what,
                      "not mapped after shutdown + init");
            }
        }
        xbox_MemoryLayoutShutdown();
    }

    /*
     * 5. RECOMP_TRAP_NULL has to actually trap.
     *
     * The guard is opt-in, and on a 16 KB-page host it currently opts itself
     * back out: protecting guest page zero is done at host page granularity,
     * so the 4 KB request covers guest 0..0x3FFF and takes XBOX_TIB_MAIN at
     * 0x1000 with it. Init writes the TIB moments later and the run dies, so
     * the code declines to install the guard at all.
     *
     * Declining is not the same as working. On every Apple Silicon host the
     * diagnostic silently does nothing: a guest null dereference reads zero
     * and the bug surfaces somewhere else entirely, which is the failure the
     * guard exists to catch. Both halves are asserted here, because a fix
     * that traps page zero by clobbering the TIB is not a fix.
     */
    {
        recomp_env_set(RENV_TRAP_NULL, "1");
        BOOL trapped = xbox_MemoryLayoutInit(xbe, n);
        check(trapped, "init succeeds with RECOMP_TRAP_NULL set",
              "the guard must not cost the run");

        if (trapped) {
            unsigned char *b = (unsigned char *)xbox_GetMemoryBase();
            unsigned char got = 0;

            /* Guest address 0 must fault. Today it reads back as zero. */
            check(!read_byte_in_child(b + 0, &got),
                  "RECOMP_TRAP_NULL faults on a read of guest address 0",
                  "page zero is readable, so the guard never installed");

            /* ...and the TIB must survive it. The first dword of the TIB is
             * the SEH chain terminator, 0xFFFFFFFF, so its low byte is 0xFF;
             * a zero here means the protect reached past page zero and the
             * TIB was never written. */
            unsigned char tib = 0;
            int tib_ok = read_byte_in_child(b + XBOX_FS_BASE, &tib);
            check(tib_ok && tib == 0xFF,
                  "the TIB is intact with RECOMP_TRAP_NULL set",
                  tib_ok ? "TIB reads zero -- the trap clobbered it"
                         : "TIB is unmapped -- the trap covered it");

            xbox_MemoryLayoutShutdown();
        }
        recomp_env_set(RENV_TRAP_NULL, NULL);
    }

    /*
     * 6. The toolkit region follows the image.
     *
     * The kernel data exports, the fake TLS, the main stack and the heap
     * used to sit at fixed VAs from 0x00700000. A title whose .data/BSS ran
     * past that had its globals under the stack and the heap. A small image
     * keeps the old addresses; a large one (the synthetic section is grown
     * to end at 0x009B68C0, as BSS) moves all of it above the image.
     */
    {
        BOOL small = xbox_MemoryLayoutInit(xbe, n);
        check(small && g_xbox_region_base == XBOX_REGION_MIN,
              "a small image keeps the region at 0x00700000", NULL);
        if (small) xbox_MemoryLayoutShutdown();

        unsigned char *big = malloc(n);
        if (big && n >= 0x40C) {
            memcpy(big, xbe, n);
            uint32_t va, vsize = 0;
            memcpy(&va, big + 0x404, 4);                 /* first section VA */
            uint32_t end = 0x009B68C0u;
            vsize = end - va;
            memcpy(big + 0x408, &vsize, 4);              /* virtual size */

            BOOL ok6 = xbox_MemoryLayoutInit(big, n);
            check(ok6, "init succeeds with an image ending at 0x009B68C0", NULL);
            if (ok6) {
                char d[128];
                snprintf(d, sizeof d, "image_hi 0x%08X region 0x%08X stack 0x%08X heap 0x%08X",
                         g_xbox_image_hi, g_xbox_region_base,
                         g_xbox_stack_base, (uint32_t)XBOX_HEAP_BASE);
                check(g_xbox_image_hi == end, "image_hi covers the grown section", d);
                check(g_xbox_region_base >= g_xbox_image_hi,
                      "the toolkit region sits above the image", d);
                check(XBOX_KERNEL_DATA_BASE >= g_xbox_image_hi,
                      "the kernel data exports sit above the image", d);
                check(g_xbox_stack_base >= g_xbox_image_hi,
                      "the main stack sits above the image", d);
                check(XBOX_HEAP_BASE >= g_xbox_image_hi,
                      "the heap sits above the image", d);
                uint32_t blk = xbox_HeapAlloc(0x1000, 0x1000);
                check(blk >= g_xbox_image_hi, "a heap block lands above the image", d);
                xbox_MemoryLayoutShutdown();
            }
        }
        free(big);
    }

    /*
     * 7. A 128 MB map (devkit RAM) keeps the contiguous window and leaves
     *    other mappings alone.
     *
     * At 128 MB the 28 mirrors reach guest 0xE8000000, past the span that
     * stops at the contiguous window. The mirror loop used to free each slot
     * before mapping it, inside the span or not. Linux places mappings
     * top-down, so the range above a fresh span is whatever was mapped
     * before it, and BLiNX 2 lost a thread's stack that way. The same
     * placement put the span right under the neighbour that the contiguous
     * window then collided with. The sentinel is mapped before init, so on
     * Linux it sits in that range above the span.
     */
    {
        unsigned char *sentinel = mmap(NULL, (size_t)host_page,
                                       PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (sentinel != MAP_FAILED)
            sentinel[0] = 0x5A;
        xbox_SetMapSize((size_t)128 << 20);
        BOOL ok7 = xbox_MemoryLayoutInit(xbe, n);
        check(ok7, "init succeeds with a 128 MB map", NULL);
        if (ok7) {
            unsigned char *b7 = (unsigned char *)xbox_GetMemoryBase();
            unsigned char got = 0;
            check(read_byte_in_child(b7 + 0x80000000u, &got),
                  "128 MB: the contiguous window at 0x80000000 is mapped",
                  "the span left no room above it for the window");
            if (sentinel != MAP_FAILED) {
                got = 0;
                check(read_byte_in_child(sentinel, &got) && got == 0x5A,
                      "128 MB: a mapping made before init survives it",
                      "the mirror loop freed a range outside the span");
            }
            xbox_MemoryLayoutShutdown();
        }
        xbox_SetMapSize(0);
        if (sentinel != MAP_FAILED)
            munmap(sentinel, (size_t)host_page);
    }

    /*
     * 8. Section paging grows the map but stops the heap where RAM ends, and
     *    a pure reservation comes from above that, never over a heap block.
     *
     * With the heap and xbox_ReserveAlloc both reaching the top of a grown
     * map, a large MEM_RESERVE in a fragmented heap was granted at
     * 0x04000000 -- inside the heap, over live blocks.
     */
    {
        xbox_SetSectionPaging(1);
        BOOL ok8 = xbox_MemoryLayoutInit(xbe, n);
        check(ok8, "init succeeds with section paging", NULL);
        if (ok8) {
            char d[160];
            uint32_t hi = 0, blk, res;
            snprintf(d, sizeof d, "map %zu MB, RAM %zu MB, heap top 0x%08X",
                     g_xbox_map_size >> 20, g_xbox_total_ram >> 20,
                     (uint32_t)XBOX_HEAP_TOP);
            check(g_xbox_map_size > g_xbox_total_ram, "paging: the map grew past RAM", d);
            check(XBOX_HEAP_TOP > g_xbox_total_ram && XBOX_HEAP_TOP < g_xbox_map_size,
                  "paging: the heap stops below the top of the map", d);
            while ((blk = xbox_HeapAlloc(0x100000, 0x1000)) != 0)
                if (blk + 0x100000 > hi) hi = blk + 0x100000;
            res = xbox_ReserveAlloc(0x400000, 0x1000);
            snprintf(d, sizeof d, "heap blocks end 0x%08X, reserve 0x%08X, heap top 0x%08X",
                     hi, res, (uint32_t)XBOX_HEAP_TOP);
            check(hi <= XBOX_HEAP_TOP, "paging: no heap block past the heap top", d);
            check(res && res >= XBOX_HEAP_TOP && res + 0x400000 <= g_xbox_map_size,
                  "paging: a reservation lands above the heap", d);
            xbox_MemoryLayoutShutdown();
        }
        xbox_SetSectionPaging(0);
        xbox_SetMapSize(0);
    }

    /*
     * 9. Shutdown closes what init opened.
     *
     * The RAM and the contiguous window are file mappings, an shm_open or
     * memfd descriptor each on POSIX. Shutdown closed the contiguous one on
     * Windows only, so every init/shutdown cycle here left a 64 MB object
     * and its descriptor behind.
     */
    {
        int before = open_fds(), cycles = 0;
        for (int i = 0; i < 3; i++) {
            if (!xbox_MemoryLayoutInit(xbe, n)) break;
            xbox_MemoryLayoutShutdown();
            cycles++;
        }
        int after = open_fds();
        char d[96];
        snprintf(d, sizeof d, "%d descriptors before, %d after %d cycles",
                 before, after, cycles);
        check(cycles == 3 && after == before,
              "init and shutdown leave no descriptor open", d);
    }

#if T_WINDOW_CASES
    /* 10. Darwin and Android: the whole window, held, on both backings and
     * both maps. */
    for (int alt = 0; alt <= 1; alt++) {
        window_cases(xbe, n, 0, alt);
        window_cases(xbe, n, (size_t)128 << 20, alt);
    }

    /* The capture itself: a write that failed on stderr sets its error flag,
     * and Darwin's fprintf then writes nothing more, which is how the
     * captured logs above went empty. */
    check(!ferror(stderr), "stderr still writes at the end of the run",
          "a failed write left stderr's error flag set");
    fflush(stderr);
    err_drain();
#endif

    printf("\n%d failure(s)\n", failures);
    free(xbe);
    return failures ? 1 : 0;
}
