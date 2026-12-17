/*
 * A read-only open shares everything on the host: a title may reopen a file
 * it is still reading with no sharing at all, which the console allows and
 * Windows refuses (STATUS_SHARING_VIOLATION) unless the runtime widens the
 * reader's share mode. Driven through the thunk table like
 * tests/kernel_skip_movies, against a host folder standing in for the disc.
 *
 * Windows is where share modes are checked. The POSIX shims check none, so
 * there the opens succeed either way and the test only proves nothing broke.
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

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static uint8_t *mem;
static int failures;

static void check(int ok, const char *what, uint32_t st)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok) printf(" -- status 0x%08X", st);
    putchar('\n');
    if (!ok) failures++;
}

enum {
    THUNK_VA = 0x10000,   /* NtOpenFile */
    STACK_VA = 0x20000,
    NAME_VA  = 0x30000,
    ANSI_VA  = 0x30100,
    OA_VA    = 0x30200,
    IOSB_VA  = 0x30300,
    HANDLE_VA = 0x30400,
};

/* NtOpenFile(GENERIC_READ) on \Device\CdRom0\<name> with the given share
 * access; returns its status and, on success, the handle. */
static uint32_t open_read(const char *name, uint32_t share, HANDLE *out)
{
    char path[128];
    uint32_t *sp = (uint32_t *)(mem + STACK_VA);
    uint32_t args[6] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, share,
                         0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */ };
    int i;

    snprintf(path, sizeof path, "\\Device\\CdRom0\\%s", name);
    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    *(uint32_t *)(mem + ANSI_VA + 4) = NAME_VA;
    *(uint32_t *)(mem + OA_VA)     = 0;
    *(uint32_t *)(mem + OA_VA + 4) = ANSI_VA;
    *(uint32_t *)(mem + OA_VA + 8) = 0x40;      /* OBJ_CASE_INSENSITIVE */
    *(uint32_t *)(mem + HANDLE_VA) = 0;
    sp[0] = 0xBEEF0000u;
    for (i = 0; i < 6; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA))();
    *out = (HANDLE)(uintptr_t)*(uint32_t *)(mem + HANDLE_VA);
    return g_eax;
}

int main(void)
{
    char dir[MAX_PATH], file[MAX_PATH + 16];
    HANDLE first = NULL, second = NULL;
    uint32_t st;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_read_share");
    CreateDirectoryA(dir, NULL);
    snprintf(file, sizeof file, "%s/data.bin", dir);
    f = fopen(file, "wb");
    if (f) { fwrite("x", 1, 1, f); fclose(f); }

    *(uint32_t *)(mem + THUNK_VA) = 0x80000000u | 202u;  /* NtOpenFile */
    xbox_kernel_set_thunk_address(THUNK_VA, 1);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    st = open_read("data.bin", 1 /* FILE_SHARE_READ */, &first);
    check(st == 0, "first reader opens (share read)", st);
    st = open_read("data.bin", 0 /* no sharing */, &second);
    check(st == 0, "second reader opens with no sharing while it is open", st);

    if (second) xbox_NtClose(second);
    if (first) xbox_NtClose(first);
    DeleteFileA(file);
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
