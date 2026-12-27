/*
 * recomp_relaunch ctest: the first image sets XBR_GONE, opens a
 * descriptor, writes its number into XBR_FD, and relaunches itself with
 * XBR_STAGE=2 and XBR_GONE unset. The second checks its arguments, the
 * environment, that the descriptor did not survive the exec, and that the
 * caller's shutdown (before) ran once, after the env was applied: it
 * leaves XBR_BEFORE=<XBR_STAGE as it saw it> for the second image.
 */
#include "recomp_relaunch.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;

static void before(void)
{
    const char *st = getenv("XBR_STAGE");
    setenv("XBR_BEFORE", st ? st : "unset", 1);
}

#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main(int argc, char **argv)
{
    const char *stage = getenv("XBR_STAGE");
    if (!stage) {
        static const char *const env[] = { "XBR_STAGE=2", "XBR_GONE", NULL };
        char why[256], fdtxt[16];
        int fd = open("/dev/null", O_RDONLY);
        CHECK(fd > 2);
        snprintf(fdtxt, sizeof fdtxt, "%d", fd);
        setenv("XBR_FD", fdtxt, 1);
        setenv("XBR_GONE", "1", 1);
        recomp_relaunch(env, before, why, sizeof why);
        fprintf(stderr, "FAIL relaunch returned: %s\n", why);
        return 1;
    }
    CHECK(!strcmp(stage, "2"));
    CHECK(getenv("XBR_GONE") == NULL);
    CHECK(getenv("XBR_BEFORE") && !strcmp(getenv("XBR_BEFORE"), "2"));
    CHECK(argc == 3);
    CHECK(argc == 3 && !strcmp(argv[1], "first") && !strcmp(argv[2], "two words"));
    {
        const char *fdtxt = getenv("XBR_FD");
        CHECK(fdtxt != NULL);
        if (fdtxt)
            CHECK(fcntl(atoi(fdtxt), F_GETFD) == -1);   /* closed on exec */
    }
    printf("recomp_relaunch: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
