/*
 * NtReadFile past the end of a file: a failure that completes nothing.
 *
 * XAPI's overlapped ReadFile stores STATUS_PENDING in the OVERLAPPED's status
 * block before calling NtReadFile, and GetOverlappedResult reports a failure
 * only when it finds an error status there. A read that the kernel fails
 * synchronously -- one starting at or past the end of the file -- returns
 * STATUS_END_OF_FILE and leaves the block, the event and the APC alone. A
 * streamer that reads ahead, signals the event itself after ReadFile fails
 * with ERROR_HANDLE_EOF and collects the request later relies on that: when
 * the bridge wrote the error into the block, the later GetOverlappedResult
 * failed and the title reported a dirty disc.
 *
 * Driven through the thunk table, as tests/kernel_io_apc does, with a buffer
 * standing in for guest memory and a host directory standing in for the disc.
 *
 * Checked:
 *   - a read inside the file still fills the status block and signals its
 *     event (the success path is unchanged);
 *   - a read past the end returns STATUS_END_OF_FILE, leaves the status block
 *     as the caller set it, does not signal the event and does not run the
 *     APC, and esp comes back exactly past NtReadFile's arguments.
 *
 * Both on a synchronous and on an asynchronous handle. RECOMP_ASYNC_IO is read
 * once per process, so ctest runs this twice: as is, and with the argument
 * "async", which sets it. There a read inside the file on the asynchronous
 * handle returns STATUS_PENDING; one past the end still fails.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

#define APC_VA       0x00005000u   /* "guest" address of the APC routine */

#define STATUS_PENDING_VALUE  0x00000103u
#define STATUS_TIMEOUT_VALUE  0x00000102u
#define STATUS_EOF_VALUE      0xC0000011u
#define INFO_SENTINEL         0x5A5AA5A5u

static uint8_t *mem;
static int apc_runs;

/* VOID NTAPI ApcRoutine(PVOID ApcContext, PIO_STATUS_BLOCK, ULONG):
 * stdcall, so it pops its return address and three arguments. */
static void test_apc(void)
{
    apc_runs++;
    g_esp += 16;
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == APC_VA ? test_apc : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* Guest layout. */
enum {
    THUNK_VA   = 0x10000,  /* NtCreateFile, NtReadFile, NtCreateEvent, NtWaitForSingleObjectEx */
    STACK_VA   = 0x20000,
    NAME_VA    = 0x30000,  /* path characters */
    ANSI_VA    = 0x30100,  /* ANSI_STRING */
    OA_VA      = 0x30200,  /* OBJECT_ATTRIBUTES */
    IOSB_VA    = 0x30300,
    HANDLE_VA  = 0x30400,
    EVENT_VA   = 0x30410,  /* two event handles */
    OFFSET_VA  = 0x30500,  /* LARGE_INTEGER ByteOffset */
    TIMEOUT_VA = 0x30600,
    BUF_VA     = 0x31000,
};

enum { SLOT_CREATE, SLOT_READ, SLOT_EVENT, SLOT_WAIT, SLOT_COUNT };

static void call(int slot, const uint32_t *args, int n)
{
    uint32_t *sp = (uint32_t *)(mem + STACK_VA);
    int i;

    sp[0] = 0xBEEF0000u | (uint32_t)slot;   /* guest return address */
    for (i = 0; i < n; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4 * slot))();
}

/* options: 0x20 (FILE_SYNCHRONOUS_IO_NONALERT) or 0, asynchronous. */
static uint32_t open_file(uint32_t options)
{
    const char *path = "\\Device\\CdRom0\\eof.bin";
    uint32_t args[9] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, 0 /* AllocationSize */,
                         0x80 /* FILE_ATTRIBUTE_NORMAL */,
                         1 /* FILE_SHARE_READ */, 1 /* FILE_OPEN */, options };

    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;         /* RootDirectory */
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;   /* ObjectName */
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;      /* OBJ_CASE_INSENSITIVE */
    call(SLOT_CREATE, args, 9);
    return g_eax == 0 ? *(uint32_t *)(mem + HANDLE_VA) : 0;
}

/* A manual-reset event, initially clear. */
static uint32_t create_event(uint32_t handle_va)
{
    uint32_t args[4] = { handle_va, 0, 0 /* NotificationEvent */, 0 };

    call(SLOT_EVENT, args, 4);
    return g_eax == 0 ? *(uint32_t *)(mem + handle_va) : 0;
}

/* Status of a zero-timeout wait: 0 when signalled, STATUS_TIMEOUT when not. */
static uint32_t poll_event(uint32_t event)
{
    uint32_t args[4] = { event, 1 /* UserMode */, 0, TIMEOUT_VA };

    memset(mem + TIMEOUT_VA, 0, 8);
    call(SLOT_WAIT, args, 4);
    return g_eax;
}

/* As XAPI's ReadFile issues it: the status block primed with STATUS_PENDING. */
static void read_at(uint32_t handle, uint32_t event, uint32_t apc,
                    uint32_t offset, uint32_t length)
{
    uint32_t args[8] = { handle, event, apc, 0, IOSB_VA, BUF_VA, length,
                         OFFSET_VA };

    *(uint32_t *)(mem + IOSB_VA)     = STATUS_PENDING_VALUE;
    *(uint32_t *)(mem + IOSB_VA + 4) = INFO_SENTINEL;
    *(uint32_t *)(mem + OFFSET_VA)     = offset;
    *(uint32_t *)(mem + OFFSET_VA + 4) = 0;
    call(SLOT_READ, args, 8);
}

static void check_handle(const char *kind, uint32_t options,
                         uint32_t in_range_status)
{
    char detail[160];
    uint32_t h, ev_ok, ev_eof, st, info;

    printf("%s handle\n", kind);
    h = open_file(options);
    snprintf(detail, sizeof detail, "status 0x%08X", g_eax);
    check(h != 0, "NtCreateFile opens the stand-in disc file", detail);
    ev_ok = create_event(EVENT_VA);
    ev_eof = create_event(EVENT_VA + 4);
    check(ev_ok != 0 && ev_eof != 0, "NtCreateEvent makes two events", NULL);
    if (!h || !ev_ok || !ev_eof)
        return;

    /* Inside the file: completes as before. */
    read_at(h, ev_ok, 0, 0, 4);
    st = *(uint32_t *)(mem + IOSB_VA);
    info = *(uint32_t *)(mem + IOSB_VA + 4);
    snprintf(detail, sizeof detail, "returned 0x%08X, block 0x%08X/%u",
             g_eax, st, info);
    check(g_eax == in_range_status && st == 0 && info == 4
          && memcmp(mem + BUF_VA, "EOF!", 4) == 0,
          "in range: the read delivers and fills the status block", detail);
    st = poll_event(ev_ok);
    snprintf(detail, sizeof detail, "wait returned 0x%08X", st);
    check(st == 0, "in range: the event is signalled", detail);

    /* Past the end: fails synchronously and completes nothing. */
    apc_runs = 0;
    read_at(h, ev_eof, APC_VA, 0x20000, 0x20000);
    snprintf(detail, sizeof detail, "returned 0x%08X", g_eax);
    check(g_eax == STATUS_EOF_VALUE,
          "past the end: NtReadFile returns STATUS_END_OF_FILE", detail);
    snprintf(detail, sizeof detail, "esp 0x%08X, expected 0x%08X",
             g_esp, STACK_VA + 4 + 32);
    check(g_esp == STACK_VA + 4 + 32,
          "past the end: esp is exactly past NtReadFile's arguments", detail);
    st = *(uint32_t *)(mem + IOSB_VA);
    info = *(uint32_t *)(mem + IOSB_VA + 4);
    snprintf(detail, sizeof detail, "block 0x%08X/0x%08X", st, info);
    check(st == STATUS_PENDING_VALUE && info == INFO_SENTINEL,
          "past the end: the status block is left as the caller set it",
          detail);
    st = poll_event(ev_eof);
    snprintf(detail, sizeof detail, "wait returned 0x%08X", st);
    check(st == STATUS_TIMEOUT_VALUE,
          "past the end: the event is not signalled", detail);
    snprintf(detail, sizeof detail, "runs %d", apc_runs);
    check(apc_runs == 0, "past the end: the APC does not run", detail);
}

int main(int argc, char **argv)
{
    char dir[MAX_PATH], file[MAX_PATH];
    FILE *f;
    int async_io = argc > 1 && strcmp(argv[1], "async") == 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (async_io)
        putenv((char *)"RECOMP_ASYNC_IO=1");

    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    /* A host directory standing in for the disc, holding one 4-byte file. */
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_read_eof");
    CreateDirectoryA(dir, NULL);
    snprintf(file, sizeof file, "%s/eof.bin", dir);
    f = fopen(file, "wb");
    if (!f) {
        printf("cannot create %s\n", file);
        return 1;
    }
    fwrite("EOF!", 1, 4, f);
    fclose(f);

    *(uint32_t *)(mem + THUNK_VA)      = 0x80000000u | 190u;  /* NtCreateFile */
    *(uint32_t *)(mem + THUNK_VA + 4)  = 0x80000000u | 219u;  /* NtReadFile */
    *(uint32_t *)(mem + THUNK_VA + 8)  = 0x80000000u | 189u;  /* NtCreateEvent */
    *(uint32_t *)(mem + THUNK_VA + 12) = 0x80000000u | 234u;  /* NtWaitForSingleObjectEx */
    xbox_kernel_set_thunk_address(THUNK_VA, SLOT_COUNT);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    check_handle("synchronous", 0x20, 0);
    check_handle("asynchronous", 0, async_io ? STATUS_PENDING_VALUE : 0);

    DeleteFileA(file);
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
