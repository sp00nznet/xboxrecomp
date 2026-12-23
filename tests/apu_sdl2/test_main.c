/* RECOMP_AUDIO_SPEAKERS on the SDL2 output: the device is opened with as many
 * channels as the switch asks for, and gets every sample in its channel. SDL's
 * disk driver stands in for the device and writes what it gets into a file. */
#include "../../src/apu/apu_sdl2.c"

#define PERIODS 64

static int16_t sent[PERIODS * 256 * APU_SPEAKERS_MAX];
static int16_t got[4 * PERIODS * 256 * APU_SPEAKERS_MAX];

int main(int argc, char **argv)
{
    int channels, n, start = 0, period = 256;
    size_t len;
    FILE *f;

    if (argc != 3) return 2;
    setenv("SDL_AUDIODRIVER", "disk", 1);
    setenv("SDL_DISKAUDIOFILE", argv[2], 1);
    setenv("RECOMP_AUDIO_SPEAKERS", strcmp(argv[1], "off") ? argv[1] : "", 1);
    remove(argv[2]);
    if (!xa2_init()) {
        fprintf(stderr, "FAIL: no device\n");
        return 1;
    }
    /* the disk driver names no device, so auto stays at two */
    channels = apu_speakers_channels();
    if (channels != (strcmp(argv[1], "5.1") ? 2 : 6)) {
        fprintf(stderr, "FAIL: %s asks for %d channels\n", argv[1], channels);
        return 1;
    }
    n = PERIODS * period * channels;
    for (int i = 0; i < n; i++)
        sent[i] = (int16_t)(i % 30011 + 1);
    for (int p = 0; p < PERIODS; p++)
        if (!xa2_submit_samples(sent + p * period * channels, period)) return 1;
    if (xa2_queued_samples() > PERIODS * period) {
        fprintf(stderr, "FAIL: %d samples queued of %d\n", xa2_queued_samples(), PERIODS * period);
        return 1;
    }
    for (int ms = 0; xa2_queued_samples() > 0 && ms < 10000; ms += 10)
        SDL_Delay(10);
    SDL_Delay(100);
    if (xa2_samples_played() != (uint64_t)PERIODS * period) {
        fprintf(stderr, "FAIL: %llu samples played\n", (unsigned long long)xa2_samples_played());
        return 1;
    }
    xa2_shutdown();

    f = fopen(argv[2], "rb");
    len = f ? fread(got, 2, sizeof(got) / 2, f) : 0;
    if (f) fclose(f);
    while ((size_t)start < len && !got[start])
        start++;
    if (start % channels || (size_t)(start + n) > len || memcmp(got + start, sent, (size_t)n * 2)) {
        fprintf(stderr, "FAIL: the device did not get what was sent (%zu values, first at %d)\n", len, start);
        return 1;
    }
    printf("PASS: %d channels, %d samples, each in its channel\n", channels, PERIODS * period);
    return 0;
}
