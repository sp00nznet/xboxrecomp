/* CreateFileMapping / MapViewOfFileEx on the Mach memory-entry path.
 *
 * iOS refuses shm_open in the app sandbox, so win32_compat backs file mappings
 * with mach_make_memory_entry_64 there. The Xbox memory model depends on every
 * view of one mapping sharing pages (28 RAM mirrors, the tiled aperture), and
 * on a fixed-address view refusing an occupied range rather than replacing it.
 * w32_filemap_force_mach(1) selects the same path on macOS. */
#include "win32_compat.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) failures++;
}

int main(void)
{
    const SIZE_T size = 4u * 1024u * 1024u;
    const SIZE_T page = (SIZE_T)sysconf(_SC_PAGESIZE);

    HANDLE stock = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
    check(stock && !w32_filemap_is_mach(stock), "stock macOS mapping stays on shm_open");
    if (stock) CloseHandle(stock);

    w32_filemap_force_mach(1);
    HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
    check(m && w32_filemap_is_mach(m), "forced mapping is a Mach memory entry");
    if (!m) return 1;

    volatile uint32_t *a = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, size);
    volatile uint32_t *b = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, size);
    check(a && b && a != b, "two views at OS-chosen addresses");
    if (!a || !b) return 1;
    a[0x1234] = 0xA11A5EEDu;
    check(b[0x1234] == 0xA11A5EEDu, "write through view 1 shows through view 2");
    b[0x4321] = 0x0B0B0B0Bu;
    check(a[0x4321] == 0x0B0B0B0Bu, "write through view 2 shows through view 1");

    /* Offset views: the contiguous window and mirrors map at page offsets. */
    DWORD off = (DWORD)(4 * page);
    volatile uint32_t *c = MapViewOfFileEx(m, FILE_MAP_ALL_ACCESS, 0, off, size - off, NULL);
    a[off / 4 + 7] = 0xC0FFEE00u;
    check(c && c[7] == 0xC0FFEE00u, "view at a page offset aliases the same pages");

    /* Fixed base inside a range we hold: carve, map, then refuse a second claim. */
    uint8_t *win = VirtualAlloc(NULL, 2 * size, MEM_RESERVE, PAGE_NOACCESS);
    check(win != NULL, "reserve a window");
    VirtualFree(win, 0, MEM_RELEASE);
    volatile uint32_t *f = MapViewOfFileEx(m, FILE_MAP_ALL_ACCESS, 0, 0, size, win);
    check(f == (volatile uint32_t *)win, "fixed-base view lands at the requested address");
    check(f && f[0x1234] == 0xA11A5EEDu, "fixed-base view aliases RAM");
    SetLastError(0);
    void *again = MapViewOfFileEx(m, FILE_MAP_ALL_ACCESS, 0, 0, size, win);
    check(again == NULL && GetLastError() == ERROR_INVALID_ADDRESS,
          "fixed-base view over an occupied range is refused, not replaced");
    check(f && f[0x1234] == 0xA11A5EEDu, "the occupied view is intact after the refusal");

    volatile uint32_t *ro = MapViewOfFile(m, FILE_MAP_READ, 0, 0, size);
    check(ro && ro[0x4321] == 0x0B0B0B0Bu, "read-only view sees the data");

    /* Win32 keeps a section alive while views exist; the vm_map references do too. */
    CloseHandle(m);
    a[0x10] = 0x5A5A5A5Au;
    check(b[0x10] == 0x5A5A5A5Au, "views still alias after CloseHandle");
    check(UnmapViewOfFile((LPCVOID)a), "UnmapViewOfFile");
    check(UnmapViewOfFile((LPCVOID)b) && UnmapViewOfFile((LPCVOID)c) &&
          UnmapViewOfFile((LPCVOID)f) && UnmapViewOfFile((LPCVOID)ro), "unmap the rest");

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
