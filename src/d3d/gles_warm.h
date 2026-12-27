/**
 * gles_warm.h - the GLES backend's shader warm-up (gles-warmup design):
 * programs made on a compile thread before the draw path asks for them,
 * and the per-game list of what to make.
 *
 * On the Mali phone a first-time program costs its flip 75-194 ms
 * (compile and link), and a cold stage entry 2.1 s. The program-binary
 * cache (RECOMP_GLES_CACHE) is keyed by the shader texts, which change
 * with render.scale and render.snap_2d, so it helps only a later launch at
 * the same settings. This part has no GL in it, so it is tested on every
 * host (tests/gles_warm):
 *
 * - The queue. The backend submits a program as its two texts; one worker
 *   thread, with a context in the backend's share group, makes each in
 *   order through the backend's build callback. The draw path asks for a
 *   program by the same two texts (gles_warm_take): one made is handed over
 *   (with the fence its link was flushed behind), one being made is waited
 *   for, one still queued is taken out of the queue and left to the caller,
 *   which makes it as it would have without the worker. So the draw path
 *   never draws with anything else and never skips a draw for it; at worst
 *   it waits less than it would have compiled.
 * - The texts the worker compiled or loaded: the backend defers its own
 *   compile of such a text (it links only when no program comes from here),
 *   as it does for a text its cache has marked.
 * - The warm list: one line per program the game linked, written as the
 *   backend's own identity strings (settings-independent: the vertex
 *   program's microcode and the combiner key without the render.scale,
 *   hor+ and snap bits, gles-warmup D3). The backend turns each line into
 *   texts at the settings in force and submits them, at the first flip and
 *   again when the settings change. This part keeps the file: it reads it,
 *   drops what it cannot read, and appends new lines.
 *
 * One backend, one worker: every function here is called from the
 * backend's thread (the NV2A ack thread) except the callbacks, which run on
 * the worker.
 */
#ifndef GLES_WARM_H
#define GLES_WARM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the worker calls. bind and unbind make the shared context current
 * on the worker and release it (bind 0: no context, the worker stops and
 * every later take answers NONE). build makes the program from the two
 * texts: its name (0 on failure) and a fence the caller waits on before
 * the first use, in *fence; *from_cache 1 when it came from the binary
 * cache. */
struct gles_warm_ops {
    int      (*bind)(void *ctx);
    void     (*unbind)(void *ctx);
    unsigned (*build)(void *ctx, const char *vs, const char *fs, void **fence,
                      int *from_cache);
    void     *ctx;
};

/* Starts the worker. 0 when it cannot (no thread); a second start without
 * a stop returns 1 and changes nothing. */
int  gles_warm_start(const struct gles_warm_ops *ops);
/* Drops the queue, waits for the program being made, stops the worker and
 * forgets every job and text (after a context loss they name nothing).
 * Safe when not started. */
void gles_warm_stop(void);
int  gles_warm_running(void);
/* While paused the worker starts no new program (the app is suspended:
 * no GL work, gles-backend D10). Pausing waits until the program being
 * made is done, at most GLES_WARM_WAIT_MS (5 s): 0 when that ran out (the
 * worker is stuck: no more waits or jobs, the backend treats its context as
 * stuck), else 1. */
int  gles_warm_pause(int on);
/* The fence of the program the worker made last, while it is still the
 * worker's (made and not handed over), else NULL: waiting on it covers all
 * the worker's GL work so far, which its context runs in order. */
void *gles_warm_last_fence(void);

/* Forgets every job, for a settings change: the old texts' programs made
 * and never handed over go to free_prog (with their fences), the queued
 * ones are dropped, and the table is empty for the new list. A program
 * being made is waited for first, at most GLES_WARM_WAIT_MS: 0 when that
 * ran out (the worker is stuck, nothing is dropped), else 1. */
int  gles_warm_drop(void (*free_prog)(void *arg, unsigned prog, void *fence), void *arg);
/* Queues the program of these two texts (copied). 1 when queued, 0 when it
 * is already known (queued, made or handed over), the worker is not
 * running, or the table is full. */
int  gles_warm_submit(const char *vs, const char *fs);

enum {
    GLES_WARM_NONE = 0,   /* not here: the caller makes it */
    GLES_WARM_READY = 1,  /* *prog and *fence are the caller's from now */
    GLES_WARM_STUCK = 2   /* as NONE, and the worker's build did not end in
                           * GLES_WARM_WAIT_MS: no more waits or jobs; the
                           * backend treats its context as stuck */
};
/* The draw path's question, for the two texts of the program it needs. A
 * program being made is waited for, at most GLES_WARM_WAIT_MS (*wait_ms says
 * how long; past it GLES_WARM_STUCK); a queued one
 * is taken out of the queue and NONE returned, as is a failed one (the
 * caller then fails it the way it always has, with its own log). A program
 * is handed over once. */
int  gles_warm_take(const char *vs, const char *fs, unsigned *prog, void **fence,
                    double *wait_ms);
/* 1 when the worker compiled this text or loaded a program made from it,
 * on this driver, in this context's lifetime. */
int  gles_warm_text_ok(const char *src);

struct gles_warm_stats {
    unsigned submitted;   /* programs queued */
    unsigned built;       /* made by the worker (compiled and linked) */
    unsigned cached;      /* made by the worker from the binary cache */
    unsigned failed;      /* the worker's build returned 0 */
    unsigned taken;       /* handed to the draw path */
    unsigned waited;      /* of those, waited for while being made */
    unsigned claimed;     /* asked for while still queued: the caller made it */
    unsigned pending;     /* queued now */
    double   wait_ms;     /* the draw path's waits, in all */
    double   work_ms;     /* the worker's build time, in all */
};
void gles_warm_stats_get(struct gles_warm_stats *s);

/* ---- the warm list ----------------------------------------------------- */

/* Most lines a list holds, and the longest identity it reads (a vertex
 * program of 136 slots is 4352 hex digits). */
#define GLES_WARM_LIST_MAX   4096
#define GLES_WARM_DESC_MAX   8192

/* Reads the list at path (absolute) and remembers it as the one new lines
 * go to. format is the backend's word for its identities (no newline, at
 * most 64 characters; "k39 i1": the combiner key's size, the identity
 * version), written in the header. A missing file is an empty list; a file
 * of another version or format, or one that does not start with this one's
 * header, is replaced at the first new line. Lines that do not parse (and
 * duplicates) are skipped, and the next new line rewrites the file without
 * them. Returns the number of programs read. */
int  gles_warm_list_open(const char *path, const char *format);
void gles_warm_list_close(void);
int  gles_warm_list_count(void);
/* Program i's two identities; 0 past the end. */
int  gles_warm_list_get(int i, const char **vs, const char **fs);
/* Program i can no longer be read by the backend (an identity its
 * generators refuse): forgotten, and gone from the file at the next
 * rewrite. Later programs move down one. */
void gles_warm_list_drop(int i);
/* A program the game linked: appended to the file when new (and when the
 * list is not full). Identities hold no space and no newline. 1 when
 * appended. */
int  gles_warm_list_note(const char *vs, const char *fs);

#ifdef __cplusplus
}
#endif

#endif /* GLES_WARM_H */
