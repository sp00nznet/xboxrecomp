/*
 * file_watch.c - see file_watch.h.
 */
#include "file_watch.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

/* Files past this are not hashed: a delta is well under a MiB. */
#define HASH_MAX (4ll << 20)

/* The sub-second part of path's write time where the host keeps one: a
 * save and a hand edit inside one second, of the same size, still differ.
 * mingw's stat has whole seconds only; the FILETIME has 100 ns ticks. */
static long long stat_nsec(const char *path, const struct stat *st)
{
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA a;
    (void)st;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a))
        return 0;
    return (long long)((((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32
                         | a.ftLastWriteTime.dwLowDateTime) % 10000000ull) * 100ull);
#elif defined(__APPLE__)
    (void)path;
    return (long long)st->st_mtimespec.tv_nsec;
#elif defined(__linux__) || defined(__unix__)
    (void)path;
    return (long long)st->st_mtim.tv_nsec;
#else
    (void)path, (void)st;
    return 0;
#endif
}

/* FNV-1a 32 of the file's bytes; 0 when it cannot be read. */
static unsigned long file_hash(const char *path)
{
    unsigned char buf[4096];
    unsigned long h = 0x811C9DC5ul;
    size_t n, i;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        for (i = 0; i < n; i++)
            h = ((h ^ buf[i]) * 0x01000193ul) & 0xFFFFFFFFul;
    fclose(f);
    return h;
}

int file_stamp_read(const char *path, struct file_stamp *st)
{
    struct stat s;
    memset(st, 0, sizeof *st);
    if (!path || !*path || stat(path, &s))
        return 0;
    st->exists = 1;
    st->mtime = (long long)s.st_mtime;
    st->nsec = stat_nsec(path, &s);
    st->size = (long long)s.st_size;
    /* Whole seconds only (a FAT drive, a host with no sub-second time, a
     * write that landed on .000): two saves of one size inside a second
     * would look the same, so the bytes decide. */
    if (!st->nsec && st->size <= HASH_MAX)
        st->hash = file_hash(path);
    return 1;
}

int file_stamp_eq(const struct file_stamp *a, const struct file_stamp *b)
{
    if (a->exists != b->exists)
        return 0;
    if (!a->exists)
        return 1;
    return a->mtime == b->mtime && a->nsec == b->nsec && a->size == b->size
           && a->hash == b->hash;
}

void file_watch_init(struct file_watch *w, const char *path)
{
    memset(w, 0, sizeof *w);
    snprintf(w->path, sizeof w->path, "%s", path ? path : "");
    file_stamp_read(w->path, &w->seen);
}

int file_watch_poll(struct file_watch *w)
{
    struct file_stamp now;
    file_stamp_read(w->path, &now);
    if (file_stamp_eq(&now, &w->seen)) {
        /* Back to what was reported (a write undone, a touch that lost the
         * race): nothing to report. */
        w->pending = 0;
        return 0;
    }
    if (w->pending && file_stamp_eq(&now, &w->cand)) {
        w->seen = now;
        w->pending = 0;
        return 1;
    }
    /* A new stamp, or one still moving: wait one more poll. */
    w->cand = now;
    w->pending = 1;
    return 0;
}
