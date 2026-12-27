/*
 * launch_env.c - the launcher's KEY=value files and log rotation, for hosts
 * that start the game from their own main (launch_env.h).
 */
#include "launch_env.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int key_char(char c, int first)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_')
        return 1;
    return !first && c >= '0' && c <= '9';
}

int launch_env_apply(const char *path, char *err, size_t errn)
{
    FILE *f = fopen(path, "r");
    char line[4096];
    int n = 0, set = 0, bad = 0;

    if (!f)
        return 0;
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        char *eq;
        int i, c;

        n++;
        /* A line longer than the buffer: report it and drop the rest, or its
         * tail would be read as a line of its own, maybe as KEY=value. */
        if (len == sizeof line - 1 && line[len - 1] != '\n' && !feof(f)) {
            while ((c = fgetc(f)) != EOF && c != '\n')
                ;
            if (!bad && err && errn)
                snprintf(err, errn, "%s:%d: line longer than %d bytes", path, n,
                         (int)sizeof line - 2);
            bad = 1;
            continue;
        }
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (!len || line[0] == '#')
            continue;
        eq = strchr(line, '=');
        for (i = 0; eq && line + i < eq; i++)
            if (!key_char(line[i], i == 0))
                break;
        if (!eq || eq == line || line + i != eq) {
            if (!bad && err && errn)
                snprintf(err, errn, "%s:%d: not a KEY=value line", path, n);
            bad = 1;
            continue;
        }
        *eq = '\0';
        setenv(line, eq + 1, 0);
        set++;
    }
    fclose(f);
    return bad ? -1 : set;
}

struct log_ent {
    char *path;
    time_t mtime;
    long nsec;
};

static int newest_first(const void *a, const void *b)
{
    const struct log_ent *x = a, *y = b;

    if (x->mtime != y->mtime)
        return x->mtime < y->mtime ? 1 : -1;
    if (x->nsec != y->nsec)
        return x->nsec < y->nsec ? 1 : -1;
    /* Same time: the stamped names sort by time, so the later name is newer. */
    return -strcmp(x->path, y->path);
}

int launch_env_keep_logs(const char *dir, const char *prefix, const char *suffix, int keep)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    struct log_ent *v = NULL;
    size_t n = 0, cap = 0, pl = strlen(prefix), sl = strlen(suffix), i;
    int gone = 0;

    if (!d)
        return -1;
    while ((de = readdir(d))) {
        size_t nl = strlen(de->d_name);
        struct stat st;
        char *p;

        if (nl < pl + sl || strncmp(de->d_name, prefix, pl) ||
            strcmp(de->d_name + nl - sl, suffix))
            continue;
        p = malloc(strlen(dir) + nl + 2);
        if (!p)
            break;
        sprintf(p, "%s/%s", dir, de->d_name);
        if (stat(p, &st) || !S_ISREG(st.st_mode)) {
            free(p);
            continue;
        }
        if (n == cap) {
            struct log_ent *nv = realloc(v, (cap = cap ? cap * 2 : 16) * sizeof *v);
            if (!nv) {
                free(p);
                break;
            }
            v = nv;
        }
        v[n].path = p;
        v[n].mtime = st.st_mtime;
#if defined(__APPLE__)
        v[n].nsec = st.st_mtimespec.tv_nsec;
#else
        v[n].nsec = st.st_mtim.tv_nsec;
#endif
        n++;
    }
    closedir(d);
    if (n)
        qsort(v, n, sizeof *v, newest_first);
    for (i = 0; i < n; i++) {
        if ((long)i >= (long)keep - 1 && !unlink(v[i].path))
            gone++;
        free(v[i].path);
    }
    free(v);
    return gone;
}

const char *launch_env_asset_name(const char *line)
{
    const char *name = strchr(line, ' ');

    if (!name || line[0] == '#')
        return NULL;
    name++;
    if (!*name || strstr(name, "..") || strchr(name, '/'))
        return NULL;
    return name;
}

const char *launch_env_adb_path(const char *p, char *buf, size_t n)
{
    static const char emu[] = "/storage/emulated/0/";

    if (!strncmp(p, emu, sizeof emu - 1))
        snprintf(buf, n, "/sdcard/%s", p + sizeof emu - 1);
    else
        snprintf(buf, n, "%s", p);
    return buf;
}
