/* pad_movie: parsing, playback across waits and marks, and recording. */
#include "pad_movie.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failed, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failed++; } } while (0)

static void test_parse(void)
{
    PadMovie m;
    char err[128];
    int n = pad_movie_parse(&m,
        "# xboxrecomp pad movie 1\n"
        "0 p1 -\r\n"
        "\n"
        "12 p1 start a   # comment\n"
        "13 P2 rt=128 lx=-9000 ly=32767\n"
        "20 wait title\n"
        "5 mark corner\n"
        "9 end\n", err, sizeof err);
    CHECK(n == 6);
    CHECK(m.ev[0].kind == PAD_MOVIE_INPUT && m.ev[0].frame == 0);
    CHECK(m.ev[1].in.digital == 0x10 && m.ev[1].in.analog[0] == 255);
    CHECK(m.ev[2].pad == 1 && m.ev[2].in.analog[7] == 128);
    CHECK(m.ev[2].in.axis[0] == -9000 && m.ev[2].in.axis[1] == 32767);
    CHECK(m.ev[3].kind == PAD_MOVIE_WAIT && strcmp(m.ev[3].name, "title") == 0);
    CHECK(m.ev[4].kind == PAD_MOVIE_MARK && m.ev[4].frame == 5);
    CHECK(m.ev[5].kind == PAD_MOVIE_END);
    pad_movie_free(&m);

    /* Typos are errors, with the line. */
    CHECK(pad_movie_parse(&m, "0 p1 -\n4 p1 strat\n", err, sizeof err) == -1);
    CHECK(strstr(err, "line 2") && strstr(err, "strat"));
    CHECK(pad_movie_parse(&m, "0 p5 a\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "x p1 a\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "0 p1 a=256\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "0 p1 lx=40000\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "0 p1 lx\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "0 p1 start=3\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "0 wait\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "0 end now\n", err, sizeof err) == -1);
    CHECK(pad_movie_parse(&m, "", err, sizeof err) == 0);
    pad_movie_free(&m);
}

/* Format and parse agree, for every field. */
static void test_round_trip(void)
{
    PadMovieInput in, none;
    PadMovie m;
    char line[256], err[128];

    memset(&in, 0, sizeof in);
    memset(&none, 0, sizeof none);
    in.digital = 0xFF;
    in.analog[0] = 255; in.analog[3] = 1; in.analog[7] = 200;
    in.axis[0] = -32768; in.axis[1] = 32767; in.axis[3] = -5;
    pad_movie_format_input(line, sizeof line, 77, 2, &in);
    CHECK(pad_movie_parse(&m, line, err, sizeof err) == 1);
    CHECK(m.ev[0].frame == 77 && m.ev[0].pad == 2);
    CHECK(pad_movie_input_equal(&m.ev[0].in, &in));
    pad_movie_free(&m);

    pad_movie_format_input(line, sizeof line, 3, 0, &none);
    CHECK(strcmp(line, "3 p1 -") == 0);
}

typedef struct {
    int met;            /* sync answers this */
    int asked;
    char log[512];
} Hooks;

static int sync_cb(const char *name, void *u)
{
    Hooks *h = (Hooks *)u;
    (void)name;
    h->asked++;
    return h->met;
}

static void event_cb(int kind, const char *name, uint32_t frame,
                     uint32_t seg, void *u)
{
    Hooks *h = (Hooks *)u;
    char b[64];
    snprintf(b, sizeof b, "%s:%s@%u/%u ", kind == PAD_MOVIE_WAIT ? "wait"
             : kind == PAD_MOVIE_MARK ? "mark" : "end", name,
             (unsigned)frame, (unsigned)seg);
    strncat(h->log, b, sizeof h->log - strlen(h->log) - 1);
}

static int a_down(const PadMovie *m, int pad)
{
    PadMovieInput in;
    pad_movie_input(m, pad, &in);
    return in.analog[0] == 255;
}

static void test_playback(void)
{
    PadMovie m;
    Hooks hk;
    PadMovieHooks h;
    char err[128];
    uint32_t f;

    memset(&hk, 0, sizeof hk);
    h.sync = sync_cb;
    h.event = event_cb;
    h.user = &hk;
    CHECK(pad_movie_parse(&m,
        "2 p1 a\n"
        "4 p1 -\n"
        "6 wait cp1\n"
        "1 p1 a\n"
        "3 mark shot\n"
        "5 end\n", err, sizeof err) == 6);

    /* Starts at absolute frame 100: frames count from there. */
    CHECK(pad_movie_step(&m, 100, &h) == PAD_MOVIE_PLAYING && !a_down(&m, 0));
    CHECK(pad_movie_step(&m, 102, &h) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    CHECK(pad_movie_step(&m, 103, &h) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    CHECK(pad_movie_step(&m, 104, &h) == PAD_MOVIE_PLAYING && !a_down(&m, 0));

    /* The wait holds until sync says yes, however long that takes. */
    for (f = 106; f < 400; f++)
        CHECK(pad_movie_step(&m, f, &h) == PAD_MOVIE_WAITING);
    CHECK(strcmp(hk.log, "wait:cp1@106/6 ") == 0);   /* announced once */
    CHECK(hk.asked == 400 - 106);
    hk.met = 1;
    CHECK(pad_movie_step(&m, 400, &h) == PAD_MOVIE_PLAYING);
    /* The next segment counts from the sync, not from the recording. */
    CHECK(!a_down(&m, 0));
    CHECK(pad_movie_step(&m, 401, &h) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    CHECK(pad_movie_step(&m, 403, &h) == PAD_MOVIE_PLAYING);
    CHECK(strstr(hk.log, "mark:shot@403/3 ") != NULL);
    CHECK(pad_movie_step(&m, 405, &h) == PAD_MOVIE_DONE && !a_down(&m, 0));
    CHECK(strstr(hk.log, "end:@405/5 ") != NULL);
    CHECK(pad_movie_step(&m, 500, &h) == PAD_MOVIE_DONE);
    pad_movie_free(&m);
}

/* A press and release in the same frame both reach the game, one frame
 * each; a frame the poll skipped does not lose a state either. */
static void test_one_state_per_frame(void)
{
    PadMovie m;
    char err[128];

    CHECK(pad_movie_parse(&m, "5 p1 a\n5 p1 -\n5 p1 a\n9 p2 b\n", err,
                          sizeof err) == 4);
    pad_movie_step(&m, 0, NULL);
    CHECK(pad_movie_step(&m, 5, NULL) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    CHECK(pad_movie_step(&m, 5, NULL) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    CHECK(pad_movie_step(&m, 6, NULL) == PAD_MOVIE_PLAYING && !a_down(&m, 0));
    CHECK(pad_movie_step(&m, 7, NULL) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    /* No "end": the last line still gets its frame before the release. */
    CHECK(pad_movie_step(&m, 20, NULL) == PAD_MOVIE_PLAYING);
    {
        PadMovieInput in;
        pad_movie_input(&m, 1, &in);
        CHECK(in.analog[1] == 255);
    }
    CHECK(pad_movie_step(&m, 21, NULL) == PAD_MOVIE_DONE);
    pad_movie_free(&m);

    /* A NULL sync meets a wait at once. */
    CHECK(pad_movie_parse(&m, "0 wait x\n0 p1 a\n1 end\n", err, sizeof err) == 3);
    CHECK(pad_movie_step(&m, 50, NULL) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    pad_movie_free(&m);
}

static char g_rec[2048];
static void rec_write(const char *line, void *u)
{
    (void)u;
    strncat(g_rec, line, sizeof g_rec - strlen(g_rec) - 1);
}

/* What the recorder writes plays back as what it saw. */
static void test_record(void)
{
    PadMovieRec r;
    PadMovie m;
    PadMovieInput none, a, stick;
    char err[128];

    memset(&r, 0, sizeof r);
    memset(&none, 0, sizeof none);
    a = none;
    a.analog[0] = 255;
    stick = none;
    stick.axis[1] = 20000;
    r.write = rec_write;
    g_rec[0] = 0;

    pad_movie_rec_input(&r, 1000, 0, &none);
    pad_movie_rec_input(&r, 1001, 0, &none);       /* unchanged: no line */
    pad_movie_rec_input(&r, 1003, 0, &a);
    pad_movie_rec_input(&r, 1003, 1, &none);
    pad_movie_rec_input(&r, 1008, 0, &stick);
    pad_movie_rec_directive(&r, 1010, PAD_MOVIE_WAIT, "cp1");
    pad_movie_rec_input(&r, 1012, 0, &none);
    pad_movie_rec_directive(&r, 1015, PAD_MOVIE_MARK, "m1");
    pad_movie_rec_directive(&r, 1016, PAD_MOVIE_END, "");
    CHECK(strcmp(g_rec,
        "# xboxrecomp pad movie 1\n"
        "0 p1 -\n"
        "3 p1 a\n"
        "3 p2 -\n"
        "8 p1 ly=20000\n"
        "10 wait cp1\n"
        "0 p1 ly=20000\n"
        "0 p2 -\n"
        "2 p1 -\n"
        "5 mark m1\n"
        "6 end\n") == 0);
    if (g_failed)
        printf("recorded:\n%s", g_rec);

    CHECK(pad_movie_parse(&m, g_rec, err, sizeof err) == 10);
    pad_movie_step(&m, 0, NULL);
    CHECK(pad_movie_step(&m, 3, NULL) == PAD_MOVIE_PLAYING && a_down(&m, 0));
    pad_movie_step(&m, 8, NULL);
    {
        PadMovieInput in;
        pad_movie_input(&m, 0, &in);
        CHECK(in.axis[1] == 20000 && in.analog[0] == 0);
    }
    pad_movie_free(&m);
}

int main(void)
{
    test_parse();
    test_round_trip();
    test_playback();
    test_one_state_per_frame();
    test_record();
    printf("pad_movie: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
