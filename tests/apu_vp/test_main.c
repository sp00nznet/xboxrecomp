/* The voice processor against a small fake guest RAM.
 *
 * apu_vp.c is compiled into this file so its static helpers can be called
 * directly. Each check below fails on the code it was written for:
 *   - adpcm_*: the decode buffers held two 36-byte blocks' worth, so a
 *     wider samples-per-block value overran them on the stack (a mono
 *     voice already at two).
 *   - voice_lock_*: VOICE_LOCK took d->lock, which the frame thread holds for
 *     a whole frame of voices, so a title's lock waited out the frame.
 *   - gain_*: a volume change stepped at the frame boundary instead of
 *     ramping across the frame.
 *   - mono_hrtf_*: a mono 3D voice was filtered into two HRTF channels, but
 *     the bin mixer still selected channels using the one-channel source
 *     format and copied the left result into every bin.
 *   - voice_fields_*: voice_set_mask was a plain read-modify-write, so the
 *     frame thread's envelope write could put back a VOICE_OFF's active bit.
 *   - idle_traps_*: each frame trapped on the first idle voice in the list,
 *     so one the title left listed hid every idle voice behind it.
 *   - ssl_*: a stream voice stayed on an empty segment list for good and
 *     replayed a list it had played (RECOMP_APU_SSL_ADVANCE).
 *   - fe_methods_*: the title's methods ran while the front end was trapped
 *     on an idle voice, beside the ISR taking that voice out of its list.
 *   - self_linked_*: an idle voice the ISR had linked to itself but left
 *     reachable took every trap, and the idle voices after it never got one.
 *   - resample_*: the resampler only interpolated linearly, which leaves
 *     the source's images in the output (RECOMP_APU_RESAMPLER=sinc).
 *
 * Run with: ctest --test-dir <build> */
#include "../../src/apu/apu_vp.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Symbols the VP takes from the rest of the APU. */
MCPXAPUState *g_state;
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
uint8_t *g_apu_ram_ptr;

#define RAM_SIZE   0x100000u
#define VOICE_BASE 0x10000u   /* NV_PAPU_VPVADDR */
#define SGE_BASE   0x20000u   /* NV_PAPU_VPSGEADDR */
#define DATA_BASE  0x30000u   /* what SGE entry 0 names */

static uint8_t *s_ram;
static int s_failures;

uint8_t *mcpx_apu_phys(uint64_t addr)
{
    if (addr >= RAM_SIZE) {
        fprintf(stderr, "FAIL: guest access at 0x%llX is outside the fake RAM\n",
                (unsigned long long)addr);
        exit(1);
    }
    return s_ram + addr;
}

const char *mcpx_apu_phys_class(uint64_t addr) { (void)addr; return "fake"; }
int apu_env_on(const char *name) { (void)name; return 0; }
ApuIrqStats apu_irq_stats;

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_failures++; } } while (0)

static void set_voice_reg(uint16_t v, uint32_t reg, uint32_t value)
{
    memcpy(s_ram + VOICE_BASE + v * NV_PAVS_SIZE + reg, &value, 4);
}

/* Voice 0: an ADPCM mono buffer voice whose block holds `blocks` * 36 bytes,
 * the data read through SGE entries 0 and 1. */
static void setup_adpcm_voice(MCPXAPUState *d, unsigned blocks)
{
    uint32_t fmt = (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM << 30) |
                   (((blocks - 1) & 0x1F) << 16);
    uint32_t sge[4] = { DATA_BASE, 0, DATA_BASE + 0x1000u, 0 };

    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    memcpy(s_ram + SGE_BASE, sge, sizeof(sge));
    set_voice_reg(0, NV_PAVS_VOICE_CFG_FMT, fmt);
    set_voice_reg(0, NV_PAVS_VOICE_PAR_NEXT, 0x1000);         /* EBO */

    /* A block header (predictor 0, step index 20) and varied nibbles. */
    s_ram[DATA_BASE + 2] = 20;
    for (unsigned i = 4; i < 36u * blocks; i++)
        s_ram[DATA_BASE + i] = (uint8_t)(i * 37u + 11u);
}

static void adpcm_wide_block_decodes(void)
{
    static MCPXAPUState d;
    float samples[NUM_SAMPLES_PER_FRAME][2];
    int16_t expect[65 * ADPCM_MAX_BLOCKS * 2];

    for (unsigned blocks = 1; blocks <= ADPCM_MAX_BLOCKS; blocks++) {
        setup_adpcm_voice(&d, blocks);
        adpcm_decode_block(expect, s_ram + DATA_BASE, 36u * blocks, 1);
        memset(samples, 0, sizeof(samples));
        int n = voice_get_samples(&d, 0, samples, NUM_SAMPLES_PER_FRAME);
        CHECK(n == NUM_SAMPLES_PER_FRAME, "%u blocks: %d samples", blocks, n);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            if (samples[i][0] != int16_to_float(expect[i])) {
                CHECK(0, "%u blocks: sample %d is %f, decoder says %f",
                      blocks, i, samples[i][0], int16_to_float(expect[i]));
                break;
            }
    }
}

static void adpcm_whole_field_fits(void)
{
    /* samples-per-block is 5 bits plus one: the buffers hold every value
     * the descriptor can name, so adpcm_wide_block_decodes covers them all
     * and no voice is ever refused. */
    CHECK(ADPCM_MAX_BLOCKS >= 0x1F + 1, "ADPCM_MAX_BLOCKS %d < 32", ADPCM_MAX_BLOCKS);
}

static MCPXAPUState s_lock_d;
static volatile LONG s_lock_done;

static DWORD WINAPI lock_voice_3(LPVOID arg)
{
    (void)arg;
    voice_lock(&s_lock_d, 3, true);
    InterlockedExchange(&s_lock_done, 1);
    return 0;
}

static int lock_finishes_within(DWORD ms)
{
    HANDLE t;
    DWORD r;

    InterlockedExchange(&s_lock_done, 0);
    t = CreateThread(NULL, 0, lock_voice_3, NULL, 0, NULL);
    r = WaitForSingleObject(t, ms);
    CloseHandle(t);
    return r == WAIT_OBJECT_0 && s_lock_done;
}

static void voice_lock_waits_only_for_its_voice(void)
{
    MCPXAPUState *d = &s_lock_d;
    HANDLE t;

    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);

    /* The frame thread holds d->lock for a whole frame of voices. */
    qemu_mutex_lock(&d->lock);
    CHECK(lock_finishes_within(1000),
          "VOICE_LOCK waited for d->lock, which the frame holds");
    qemu_mutex_unlock(&d->lock);
    CHECK(is_voice_locked(d, 3), "voice 3 is not locked");
    CHECK(!is_voice_locked(d, 4), "voice 4 is locked");

    /* While the processor mixes voice 3, a lock on it waits for that. */
    voice_lock(d, 3, false);
    voice_spin_lock(d, 3);
    InterlockedExchange(&s_lock_done, 0);
    t = CreateThread(NULL, 0, lock_voice_3, NULL, 0, NULL);
    CHECK(WaitForSingleObject(t, 200) == WAIT_TIMEOUT,
          "VOICE_LOCK did not wait while voice 3 was being mixed");
    voice_spin_unlock(d, 3);
    CHECK(WaitForSingleObject(t, 1000) == WAIT_OBJECT_0,
          "VOICE_LOCK did not finish once voice 3 was mixed");
    CloseHandle(t);
    CHECK(is_voice_locked(d, 3), "voice 3 is not locked");
}

/* Voice 100 (not 3D, so no HRTF) in multipass mode: its input is mixbin 20,
 * held at 1.0, and only bin 1 is audible. Full volume for a frame, then
 * silent: the second frame must fall from the first's level to nothing. */
static void gain_ramps_across_a_frame(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 100;
    const uint32_t vola_silent = 0xFFFFFFFFu;  /* every volume 0xFFF: off */
    const uint32_t vola_full = vola_silent & ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);  /* envelopes off: 1.0 */
    set_voice_reg(v, NV_PAVS_VOICE_CFG_VBIN, 1);              /* V0BIN = 1 */
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mixbins[20][i] = 1.0f;

    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_full);
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (mixbins[1][i] != 1.0f) {
            CHECK(0, "frame 1 sample %d is %f, expected the voice's level 1.0",
                  i, mixbins[1][i]);
            break;
        }

    memset(mixbins[1], 0, sizeof(mixbins[1]));
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_silent);
    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float expect = 1.0f - (float)(i + 1) / NUM_SAMPLES_PER_FRAME;
        if (fabsf(mixbins[1][i] - expect) > 1e-6f) {
            CHECK(0, "frame 2 sample %d is %f, expected the ramp's %f",
                  i, mixbins[1][i], expect);
            break;
        }
    }
}

static void mono_hrtf_keeps_binaural_channels(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v = 0;
    const uint32_t vola_binaural =
        0xFFFFFFFFu &
        ~NV_PAVS_VOICE_TAR_VOLA_VOLUME0 &
        ~NV_PAVS_VOICE_TAR_VOLA_VOLUME1;
    HrtfFilter *hrtf;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    memset(mixbins, 0, sizeof(mixbins));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.vp.hrtf_submix[0] = 6;
    d.vp.hrtf_submix[1] = 7;
    d.vp.hrtf_submix[2] = 8;
    d.vp.hrtf_submix[3] = 9;

    set_voice_reg(v, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (20u << 16));
    set_voice_reg(v, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    set_voice_reg(v, NV_PAVS_VOICE_CFG_HRTF_TARGET, 0);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLA, vola_binaural);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
    set_voice_reg(v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mixbins[20][i] = 1.0f;

    hrtf = &d.vp.filters[v].hrtf;
    hrtf->ch[0].hrir_coeff_cur[0] = 1.0f;
    hrtf->ch[0].hrir_coeff_tar[0] = 1.0f;
    hrtf->ch[1].hrir_coeff_cur[0] = -1.0f;
    hrtf->ch[1].hrir_coeff_tar[0] = -1.0f;

    voice_process(&d, mixbins, d.vp.sample_buf, v, 0);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        if (fabsf(mixbins[6][i] - 1.0f) > 1e-6f ||
            fabsf(mixbins[7][i] + 1.0f) > 1e-6f) {
            CHECK(0,
                  "mono HRTF sample %d routed left/right as %f/%f, expected 1/-1",
                  i, mixbins[6][i], mixbins[7][i]);
            break;
        }
    }
}

/* voice_set_mask from two threads on two fields of one word, as the frame
 * thread's envelope and a title's VOICE_OFF share PAR_STATE: each thread
 * counts its own half up, so a write that puts back the other half's old
 * value shows as a count that comes up short. */
#define FIELD_RACE_N 300000
static MCPXAPUState s_race_d;
static volatile LONG s_race_go;

static DWORD WINAPI field_race_thread(LPVOID arg)
{
    uint32_t mask = (uint32_t)(uintptr_t)arg;
    while (!s_race_go)
        ;
    for (int i = 0; i < FIELD_RACE_N; i++) {
        uint32_t n = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, mask);
        voice_set_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, mask, (n + 1) & 0xFFFF);
    }
    return 0;
}

static void voice_fields_survive_concurrent_writes(void)
{
    HANDLE t[2];

    memset(s_ram, 0, RAM_SIZE);
    memset(&s_race_d, 0, sizeof(s_race_d));
    s_race_d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    s_race_go = 0;
    t[0] = CreateThread(NULL, 0, field_race_thread, (LPVOID)(uintptr_t)0x0000FFFFu, 0, NULL);
    t[1] = CreateThread(NULL, 0, field_race_thread, (LPVOID)(uintptr_t)0xFFFF0000u, 0, NULL);
    InterlockedExchange(&s_race_go, 1);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    CloseHandle(t[0]);
    CloseHandle(t[1]);

    uint32_t lo = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, 0x0000FFFFu);
    uint32_t hi = voice_get_mask(&s_race_d, 5, NV_PAVS_VOICE_PAR_STATE, 0xFFFF0000u);
    CHECK(lo == (FIELD_RACE_N & 0xFFFF) && hi == (FIELD_RACE_N & 0xFFFF),
          "a field write lost the other field's update: low %u, high %u, expected %u each",
          lo, hi, FIELD_RACE_N & 0xFFFF);
}

/* Two idle voices left listed (0xF2 then 0xF4, as DirectSound leaves a
 * stopped two-voice stream until its last voice's notice): the front end
 * traps on one per frame, and the ISR resumes it between frames. Each must
 * get its turn; starting from the list head every frame, 0xF4 never did. */
static void idle_traps_take_turns(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    static const uint16_t expect[4] = { 0xF2, 0xF4, 0xF2, 0xF4 };

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL2D] = 0xF2;
    d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    d.vp.idle_trap_last = 0xFFFF;
    voice_set_mask(&d, 0xF2, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xF4);
    voice_set_mask(&d, 0xF4, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);

    for (int f = 0; f < 4; f++) {
        mcpx_apu_vp_frame(&d, mixbins);
        CHECK((d.regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                  == NV_PAPU_FECTL_FEMETHMODE_TRAPPED,
              "frame %d raised no idle-voice trap", f);
        CHECK(d.regs[NV_PAPU_FEDECPARAM] == expect[f],
              "frame %d trapped on voice 0x%X, expected 0x%X",
              f, d.regs[NV_PAPU_FEDECPARAM], expect[f]);
        d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    }
}

/* Stream voice 1: 16-bit mono, persistent, lists A (page 0) and B (page 1)
 * of one 32-sample segment each. A segment's samples all hold its tag, so
 * the level tells which segment played. */
#define SSL_BASE 0x40000u
static void ssl_segment(unsigned page, unsigned slot, int16_t tag)
{
    uint32_t at = DATA_BASE + slot * 0x100u;
    uint32_t desc[2] = { at, NUM_SAMPLES_PER_FRAME
                             | (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 16) };
    for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        memcpy(s_ram + at + i * 2, &tag, 2);
    memcpy(s_ram + SSL_BASE + page * 8, desc, sizeof(desc));
}

static float ssl_frame(MCPXAPUState *d)
{
    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));
    return voice_get_samples(d, 1, samples, NUM_SAMPLES_PER_FRAME) > 0
         ? samples[0][0] * 32768.0f : 0.0f;
}

static void ssl_set(MCPXAPUState *d, int list, unsigned base, unsigned count)
{
    d->regs[NV_PAPU_FECV] = 1;
    fe_method(d, list ? NV1BA0_PIO_SET_VOICE_SSL_B : NV1BA0_PIO_SET_VOICE_SSL_A,
              (base << 8) | count);
}

/* What DirectSound does when the packet after list B comes late: B plays
 * out with A empty, and the next packet goes in B, the list that finished.
 * The voice must go on to it through the empty A, and must not replay a
 * list it has played. */
static void ssl_empty_list_passes_on(void)
{
    static MCPXAPUState d;

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_VPSSLADDR] = SSL_BASE;
    set_voice_reg(1, NV_PAVS_VOICE_CFG_FMT,
                  NV_PAVS_VOICE_CFG_FMT_DATA_TYPE | NV_PAVS_VOICE_CFG_FMT_PERSIST
                  | (NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28)
                  | ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30));
    ssl_segment(0, 0, 100);
    ssl_segment(1, 1, 200);
    ssl_set(&d, 0, 0, 1);
    ssl_set(&d, 1, 1, 1);

    s_ssl_advance = 1;
    CHECK(ssl_frame(&d) == 100.0f, "list A did not play first");
    CHECK(ssl_frame(&d) == 200.0f, "list B did not play second");
    CHECK(ssl_frame(&d) == 0.0f, "a played list A was replayed");
    CHECK(ssl_frame(&d) == 0.0f, "a played list was replayed");

    ssl_segment(2, 2, 300);             /* the late packet, in list B */
    ssl_set(&d, 1, 2, 1);
    CHECK(ssl_frame(&d) == 300.0f, "the voice stayed on the empty list A");
    CHECK(ssl_frame(&d) == 0.0f, "the late packet was replayed");

    /* xemu's rule, kept as the default: on the empty list for good. */
    memset(&d.vp.ssl, 0, sizeof(d.vp.ssl));
    s_ssl_advance = 0;
    ssl_set(&d, 0, 0, 1);
    ssl_set(&d, 1, 1, 1);
    ssl_frame(&d); ssl_frame(&d);
    ssl_set(&d, 0, 0, 0);
    ssl_set(&d, 1, 2, 1);
    CHECK(ssl_frame(&d) == 0.0f && ssl_frame(&d) == 0.0f,
          "default: the voice left the empty list");
}

/* While the front end is trapped, the hardware decodes no method: the
 * title's wait in the PIO FIFO and run, in order, once the ISR resumes it.
 * Run at once, they raced the ISR's unlinking of the trapped voice (JSRF lost
 * a VOICE_ON's voice that way, and with it its level music). */
static void fe_methods_wait_while_trapped(void)
{
    static MCPXAPUState d;

    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 3, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "a method did not run on a running front end");

    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 6, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 7, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3 && d.regs[NV_PAPU_FEAV] == 0,
          "a method ran while the front end was trapped (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);

    /* A FECTL write that leaves it trapped runs nothing. */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "the queue ran while still trapped");

    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 7 && d.regs[NV_PAPU_FEAV] == 6,
          "the queued methods did not run in order on resume (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 9, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 9, "a method after the resume did not run at once");

    /* The ISR's FECTL write stores "running" before mcpx_apu_fe_resumed
     * takes the lock. A method from another thread in between must not run
     * ahead of the ones still queued: it drains them first. */
    d.regs[NV_PAPU_FEAV] = 0;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 11, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 12, 4);
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* resumed, not yet drained */
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 13, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 13 && d.regs[NV_PAPU_FEAV] == 12,
          "a method between the resume and the drain ran ahead of the queue"
          " (FECV %u, FEAV %u)", d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);
    mcpx_apu_fe_resumed(&d);                              /* the late drain */
    CHECK(d.regs[NV_PAPU_FECV] == 13,
          "the late drain replayed methods already run (FECV %u)",
          d.regs[NV_PAPU_FECV]);
}

/* 2D list 0x13 -> 0x17 -> 0x17 (the ISR linked 0x17 to itself to take it
 * out, but 0x13 still points at it), then the 3D list's idle 0x20. All idle;
 * 0x13 trapped last. 0x17 must be cut out and the trap go to 0x20, not to
 * 0x17 again, which is what left JSRF's DirectSound waiting on 0x20 for good. */
static void self_linked_idle_voice_is_cut_out(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL2D] = 0x13;
    d.regs[NV_PAPU_TVL3D] = 0x20;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    d.vp.idle_trap_last = 0x13;
    voice_set_mask(&d, 0x13, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0x17);
    voice_set_mask(&d, 0x17, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0x17);
    voice_set_mask(&d, 0x20, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);

    mcpx_apu_vp_frame(&d, mixbins);
    CHECK((d.regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
              == NV_PAPU_FECTL_FEMETHMODE_TRAPPED, "no idle-voice trap");
    CHECK(d.regs[NV_PAPU_FEDECPARAM] == 0x20,
          "trapped on voice 0x%X, expected 0x20 behind the self-linked 0x17",
          d.regs[NV_PAPU_FEDECPARAM]);
    CHECK(voice_get_mask(&d, 0x13, NV_PAVS_VOICE_TAR_PITCH_LINK,
                         NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE) == 0xFFFF,
          "0x13 still links to the self-linked 0x17");
}

/* Resampler checks. Voice 0 plays one second of 44.1 kHz mono S16 PCM from
 * a buffer (no loop) through voice_resample, RS_N output frames a call, and
 * the output is measured with a Hann-windowed single-bin DFT. */
#define RS_SRC_RATE   44100
#define RS_DATA_BASE  0x80000u
#define RS_N          NUM_SAMPLES_PER_FRAME
#define RS_FRAMES     600
#define RS_SKIP       4          /* calls left out of the measurement */

static void rs_setup_voice(MCPXAPUState *d, double hz, double amp)
{
    const uint32_t fmt =
        ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
        ((uint32_t)NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28);
    const unsigned pages = (RS_SRC_RATE * 2 + 0xFFF) / 0x1000;

    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    for (unsigned p = 0; p < pages; p++) {
        uint32_t e[2] = { RS_DATA_BASE + p * 0x1000u, 0 };
        memcpy(s_ram + SGE_BASE + p * 8, e, sizeof(e));
    }
    set_voice_reg(0, NV_PAVS_VOICE_CFG_FMT, fmt);
    set_voice_reg(0, NV_PAVS_VOICE_PAR_NEXT, RS_SRC_RATE - 1);   /* EBO */
    set_voice_reg(0, NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    for (int i = 0; i < RS_SRC_RATE; i++) {
        int16_t s = (int16_t)lrint(amp * 32767.0 *
                                   sin(2.0 * M_PI * hz * i / RS_SRC_RATE));
        memcpy(s_ram + RS_DATA_BASE + i * 2, &s, 2);
    }
}

/* Plays voice 0 at `rate` (out/src) into out[], RS_FRAMES calls of RS_N;
 * returns the frames made. */
static int rs_run(MCPXAPUState *d, float rate, float (*out)[2])
{
    int total = 0;
    for (int f = 0; f < RS_FRAMES; f++) {
        int n = voice_resample(d, 0, &out[total], RS_N, rate);
        if (n < 0) break;
        total += n;
    }
    return total;
}

/* Level of `hz` in out[RS_SKIP * RS_N, total) at 48 kHz, in dB full scale
 * (a full-scale sine reads 0). */
static double rs_level_db(float (*out)[2], int total, double hz)
{
    double re = 0.0, im = 0.0, wsum = 0.0;
    int first = RS_SKIP * RS_N, n = total - first;
    for (int i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2.0 * M_PI * i / (n - 1));
        double ph = 2.0 * M_PI * hz * i / 48000.0;
        re += w * out[first + i][0] * cos(ph);
        im -= w * out[first + i][0] * sin(ph);
        wsum += w;
    }
    return 20.0 * log10(2.0 * sqrt(re * re + im * im) / wsum + 1e-12);
}

static float s_rs_out[RS_FRAMES * RS_N][2];

/* A 15 kHz tone in 44.1 kHz material at the 48 kHz frame rate: its image at
 * 29.1 kHz folds back to 18.9 kHz. Linear interpolation leaves that alias
 * about 15 dB down and the tone itself 3.4 dB down; the sinc must keep the
 * tone within 0.5 dB and the alias below -60 dB. */
static void resample_sinc_rejects_images(void)
{
    static MCPXAPUState d;
    const float rate = 48000.0f / RS_SRC_RATE;
    int total;
    double tone, alias;

    rs_setup_voice(&d, 15000.0, 1.0);
    s_rs_sinc = 1;
    total = rs_run(&d, rate, s_rs_out);
    s_rs_sinc = -1;
    tone = rs_level_db(s_rs_out, total, 15000.0);
    alias = rs_level_db(s_rs_out, total, 48000.0 - (RS_SRC_RATE - 15000.0));
    CHECK(total == RS_FRAMES * RS_N, "made %d frames, expected %d",
          total, RS_FRAMES * RS_N);
    CHECK(fabs(tone) < 0.5, "15 kHz tone at %.2f dB, expected 0 +-0.5", tone);
    CHECK(alias < -60.0, "18.9 kHz alias at %.1f dB, expected below -60", alias);
}

/* A voice pitched up (rate 0.5 of 44.1 -> 48 kHz: a step of 1.84) plays an
 * 18 kHz source tone at 36 kHz, past the output's Nyquist, where it folds
 * to 12 kHz. The stretched kernel must remove it (linear: about -3 dB); a
 * 4 kHz tone, played at 8 kHz, must pass within 0.5 dB. */
static void resample_sinc_pitched_up(void)
{
    static MCPXAPUState d;
    const float rate = 0.5f * 48000.0f / RS_SRC_RATE;
    double alias, tone;

    s_rs_sinc = 1;
    rs_setup_voice(&d, 18000.0, 1.0);
    alias = rs_level_db(s_rs_out, rs_run(&d, rate, s_rs_out), 12000.0);
    rs_setup_voice(&d, 4000.0, 1.0);
    tone = rs_level_db(s_rs_out, rs_run(&d, rate, s_rs_out), 8000.0);
    s_rs_sinc = -1;
    CHECK(alias < -50.0, "pitched-up alias at %.1f dB, expected below -50", alias);
    CHECK(fabs(tone) < 0.5, "pitched-up 8 kHz tone at %.2f dB, expected 0 +-0.5",
          tone);
}

/* Both paths fetch exactly the source the outputs step past: over the run
 * the buffer offset (frames consumed) is 1 + (outputs - 1) * step to within
 * one frame. Over-reading a frame a call played music 3 % fast. */
static void resample_consumes_at_the_rate(void)
{
    static MCPXAPUState d;
    const float rates[3] = { 48000.0f / RS_SRC_RATE, 1.0f, 0.5f };
    for (int mode = 0; mode < 2; mode++) {
        for (int r = 0; r < 3; r++) {
            int total;
            uint32_t cbo;
            double expect;

            rs_setup_voice(&d, 1000.0, 0.5);
            s_rs_sinc = mode;
            total = rs_run(&d, rates[r], s_rs_out);
            s_rs_sinc = -1;
            cbo = voice_get_mask(&d, 0, NV_PAVS_VOICE_PAR_OFFSET,
                                 NV_PAVS_VOICE_PAR_OFFSET_CBO);
            expect = 1.0 + (total - 1) / (double)rates[r];
            CHECK(fabs((double)cbo - expect) <= 1.0,
                  "%s at rate %.3f: consumed %u frames for %d outputs, "
                  "expected %.1f", mode ? "sinc" : "linear", rates[r],
                  cbo, total, expect);
        }
    }
}

/* At the source rate the sinc kernel is the identity: every output is the
 * source frame RS_SINC_RING / 2 - 1 frames back. */
static void resample_sinc_unity_is_exact(void)
{
    static MCPXAPUState d;
    const int delay = RS_SINC_RING / 2 - 1;
    int total;

    rs_setup_voice(&d, 1234.0, 0.7);
    s_rs_sinc = 1;
    total = rs_run(&d, 1.0f, s_rs_out);
    s_rs_sinc = -1;
    for (int i = delay; i < total; i++) {
        int16_t s;
        memcpy(&s, s_ram + RS_DATA_BASE + (i - delay) * 2, 2);
        if (fabsf(s_rs_out[i][0] - int16_to_float(s)) > 1e-6f) {
            CHECK(0, "unity output %d is %f, source %f", i, s_rs_out[i][0],
                  int16_to_float(s));
            break;
        }
    }
}

/* A voice's history goes with it: after voice_reset_filters a silent voice
 * in the same slot plays silence, not the tail of the last one's sound. */
static void resample_reset_clears_history(void)
{
    static MCPXAPUState d;
    const float rate = 48000.0f / RS_SRC_RATE;
    int bad = 0;

    rs_setup_voice(&d, 3000.0, 1.0);
    s_rs_sinc = 1;
    rs_run(&d, rate, s_rs_out);
    voice_reset_filters(&d, 0);
    memset(s_ram + RS_DATA_BASE, 0, RS_SRC_RATE * 2);
    set_voice_reg(0, NV_PAVS_VOICE_PAR_OFFSET, 0);               /* CBO 0 */
    for (int i = 0; i < 4 && !bad; i++) {
        float out[RS_N][2];
        int n;
        memset(out, 0, sizeof(out));
        n = voice_resample(&d, 0, out, RS_N, rate);
        for (int k = 0; k < n && !bad; k++)
            if (out[k][0] != 0.0f || out[k][1] != 0.0f) {
                CHECK(0, "call %d output %d after a reset is %f/%f", i, k,
                      out[k][0], out[k][1]);
                bad = 1;
            }
    }
    s_rs_sinc = -1;
}

int main(void)
{
    s_ram = (uint8_t *)calloc(1, RAM_SIZE);
    if (!s_ram) return 2;

    voice_lock_waits_only_for_its_voice();
    adpcm_wide_block_decodes();
    adpcm_whole_field_fits();
    gain_ramps_across_a_frame();
    mono_hrtf_keeps_binaural_channels();
    voice_fields_survive_concurrent_writes();
    idle_traps_take_turns();
    ssl_empty_list_passes_on();
    fe_methods_wait_while_trapped();
    self_linked_idle_voice_is_cut_out();
    resample_sinc_rejects_images();
    resample_sinc_pitched_up();
    resample_consumes_at_the_rate();
    resample_sinc_unity_is_exact();
    resample_reset_clears_history();

    free(s_ram);
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: every ADPCM block count the descriptor can name decodes, "
         "VOICE_LOCK waits only for its own voice, and volume "
         "changes ramp across a frame; mono HRTF keeps both output channels; "
         "voice fields survive concurrent writes; "
         "idle-voice traps take turns; "
         "a stream voice passes through an empty segment list; "
         "methods wait while the front end is trapped; "
         "a self-linked idle voice is cut out of its list; "
         "the sinc resampler rejects images, keeps the passband, consumes "
         "at the pitch's rate and forgets a reset voice.");
    return 0;
}
