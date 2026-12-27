/*
 * file_read_filter.h - callbacks that see (and may change) the bytes a
 * title reads from chosen files, before the title does.
 *
 * Why: a mod can change what the game hears or loads without touching its
 * code: silence part of a streamed voice clip, fix a table in a data file.
 * The enhancements layer's mods reach it through the mod API's file_read
 * (mod.h, version 13), which also stops the callbacks while the mod is off.
 *
 * A filter names a path suffix, matched case-insensitively, '\\' and '/'
 * alike, against the name the title opens: "afs00.afs" or "\\AFS\\afs00.afs".
 * A name opened relative to a RootDirectory is matched as given (the bare
 * name). kernel_file.c asks the filters at each successful NtCreateFile of
 * a host file (the RAM file system is not filtered), remembers the handle's
 * filters, and after each read on that handle calls them in the order they
 * were added with the file offset of the read's first byte, the buffer and
 * the bytes read, before it sets the read's I/O status block and signals
 * its event: a guest thread waiting on either never sees the bytes
 * unfiltered. A read that fails or reads nothing calls nothing.
 *
 * Limits:
 * - A sequential read (no ByteOffset) gets the offset of the handle's file
 *   position as kernel_file.c reads it just before the read (host_tell),
 *   outside any lock. Two threads reading one handle sequentially at once
 *   can each be given the other's offset. A read with an explicit offset
 *   is exact.
 * - Only the handle NtCreateFile returned has the filters: a copy made
 *   with NtDuplicateObject is a different handle and is not filtered.
 *
 * With no filter (the default), NtCreateFile and NtReadFile pay one load
 * each and nothing else runs.
 *
 * Threads: add before the guest starts. The handle table is behind a lock;
 * callbacks run on the reading thread, inside the read, and must not block.
 */
#ifndef XBOX_FILE_READ_FILTER_H
#define XBOX_FILE_READ_FILTER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_FILE_READ_FILTER_MAX 8u
#define XBOX_FILE_READ_FILTER_HANDLES 32u

typedef void (*xbox_file_read_fn)(uint64_t off, uint8_t *buf, uint32_t len, void *user);

/* Add a filter on files whose name ends with suffix (copied; at most 127
 * bytes). Returns 0 when the table is full or an argument is missing. */
int xbox_file_read_filter_add(const char *suffix, xbox_file_read_fn fn, void *user);
/* Remove the filter added with fn and user (before the guest starts, as
 * add: a re-init of the mods in the tests). The handles' masks are
 * forgotten, since the bits move. */
void xbox_file_read_filter_remove(xbox_file_read_fn fn, void *user);
unsigned xbox_file_read_filter_count(void);

/* The filters whose suffix ends name, as a bit mask (bit i: the i-th
 * added); 0 for none or a NULL name. */
unsigned xbox_file_read_filter_match(const char *name);

/* Handle h was opened with these filters (mask 0 forgets it, so a handle
 * value the host reuses never keeps another file's filters). A full table
 * drops the new handle's filters with one line. */
void xbox_file_read_filter_opened(const void *h, unsigned mask);
void xbox_file_read_filter_closed(const void *h);
unsigned xbox_file_read_filter_of(const void *h);

/* Run the filters in mask over len bytes at buf, read from offset off. */
void xbox_file_read_filter_run(unsigned mask, uint64_t off, uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_FILE_READ_FILTER_H */
