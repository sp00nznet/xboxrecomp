/*
 * file_watch.h - notice that a file changed on disk, by stat polls.
 *
 * A stamp is what stat says of a file: whether it is there, its mtime (with
 * the nanoseconds where the host keeps them, so two saves inside one second
 * still differ) and its size. Where the time has whole seconds only, the
 * stamp also hashes the file's bytes. Two stamps that differ mean the file
 * changed.
 *
 * file_watch_poll adds a debounce for files another program saves while
 * the game runs (an editor's save, a Godot plugin's write): a change is
 * reported only once the file has kept the same new stamp over two polls in
 * a row, so a half-written file is never read. Editors that save by rename
 * show one change; ones that truncate and write show it once they stop.
 *
 * No threads and no OS notifications: the caller polls from wherever it
 * already runs (a frame callback, a menu build), as often as it likes.
 * C11 and stat(2), plus GetFileAttributesEx on Windows.
 */
#ifndef FILE_WATCH_H
#define FILE_WATCH_H

#ifdef __cplusplus
extern "C" {
#endif

struct file_stamp {
    int exists;
    long long mtime, nsec, size;
    unsigned long hash;         /* the bytes' FNV-1a when nsec is 0; else 0 */
};

/* stat path into *st; a missing file is { exists = 0 }. Returns exists. */
int file_stamp_read(const char *path, struct file_stamp *st);
/* 1 when the two stamps say the same file contents. */
int file_stamp_eq(const struct file_stamp *a, const struct file_stamp *b);

struct file_watch {
    char path[1024];
    struct file_stamp seen;     /* the stamp last reported (or found at init) */
    struct file_stamp cand;     /* a new stamp waiting for its second poll */
    int pending;
};

/* Watch path from now: its current stamp is the baseline, so a file that
 * is already there is not reported as a change. */
void file_watch_init(struct file_watch *w, const char *path);
/* One poll. 1 when the file changed (written, created or removed) and has
 * held its new stamp since the previous poll; 0 otherwise. After a 1, the
 * new stamp is the baseline. */
int file_watch_poll(struct file_watch *w);

#ifdef __cplusplus
}
#endif

#endif /* FILE_WATCH_H */
