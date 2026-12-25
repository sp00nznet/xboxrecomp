/*
 * MCPX APU Audio Emulation - Public API
 *
 * Extracted from xemu (LGPL v2+), adapted for standalone use.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MCPXAPUState MCPXAPUState;

/* Initialize the APU emulation.
 * ram_ptr: pointer to the base of Xbox physical RAM (64MB).
 * Returns the APU state, or NULL on failure. */
MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);

/* Shut down and free the APU state. */
void mcpx_apu_shutdown(MCPXAPUState *d);
/* The voice processor's powf (pitch rate, envelopes, volume, filter). The
 * rate and the envelope state land in guest-visible voice memory, so two
 * hosts of one netplay session must compute them alike: the portable float
 * mode (portable_math.c) installs musl-based pow here. NULL: the host's
 * powf, stock. */
void apu_vp_set_powf(float (*fn)(float base, float exp));

/* MMIO read from APU register space (addr is offset from 0xFE800000). */
uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size);

/* MMIO write to APU register space (addr is offset from 0xFE800000). */
void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size);

/* RECOMP_APU_FAULT_BENCH: time n trapped reads of PIO_FREE through the page
 * fault + VEH + decoder path; prints one line, returns us per access (0 if
 * not run). Windows x86-64 only (apu_mmio_hook.c). */
double apu_hook_fault_bench(unsigned n);

/* RECOMP_APU_TRACE: start the periodic access-rate reporter (no-op when the
 * variable is unset, or off Windows). */
void apu_hook_trace_start(void);

/* One APU register access made without a fault: generated code calls these
 * (through xbox_MmioRead/xbox_MmioWrite) for a mov at a constant address in
 * the trapped window. Same model path, size handling and RECOMP_APU_TRACE
 * tallies as the fault handlers; off is from 0xFE800000, size 1, 2 or 4. The
 * caller has checked g_apu_state. */
uint32_t apu_hook_direct_rd(uint32_t off, int size);
void apu_hook_direct_wr(uint32_t off, uint32_t v, int size);

/* Play a 440Hz test tone through the APU pipeline to verify audio output.
 * Directly programs a voice without going through DirectSound. */
void mcpx_apu_play_test_tone(MCPXAPUState *d);
/* Silence at the device only: the mix, its pacing and the RECOMP_AUDIO_WAV
 * tap go on as usual. RECOMP_MUTE=1 sets it at start; a port can also use
 * it (say, while its window is in the background). */
void mcpx_apu_set_device_muted(int on);

/* Deterministic mode only (a netplay session, a det replay): frames held
 * because the sequencer read off after rendering, and holds that ran out
 * into lightweight frames (mcpx_apu_frame_kind). Both decide guest-visible
 * APU state, so two peers of a session must count the same. */
void mcpx_apu_det_seq_counts(unsigned *held, unsigned *expired);

/* ============================================================
 * Software mixer - DirectSound buffer bridge
 *
 * DirectSound buffers register here. The APU frame thread
 * mixes active buffers directly into the waveOut output,
 * bypassing the VP hardware voice pipeline.
 * ============================================================ */

#define APU_MIXER_MAX_VOICES 64

typedef struct APUMixerVoice {
    volatile int     active;       /* 1 = playing, 0 = stopped */
    volatile int     looping;      /* 1 = loop, 0 = one-shot */
    const int16_t   *pcm_data;     /* Pointer to 16-bit PCM samples */
    uint32_t         pcm_bytes;    /* Total buffer size in bytes */
    uint32_t         num_channels;  /* 1=mono, 2=stereo */
    uint32_t         sample_rate;   /* e.g. 22050, 44100, 48000 */
    uint64_t         play_offset; /* Source frame position, 16 fractional bits */
    float            volume;       /* 0.0 to 1.0 */
} APUMixerVoice;

/* Allocate a mixer voice slot. Returns slot index or -1 if full. */
int apu_mixer_alloc_voice(void);

/* Free a mixer voice slot. */
void apu_mixer_free_voice(int slot);

/* Get pointer to a mixer voice for configuration. */
APUMixerVoice *apu_mixer_get_voice(int slot);

/* Seek in PCM bytes (rounded down to a whole frame). Returns 0 if invalid. */
int apu_mixer_set_position(int slot, uint32_t byte_offset);

/* Snapshot playback state under the mixer lock; output pointers may be NULL. */
void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping);

/* Start/resume or stop playback without changing the current position. */
void apu_mixer_play(int slot, int looping);
void apu_mixer_stop(int slot);

#ifdef __cplusplus
}
#endif
