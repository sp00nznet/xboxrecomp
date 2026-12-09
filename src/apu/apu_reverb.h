/*
 * I3DL2 reverb of the XDK DirectSound effects image, as a host-side model.
 *
 * The MCPX GP is a DSP56300 that runs the DirectSound effects image
 * (dsstdfx.bin). Its first effect is the I3DL2 listener reverb: it reads
 * mixbin 10 (DSMIXBIN_I3DL2) and adds its output to mixbins 6..9. This file
 * does that work in C instead of emulating the DSP. It reads the reverb's
 * parameters the same way the DSP does: as the X-memory state words that
 * DirectSound copies through the GP command doorbell.
 *
 * Written from a description of the program's signal flow (14 delay lines,
 * 31 taps, one-pole filters, a 24 kHz inner rate). No DSP code is
 * included. The model runs only when the loaded program hashes to the one it
 * was written from (apu_reverb_code_matches).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef APU_REVERB_H
#define APU_REVERB_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APU_REVERB_FRAME        32      /* samples per APU frame, 48 kHz */
#define APU_REVERB_IN_BIN       10      /* DSMIXBIN_I3DL2 */
#define APU_REVERB_OUT_BIN      6       /* outputs go to bins 6..9 */
#define APU_REVERB_OUT_CHANNELS 4

/* The program's P-memory range the signature covers, and where DirectSound
 * stages it in GP scratch (P word n at scratch byte 4n). */
#define APU_REVERB_CODE_FIRST   0x206u
#define APU_REVERB_CODE_WORDS   0x4BAu
/* State word N is X:(0x80 + N). Words past this are not used here. */
#define APU_REVERB_WORDS        530u

typedef struct ApuReverb ApuReverb;

ApuReverb *apu_reverb_new(void);
void apu_reverb_free(ApuReverb *r);

/* 1 when code[0..APU_REVERB_CODE_WORDS) (24-bit words of P:0x206..) is the
 * program this model was written from. */
int apu_reverb_code_matches(const uint32_t *code, unsigned nwords);

/* State words N = first .. first+n-1, as a GP state-copy command writes
 * them (24-bit, low bits of each dword). Indices past the model's range are
 * ignored. */
void apu_reverb_write_words(ApuReverb *r, unsigned first,
                            const uint32_t *words, unsigned n);

/* 1 once a full state block has been written (the image-load command). */
int apu_reverb_loaded(const ApuReverb *r);

/* State word n as the DSP holds it now: what was written, plus what the
 * program itself changes (flag word 4, the line bases in words 42..68).
 * DirectSound reads words 0..69 back from GP X memory before every change. */
uint32_t apu_reverb_word(const ApuReverb *r, unsigned n);
#define APU_REVERB_LIVE_FIRST 4u
#define APU_REVERB_LIVE_LAST  69u

/* Output gains the title last set, as linear factors: the strongest of the
 * four reflection gains and the two reverb gains. All 0 = the title turned
 * the reverb off (I3DL2 levels of -10000 mB). */
void apu_reverb_gains(const ApuReverb *r, float *reflections, float *reverb);

/* Sums of squares of the input (bin 10) and of the output (all channels)
 * since the last call, and the frames they cover; resets them. */
void apu_reverb_take_levels(ApuReverb *r, double *in_sq, double *out_sq,
                            unsigned *frames);

/* One APU frame: reads in[32] (mixbin 10) and ADDS the reverb into
 * out[0..3] (mixbins 6..9), 32 samples each. Does nothing until loaded. */
void apu_reverb_frame(ApuReverb *r, const float *in, float *const out[4]);

#ifdef __cplusplus
}
#endif

#endif
