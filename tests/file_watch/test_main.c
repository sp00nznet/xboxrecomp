/*
 * file_watch (src/enhance/file_watch.c): the stamp and the debounce.
 * Sizes differ between the writes, so the test does not depend on the
 * host's mtime resolution; the last case pins the mtime to a whole second
 * so the stamp falls back on the bytes' hash.
 */
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <utime.h>

#include "file_watch.h"

static int s_fail;
#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            s_fail = 1;                                                          \
        }                                                                        \
    } while (0)

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fputs(text, f);
    fclose(f);
}

int main(void)
{
    const char *p = "file_watch_test.toml";
    struct file_watch w;
    struct file_stamp a, b;

    remove(p);
    /* A missing file: a stamp that says so, and equal to another missing. */
    CHECK(!file_stamp_read(p, &a));
    CHECK(!a.exists);
    CHECK(!file_stamp_read(NULL, &b));
    CHECK(file_stamp_eq(&a, &b));

    /* Watching a missing file: nothing until it appears and holds. */
    file_watch_init(&w, p);
    CHECK(!file_watch_poll(&w));
    put(p, "a = 1\n");
    CHECK(!file_watch_poll(&w));    /* first sight of the new stamp */
    CHECK(file_watch_poll(&w));     /* held over a poll: reported */
    CHECK(!file_watch_poll(&w));    /* once */
    CHECK(file_stamp_read(p, &a) && a.size == 6);

    /* A file already there at init is the baseline, not a change. */
    file_watch_init(&w, p);
    CHECK(!file_watch_poll(&w));
    CHECK(!file_watch_poll(&w));

    /* A write still moving (another size each poll) waits. */
    put(p, "a = 12\n");
    CHECK(!file_watch_poll(&w));
    put(p, "a = 123\n");
    CHECK(!file_watch_poll(&w));    /* moved again: a new candidate */
    CHECK(file_watch_poll(&w));     /* held */
    CHECK(w.seen.size == 8);

    /* Written and put back before the second poll: nothing to read. */
    put(p, "a = 1234\n");
    CHECK(!file_watch_poll(&w));
    put(p, "a = 123\n");
    file_stamp_read(p, &a);
    w.seen = a;                     /* the same stamp as reported (mtime moved) */
    CHECK(!file_watch_poll(&w));
    CHECK(!w.pending);

    /* A delete is a change too. */
    remove(p);
    CHECK(!file_watch_poll(&w));
    CHECK(file_watch_poll(&w));
    CHECK(!w.seen.exists);

    /* Whole-second times (utime sets no sub-second part): two writes of
     * one size inside one second differ by their bytes. */
    {
        struct utimbuf t = { 1700000000, 1700000000 };
        put(p, "a = 1\n");
        CHECK(utime(p, &t) == 0);
        file_stamp_read(p, &a);
        put(p, "a = 2\n");
        CHECK(utime(p, &t) == 0);
        file_stamp_read(p, &b);
        CHECK(a.nsec == 0 && b.nsec == 0 && a.size == b.size && a.mtime == b.mtime);
        CHECK(a.hash && b.hash && a.hash != b.hash);
        CHECK(!file_stamp_eq(&a, &b));
        file_watch_init(&w, p);
        put(p, "a = 3\n");
        CHECK(utime(p, &t) == 0);
        CHECK(!file_watch_poll(&w));
        CHECK(file_watch_poll(&w));
        remove(p);
    }

    if (s_fail)
        return 1;
    printf("file_watch: ok\n");
    return 0;
}
