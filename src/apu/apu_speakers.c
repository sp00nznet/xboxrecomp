/*
 * apu_speakers.c -- see apu_speakers.h.
 */
#include "apu_speakers.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FL, FR, CENTRE, BASS, BL, BR,         /* mix bins 0 to 5 */
       FL_3D, FR_3D, BL_3D, BR_3D,           /* 6 to 9 */
       REVERB };                             /* 10; the title's own effects follow */

#define PERIOD     (8 * NUM_SAMPLES_PER_FRAME)
#define AUTO       (-1)
#define MUTED      0xF00u  /* volumes count down in 1/64 dB: -60 dB, no ear hears it */
#define VOL_MAX    0xFFF
#define SIX_DB     385     /* half, in the same steps */
#define HALF_POWER 0.7071f

static int      s_mode = -2;              /* the switch: 0, 2, 6 or AUTO; -2 not read yet */
static int      s_channels = 2;
static uint32_t s_read_back;              /* bins that multipass voices read */
static int16_t  s_rest[PERIOD][4];        /* centre, bass, back left, back right */

static int mode(void)
{
    if (s_mode == -2) {
        const char *e = getenv("RECOMP_AUDIO_SPEAKERS");
        s_mode = 0;
        if (e && !strcmp(e, "stereo"))    s_mode = 2;
        else if (e && !strcmp(e, "5.1"))  s_mode = 6;
        else if (e && !strcmp(e, "auto")) s_mode = AUTO;
        else if (e && *e && strcmp(e, "0"))
            fprintf(stderr, "[APU] RECOMP_AUDIO_SPEAKERS=%s: not one of stereo, 5.1, auto\n", e);
    }
    return s_mode;
}

int apu_speakers_for(int device_channels)
{
    return mode() == AUTO ? (device_channels > 2 ? 6 : 2) : mode();
}

void apu_speakers_use(int channels)
{
    s_channels = channels == 6 ? 6 : 2;
}

int apu_speakers_channels(void)
{
    return s_channels;
}

static int heard(uint16_t vol)
{
    return vol < MUTED;
}

static uint16_t quieter(uint16_t vol, int by)
{
    int v = vol + by;
    return (uint16_t)(v < 0 ? 0 : v > VOL_MAX ? VOL_MAX : v);
}

/* Send slot s to a speaker instead, as loud as it was. */
static void move(int s, int to, int bin[8], uint16_t vol[8], const uint8_t *headroom)
{
    if (heard(vol[s]))
        vol[s] = quieter(vol[s], SIX_DB * (headroom[bin[s]] - headroom[to]));
    bin[s] = to;
}

static int is_effect(int bin)
{
    return bin > REVERB && !(s_read_back >> bin & 1);
}

/* A voice that no speaker plays goes through the title's own effects only
 * (its whole output, or its music). What they would do to it is not known;
 * that they end in front of the player is a safe guess. The console gives a
 * voice's left channel to its even slots and the right one to the odd. A
 * mono voice is the same in all of them: two neighbouring bins are its left
 * and right, a single one is the middle. */
static void effects_to_front(int stereo, int bin[8], uint16_t vol[8], const uint8_t *headroom)
{
    for (int s = 0; s < 8; s++)
        if (heard(vol[s]) && bin[s] < REVERB && bin[s] != BASS)
            return;
    for (int s = 0; s < 8; s++) {
        if (!is_effect(bin[s]))
            continue;
        if (stereo) {
            move(s, s & 1 ? FR : FL, bin, vol, headroom);
        } else if (s < 7 && bin[s + 1] == bin[s] + 1 && is_effect(bin[s + 1])) {
            move(s, FL, bin, vol, headroom);
            move(++s, FR, bin, vol, headroom);
        } else {
            move(s, CENTRE, bin, vol, headroom);
        }
    }
}

static void swap(int a, int b, int bin[8], uint16_t vol[8])
{
    int t = bin[a];
    uint16_t v = vol[a];
    bin[a] = bin[b]; bin[b] = t;
    vol[a] = vol[b]; vol[b] = v;
}

/* A stereo voice that lists the speakers one after the other gives the
 * centre its left channel only and the bass its right one, by the rule
 * above. Listed front, centre, back, bass, even its back pair is crossed,
 * and two speakers would then lose most of the stereo. Put the back pair
 * right, and give centre and bass both channels, half of each, with the help
 * of a slot that is silent. */
static void stereo_to_both(int bin[8], uint16_t vol[8])
{
    for (int odd = 1; odd < 8; odd += 2)
        for (int even = 0; even < 8; even += 2)
            if (bin[odd] == BL && bin[even] == BR)
                swap(odd, even, bin, vol);

    for (int to = CENTRE; to <= BASS; to++) {
        int from[2] = { -1, -1 }, s, one;
        for (s = 0; s < 8; s++)
            if (bin[s] == to && heard(vol[s]))
                from[s & 1] = s;
        if ((from[0] < 0) == (from[1] < 0))
            continue;                               /* both channels, or none */
        one = from[0] < 0 ? from[1] : from[0];
        for (s = from[0] < 0 ? 6 : 7; s >= 0 && heard(vol[s]); s -= 2)
            ;
        if (s < 0)
            continue;
        bin[s] = to;
        vol[s] = vol[one] = quieter(vol[one], SIX_DB);
    }
}

void apu_speakers_route(int stereo, int from_bin, int bin[8], uint16_t vol[8],
                        const uint8_t headroom[NUM_MIXBINS])
{
    if (!mode())
        return;
    if (from_bin >= 0)
        s_read_back |= 1u << from_bin;
    effects_to_front(stereo, bin, vol, headroom);
    if (stereo)
        stereo_to_both(bin, vol);
}

/* The bass channel holds the bass only: 120 Hz, as in the console's own
 * Dolby Digital output. A title may send it everything. */
static float low_pass(float x)
{
    /* second order Butterworth: b, 2b, b over 1, a1, a2 */
    static double b, a1, a2, z1, z2;
    double y;

    if (b == 0.0) {
        const double w = 2.0 * 3.14159265358979 * 120.0 / 48000.0;
        const double k = sin(w) * 0.70710678118655;
        b  = (1.0 - cos(w)) / 2.0 / (1.0 + k);
        a1 = -2.0 * cos(w) / (1.0 + k);
        a2 = (1.0 - k) / (1.0 + k);
    }
    y  = b * x + z1;
    z1 = 2.0 * b * x - a1 * y + z2;
    z2 = b * x - a2 * y;
    if (fabs(z1) < 1e-15) z1 = 0.0;                 /* no denormals in silence */
    if (fabs(z2) < 1e-15) z2 = 0.0;
    return (float)y;
}

static int16_t pcm(float x)
{
    return (int16_t)((x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x) * 32767.0f);
}

void apu_speakers_fold(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                       int16_t front[][2], int off)
{
    if (!mode())
        return;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float l  = mixbins[FL][i] + mixbins[FL_3D][i];
        float r  = mixbins[FR][i] + mixbins[FR_3D][i];
        float bl = mixbins[BL][i] + mixbins[BL_3D][i];
        float br = mixbins[BR][i] + mixbins[BR_3D][i];
        float c  = mixbins[CENTRE][i], bass = low_pass(mixbins[BASS][i]);

        if (s_channels == 6) {
            int16_t *rest = s_rest[off + i];
            rest[0] = pcm(c);
            rest[1] = pcm(bass);
            rest[2] = pcm(bl);
            rest[3] = pcm(br);
        } else {
            l += HALF_POWER * (c + bl) + 0.5f * bass;
            r += HALF_POWER * (c + br) + 0.5f * bass;
        }
        front[off + i][0] = pcm(l);
        front[off + i][1] = pcm(r);
    }
}

void apu_speakers_join(int16_t *out, const int16_t front[][2], int samples, int muted)
{
    if (s_channels == 2) {
        memcpy(out, front, (size_t)samples * 2 * sizeof(*out));
        return;
    }
    for (int i = 0; i < samples; i++, out += 6) {
        out[0] = front[i][0];
        out[1] = front[i][1];
        for (int c = 0; c < 4; c++)
            out[2 + c] = muted ? 0 : s_rest[i][c];
    }
    memset(s_rest, 0, sizeof(s_rest));
}
