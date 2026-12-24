/*
 * The kernel layer starts without a title's import table, and does not report
 * imports as missing when the title has none that are.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern ptrdiff_t g_xbox_mem_offset;
guest_fn recomp_lookup(uint32_t va);
guest_fn recomp_lookup(uint32_t va) { (void)va; return NULL; }
guest_fn recomp_lookup_manual(uint32_t va);
guest_fn recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

enum { THUNKS = 0x10000 };

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    failures += !ok;
}

int main(void)
{
    static const uint32_t imports[] = { 187 /* NtClose */, 156 /* KeTickCount */ };
    uint32_t base = 1, count = 1, i;
    char line[512];
    int complaints = 0, lines = 0;
    uint8_t *memory;
    FILE *log;

    /* No XBE is loaded: there is no guest memory to read a table from. */
    xbox_kernel_get_thunk_address(&base, &count);
    check(base == 0 && count == 0, "no import table before a title is loaded");
    xbox_kernel_bridge_init();

    memory = VirtualAlloc(NULL, 32 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory)
        return 2;
    g_xbox_mem_offset = (ptrdiff_t)memory;
    for (i = 0; i < 2; i++)
        ((uint32_t *)(memory + THUNKS))[i] = 0x80000000u | imports[i];
    xbox_kernel_set_thunk_address(THUNKS, 2);

    xbox_kernel_init();
    xbox_kernel_bridge_init();
    check(recomp_lookup_kernel(*(uint32_t *)(memory + THUNKS)) != NULL,
          "a function import reaches the dispatcher");
    xbox_kernel_shutdown();

    log = fopen("xbox_kernel.log", "r");
    while (log && fgets(line, sizeof(line), log)) {
        lines++;
        if (strstr(line, "nresolved")) {
            if (!complaints++)
                printf("  %s", line);
        }
    }
    if (log)
        fclose(log);
    check(lines > 0 && complaints == 0, "the log names no import as unresolved");
    return failures ? 1 : 0;
}
