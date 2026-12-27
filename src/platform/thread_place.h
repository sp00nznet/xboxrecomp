/* The cores a RECOMP_DEBUG=thread_place spec gives a role, apart from the
 * sysfs reads and the affinity call (kernel_bridge.c thread_place), so the
 * choice can be tested on any host (tests/thread_place). */
#ifndef XBOXRECOMP_THREAD_PLACE_H
#define XBOXRECOMP_THREAD_PLACE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* What thread_place_pick found for a role. */
enum {
    THREAD_PLACE_NONE,      /* the spec doesn't name the role */
    THREAD_PLACE_SET,       /* *set holds the cores */
    THREAD_PLACE_NO_CORES,  /* no big (or little) cores on this host */
    THREAD_PLACE_NO_NTH     /* bigN past the host's big cores */
};

/* The role's entry in spec (<role>:big|bigN|little joined by '+'), and its
 * cores out of the host's big and little sets. *is_big tells which kind the
 * entry asked for.
 *
 * bigN is the n-th big core in cpu order. When the host has no n-th, the
 * role stays unplaced rather than share the last big core: the Android
 * default with the lock gives guest-main and the workers big0 and the APU
 * frame thread big1, and on a SoC with one prime core (1+3+4) a fallback
 * would pile them all onto it. Two guest-thread placements sharing one A76
 * with the APU frame thread cost the audio 22-27 underruns a run on the
 * Moto, so unplaced, where the scheduler finds it a core, is the
 * safer guess. */
static inline int thread_place_pick(const char *spec, const char *role, uintptr_t big_set,
                                    uintptr_t little_set, uintptr_t *set, int *is_big)
{
    size_t n = strlen(role);
    const char *at;
    uintptr_t from;
    int nth = -1;

    *set = 0;
    *is_big = 0;
    for (at = strstr(spec, role); at; at = strstr(at + 1, role))
        if ((at == spec || at[-1] == '+') && at[n] == ':')
            break;
    if (!at)
        return THREAD_PLACE_NONE;
    *is_big = !strncmp(at + n + 1, "big", 3);
    if (*is_big && at[n + 4] >= '0' && at[n + 4] <= '9')
        nth = atoi(at + n + 4);
    from = *is_big ? big_set : little_set;
    if (!from)
        return THREAD_PLACE_NO_CORES;
    if (nth < 0) {
        *set = from;
        return THREAD_PLACE_SET;
    }
    while (from) {
        uintptr_t one = from & (uintptr_t)(-(intptr_t)from);
        if (!nth--) {
            *set = one;
            return THREAD_PLACE_SET;
        }
        from &= ~one;
    }
    return THREAD_PLACE_NO_NTH;
}

/* Placements the host refused, tried again when the app comes back to the
 * foreground (kernel_bridge.c). Android runs an app started behind the
 * lock screen in the background cpuset (the little cores only), so a big
 * core placement made at thread start is refused, and nothing placed the
 * thread again once the app came to the front: AM's guest threads stayed
 * on the little cores for the whole session. A row is
 * a thread by its kernel id and its OS name at the refusal: a thread id
 * the kernel hands to a new thread after the old one ended has another
 * name, and is dropped, not placed. */
#define THREAD_PLACE_RETRY_MAX 64

struct thread_place_retry {
    int n;
    struct {
        long tid;
        uintptr_t set;
        char name[16];
    } row[THREAD_PLACE_RETRY_MAX];
};

/* Notes a refused placement. 0 when the table is full (the thread stays
 * unplaced, as before this table). A thread already in it gets the newer
 * set. */
static inline int thread_place_defer(struct thread_place_retry *r, long tid, uintptr_t set,
                                     const char *name)
{
    int i;

    for (i = 0; i < r->n && r->row[i].tid != tid; i++)
        ;
    if (i == r->n) {
        if (r->n == THREAD_PLACE_RETRY_MAX)
            return 0;
        r->n++;
    }
    r->row[i].tid = tid;
    r->row[i].set = set;
    strncpy(r->row[i].name, name, sizeof r->row[i].name - 1);
    r->row[i].name[sizeof r->row[i].name - 1] = 0;
    return 1;
}

/* What a retry's apply callback reports for one row. */
enum {
    THREAD_PLACE_KEEP = 0,  /* refused again: try at the next resume */
    THREAD_PLACE_DONE = 1,  /* placed */
    THREAD_PLACE_GONE = -1  /* the thread ended, or the id is another's */
};

/* Tries every row with apply(tid, set, name, user) and keeps only the ones
 * it refuses again. Returns how many it placed. */
static inline int thread_place_retry_all(struct thread_place_retry *r,
                                         int (*apply)(long tid, uintptr_t set, const char *name,
                                                      void *user),
                                         void *user)
{
    int i, kept = 0, placed = 0;

    for (i = 0; i < r->n; i++) {
        int got = apply(r->row[i].tid, r->row[i].set, r->row[i].name, user);
        if (got == THREAD_PLACE_DONE)
            placed++;
        if (got != THREAD_PLACE_KEEP)
            continue;
        if (kept != i)
            r->row[kept] = r->row[i];
        kept++;
    }
    r->n = kept;
    return placed;
}

#endif
