/*
 * path_shader_cache ctest (openspec coop-pacing D6): the shader cache
 * stays under the hdd root of the first xbox_path_init after a netplay
 * session moves the hdd to its scratch disk (xbox_path_reinit), so a
 * session's shaders are compiled once, not every session; the hdd root
 * itself does move.
 */
#include "kernel.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

/* The kernel library names the game's lookup tables; this test runs no
 * guest code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int g_fail, g_checks;

#define CHECK(c, ...)                                                       \
    do {                                                                    \
        g_checks++;                                                         \
        if (!(c)) {                                                         \
            g_fail++;                                                       \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                     \
            printf(__VA_ARGS__);                                            \
            putchar('\n');                                                  \
        }                                                                   \
    } while (0)

static int make_dir(const char *p)
{
#if defined(_WIN32)
    return CreateDirectoryA(p, NULL) ? 0 : -1;
#else
    return mkdir(p, 0755);
#endif
}

static void slashes(char *s)
{
    for (; *s; s++)
        if (*s == '\\')
            *s = '/';
}

int main(int argc, char **argv)
{
    char root[512], scratch[600], c0[1024], c1[1024], h0[1024], h1[1024];

    if (argc > 1 && !freopen(argv[1], "w", stdout))
        return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        unsigned n = 0;
        GetTempPathA(MAX_PATH, tmp);
        do snprintf(root, sizeof root, "%sshcache-%lu-%u", tmp,
                    (unsigned long)GetCurrentProcessId(), n);
        while (!CreateDirectoryA(root, NULL) && ++n < 1000);
        if (n == 1000)
            return 2;
    }
#else
    {
        char tmpl[] = "/tmp/shcacheXXXXXX";
        if (!mkdtemp(tmpl))
            return 2;
        snprintf(root, sizeof root, "%s", tmpl);
    }
#endif
    snprintf(scratch, sizeof scratch, "%s/net", root);
    make_dir(scratch);
    xbox_path_init(root, root);
    CHECK(xbox_path_shader_cache(c0, sizeof c0) && xbox_path_hdd_root(h0, sizeof h0),
          "first init: no cache path");
    xbox_path_reinit(scratch);
    CHECK(xbox_path_shader_cache(c1, sizeof c1) && xbox_path_hdd_root(h1, sizeof h1),
          "after reinit: no cache path");
    slashes(c0);
    slashes(c1);
    slashes(h0);
    slashes(h1);
    printf("cache %s -> %s; hdd %s -> %s\n", c0, c1, h0, h1);
    CHECK(strcmp(c0, c1) == 0, "the cache moved with the hdd: %s -> %s", c0, c1);
    CHECK(strcmp(h0, h1) != 0, "the hdd root did not move: %s", h1);
    CHECK(strstr(c1, "/net") == NULL, "the cache is on the scratch disk: %s", c1);
    if (g_fail) {
        printf("path_shader_cache: %d of %d checks failed\n", g_fail, g_checks);
        return 1;
    }
    printf("path_shader_cache: %d checks passed\n", g_checks);
    return 0;
}
