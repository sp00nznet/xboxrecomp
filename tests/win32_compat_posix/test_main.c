/*
 * Fixed-address mappings in the POSIX Win32 shim.
 *
 * Win32 refuses a VirtualAlloc or MapViewOfFileEx at an address that is
 * already in use. mmap(MAP_FIXED) does the opposite: it unmaps whatever is
 * there and succeeds. Linux has MAP_FIXED_NOREPLACE for this; Darwin has
 * nothing, so the shim claims the range with mach_vm_map(VM_FLAGS_FIXED) and
 * only then maps over its own placeholder. These checks pin both halves:
 *
 *   1. refusal      a fixed request over a live mapping fails, and the bytes
 *                   that were there survive it
 *   2. aliasing     two views of one CreateFileMapping are the same memory,
 *                   which is what the 28 RAM mirror views are built on
 *   3. no residue   a fixed view that fails after the range was claimed gives
 *                   the range back, so the same address can be mapped again
 *   4. release      UnmapViewOfFile and VirtualFree(MEM_RELEASE) free the
 *                   address for reuse
 *   7. over         (Linux, Android) w32_map_view_over and w32_alloc_over map
 *                   inside a reservation the caller holds, in one MAP_FIXED
 *                   step: views alias, freeing one frees only it, and bad
 *                   arguments are refused before any mmap
 *
 * The addresses come from the OS: map anonymously, note where it landed,
 * unmap. Nothing here assumes a fixed host layout.
 */
#include "win32_compat.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* An address range nothing currently occupies. */
static void *free_range(size_t len)
{
    void *p = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    munmap(p, len);
    return p;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    const size_t len = 4 * (size_t)sysconf(_SC_PAGESIZE);

    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                    0, (DWORD)len, NULL);
    check(map != NULL, "CreateFileMapping returns a mapping");
    if (!map) return 1;

    /* 1. Refusal. A live anonymous mapping stands in for whatever else the
     *    process might have at the address a guest asks for. */
    unsigned char *live = mmap(NULL, len, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (live == MAP_FAILED) { perror("mmap"); return 1; }
    memset(live, 0xC3, len);

    void *v = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 0, len, live);
    check(v == NULL, "MapViewOfFileEx over a live mapping fails");
    check(live[0] == 0xC3 && live[len - 1] == 0xC3,
          "...and the live mapping keeps its contents");

    void *a = VirtualAlloc(live, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(a == NULL, "VirtualAlloc over a live mapping fails");
    check(live[0] == 0xC3 && live[len - 1] == 0xC3,
          "...and the live mapping keeps its contents");
    munmap(live, len);

    /* 2. Aliasing: a fixed view and a floating view of the same mapping. */
    unsigned char *at = free_range(len);
    unsigned char *v1 = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 0, len, at);
    unsigned char *v2 = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, len);
    check(at && v1 == at, "MapViewOfFileEx maps at a free address");
    check(v2 != NULL, "MapViewOfFile maps a second view");
    if (v1 == at && v2) {
        v1[0x10] = 0x5A;
        v2[len - 1] = 0xA5;
        check(v2[0x10] == 0x5A && v1[len - 1] == 0xA5,
              "the two views alias the same memory");
    }

    /* 4. Release. Done before 3 so 3 starts from a known free address. */
    check(v1 && UnmapViewOfFile(v1), "UnmapViewOfFile releases the fixed view");
    unsigned char *again = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 0, len, at);
    check(again == at, "the address can be mapped again after UnmapViewOfFile");
    if (again) UnmapViewOfFile(again);
    if (v2) UnmapViewOfFile(v2);

    /* 3. No residue. An offset that is not page aligned makes the mmap itself
     *    fail, after the range has been checked and, on Darwin, claimed. */
    void *bad = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 1, len / 2, at);
    check(bad == NULL, "MapViewOfFileEx with an unaligned offset fails");
    unsigned char *after = MapViewOfFileEx(map, FILE_MAP_ALL_ACCESS, 0, 0, len, at);
    check(after == at, "...and leaves the address free for the next view");
    if (after) UnmapViewOfFile(after);

    a = VirtualAlloc(at, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(a == at, "VirtualAlloc maps at a free address");
    check(a && VirtualFree(a, 0, MEM_RELEASE), "VirtualFree(MEM_RELEASE) releases it");
    a = VirtualAlloc(at, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(a == at, "the address can be allocated again after VirtualFree");
    if (a) VirtualFree(a, 0, MEM_RELEASE);

#if !defined(__APPLE__)
    /* 7. Over a reservation, as the memory layout maps its windows inside the
     *    4 GB span it holds. The first view sits at the reservation's start,
     *    as guest RAM does at the span's base: unmapping it must free that
     *    view alone, not the whole reservation registered at the same
     *    address. */
    {
        const size_t res_len = 4 * len;
        unsigned char *res = VirtualAlloc(NULL, res_len, MEM_RESERVE, PAGE_NOACCESS);
        check(res != NULL, "over: VirtualAlloc reserves a range");
        if (res) {
            unsigned char *o1 = w32_map_view_over(map, len, res);
            unsigned char *o2 = w32_map_view_over(map, len, res + len);
            unsigned char *z  = w32_alloc_over(res + 2 * len, len, PAGE_READWRITE);
            check(o1 == res && o2 == res + len,
                  "over: two views map at their addresses in the reservation");
            if (o1 == res && o2 == res + len) {
                o1[0x20] = 0x3C;
                o2[len - 2] = 0xC3;
                check(o2[0x20] == 0x3C && o1[len - 2] == 0xC3,
                      "over: the two views alias the same memory");
            }
            check(z == res + 2 * len && z[0] == 0 && z[len - 1] == 0,
                  "over: w32_alloc_over maps zeroed memory at its address");
            if (z == res + 2 * len) {
                z[1] = 0x11;
                check(z[1] == 0x11, "over: ...and it is writable");
            }

            /* 3 (review): refused before any mmap, the reservation intact. */
            SetLastError(0);
            void *big = w32_map_view_over(map, len + (size_t)sysconf(_SC_PAGESIZE),
                                          res + 3 * len);
            check(big == NULL && GetLastError() == ERROR_INVALID_PARAMETER,
                  "over: a view longer than the mapping is refused");
            SetLastError(0);
            void *nul = w32_alloc_over(NULL, len, PAGE_READWRITE);
            check(nul == NULL && GetLastError() == ERROR_INVALID_PARAMETER,
                  "over: w32_alloc_over at NULL is refused");

            check(o1 == res && UnmapViewOfFile(o1),
                  "over: UnmapViewOfFile frees the view at the start");
            check(o2 == res + len && o2[0x20] == 0x3C,
                  "over: ...and the next view in the reservation survives");
            check(o2 == res + len && UnmapViewOfFile(o2),
                  "over: UnmapViewOfFile frees a view inside it");
            check(z == res + 2 * len && VirtualFree(z, 0, MEM_RELEASE),
                  "over: VirtualFree(MEM_RELEASE) frees the allocation");
            /* What is left of the reservation goes with an explicit size,
             * as the layout releases its span. */
            check(VirtualFree(res, res_len, MEM_RELEASE),
                  "over: VirtualFree releases the reservation");
            void *back = VirtualAlloc(res, res_len, MEM_RESERVE | MEM_COMMIT,
                                      PAGE_READWRITE);
            check(back == res, "over: ...and the whole range is free again");
            if (back) VirtualFree(back, 0, MEM_RELEASE);
        }
    }
#endif

    /* 5. The backing's name, for the layout's log line. */
    {
        const char *b = w32_filemap_backing(map);
#if defined(__APPLE__)
        check(!strcmp(b, "shm_open") || !strcmp(b, "Mach memory entry"),
              "the mapping names its backing (shm_open or Mach)");
#else
        check(!strcmp(b, "memfd") || !strcmp(b, "ASharedMemory"),
              "the mapping names its backing (memfd or ASharedMemory)");
#endif
        check(!strcmp(w32_filemap_backing(NULL), "none"), "no mapping names none");
    }
    CloseHandle(map);

#if defined(__ANDROID__)
    /* 6. Android: ASharedMemory forced, as when memfd_create is refused. Two
     *    views still alias, and a fixed view still refuses a live range. */
    {
        w32_filemap_force_ashmem(1);
        HANDLE am = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                       0, (DWORD)len, NULL);
        w32_filemap_force_ashmem(0);
        check(am != NULL, "ashmem: CreateFileMapping returns a mapping");
        check(am && !strcmp(w32_filemap_backing(am), "ASharedMemory"),
              "ashmem: the mapping is ASharedMemory");
        unsigned char *f = free_range(len);
        unsigned char *w1 = am ? MapViewOfFileEx(am, FILE_MAP_ALL_ACCESS, 0, 0, len, f) : NULL;
        unsigned char *w2 = am ? MapViewOfFile(am, FILE_MAP_ALL_ACCESS, 0, 0, len) : NULL;
        check(w1 == f && w2, "ashmem: a fixed and a floating view map");
        if (w1 == f && w2) {
            w1[7] = 0x77;
            check(w2[7] == 0x77, "ashmem: the two views alias the same memory");
            void *over = MapViewOfFileEx(am, FILE_MAP_ALL_ACCESS, 0, 0, len, w2);
            check(over == NULL, "ashmem: a view over a live view fails");
        }
        if (w1) UnmapViewOfFile(w1);
        if (w2) UnmapViewOfFile(w2);
        if (am) CloseHandle(am);
    }
#endif

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
