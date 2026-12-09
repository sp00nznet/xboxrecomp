# apu_mixdown

`mcpx_apu_dsp_frame` used to read mixbins 0 and 1 and discard 2..31. On
hardware the GP and EP mix the submixes down; here they are stubs, so thirty
of thirty-two bins were computed correctly and thrown away every frame, with
no counter anywhere to say so.

Titles route their 3D positional voices — their sound effects — to bins above
1. Measured on Jet Set Radio Future over one 200 s gameplay run:

    [APU-BIN] 2D heard=557466 lost=0
              3D heard=0      lost=377768
              lost by bin: 6,7,8,9,10

Music is on 2D voices and lands in bins 0 and 1, which is why it was always
audible while no effect ever was.

## Running

    cmake -S tests/apu_mixdown -B build/apu-mixdown
    cmake --build build/apu-mixdown
    ctest --test-dir build/apu-mixdown

Two tests, and both matter. `apu_mixdown_all` puts a signal only in bins 6..10
and requires it to reach the frame buffer. `apu_mixdown_two_bins` requires the
same signal to be *lost* with the switch off — without that arm, a mixdown
that ignored its own switch would pass.

## Effect sends

Even/odd puts mixbin 10 on the left. Bin 10 is DirectSound's I3DL2 reverb
send (`DSMIXBIN_I3DL2` 0x400), and 11..30 are FXSEND0..19; on hardware the
GP's effects image reads them and returns only its output. Measured on Jet
Set Radio Future over a 135 s skating run: effects in bins 6 and 7 at equal
level, the same signal in bin 10 at exactly -6.0 dB, nothing in 2..5 or 8..9.
Summed dry, every effect came out 1.5x louder on the left.

Recorded output (`RECOMP_AUDIO_WAV`) of that run, both ways:

    sends mixed:  L -16.27 dB  R -18.45 dB  L-R +2.18 dB  clipped L 0.074%
    sends out:    L -18.45 dB  R -18.47 dB  L-R +0.02 dB  clipped L 0.005%

The right channel does not move; only bin 10's dry copy leaves.

`RECOMP_APU_MIXDOWN_SENDS=0` leaves bins 10 and up out. Two more tests:
`apu_mixdown_sends_off` feeds that JSRF-shaped frame and requires equal
channels (fails on main: L=19660 R=13106); `apu_mixdown_sends_on` requires
the default to still show the imbalance, so the first arm can fail.
