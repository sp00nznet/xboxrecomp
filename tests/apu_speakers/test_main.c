/* RECOMP_AUDIO_SPEAKERS: every mix bin on its own speaker.
 *
 *   - route_*: where a voice's eight sends go. A voice that plays through the
 *     title's own effects only (bins 11 and up) is heard in front: a pair on
 *     its two sides, a single one in the middle. A stereo voice that lists
 *     the speakers one by one fills centre and bass from both its channels
 *     and keeps left and right in its back pair.
 *   - fold_*: what each bin comes out of, on two speakers and on six.
 *   - period_*: a voice through the voice processor, the fold and the
 *     monitor to the device, six channels wide, with the software mixer in
 *     the front pair; and with the switch off, what it was before.
 *
 * Run with: ctest --test-dir <build> */
#include "../../src/apu/apu_speakers.c"
#include "../../src/apu/apu_vp.c"
#include "apu_xaudio2.h"

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

/* ---- fake device: every xa2_* symbol, so apu_xaudio2.o is not linked ---- */
static int     device = 2;                /* its channels */
static int16_t got[256 * APU_SPEAKERS_MAX];
static int     got_samples;

int  xa2_init(void)
{
    if (apu_speakers_for(APU_SPEAKERS_MAX) > 2)
        apu_speakers_use(apu_speakers_for(device));
    return 1;
}
void xa2_shutdown(void)      {}
int  xa2_is_active(void)     { return 1; }
int  xa2_get_buffer_size(void) { return 512; }
int  xa2_get_buffer_count(void) { return 4; }
unsigned xa2_underruns(void) { return 0; }
uint64_t xa2_samples_played(void) { return 0; }
int  xa2_queued_samples(void) { return 0; }
void xa2_expect_drain(void)  {}
int  xa2_submit_samples(const int16_t *s, int n)
{
    memcpy(got, s, (size_t)(n * apu_speakers_channels()) * sizeof(*s));
    got_samples = n;
    return 1;
}

extern volatile int g_audio_muted;
extern void xbox_kernel_set_audio_flags(ULONG flags);
extern LONG __stdcall xbox_ExQueryNonVolatileSetting(ULONG index, ULONG *type, void *value,
                                                     ULONG size, ULONG *len);

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); failures++; } } while (0)

static void set(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/* Start over with this setting, on a device with so many channels. */
static void speakers(const char *setting, int channels)
{
    set("RECOMP_AUDIO_SPEAKERS", setting);
    s_mode = -2;
    s_channels = 2;
    s_read_back = 0;
    device = channels;
    xa2_init();
}

/* ---- route ---- */

#define OFF 0xFFF
typedef struct { int bin; int vol; } Slot;

static void routed(const char *what, int stereo, int from_bin,
                   const Slot in[8], const Slot want[8], const uint8_t *headroom)
{
    static const uint8_t none[NUM_MIXBINS];
    int bin[8];
    uint16_t vol[8];
    for (int s = 0; s < 8; s++) {
        bin[s] = in[s].bin;
        vol[s] = (uint16_t)in[s].vol;
    }
    apu_speakers_route(stereo, from_bin, bin, vol, headroom ? headroom : none);
    for (int s = 0; s < 8; s++)
        if (vol[s] != want[s].vol || (want[s].vol != OFF && bin[s] != want[s].bin))
            CHECK(0, "%s: slot %d goes to bin %d at %d, expected bin %d at %d",
                  what, s, bin[s], vol[s], want[s].bin, want[s].vol);
}

#define REST {0,OFF},{0,OFF}
static void route_effects_to_the_front(void)
{
    static const uint8_t headroom[NUM_MIXBINS] = { [0] = 1, [1] = 1, [2] = 3, [11] = 2, [12] = 0 };

    speakers("stereo", 2);
    routed("a stereo voice in a pair of effects", 1, -1,
           (Slot[8]){{11,64},{12,64},{0,OFF},{1,OFF},{2,OFF},{3,OFF},REST},
           (Slot[8]){{0,64},{1,64},{0,OFF},{1,OFF},{2,OFF},{3,OFF},REST}, NULL);
    routed("a mono voice in a pair of effects, on its left", 0, -1,
           (Slot[8]){{11,64},{12,OFF},{0,OFF},{1,OFF},{2,OFF},{3,OFF},REST},
           (Slot[8]){{0,64},{1,OFF},{0,OFF},{1,OFF},{2,OFF},{3,OFF},REST}, NULL);
    routed("a mono voice in one effect, and in the bass", 0, -1,
           (Slot[8]){{3,200},{11,100},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{3,200},{2,100},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST}, NULL);
    routed("as loud as the effect's headroom left it", 0, -1,
           (Slot[8]){{11,1000},{0,OFF},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{2,1000 - 385},{0,OFF},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST}, headroom);
    routed("a side that is silent stays silent", 1, -1,
           (Slot[8]){{11,1000},{12,OFF},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{0,1000 + 385},{1,OFF},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST}, headroom);
    routed("a speaker at -61 dB plays nothing", 0, -1,
           (Slot[8]){{0,3904},{1,3904},{11,64},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{0,3904},{1,3904},{2,64},{0,OFF},{0,OFF},{0,OFF},REST}, NULL);
    /* what a speaker plays already is not played twice */
    routed("a voice with a speaker of its own", 0, -1,
           (Slot[8]){{4,300},{11,0},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{4,300},{11,0},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST}, NULL);
    routed("a far 3D sound of which only the reverb is left", 0, -1,
           (Slot[8]){{6,OFF},{8,OFF},{7,OFF},{9,OFF},{10,100},{0,OFF},REST},
           (Slot[8]){{6,OFF},{8,OFF},{7,OFF},{9,OFF},{10,100},{0,OFF},REST}, NULL);
    /* bin 20 is the input of another voice from here on */
    routed("a voice that reads bin 20", 0, 20,
           (Slot[8]){{0,0},{1,0},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{0,0},{1,0},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST}, NULL);
    routed("the voice that feeds it", 0, -1,
           (Slot[8]){{20,0},{0,OFF},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST},
           (Slot[8]){{20,0},{0,OFF},{0,OFF},{0,OFF},{0,OFF},{0,OFF},REST}, NULL);
}

static void route_a_stereo_voice_in_all_speakers(void)
{
    speakers("5.1", 6);
    routed("the speakers in the order of their bins", 1, -1,
           (Slot[8]){{0,64},{1,64},{2,64},{3,64},{4,64},{5,64},{6,OFF},{7,OFF}},
           (Slot[8]){{0,64},{1,64},{2,449},{3,449},{4,64},{5,64},{3,449},{2,449}}, NULL);
    routed("the bass last, which crosses the back pair", 1, -1,
           (Slot[8]){{0,64},{1,64},{2,64},{4,70},{5,80},{3,900},{6,OFF},{7,OFF}},
           (Slot[8]){{0,64},{1,64},{2,449},{5,80},{4,70},{3,1285},{3,1285},{2,449}}, NULL);
    routed("centre and bass that the title feeds from both", 1, -1,
           (Slot[8]){{0,64},{1,64},{2,64},{2,64},{4,64},{5,64},{3,64},{3,64}},
           (Slot[8]){{0,64},{1,64},{2,64},{2,64},{4,64},{5,64},{3,64},{3,64}}, NULL);
    routed("the same, with slots to spare", 1, -1,
           (Slot[8]){{0,64},{1,64},{2,64},{2,90},{4,OFF},{5,OFF},{6,OFF},{7,OFF}},
           (Slot[8]){{0,64},{1,64},{2,64},{2,90},{4,OFF},{5,OFF},{6,OFF},{7,OFF}}, NULL);
    routed("no slot to spare", 1, -1,
           (Slot[8]){{0,64},{1,64},{2,64},{5,64},{4,64},{10,64},{12,64},{13,64}},
           (Slot[8]){{0,64},{1,64},{2,64},{5,64},{4,64},{10,64},{12,64},{13,64}}, NULL);
    routed("a quiet centre stays quiet", 1, -1,
           (Slot[8]){{0,64},{1,64},{2,3800},{3,OFF},{4,OFF},{5,OFF},{6,OFF},{7,OFF}},
           (Slot[8]){{0,64},{1,64},{2,OFF},{3,OFF},{4,OFF},{5,OFF},{6,OFF},{2,OFF}}, NULL);
    routed("a mono voice is the same in every slot", 0, -1,
           (Slot[8]){{0,64},{1,64},{2,64},{4,64},{5,64},{3,64},{6,OFF},{7,OFF}},
           (Slot[8]){{0,64},{1,64},{2,64},{4,64},{5,64},{3,64},{6,OFF},{7,OFF}}, NULL);

    speakers("", 6);
    routed("off, nothing moves", 1, -1,
           (Slot[8]){{11,64},{12,64},{2,OFF},{3,OFF},{4,OFF},{5,OFF},REST},
           (Slot[8]){{11,64},{12,64},{2,OFF},{3,OFF},{4,OFF},{5,OFF},REST}, NULL);
}

/* ---- fold and period ---- */

static MCPXAPUState *apu;
static float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

/* One period the way the frame thread runs it, with bins as they are. */
static void run_period(void)
{
    got_samples = 0;
    for (int k = 0; k < 8; k++) {
        apu->ep_frame_div = k;
        mcpx_apu_dsp_frame(apu, bins);
        mcpx_apu_monitor_frame(apu);
    }
    CHECK(got_samples == 256, "the device got %d samples", got_samples);
}

/* Bins as they are for 20 periods, 107 ms: the bass filter has settled. */
static void settle(void)
{
    for (int n = 0; n < 20; n++)
        run_period();
}

/* Bin b at a constant 0.25: the device's channels at the period's end. A
 * constant is all bass, so after a while it passes the bass filter whole. */
static void fold(int b, const float *want, int channels)
{
    memset(bins, 0, sizeof(bins));
    settle();
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        bins[b][i] = 0.25f;
    settle();
    for (int c = 0; c < channels; c++) {
        float v = got[255 * channels + c] / 32767.0f;
        CHECK(fabsf(v - 0.25f * want[c]) < 1e-3f, "bin %d in channel %d of %d: %.4f, expected %.4f",
              b, c, channels, v, 0.25f * want[c]);
    }
}

static void fold_every_bin(void)
{
    static const float two[11][2] = {
        {1,0}, {0,1}, {.7071f,.7071f}, {.5f,.5f}, {.7071f,0}, {0,.7071f}, {1,0}, {0,1}, {.7071f,0}, {0,.7071f} };
    static const float six[11][6] = {
        {1,0}, {0,1}, {0,0,1}, {0,0,0,1}, {0,0,0,0,1}, {0,0,0,0,0,1}, {1,0}, {0,1}, {0,0,0,0,1}, {0,0,0,0,0,1} };

    speakers("stereo", 6);
    CHECK(apu_speakers_channels() == 2, "stereo asks for %d channels", apu_speakers_channels());
    for (int b = 0; b < NUM_MIXBINS; b++)
        fold(b, two[b < 10 ? b : 10], 2);
    speakers("auto", 2);
    CHECK(apu_speakers_channels() == 2, "auto on a stereo device: %d channels", apu_speakers_channels());
    speakers("5.1", 2);
    CHECK(apu_speakers_channels() == 6, "5.1 on a stereo device: %d channels", apu_speakers_channels());
    speakers("auto", 8);
    CHECK(apu_speakers_channels() == 6, "auto on eight channels: %d", apu_speakers_channels());
    for (int b = 0; b < NUM_MIXBINS; b++)
        fold(b, six[b < 10 ? b : 10], 6);
}

/* What the bass channel lets through of a tone: its peak over the tone's. */
static float bass_of(float hz)
{
    float top = 0.0f;
    memset(bins, 0, sizeof(bins));
    for (int n = 0; n < 9600; n += 32) {
        for (int i = 0; i < 32; i++)
            bins[BASS][i] = 0.5f * sinf(2.0f * 3.14159265f * hz * (n + i) / 48000.0f);
        apu_speakers_fold(bins, apu->monitor.frame_buf, 0);
        for (int i = 0; n > 4800 && i < 32; i++)
            if (abs(s_rest[i][1]) > top) top = (float)abs(s_rest[i][1]);
    }
    return top / 32767.0f / 0.5f;
}

static void the_bass_is_bass(void)
{
    speakers("5.1", 6);
    CHECK(bass_of(40) > 0.97f, "40 Hz: %.3f", bass_of(40));
    CHECK(fabsf(bass_of(120) - 0.7071f) < 0.02f, "120 Hz: %.3f", bass_of(120));
    CHECK(bass_of(1000) < 0.02f, "1000 Hz: %.3f", bass_of(1000));
}

static void too_loud_is_clipped(void)
{
    speakers("5.1", 6);
    memset(bins, 0, sizeof(bins));
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        bins[FL][i] = bins[FL_3D][i] = 0.75f;
        bins[BR][i] = bins[BR_3D][i] = -0.75f;
    }
    run_period();
    CHECK(got[0] == 32767 && got[5] == -32767, "clipped to %d and %d", got[0], got[5]);
}

static void set_voice_reg(uint16_t v, uint32_t reg, uint32_t value)
{
    memcpy(g_apu_ram_ptr + 0x10000 + v * NV_PAVS_SIZE + reg, &value, 4);
}

/* Voice 100: its input is bin 20 held at 0.25 (a multipass voice), sent at
 * full volume to bin 11 and, unless it is stereo, to bin 12. Two frames: the
 * voice processor fades to a new volume in the first. */
static void run_voice(int stereo)
{
    memset(g_apu_ram_ptr, 0, 0x40000);
    apu->regs[NV_PAPU_VPVADDR] = 0x10000;
    set_voice_reg(100, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16)
                  | (stereo ? NV_PAVS_VOICE_CFG_FMT_STEREO : 0));
    set_voice_reg(100, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(100, NV_PAVS_VOICE_CFG_VBIN, 11 | (stereo ? 0 : 12u << 5));
    set_voice_reg(100, NV_PAVS_VOICE_TAR_VOLA,
                  0xFFFFFFFFu & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0
                  & ~(stereo ? 0 : NV_PAVS_VOICE_TAR_VOLA_VOLUME1));
    set_voice_reg(100, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(100, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    for (int n = 0; n < 2; n++) {
        memset(bins, 0, sizeof(bins));
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            bins[20][i] = 0.25f;
        voice_process(apu, bins, apu->vp.sample_buf, 100, 0);
    }
}

static void is_silent(const char *what)
{
    int i = 0;
    while (i < 256 * 6 && !got[i])
        i++;
    CHECK(i == 256 * 6, "%s, value %d is %d", what, i, got[i % (256 * 6)]);
}

static void period_reaches_the_device(void)
{
    static int16_t pcm_in[64][2];
    APUMixerVoice *v;
    const int quarter = (int16_t)(0.25f * 32767.0f);

    speakers("auto", 6);
    memset(bins, 0, sizeof(bins));
    settle();
    run_voice(1);
    CHECK(bins[0][5] == 0.25f && bins[1][5] == 0.0f && bins[2][5] == 0.0f && bins[11][5] == 0.0f,
          "the left of a stereo voice in an effect: bins 0, 1, 2, 11 hold %.2f %.2f %.2f %.2f",
          bins[0][5], bins[1][5], bins[2][5], bins[11][5]);
    CHECK(s_read_back == 1u << 20, "the bins that voices read: %08x", s_read_back);
    apu->vp.submix_headroom[11] = 1;
    run_voice(0);
    apu->vp.submix_headroom[11] = 0;
    CHECK(fabsf(bins[0][5] - 0.125f) < 1e-3f && bins[1][5] == 0.25f,
          "an effect with a headroom of 6 dB: bins 0 and 1 hold %.3f %.3f", bins[0][5], bins[1][5]);
    run_voice(0);
    CHECK(bins[0][5] == 0.25f && bins[1][5] == 0.25f && bins[11][5] == 0.0f && bins[12][5] == 0.0f,
          "a voice in a pair of effects: bins 0, 1, 11, 12 hold %.2f %.2f %.2f %.2f",
          bins[0][5], bins[1][5], bins[11][5], bins[12][5]);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        bins[BL][i] = 0.5f;
    run_period();
    CHECK(got[6 * 9] == quarter && got[6 * 9 + 1] == quarter && got[6 * 9 + 4] == (int16_t)(0.5f * 32767.0f)
          && got[6 * 9 + 2] == 0 && got[6 * 9 + 3] == 0 && got[6 * 9 + 5] == 0,
          "sample 9: %d %d %d %d %d %d", got[54], got[55], got[56], got[57], got[58], got[59]);

    /* the software mixer plays in the front pair */
    v = apu_mixer_get_voice(apu_mixer_alloc_voice());
    for (int i = 0; i < 64; i++) { pcm_in[i][0] = 1000; pcm_in[i][1] = -2000; }
    v->pcm_data = &pcm_in[0][0];
    v->pcm_bytes = sizeof(pcm_in);
    v->num_channels = 2;
    v->sample_rate = 48000;
    v->looping = 1;
    v->volume = 1.0f;
    v->active = 1;
    run_period();
    CHECK(got[6 * 9] == quarter + 1000 && got[6 * 9 + 1] == quarter - 2000 && got[6 * 9 + 2] == 0,
          "with the software mixer: %d %d %d", got[54], got[55], got[56]);
    v->active = 0;

    /* silence is silence in all six: at the device, with all of the sound
     * muted, and when the next period comes without a frame */
    mcpx_apu_set_device_muted(1);
    run_period();
    is_silent("muted at the device");
    mcpx_apu_set_device_muted(0);
    g_audio_muted = 1;
    run_period();
    is_silent("muted");
    g_audio_muted = 0;
    run_period();
    mcpx_apu_monitor_frame(apu);
    is_silent("paused");

    /* off: bins 11 and 12 as they come, odd right, even left, two channels */
    speakers("", 6);
    CHECK(apu_speakers_channels() == 2, "off: %d channels", apu_speakers_channels());
    run_voice(0);
    bins[20][5] = 0.0f;
    CHECK(bins[11][5] == 0.25f && bins[12][5] == 0.25f && bins[0][5] == 0.0f, "off: the voice was moved");
    memset(bins, 0, sizeof(bins));
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) { bins[11][i] = 0.25f; bins[2][i] = 0.5f; }
    run_period();
    CHECK(got[2 * 9] == (int16_t)(0.5f * 32767.0f) && got[2 * 9 + 1] == quarter, "off: %d %d", got[18], got[19]);
}

/* The title asks the console's settings which speakers there are. The
 * recording is as wide as the device's input. */
static void the_title_finds_a_surround_console(void)
{
    ULONG type, len, flags;
    uint8_t h[44];
    FILE *f;
    static const struct { const char *set; int device; ULONG want; } c[] = {
        { "", 8, 0 }, { "stereo", 8, 0 }, { "auto", 2, 0 }, { "auto", 6, 2 }, { "5.1", 2, 2 } };
    for (int i = 0; i < 5; i++) {
        MCPXAPUState *d;                    /* as the runtime starts it */
        xbox_kernel_set_audio_flags(0);
        speakers(c[i].set, c[i].device);
        set("RECOMP_AUDIO_WAV", "apu_speakers.wav");
        d = mcpx_apu_init_standalone(g_apu_ram_ptr);
        flags = 99;
        xbox_ExQueryNonVolatileSetting(9 /* XC_AUDIO */, &type, &flags, 4, &len);
        CHECK(flags == c[i].want, "RECOMP_AUDIO_SPEAKERS=%s on %d channels: XC_AUDIO %lu",
              c[i].set, c[i].device, (unsigned long)flags);
        mcpx_apu_shutdown(d);
        f = fopen("apu_speakers.wav", "rb");
        CHECK(f && fread(h, 1, 44, f) == 44 && h[22] == apu_speakers_channels(),
              "RECOMP_AUDIO_SPEAKERS=%s on %d channels: %d in the recording",
              c[i].set, c[i].device, f ? h[22] : 0);
        if (f) fclose(f);
        remove("apu_speakers.wav");
    }
}

int main(void)
{
    uint8_t *ram = (uint8_t *)calloc(1, 0x400000);
    apu = (MCPXAPUState *)calloc(1, sizeof(*apu));
    if (!ram || !apu) return 2;
    g_apu_ram_ptr = ram;

    route_effects_to_the_front();
    route_a_stereo_voice_in_all_speakers();
    fold_every_bin();
    the_bass_is_bass();
    too_loud_is_clipped();
    period_reaches_the_device();
    the_title_finds_a_surround_console();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("PASS: every bin plays on its own speaker, on two and on six.");
    return 0;
}
