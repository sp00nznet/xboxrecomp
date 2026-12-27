/*
 * file_read_filter.c - callbacks over the bytes of chosen files' reads
 * (file_read_filter.h).
 */
#include "file_read_filter.h"

#include <stdio.h>
#include <string.h>

static struct {
    char suffix[128];
    size_t len;
    xbox_file_read_fn fn;
    void *user;
} s_filter[XBOX_FILE_READ_FILTER_MAX];
static unsigned s_nfilter;

/* The open handles that have filters. Any guest thread opens, reads and
 * closes, so the table is behind a spin lock held for a short scan. */
static struct {
    const void *h;
    unsigned mask;
} s_open[XBOX_FILE_READ_FILTER_HANDLES];
static volatile int s_lock;

static void lock(void)
{
    while (__atomic_exchange_n(&s_lock, 1, __ATOMIC_ACQUIRE))
        ;
}

static void unlock(void)
{
    __atomic_store_n(&s_lock, 0, __ATOMIC_RELEASE);
}

int xbox_file_read_filter_add(const char *suffix, xbox_file_read_fn fn, void *user)
{
    size_t n;
    if (!suffix || !fn || s_nfilter >= XBOX_FILE_READ_FILTER_MAX)
        return 0;
    n = strlen(suffix);
    if (!n || n >= sizeof s_filter[0].suffix)
        return 0;
    memcpy(s_filter[s_nfilter].suffix, suffix, n + 1);
    s_filter[s_nfilter].len = n;
    s_filter[s_nfilter].fn = fn;
    s_filter[s_nfilter].user = user;
    __atomic_store_n(&s_nfilter, s_nfilter + 1, __ATOMIC_RELEASE);
    return 1;
}

void xbox_file_read_filter_remove(xbox_file_read_fn fn, void *user)
{
    unsigned i, j;
    for (i = 0; i < s_nfilter; i++) {
        if (s_filter[i].fn != fn || s_filter[i].user != user)
            continue;
        for (j = i + 1; j < s_nfilter; j++)
            s_filter[j - 1] = s_filter[j];
        __atomic_store_n(&s_nfilter, s_nfilter - 1, __ATOMIC_RELEASE);
        lock();
        memset(s_open, 0, sizeof s_open);
        unlock();
        return;
    }
}

unsigned xbox_file_read_filter_count(void)
{
    return __atomic_load_n(&s_nfilter, __ATOMIC_ACQUIRE);
}

static int fold(int c)
{
    if (c == '/')
        return '\\';
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 'a';
    return c;
}

unsigned xbox_file_read_filter_match(const char *name)
{
    unsigned i, mask = 0, n = xbox_file_read_filter_count();
    size_t len, k;
    if (!name)
        return 0;
    len = strlen(name);
    for (i = 0; i < n; i++) {
        const char *s = s_filter[i].suffix;
        size_t sl = s_filter[i].len;
        if (sl > len)
            continue;
        for (k = 0; k < sl; k++)
            if (fold((unsigned char)name[len - sl + k]) != fold((unsigned char)s[k]))
                break;
        if (k == sl)
            mask |= 1u << i;
    }
    return mask;
}

void xbox_file_read_filter_opened(const void *h, unsigned mask)
{
    unsigned i, free_at = XBOX_FILE_READ_FILTER_HANDLES;
    if (!h)
        return;
    lock();
    for (i = 0; i < XBOX_FILE_READ_FILTER_HANDLES; i++) {
        if (s_open[i].h == h) {
            s_open[i].mask = mask;
            if (!mask)
                s_open[i].h = NULL;
            unlock();
            return;
        }
        if (!s_open[i].h && free_at == XBOX_FILE_READ_FILTER_HANDLES)
            free_at = i;
    }
    if (mask && free_at < XBOX_FILE_READ_FILTER_HANDLES) {
        s_open[free_at].h = h;
        s_open[free_at].mask = mask;
        unlock();
        return;
    }
    unlock();
    if (mask)
        fprintf(stderr, "[FILE] read filters: %u handles open already; this one is not"
                " filtered\n", XBOX_FILE_READ_FILTER_HANDLES);
}

void xbox_file_read_filter_closed(const void *h)
{
    xbox_file_read_filter_opened(h, 0);
}

unsigned xbox_file_read_filter_of(const void *h)
{
    unsigned i, mask = 0;
    if (!h)
        return 0;
    lock();
    for (i = 0; i < XBOX_FILE_READ_FILTER_HANDLES; i++)
        if (s_open[i].h == h) {
            mask = s_open[i].mask;
            break;
        }
    unlock();
    return mask;
}

void xbox_file_read_filter_run(unsigned mask, uint64_t off, uint8_t *buf, uint32_t len)
{
    unsigned i, n = xbox_file_read_filter_count();
    if (!buf || !len)
        return;
    for (i = 0; i < n; i++)
        if (mask & (1u << i))
            s_filter[i].fn(off, buf, len, s_filter[i].user);
}
