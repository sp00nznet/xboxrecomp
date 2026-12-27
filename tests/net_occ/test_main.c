/*
 * net_occ ctest: a session whose two players may draw at
 * different render scales fixes every visibility result visible on both,
 * at GET_REPORT (nv2a_report_force) and through nv2a_report_write's hook;
 * equal scales keep the GPU's answer; occ_fixed wins either way; occ_log
 * writes one line per result. The case is argv[1]; the environment is the
 * CMakeLists' per test.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "net_occ.h"
#include "nv2a_backend_common.h"

/* The runtime's guest vblank clock, which the log stamps with. */
uint64_t xbox_GuestTimeVblanks(void) { return 1234; }

static int s_fail, s_checks;
static uint32_t s_mem[64];          /* a few reports of "guest memory" */

#define CHECK(c, ...) do { s_checks++; if (!(c)) { s_fail++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A backend's result for the report at byte offset off: what the title
 * then reads as the count, with the status done. */
static uint32_t report(uint32_t off, uint32_t count)
{
    s_mem[off / 4 + 3] = 0xFFFFFFFFu;
    nv2a_report_write((uint8_t *)s_mem, off, count);
    return s_mem[off / 4 + 3] == 0 ? s_mem[off / 4 + 2] : 0xDEADu;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "plain";
    uint32_t v = 7;

    net_occ_configure();
    if (!strcmp(mode, "plain")) {
        CHECK(nv2a_report_hook == NULL && !nv2a_report_forced(&v), "no key, no session: none");
        CHECK(report(0x10, 37) == 37, "the GPU's count reaches the title");
        CHECK(net_occ_session_rule(0) == 0 && nv2a_report_hook == NULL
              && !nv2a_report_forced(&v), "equal scales keep the GPU's answer");
        CHECK(net_occ_session_rule(1) == 1 && nv2a_report_hook != NULL,
              "mixed scales: the fixed rule");
        CHECK(nv2a_report_forced(&v) && v == 0x10000u, "written at GET_REPORT: %u", v);
        CHECK(report(0x00, 0) == 0x10000u && report(0x10, 0x10000u) == 0x10000u
              && report(0x20, 37) == 0x10000u, "every result visible on any path");
    } else if (!strcmp(mode, "off")) {
        CHECK(net_occ_session_rule(1) == 0 && !nv2a_report_forced(&v) && report(0x00, 0) == 0,
              "occ_fixed=off: the GPU's answer even when the scales differ");
    } else if (!strcmp(mode, "hidden")) {
        CHECK(nv2a_report_forced(&v) && v == 0 && report(0x00, 0x10000u) == 0,
              "occ_fixed=hidden from the start");
        CHECK(net_occ_session_rule(1) == 1 && nv2a_report_forced(&v) && v == 0
              && report(0x00, 0x10000u) == 0, "a session leaves the forced rule alone");
        CHECK(net_occ_session_rule(0) == 1, "also with equal scales");
    } else if (!strcmp(mode, "log") && argc > 2) {
        char line[128];
        FILE *f;
        CHECK(!nv2a_report_forced(&v), "the log alone forces nothing");
        CHECK(report(0x10, 0x10000u) == 0x10000u && report(0x20, 0) == 0,
              "the log alone changes no result");
        f = fopen(argv[2], "r");
        CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "1234 00000010 65536 65536\n"),
              "first line: '%s'", f ? line : "(no file)");
        CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "1234 00000020 0 0\n"),
              "second line: '%s'", f ? line : "(no file)");
        if (f)
            fclose(f);
    } else {
        CHECK(0, "unknown case %s", mode);
    }
    printf("net_occ %s: %d checks, %d failed\n", mode, s_checks, s_fail);
    return s_fail != 0;
}
