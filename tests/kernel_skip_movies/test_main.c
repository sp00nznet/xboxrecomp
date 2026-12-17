/*
 * RECOMP_SKIP_MOVIES: a movie file opens as "not found", everything else as
 * usual. Driven through the thunk table like tests/kernel_io_apc, against a
 * host folder standing in for the disc.
 *
 * The switch is read once, at the first open, so this sets the list form
 * (".xmv,.bik") before any open and checks:
 *   - a listed extension is not found, whatever its case
 *   - an extension the list leaves out (.sfd, in the default list) opens
 *   - a plain data file opens
 *   - a folder name with a dot does not count as the file's extension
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

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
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

/* NtOpenFile on \Device\CdRom0\<name>; returns its status. */
static uint32_t open_status(const char *name)
{
    char path[128];
    uint32_t *sp = (uint32_t *)(mem + STACK_VA);
    uint32_t args[6] = { HANDLE_VA, 0x80100000u /* GENERIC_READ|SYNCHRONIZE */,
                         OA_VA, IOSB_VA, 1 /* FILE_SHARE_READ */,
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
    sp[0] = 0xBEEF0000u;
    for (i = 0; i < 6; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA))();
    return g_eax;
}

static void make(const char *dir, const char *name)
{
    char file[MAX_PATH];
    FILE *f;
    snprintf(file, sizeof file, "%s/%s", dir, name);
    f = fopen(file, "wb");
    if (f) { fwrite("x", 1, 1, f); fclose(f); }
}

static void drop(const char *dir, const char *name)
{
    char file[MAX_PATH];
    snprintf(file, sizeof file, "%s/%s", dir, name);
    DeleteFileA(file);
}

int main(void)
{
    static const char *files[] = { "intro.xmv", "LOGO.BIK", "attract.sfd", "data.bin",
                                   "movies.xmv/menu.bin" };
    char dir[MAX_PATH], sub[MAX_PATH], detail[64];
    unsigned i;
    uint32_t st;

    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    _putenv("RECOMP_SKIP_MOVIES=.xmv,.bik");
#else
    setenv("RECOMP_SKIP_MOVIES", ".xmv,.bik", 1);
#endif

    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_skip_movies");
    CreateDirectoryA(dir, NULL);
    snprintf(sub, sizeof sub, "%s/movies.xmv", dir);
    CreateDirectoryA(sub, NULL);
    for (i = 0; i < sizeof files / sizeof files[0]; i++)
        make(dir, files[i]);

    *(uint32_t *)(mem + THUNK_VA) = 0x80000000u | 202u;  /* NtOpenFile */
    xbox_kernel_set_thunk_address(THUNK_VA, 1);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    st = open_status("intro.xmv");
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0xC0000034u, "a listed movie (.xmv) is not found", detail);
    st = open_status("LOGO.BIK");
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0xC0000034u, "the list ignores case (.BIK)", detail);
    st = open_status("attract.sfd");
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0, "an extension the list leaves out (.sfd) opens", detail);
    st = open_status("data.bin");
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0, "a data file opens", detail);
    st = open_status("movies.xmv\\menu.bin");
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0, "a dot in a folder name is not the extension", detail);

    for (i = 0; i < sizeof files / sizeof files[0]; i++)
        drop(dir, files[i]);
    RemoveDirectoryA(sub);
    RemoveDirectoryA(dir);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
