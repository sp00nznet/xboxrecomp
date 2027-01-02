/*
 * Kernel exports nothing implements: what they answer, and that they say so.
 *
 * Driven through the thunk dispatcher, like a title's calls. By default each
 * answers 0, as it always did. With RECOMP_KERNEL_UNIMPL_FAIL=1 the ones that
 * return an NTSTATUS answer STATUS_NOT_IMPLEMENTED and the others still 0.
 * Either way the log gets one line for each, however often it is called.
 *
 * Runs the real memory layout on the small synthetic XBE from
 * tools/conformance, so no title and no game files are needed.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static const struct { uint32_t ordinal; const char *name; int has_status; } CALLS[] = {
    { 191, "NtCreateIoCompletion", 1 },
    { 201, "NtOpenDirectoryObject", 1 },
    { 208, "NtQueryDirectoryObject", 1 },
    { 209, "NtQueryEvent", 1 },
    { 212, "NtQueryIoCompletion", 1 },
    { 213, "NtQueryMutant", 1 },
    { 214, "NtQuerySemaphore", 1 },
    { 216, "NtQueryTimer", 1 },
    { 223, "NtRemoveIoCompletion", 1 },
    { 227, "NtSetIoCompletion", 1 },
    { 239, "ObCreateObject", 1 },
    { 241, "ObInsertObject", 1 },
    { 243, "ObOpenObjectByName", 1 },
    { 244, "ObOpenObjectByPointer", 1 },
    {  60, "IoBuildAsynchronousFsdRequest", 0 },
    { 114, "KeInsertByKeyDeviceQueue", 0 },
    { 115, "KeInsertDeviceQueue", 0 },
    { 116, "KeInsertHeadQueue", 0 },
    { 117, "KeInsertQueue", 0 },
    { 133, "KeRemoveByKeyDeviceQueue", 0 },
    { 134, "KeRemoveDeviceQueue", 0 },
    { 135, "KeRemoveEntryDeviceQueue", 0 },
    { 136, "KeRemoveQueue", 0 },
    { 141, "KeRundownQueue", 0 },
    { 257, "PsSetCreateThreadNotifyRoutine", 0 },
};
#define N_CALLS ((int)(sizeof CALLS / sizeof CALLS[0]))

static uint32_t *G(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    const char *e = getenv("RECOMP_KERNEL_UNIMPL_FAIL");
    int fails = e && e[0] == '1', failures = 0, i, round;
    const char *log_path = fails ? "unimpl_fail_1.log" : "unimpl_fail_0.log";
    size_t xbe_len = 0, log_len = 0;
    unsigned char *xbe = load_file(path, &xbe_len), *log;
    uint32_t thunks, stack, answer[2][N_CALLS];

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
    thunks = xbox_HeapAlloc(0x2000, 4096);
    stack = thunks + 0x1800;
    for (i = 0; i < N_CALLS; i++)
        *G(thunks + 4 * i) = 0x80000000u | CALLS[i].ordinal;
    xbox_kernel_set_thunk_address(thunks, N_CALLS);
    xbox_kernel_init();
    xbox_kernel_bridge_init();

    if (!freopen(log_path, "w", stderr)) {
        puts("cannot write the log");
        return 2;
    }
    for (round = 0; round < 2; round++)
        for (i = 0; i < N_CALLS; i++) {
            recomp_func_t fn = recomp_lookup_kernel(*G(thunks + 4 * i));

            if (!fn) {
                printf("%s has no bridge\n", CALLS[i].name);
                return 2;
            }
            memset(G(stack), 0, 64);
            *G(stack) = 0xBEEF0001u;
            g_esp = stack;
            g_eax = 0xDEADBEEFu;
            fn();
            answer[round][i] = g_eax;
        }
    fclose(stderr);

    /* load_file's buffer has no terminator: count in a copy that has one. */
    log = load_file(log_path, &log_len);
    log = realloc(log, log_len + 1);
    if (!log) return 2;
    log[log_len] = 0;

    for (i = 0; i < N_CALLS; i++) {
        uint32_t want = fails && CALLS[i].has_status
                            ? (uint32_t)STATUS_NOT_IMPLEMENTED : 0;
        char line[96];
        const char *at;
        int lines = 0, ok;

        snprintf(line, sizeof line, "[KERNEL] %s is not implemented (called from"
                 " 0xBEEF0001)", CALLS[i].name);
        for (at = (const char *)log; (at = strstr(at, line)); at++)
            lines++;
        ok = answer[0][i] == want && answer[1][i] == want && lines == 1;
        printf("  %-32s 0x%08X, %d line(s) in the log  %s\n", CALLS[i].name,
               answer[1][i], lines, ok ? "PASS" : "FAIL");
        failures += !ok;
    }
    printf("\nkernel_not_implemented: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
