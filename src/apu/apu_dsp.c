/*
 * MCPX APU DSP (GP/EP) - Stub implementation
 *
 * The DSP Global Processor (GP) and Encode Processor (EP) handle effects
 * processing (reverb, chorus, etc.) and final output encoding. The full
 * DSP is ~3000 lines of DSP56300 emulation code.
 *
 * For initial audio, we bypass the DSP entirely:
 * - VP mixbins are passed directly to the EP output
 * - GP effects processing is skipped
 * - The EP just copies mixbin 0/1 (front L/R) to the monitor buffer
 *
 * This gives us basic voice playback without effects. The DSP can be
 * connected later for reverb, EQ, and other processing.
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "apu_state.h"
#include "apu_reverb.h"
#include "../kernel/xbox_memory_layout.h"   /* the GP window in guest memory */
#include "fpconv.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ── DSP command doorbell acknowledgement ────────────────────────────────
 *
 * DirectSound does not stop at creating the device. It hands the audio DSP a
 * command block in guest RAM, writes a command word, and spins until the DSP
 * writes zero back. On real hardware the GP runs a DSP56300 program that does
 * that. Here the DSP is a passthrough stub, so the word never changes and the
 * title hangs inside DirectSound initialisation -- which on Wreckless gates the
 * entire engine, not just audio.
 *
 * RECOMP_APU_DSP_ACK=<addr>[,<addr>...] clears those guest dwords once per APU
 * frame, which is what "the command completed" looks like to the title.
 *
 * RECOMP_APU_DSP_ACK=auto, the default when the variable is unset, finds the
 * doorbell from what the title programs; "0" or "off" turns the ack off.
 * The XDK DSOUND GP program takes its commands through the first page of
 * the GP's scratch space: a 2 KB command FIFO, then a header whose dword at
 * +0x810 is the doorbell the host writes and the DSP program clears (the
 * DSOUND submit of every XDK title seen spins on <block>+0x810). The
 * scratch pages are what NV_PAPU_GPSADDR's scatter-gather table maps -- 8
 * bytes an entry, the physical page in the first dword, as xemu's apu.c
 * scratch_rw walks it -- so the doorbell is SGE[0] + 0x810 wherever the
 * contiguous allocator put the block. A fixed address moves with allocation
 * order (reserving physical page 0 moved one title's by a page); this does
 * not. Wreckless fits too: its doorbell 0x014F8810 is the first page of the
 * scratch its GPSADDR table (0x01504000) maps, not the table itself, which
 * is where the earlier note here looked.
 *
 * ponytail: this is a handshake acknowledgement, not a DSP. It says every
 * command succeeded instantly and computes nothing, so anything whose *result*
 * the title reads back will still be wrong. The real fix is DSP56300 emulation
 * in the GP/EP; this exists so audio init stops blocking everything behind it.
 */
#define APU_DSP_ACK_MAX 8
#define GP_DOORBELL_OFFSET 0x810u
static uint32_t s_dsp_ack[APU_DSP_ACK_MAX];
static int s_dsp_ack_count = -1;
static int s_dsp_ack_auto;                /* =auto: derive from GPSADDR */
static uint32_t s_dsp_ack_auto_page;      /* the page last reported */
static volatile int s_gp_in_reset;        /* last GPRST write held the GP */

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_APU_DSP_ACK");
    char buf[256], *p, *end;

    s_dsp_ack_count = 0;
    if (!spec || !*spec)
        spec = "auto";                    /* default: derive it */
    if (!strcmp(spec, "0") || !strcmp(spec, "off"))
        return;
    if (!strcmp(spec, "auto")) {
        s_dsp_ack_auto = 1;
        fprintf(stderr, "[APU] DSP doorbell ack: auto (GP scratch page 0"
                        " + 0x%X, from GPSADDR)\n", GP_DOORBELL_OFFSET);
        return;
    }
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf; *p && s_dsp_ack_count < APU_DSP_ACK_MAX; ) {
        unsigned long v = strtoul(p, &end, 0);
        if (end == p)
            break;
        if (v)
            s_dsp_ack[s_dsp_ack_count++] = (uint32_t)v;
        p = (*end == ',') ? end + 1 : end;
    }
    if (s_dsp_ack_count)
        fprintf(stderr, "[APU] DSP doorbell ack: %d address(es), first 0x%08X\n",
                s_dsp_ack_count, s_dsp_ack[0]);
}

/* SUM EVERY MIXBIN THE GUEST ROUTED TO, NOT JUST THE FIRST TWO.
 *
 * Default ON. RECOMP_APU_MIXDOWN_ALL=0 restores the previous two-bin read,
 * because this changes audible output for every title and an escape hatch
 * costs one branch. */
static int mcpx_apu_mixdown_all(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_MIXDOWN_ALL");
        on = (e && *e) ? (atoi(e) != 0) : 1;
    }
    return on;
}

/* GPRST (GP region + 0xFFFC): the GP runs only with both reset bits set, as
 * in xemu's gp_write. Nothing else models the GP, so this is kept for the
 * =auto ack alone. Before the first write the GP counts as running: a title
 * that never touches GPRST keeps its ack. */
void mcpx_apu_dsp_gprst_write(uint32_t val)
{
    const uint32_t run = NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST;
    int held = (val & run) != run;

    if (held != s_gp_in_reset && s_dsp_ack_auto)
        fprintf(stderr, "[APU] GPRST 0x%X: GP %s; DSP doorbell ack %s\n",
                val, held ? "held in reset" : "running",
                held ? "paused" : "resumed");
    s_gp_in_reset = held;
}

/* The doorbell for =auto: SGE[0] of the GP scratch table + 0x810, re-read on
 * every poll, so the slot always lies in the page the table names now. NULL
 * while GPSADDR is unset, the table's first entry names no page, or the GP
 * is held in reset: a title that tears DirectSound down frees the scratch,
 * and a dword cleared there after that would land in whatever reuses the
 * page. */
static uint32_t *dsp_ack_auto_slot(MCPXAPUState *d)
{
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]), page;

    if (!sge || s_gp_in_reset)
        return NULL;
    page = *(const uint32_t *)mcpx_apu_phys(sge);
    if (!page || (page & 0xFFF))
        return NULL;                       /* table not filled in yet */
    if (page != s_dsp_ack_auto_page) {
        s_dsp_ack_auto_page = page;
        fprintf(stderr, "[APU] DSP doorbell: GP scratch SGE table 0x%08X maps"
                        " page 0x%08X (%s); doorbell at physical 0x%08X\n",
                sge, page, mcpx_apu_phys_class(page),
                page + GP_DOORBELL_OFFSET);
    }
    return (uint32_t *)(mcpx_apu_phys(page) + GP_DOORBELL_OFFSET);
}

/* ── I3DL2 reverb (RECOMP_APU_REVERB=1) ─────────────────────────────────
 *
 * The GP is not emulated, so nothing reads mixbin 10 (DSMIXBIN_I3DL2), the
 * listener reverb's send. With the switch on, apu_reverb.c does the reverb
 * of the XDK effects image on the host: it watches the same doorbell the ack
 * clears, checks the program the title loads (command bit 0), takes the
 * state words the title copies (command bit 1), and each frame adds its
 * output to bins 6..9 as the GP program does. Any other program leaves it
 * off. Default off: it changes what every title using the image sounds like.
 * Pair it with RECOMP_APU_MIXDOWN_SENDS=0, where that exists, so bin 10 is
 * not also played dry.
 *
 * GP X memory. DirectSound does not only write the effect state: before
 * every change it reads words 0..69 of it back from the GP's X RAM, which the
 * CPU sees at 0xFE830000 (one 24-bit word per dword), and works from what it
 * reads (line lengths, the flag word). That window is plain guest memory, not
 * trapped (see xbox_memory_layout.c), and nothing wrote it, so DirectSound
 * read zeros: it turned the reverb's four feedback lines off (zero gain) and
 * cleared the "initialised" flag, so every change restarted the reverb. With
 * the switch on, the GP program's own writes land there too: the cleared
 * state on a program load, the words each command copies, and the words the
 * reverb changes as it runs. */
#define GP_CMD_HEADER 0x800u       /* x:0 dest, x:1 code words, x:2 src, x:3 count */
#define GP_XMEM_VA    0xFE830000u  /* GP X RAM as the CPU sees it */
#define GP_XMEM_WORDS (NV_PAPU_GPMIXBUF / 4)    /* X RAM below the mix buffers */
#define GP_STATE_X    0x80u        /* the executive copies state to X:0x80+dst */

static ApuReverb *s_reverb;
static int s_reverb_image_ok;

/* GP X RAM in guest memory; NULL before the memory layout exists. */
static uint32_t *gp_xmem(void)
{
    if (!xbox_GetMemoryBase())
        return NULL;
    return (uint32_t *)((char *)xbox_GetMemoryOffset() + GP_XMEM_VA);
}

static void gp_xmem_set(uint32_t x, uint32_t val)
{
    uint32_t *m = gp_xmem();
    if (m && x < GP_XMEM_WORDS)
        qatomic_set(&m[x], val & 0xFFFFFF);
}

static int mcpx_apu_reverb_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_REVERB");
        on = (e && *e) ? (atoi(e) != 0) : 0;
    }
    return on;
}

/* A dword of GP scratch at byte offset off, through the GPSADDR page table;
 * NULL when that page is not mapped. */
static const uint32_t *gp_scratch_dword(MCPXAPUState *d, uint32_t off)
{
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]);
    uint32_t idx = off >> 12, page;

    if (!sge || (off & 3) || idx > d->regs[NV_PAPU_GPSMAXSGE])
        return NULL;
    page = *(const uint32_t *)mcpx_apu_phys(sge + idx * 8);
    if (!page || (page & 0xFFF))
        return NULL;
    return (const uint32_t *)(mcpx_apu_phys(page) + (off & 0xFFF));
}

static void reverb_doorbell(MCPXAPUState *d, uint32_t cmd)
{
    static uint32_t buf[APU_REVERB_CODE_WORDS > APU_REVERB_WORDS
                        ? APU_REVERB_CODE_WORDS : APU_REVERB_WORDS];
    uint32_t hdr[4];
    unsigned i, n;

    for (i = 0; i < 4; i++) {
        const uint32_t *p = gp_scratch_dword(d, GP_CMD_HEADER + 4 * i);
        if (!p)
            return;
        hdr[i] = *p & 0xFFFFFF;
    }
    if (cmd & 1) {                         /* program load */
        int ok = 1;
        /* the executive clears X:0x80..0xFFF before it copies the state */
        for (i = GP_STATE_X; i < 0x1000; i++)
            gp_xmem_set(i, 0);
        for (i = 0; i < APU_REVERB_CODE_WORDS && ok; i++) {
            const uint32_t *p =
                gp_scratch_dword(d, 4 * (APU_REVERB_CODE_FIRST + i));
            if (p) buf[i] = *p; else ok = 0;
        }
        ok = ok && apu_reverb_code_matches(buf, APU_REVERB_CODE_WORDS);
        if (ok != s_reverb_image_ok || !ok)
            fprintf(stderr, "[APU] reverb: GP program %s\n",
                    ok ? "is the XDK effects image; I3DL2 reverb on"
                       : "not recognised; reverb stays off");
        s_reverb_image_ok = ok;
    }
    if ((cmd & 2) && s_reverb_image_ok) {
        for (i = 0; i < hdr[3] && GP_STATE_X + hdr[0] + i < GP_XMEM_WORDS; i++) {
            const uint32_t *p = gp_scratch_dword(d, hdr[2] + 4 * i);
            if (!p)
                break;
            gp_xmem_set(GP_STATE_X + hdr[0] + i, *p);
        }
    }
    if ((cmd & 2) && s_reverb_image_ok && hdr[0] < APU_REVERB_WORDS) {
        n = hdr[3];
        if (n > APU_REVERB_WORDS - hdr[0])
            n = APU_REVERB_WORDS - hdr[0];
        for (i = 0; i < n; i++) {
            const uint32_t *p = gp_scratch_dword(d, hdr[2] + 4 * i);
            if (!p)
                break;
            buf[i] = *p;
        }
        apu_reverb_write_words(s_reverb, hdr[0], buf, i);
        if (apu_reverb_loaded(s_reverb)) {
            float refl, rev;
            apu_reverb_gains(s_reverb, &refl, &rev);
            /* word 120: gain of the first feedback line's one-pole */
            fprintf(stderr, "[APU] reverb: title set reflections %.3f,"
                            " reverb %.3f, feedback lines %s (%s)\n", refl, rev,
                    apu_reverb_word(s_reverb, 120) ? "on" : "off",
                    refl > 0.0f || rev > 0.0f ? "active" : "silent");
        }
    }
}

/* After a frame: the words the reverb program changes, into X RAM. */
static void reverb_publish(void)
{
    unsigned n;
    for (n = APU_REVERB_LIVE_FIRST; n <= APU_REVERB_LIVE_LAST; n++)
        gp_xmem_set(GP_STATE_X + n, apu_reverb_word(s_reverb, n));
}

/* Every 10 s while the reverb is audible: its send and output levels. */
static void reverb_meter(void)
{
    double in_sq, out_sq;
    unsigned frames;
    float refl, rev;

    apu_reverb_gains(s_reverb, &refl, &rev);
    if (refl <= 0.0f && rev <= 0.0f) {
        apu_reverb_take_levels(s_reverb, &in_sq, &out_sq, &frames);
        return;
    }
    {
        static unsigned count;
        if (++count < 15000)              /* 1500 frames a second */
            return;
        count = 0;
    }
    apu_reverb_take_levels(s_reverb, &in_sq, &out_sq, &frames);
    if (!frames)
        return;
    in_sq /= (double)frames * APU_REVERB_FRAME;
    out_sq /= (double)frames * APU_REVERB_FRAME;
    fprintf(stderr, "[APU] reverb: last 10 s: send %.1f dBFS, reverb out"
                    " %.1f dBFS\n", 10.0 * log10(in_sq + 1e-20),
            10.0 * log10(out_sq + 1e-20));
}

void mcpx_apu_dsp_ack_poll(MCPXAPUState *d)
{
    int i;

    if (s_dsp_ack_count < 0)
        dsp_ack_init();
    if (!d->ram_ptr)
        return;
    if (s_dsp_ack_auto) {
        uint32_t *slot = dsp_ack_auto_slot(d);
        if (slot && *slot) {
            static int shown;
            if (s_reverb)
                reverb_doorbell(d, *slot);
            if (shown++ < 3)
                fprintf(stderr, "[APU] DSP doorbell (auto): command 0x%08X"
                                " acknowledged\n", *slot);
            *slot = 0;
        }
    }
    for (i = 0; i < s_dsp_ack_count; i++) {
        uint32_t *slot = (uint32_t *)(d->ram_ptr + s_dsp_ack[i]);
        if (*slot) {
            static int shown[APU_DSP_ACK_MAX];
            if (shown[i]++ < 3)
                fprintf(stderr, "[APU] DSP doorbell 0x%08X: command 0x%08X"
                                " acknowledged\n", s_dsp_ack[i], *slot);
            *slot = 0;
        }
    }
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    /* The doorbell ack's state is file-static, so it outlives an instance:
     * a GP the last instance held in reset would leave this one's ack
     * paused, and the RECOMP_APU_DSP_ACK setting would never be read again.
     * Start from what a fresh process has. */
    s_dsp_ack_count = -1;                  /* re-read on the first poll */
    s_dsp_ack_auto = 0;
    s_dsp_ack_auto_page = 0;
    s_gp_in_reset = 0;

    /* Allocate minimal DSP state for GP and EP.
     * We need these to exist so reset doesn't crash,
     * but they won't actually run DSP programs. */
    d->gp.dsp = (DSPState *)calloc(1, sizeof(DSPState));
    d->ep.dsp = (DSPState *)calloc(1, sizeof(DSPState));

    if (d->gp.dsp) d->gp.dsp->is_gp = true;
    if (d->ep.dsp) d->ep.dsp->is_gp = false;

    d->gp.realtime = false;
    d->ep.realtime = false;

    apu_reverb_free(s_reverb);
    s_reverb = mcpx_apu_reverb_on() ? apu_reverb_new() : NULL;
    s_reverb_image_ok = 0;
    if (s_reverb)
        fprintf(stderr, "[APU] reverb: on (RECOMP_APU_REVERB), waiting for"
                        " the GP program\n");

    fprintf(stderr, "[APU] DSP GP/EP initialized (STUBBED - passthrough mode)\n");
}

/* Called after the frame thread is joined. Only mcpx_apu_reset_locked
 * (currently uncalled) reads this state, and it would run on that thread.
 * Safe to call twice. */
void mcpx_apu_dsp_finalize(MCPXAPUState *d)
{
    free(d->gp.dsp);
    free(d->ep.dsp);
    apu_reverb_free(s_reverb);
    s_reverb = NULL;
    d->gp.dsp = NULL;
    d->ep.dsp = NULL;
}

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    /* In the real xemu, this reads settings to decide whether
     * GP/EP should run in realtime or cached mode. We ignore it. */
    (void)d;
}

void mcpx_apu_dsp_frame(MCPXAPUState *d,
                         float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    /* Bypass DSP: take mixbin 0 (front-left) and mixbin 1 (front-right)
     * and write them directly to the monitor frame buffer as the final
     * EP output.
     *
     * The Xbox DirectSound typically routes:
     *   Mixbin 0 = Front Left
     *   Mixbin 1 = Front Right
     *   Mixbin 2 = Center (often unused in stereo)
     *   Mixbin 3 = LFE
     *   Mixbin 4-5 = Rear L/R
     *
     * For stereo output, bins 0 and 1 are what we want.
     */

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

    if (s_reverb && s_reverb_image_ok && !s_gp_in_reset) {
        float *const out[APU_REVERB_OUT_CHANNELS] = {
            mixbins[APU_REVERB_OUT_BIN],     mixbins[APU_REVERB_OUT_BIN + 1],
            mixbins[APU_REVERB_OUT_BIN + 2], mixbins[APU_REVERB_OUT_BIN + 3],
        };
        apu_reverb_frame(s_reverb, mixbins[APU_REVERB_IN_BIN], out);
        reverb_publish();
        reverb_meter();
    }

    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            /* Bins 2..31 used to be computed and then dropped on the floor.
             * On hardware the GP and EP mix the submixes down; here they are
             * stubs, so thirty of thirty-two bins were discarded every frame
             * with no counter anywhere to say so.
             *
             * Measured on Jet Set Radio Future, one 200 s gameplay run, with
             * a positive control moving beside it:
             *
             *     [APU-BIN] 2D heard=557466 lost=0
             *               3D heard=0      lost=377768
             *               lost by bin: 6,7,8,9,10
             *
             * 557,466 music voice-frames heard and none lost; 377,768 effect
             * voice-frames produced correctly and thrown away. The title's 3D
             * positional voices -- its sound effects -- are routed to bins 6
             * to 10 by the guest's own V0BIN..V3BIN, and music on 2D voices
             * lands in bins 0 and 1, which is why the music was always
             * audible and no effect ever was. Every instrument upstream of
             * this line read healthy.
             *
             * Gating the HRTF submix override was tried first and did not fix
             * it, so the defect is the width of this mixdown and nothing else.
             *
             * Even bins left, odd bins right, which preserves the stereo
             * pairing the guest set up -- bins 6/7 and 8/9 arrive with matched
             * counts. This is not what a real EP does; it is the cheapest
             * mixdown that stops discarding audio. */
            float left, right;
            if (mcpx_apu_mixdown_all()) {
                left = 0.0f;
                right = 0.0f;
                for (int b = 0; b < NUM_MIXBINS; ++b) {
                    if (b & 1) right += mixbins[b][i];
                    else       left  += mixbins[b][i];
                }
            } else {
                left = mixbins[0][i];
                right = mixbins[1][i];
            }
            /* Clamp to [-1, 1] range */
            if (left > 1.0f) left = 1.0f;
            if (left < -1.0f) left = -1.0f;
            if (right > 1.0f) right = 1.0f;
            if (right < -1.0f) right = -1.0f;

            /* Convert to 16-bit and write (not accumulate) into frame buffer.
             * Each of the 8 sub-frames writes its own 32-sample slice. */
            d->monitor.frame_buf[off + i][0] = (int16_t)(left * 32767.0f);
            d->monitor.frame_buf[off + i][1] = (int16_t)(right * 32767.0f);
        }
    }

    g_dbg.gp.cycles = 0;
    g_dbg.ep.cycles = 0;
}
