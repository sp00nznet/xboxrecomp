/*
 * pad_movie.h -- recorded pad input, keyed by frame, with checkpoints.
 *
 * A pad movie is a text file of pad states, each stamped with the guest
 * frame (flip) it starts on, so a played session can be replayed later as
 * a regression test. The runtime is not deterministic -- loading takes as
 * long as it takes, audio and the GPU run on their own threads -- so a long
 * movie drifts. Checkpoints bound the drift: a movie is a series of short
 * segments, and each one starts only when the screen (or anything else a
 * test runner can check) says the game is where the recording was.
 *
 *   # xboxrecomp pad movie 1
 *   0 p1 -
 *   12 p1 start
 *   20 p1 -
 *   95 wait title          (hold the pad neutral until "title" is synced;
 *                           frames after it count from the sync)
 *   30 p1 a ly=32767       (A, and the left stick fully up)
 *   41 p1 rt=128 lx=-9000  (right trigger half way, stick a little left)
 *   300 mark corner        (take a screenshot here)
 *   400 end
 *
 * Every line is "<frame> <what>", frames counted from the start of the
 * movie or from the last wait. Pad states hold until the next line for the
 * same pad. Button names are the RECOMP_PAD_SCRIPT ones (a b x y black
 * white lt rt; up down left right start back lthumb rthumb); an analog
 * button alone is fully pressed, "name=0..255" partly. lx ly rx ry are the
 * stick axes, -32768..32767, up positive. "-" is nothing pressed.
 *
 * Plain C, no host APIs: the runtime supplies the frame count and the
 * actions for wait and mark, and tests drive it with made-up frames.
 */
#ifndef XBOX_PAD_MOVIE_H
#define XBOX_PAD_MOVIE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAD_MOVIE_PADS 4
#define PAD_MOVIE_NAME 48

typedef struct {
    uint8_t digital;        /* report byte 2: d-pad, start, back, thumbs */
    uint8_t analog[8];      /* a b x y black white lt rt, 0..255 */
    int16_t axis[4];        /* lx ly rx ry */
} PadMovieInput;

enum { PAD_MOVIE_INPUT, PAD_MOVIE_WAIT, PAD_MOVIE_MARK, PAD_MOVIE_END };

typedef struct {
    uint32_t frame;         /* from the segment's start */
    uint8_t kind;           /* PAD_MOVIE_* */
    uint8_t pad;            /* PAD_MOVIE_INPUT: 0..3 */
    PadMovieInput in;
    char name[PAD_MOVIE_NAME];
} PadMovieEvent;

/* What the player is doing, from pad_movie_step. */
enum { PAD_MOVIE_PLAYING, PAD_MOVIE_WAITING, PAD_MOVIE_DONE };

/* Called by pad_movie_step. sync answers whether wait `name` is met (it is
 * asked again every frame until it says yes); event is told of each wait as
 * it starts, each mark and the end, with the absolute frame. Either may be
 * NULL: a NULL sync meets every wait at once. */
typedef struct {
    int  (*sync)(const char *name, void *user);
    void (*event)(int kind, const char *name, uint32_t frame,
                  uint32_t segment_frame, void *user);
    void *user;
} PadMovieHooks;

typedef struct {
    PadMovieEvent *ev;
    int n, cap;
    /* playback */
    int idx;                /* next event */
    int started, state;
    uint32_t base;          /* absolute frame the segment started on */
    uint32_t last_frame;    /* absolute frame of the last step */
    int announced;          /* the wait at idx has been reported */
    uint32_t applied[PAD_MOVIE_PADS]; /* segment frame + 1 an input was
                                         last applied on, 0 for none */
    PadMovieInput cur[PAD_MOVIE_PADS];
} PadMovie;

/* Parse a movie. Returns the number of events, or -1 with a message in err
 * (line number and reason). Unknown words are errors: a typo in a test
 * input must not quietly become "nothing pressed". */
int  pad_movie_parse(PadMovie *m, const char *text, char *err, size_t errlen);
void pad_movie_free(PadMovie *m);

/* Advance to absolute frame `frame` and return PAD_MOVIE_*. The first call
 * starts the movie at that frame. While waiting every pad reads neutral;
 * after the wait the held states carry on. Each input line is shown for at
 * least one frame, so a press and release recorded within one frame both
 * reach the game. */
int  pad_movie_step(PadMovie *m, uint32_t frame, const PadMovieHooks *h);

/* The state pad `pad` should report now (neutral while waiting). */
void pad_movie_input(const PadMovie *m, int pad, PadMovieInput *out);

/* "<frame> p<n> <tokens>" without a newline, as pad_movie_parse reads it.
 * Returns the length written (truncated to n - 1). */
int  pad_movie_format_input(char *buf, size_t n, uint32_t frame, int pad,
                            const PadMovieInput *in);

int  pad_movie_input_equal(const PadMovieInput *a, const PadMovieInput *b);

/* Recording: feed every report; a line is written when a pad changes.
 * write is called with each complete line (newline included). */
typedef struct {
    void (*write)(const char *line, void *user);
    void *user;
    int started;
    uint32_t base;
    int have[PAD_MOVIE_PADS];
    PadMovieInput last[PAD_MOVIE_PADS];
} PadMovieRec;

void pad_movie_rec_input(PadMovieRec *r, uint32_t frame, int pad,
                         const PadMovieInput *in);
/* A wait (later frames count from here) or a mark, at `frame`. */
void pad_movie_rec_directive(PadMovieRec *r, uint32_t frame, int kind,
                             const char *name);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_PAD_MOVIE_H */
