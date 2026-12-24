/* An on/off RECOMP_* switch: unset, empty and 0 are off, the rest is on. */
#if !defined(_WIN32)
#define _GNU_SOURCE     /* setenv, unsetenv */
#endif
#include "platform/env_switch.h"
#include <stdio.h>

#define NAME "RECOMP_TEST_SWITCH"

static void set(const char *v)
{
#if defined(_WIN32)
    _putenv_s(NAME, v ? v : "");    /* empty removes it: the same as unset */
#else
    if (v)
        setenv(NAME, v, 1);
    else
        unsetenv(NAME);
#endif
}

int main(void)
{
    static const struct { const char *value; int on; } row[] = {
        { NULL, 0 }, { "", 0 }, { "0", 0 },
        { "0 ", 0 },                /* cmd: set RECOMP_X=0 && game.exe */
        { "1", 1 }, { "yes", 1 }, { "all", 1 },
    };
    size_t i;
    int failures = 0;

    for (i = 0; i < sizeof row / sizeof row[0]; i++) {
        set(row[i].value);
        if (xbox_EnvOn(NAME) != row[i].on) {
            printf("FAIL: \"%s\" should be %s\n",
                   row[i].value ? row[i].value : "(unset)", row[i].on ? "on" : "off");
            failures++;
        }
    }
    printf("env_switch: %d failure(s)\n", failures);
    return failures != 0;
}
