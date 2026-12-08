/*
 * Pad movies on the reads clock (RECOMP_PAD_CLOCK=reads): the movie is played
 * and recorded where the title reads the pad, usb_gamepad_title_read, and
 * counted in the title's reads of pad 0.
 *
 *   pad_movie_reads_test play    a movie line at frame N is what read N+1 gets
 *                                read for read; the packet number moves with
 *                                each change; the USB report is left alone
 *                                (the title's read is the one place it plays)
 *   pad_movie_reads_test record  what read N+1 got is recorded at frame N
 *
 * The two are separate runs because the movie state is per process. The
 * host's input and the executor's flip count are stubbed: a disconnected
 * host pad and a flip count that does not move.
 */
#include "usb_gamepad.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- stubs for what usb_gamepad.c reaches outside src/usb -------------- */

uint32_t nv2a_pb_exec_flip_count(void) { return 4; }
int xbox_FramebufferKeyDown(int vk) { (void)vk; return 0; }
unsigned long xbox_InputGetState(unsigned long port, void *state)
{
    (void)port; (void)state;
    return 1167;                        /* ERROR_DEVICE_NOT_CONNECTED */
}

/* ---- helpers ------------------------------------------------------------ */

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); } } while (0)

static void set_env(const char *k, const char *v)
{
#ifdef _WIN32
    char buf[1100];
    snprintf(buf, sizeof buf, "%s=%s", k, v ? v : "");
    _putenv(buf);
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

static int16_t lx(const uint8_t *gp) { return (int16_t)(gp[10] | (gp[11] << 8)); }

/* ---- play ---------------------------------------------------------------- */

static void test_play(const char *dir)
{
    char path[1024];
    FILE *f;
    int read;

    snprintf(path, sizeof path, "%s/reads_play.pad", dir);
    f = fopen(path, "wb");
    if (!f) { CHECK(0, "cannot write %s", path); return; }
    fputs("# xboxrecomp pad movie 1\n"
          "0 p1 -\n"
          "3 p1 a\n"
          "5 p1 lx=1000\n"
          "8 end\n", f);
    fclose(f);
    set_env("RECOMP_PAD_CLOCK", "reads");
    set_env("RECOMP_PAD_MOVIE", path);
    set_env("RECOMP_PAD_RECORD", NULL);
    set_env("RECOMP_PAD_SYNC", NULL);

    /* Movie frames count from the first read: read 1 is frame 0. */
    for (read = 1; read <= 11; read++) {
        int fr = read - 1;
        uint8_t gp[18];
        uint32_t packet = 100;
        int replaced;
        memset(gp, 0, sizeof gp);
        gp[3] = 255;                    /* the live pad holds B */
        replaced = usb_gamepad_title_read(0, gp, &packet);
        if (fr < 8) {
            int want_a = fr >= 3 && fr < 5;
            int want_lx = fr >= 5 ? 1000 : 0;
            CHECK(replaced, "read %d: the movie did not answer", read);
            CHECK(gp[2] == (want_a ? 255 : 0), "read %d: A %d", read, gp[2]);
            CHECK(gp[3] == 0, "read %d: the live B came through", read);
            CHECK(lx(gp) == want_lx, "read %d: LX %d, want %d", read, lx(gp), want_lx);
            /* The packet number moves once per change: 100, 101 at A, 102 at LX. */
            CHECK(packet == 100u + (fr >= 3) + (fr >= 5),
                  "read %d: packet %u", read, (unsigned)packet);
        } else {
            CHECK(!replaced, "read %d: the movie answered after its end", read);
            CHECK(gp[3] == 255, "read %d: the live pad did not come back", read);
        }
    }

    /* The USB report is not where a reads movie plays: under the flip clock
     * (stub: frame 4) this report would carry A. */
    {
        uint8_t out[20];
        CHECK(usb_gamepad_report(0, out, sizeof out) == 20, "report length");
        CHECK(out[4] == 0, "the USB report carried the movie's A");
    }
}

/* ---- record -------------------------------------------------------------- */

static void test_record(const char *dir)
{
    char path[1024], line[256];
    FILE *f;
    long fa = -1, fl = -1, f0 = -1;
    int read;

    snprintf(path, sizeof path, "%s/reads_record.pad", dir);
    remove(path);
    set_env("RECOMP_PAD_CLOCK", "reads");
    set_env("RECOMP_PAD_MOVIE", NULL);
    set_env("RECOMP_PAD_RECORD", path);

    for (read = 1; read <= 6; read++) {
        uint8_t gp[18];
        uint32_t packet = 7;
        memset(gp, 0, sizeof gp);
        if (read == 3 || read == 4)
            gp[2] = 255;                /* A on reads 3 and 4 */
        if (read >= 5) {
            gp[10] = 1000 & 0xFF;       /* LX 1000 from read 5 */
            gp[11] = 1000 >> 8;
        }
        CHECK(usb_gamepad_title_read(0, gp, &packet) == 0,
              "read %d: recording changed the state", read);
        CHECK(packet == 7, "read %d: recording moved the packet", read);
    }

    f = fopen(path, "rb");
    if (!f) { CHECK(0, "nothing recorded at %s", path); return; }
    while (fgets(line, sizeof line, f)) {
        long fr;
        char what[200];
        if (line[0] == '#' || sscanf(line, "%ld %199[^\n]", &fr, what) != 2)
            continue;
        if (!strcmp(what, "p1 -") && f0 < 0) f0 = fr;
        if (!strcmp(what, "p1 a")) fa = fr;
        if (!strcmp(what, "p1 lx=1000")) fl = fr;
    }
    fclose(f);
    CHECK(f0 >= 0 && fa >= 0 && fl >= 0, "lines: neutral %ld, a %ld, lx %ld", f0, fa, fl);
    CHECK(fa - f0 == 2, "A recorded %ld reads after the start, want 2", fa - f0);
    CHECK(fl - fa == 2, "LX recorded %ld reads after A, want 2", fl - fa);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 2 ? argv[2] : ".";
    if (argc > 1 && !strcmp(argv[1], "play"))
        test_play(dir);
    else if (argc > 1 && !strcmp(argv[1], "record"))
        test_record(dir);
    else {
        printf("usage: pad_movie_reads_test play|record [dir]\n");
        return 2;
    }
    printf("pad_movie_reads %s: %d checks, %d failed\n", argv[1], g_checks, g_fail);
    return g_fail ? 1 : 0;
}
