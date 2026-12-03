# M17 plugin (`plugins/m17/`)

M17 amateur digital voice and data (4FSK 4800 symbols/s, Codec 2 voice).
User-facing summary and the Codec 2 install: `plugins/m17/README.md`. Added
2026-12 (worker branch of `worktree-m17-plugin`).

## Sources

Written from the M17 Protocol Specification Part I - Air Interface alone:
v2.1.1 (M17-Project/M17_spec main 9ae2874d8b, 2026-11-19), plus the TYPE
and META layouts of the v3.0.0 draft. Facts only: no code or prose from
the spec's listings, and nothing from any M17 implementation (libm17,
M17_Implementations, m17-cxx-demod, OpenRTX, SDR++, dsd-fme are all GPL).
No third-party M17 program was downloaded, built or run. Codec 2 is only
the installed shared library (`dig::Codec2Lib`, no Codec 2 header; the 5
functions are declared by hand from the library's C ABI).

Files: `m17_coding.{hpp,cpp}` (the spec's coding layer: addresses, CRC,
Golay(24,12), K=5 code + P1 / P2 / P3 puncturing, QPP interleaver,
randomizer, sync words, TYPE, META / GNSS, PRBS9), `m17.{hpp,cpp}` (the
receiver), `decoder.cpp` (the plugin), `tools/m17_gen.py` (an independent
Python encoder: test signals), `tools/testsignals.json`.

## Receiver

48 kHz complex -> 63-tap Blackman channel low-pass, -6 dB at 5.5 kHz ->
FM discriminator (Hz), clicks limited to +-7 kHz -> RRC 0.5 (81 taps, 10
samples a symbol) -> normalized correlation with the two sync templates
(LSF = -STREAM, PACKET = -BERT) at every sample, peak picked over one
symbol. A candidate's 8 sync symbols give the timing and the levels (least
squares: Hz per level step = deviation, centre = carrier offset); the frame
is then decoded as every kind the correlation sign allows, in both
polarities, and the frame's own checks decide (thresholds below).

After a good frame the next is expected 40 ms (1920 samples) later and is
decoded there however weak its sync: at the strongest correlation within
+-3 samples if that clears SYNC_THRESHOLD, else at the grid's own timing,
with the levels of the last good frames when its own fit is off. MAX_MISS
failed frames in a row end the grid. The levels are refitted from the 184
payload symbols re-encoded (the sync's 8 symbols alone are noisy) and
smoothed. End of Transmission: 22 of 24 symbols of the EoT pattern where
the next frame was due (+-2 samples) ends the transmission; otherwise the
end-of-stream bit, or 1 s without a frame.

Late join: the 40-bit LICH chunks (counter 0-5) are collected; only when the reassembled link setup data passes its CRC are
the callsigns, TYPE and META taken. Until then the stream is "Receiving
M17" with no talker and no voice (the TYPE might say encrypted).

Front-end choice: kraken's shared FmFrontEnd (6.5 kHz) was replaced by the
plugin's own 5.5 kHz filter, ~1 dB better at the FER knee: below ~8 dB the
errors are FM clicks (rate ~ the filter's noise bandwidth), above it the
filter's inter-symbol interference. Noise-free eye (`isi.py`, rms / max
distance of the symbol centres from the levels, in level steps):

| filter | 0 Hz offset | +1500 Hz offset |
|---|---|---|
| none | 0.002 / 0.01 | 0.002 / 0.01 |
| 6.5 kHz | 0.009 / 0.04 | 0.030 / 0.14 |
| 5.5 kHz (chosen) | 0.028 / 0.11 | 0.081 / 0.32 |
| 5.0 kHz | 0.049 / 0.19 | 0.124 / 0.47 |

## Thresholds and how they were chosen

`m17.hpp` / `m17.cpp`:

| constant | value | basis |
|---|---|---|
| SYNC_THRESHOLD | 0.85 | normalized 8-symbol correlation; the grid catches what it misses |
| MAX_ERR (search) | LSF 28, STREAM 26, PACKET -, BERT 40 | re-encode disagreements of the Viterbi path, of 368 / 272 / 368 / 368 coded bits |
| MAX_ERR_GRID | 28, 30, 36, 44 | the same on the grid of a transmission already received |
| LSF | CRC == 0 | |
| LICH | each Golay word <= 3 corrections, <= LICH_MAX_ERR 8 over the 4 words, counter <= 5, on the grid the next in turn | |
| packet frames | only on the grid of a packet-mode LSF | no LICH: a packet can't be joined late |
| BERT | <= BERT_MAX_CHK 30 of the 188 PRBS9 recursion checks fail | b[n] = b[n-9] ^ b[n-5] |
| MAX_MISS | 6 | one superframe |
| acquisition (off the grid) | 400-1300 Hz a level step (nominal 800), centre within +-3 kHz, rms sync residual <= 0.7 level steps | attempts on noise / random 4FSK: 373 -> 8.7 a second |

The MAX_ERR values come from the error-count distributions (`randerr`:
100000 random soft inputs, and real frames at channel BERs 2-8 %): random
input gives err <= 28 with p = 1e-4 for LSF (then the CRC), <= 26 with p
< 1e-5 for STREAM (then the LICH), first values 38 / 41 for PACKET /
BERT; a true frame at 6 % channel BER has err <= 27 (STREAM) / 33 (BERT).
Packet frames are never taken in the search: their only check is the
packet CRC at the end, and random input reaches 38.

Tested end to end through `decoder --file` (thresholds.py; all ok):
A no frame, talker or event in 240 s of random 4FSK at 15 dB and noise,
and at most 40 attempts a second; B at 8 dB Eb/N0 every transmission
found, stream FER <= 3 %; C a gap of 5 sync-less frames is held, 6 is not;
D BERT at 8 dB passes, a PRBS frame with 8 bit errors passes, random BERT
payloads don't; E transmissions cut off into random 4FSK give exactly the
frames sent; F an LSF with a wrong CRC gives nothing; G random LICHs are
refused (600 good + 600 random: 600 accepted); H stream frames with a
right LICH and a random payload are refused alone and on the grid; I LICH
counters out of turn are refused on the grid. 20 mutants (each threshold
too loose and too tight, the LSF CRC and the LICH counter rule removed)
each fail at least one of A-I.

## Where the spec leaves a choice

1. **Polarity**: the spec fixes the dibit mapping; a receiver's
   discriminator or an IQ swap may invert it. Both are tried; an inverted
   LSF sync looks like a stream sync, so each candidate is decoded as both
   kinds and the CRC / LICH decide.
2. **Deviation and carrier offset tolerance**: not given. Levels are fitted
   per frame; a new transmission needs 400-1300 Hz a level step and a
   centre within +-3 kHz (the host's AFC follows the offset after that).
3. **Receive filtering** before the RRC: not given; 5.5 kHz (above).
4. **Sync detection and decoding thresholds**, **when frame sync is lost**
   (6 frames), **when a call without EoT ends** (1 s), **how much of the EoT
   must match** (22 of 24 symbols): not given; the table above.
5. **Late join**: the spec gives the LICH chunks and counter; the plugin
   keeps the newest chunk of each counter value and takes the link setup
   data when all six pass the LSF CRC (chunks of two superframes whose META
   differs fail it; the next full set is tried), then announces the call
   "(joined late)". A stream whose LICH later names other callsigns or
   another TYPE is a new transmission (another talker).
6. **Talker**: the SOURCE field is "the station transmitting"; a source
   that is no callsign (reserved, broadcast, extended addresses) names
   no talker. The extended callsign data's originator / reflector go into
   the label and facts; a GNSS point is filed under the originator when
   there is one, else the source.
7. **Scrambler and AES** streams are muted alike (the scrambler seed is a
   key the receiver doesn't have); the voice state says which.
8. **Authentication and signature frames** (FN 7FFB-7FFE, FFFF) are
   reported (signer, destination, time) but never played and the signature
   isn't verified (no keys).
9. **META text**: v2 blocks are space-padded, the control byte's mask
   tells the block count; text is reported once all blocks of a message
   arrived (and again only when it changes). The v3 draft's TYPE (a non-zero
   top nibble) selects its layouts.
10. **GNSS**: the v2 (metric) and the older v1.x (degrees) layouts are
    told apart by which one gives valid fields; out-of-range fields are
    NaN (unknown), not zero.
11. **Packets**: type specifier 05 SMS, 02 APRS, 07 TLE as text, others
    hex; a packet with a missing frame (counter gap) or a bad CRC is
    reported as broken, not shown.
12. **BERT**: the spec's receiver (sync on 18 good bits in a row, resync
    after more than 18 errors in 128 bits, errors during sync not counted);
    the frame acceptance (BERT_MAX_CHK) is the plugin's.

## Measurements

FER of stream frames (510 frames + 6 LSFs a run, `perf.py`), against
Eb/N0 (C/N in 9 kHz = Eb/N0 + 0.28 dB); "theory" = an ideal
discriminator's Gaussian noise on exact symbols through the same decoder,
"+clicks" adds FM clicks (Rice's rate for an 11 kHz noise bandwidth, ~3
bits a click). Lx/6 = LSFs decoded.

| Eb/N0 | theory BER | +clicks | 0 Hz | +1500 Hz | -1500 Hz | +1500 Hz +100 ppm | -1500 Hz -100 ppm |
|---|---|---|---|---|---|---|---|
| 5 dB | 2.0e-2 | 7.1e-2 | FER 0.17 | 0.44 | 0.41 | 0.44 | 0.40 |
| 6 dB | 1.2e-2 | 3.6e-2 | FER 0.031, BER 3.8e-2, L4 | 0.077 | 0.126 | 0.114 | 0.124 |
| 7 dB | 5.8e-3 | 1.5e-2 | FER 0.002, BER 2.0e-2, L5 | 0.020 | 0.020 | 0.022 | 0.016 |
| 8 dB | 2.5e-3 | 5.4e-3 | FER 0, BER 8.8e-3, L6 | 0.004 | 0 | 0 | 0 |
| 10 dB | 2.2e-4 | 3.3e-4 | BER 1.2e-3 | 2.9e-3 | 1.9e-3 | 2.8e-3 | 2.4e-3 |
| 12 dB | 6.8e-6 | 7.4e-6 | BER 8.7e-5 | 4.3e-4 | 1.0e-4 | 3.2e-4 | 1.4e-4 |

The gap to the Gaussian theory (~2 dB at the knee) is the FM threshold:
with clicks the theory's BER is within ~1.5x of the measured one from 6 to
9 dB. Above ~10 dB the residual is the channel filter's ISI (0.11 level
steps worst case at 0 Hz). +-1.5 kHz costs ~1 dB (ISI 0.32 worst case,
more clicks at the band edge); on a receiver the host's AFC (the reported
carrier offset) takes the offset out within a call, so this is the first
frames' figure. 100 ppm of sample clock costs nothing measurable.

Voice (`speech.py`): speech -> m17_gen.py (Codec 2 through the system
library) -> decoder --file -> audio, against the library's own decode of
the same frames: 3200 and 1600 bit/s, clean and at 10 dB, lag 0,
correlation 1.00000, difference = int16 rounding (72-74 dB), no sample
beyond +-1. Codec 2's decoder draws on the C library's process-global
rand() (unvoiced phases), so a bit-exact reference must decode in a fresh
process, as the plugin does (one stream per process).

ID separation (`uca_scene.py`, 5-element UCA r = 0.12 m, 438.8 MHz,
`decoder --channels 5 --uca 0.12`), bearing wanted / got: three callsigns
taking turns 40/40.0, 160/160.0, 280/280.0; two at once on +-12.5 kHz
70/70.5, 220/219.5; three at once on -25 / 0 / +25 kHz 20/21.3, 135/136.5,
250/248.9 (the neighbours fall inside the 48 kHz input); two taking turns,
one joined late, 100/100.0, 330/330.0.

CPU (x86-64, one core, `decoder --file`, best of 3): m17 1.0 % on noise
or random 4FSK, 1.15 % on a voice stream with Codec 2; ysf 0.78 / 0.72 /
2.03 %.

Debug playback (2026-12-04, a scratch TEST build of kraken_doa on its own
ports, no heimdall, the page in headless Chromium; VFO 0 switched to Demod
Digital, so the voice FIFO is pulled and the plugin gets VOICE_WANTED):
both entries pass the page's Check (all six talkers at 40.0 / 160.0 /
280.0 and 60.0 / 200.0 / 320.0 deg, the text, position and SMS events).
Audio the page received (Opus, rms per packet placed in the loop): 70-90 %
of each clear call non-silent - the late join included - and exactly
silent over the AES-256 call and the SMS packet. The page's audio peaks at
1.04-1.09 after the host's FIFO (tanh limiter, x6 interpolation) and Opus;
ysf on the same path peaks at 1.44, so that is the host's, not the
plugin's (the plugin's own output is within +-1, `speech.py`). With the
VFO moved +1.5 and -1.5 kHz off the signals (the host's AFC then steps the
plugin's input during the calls), every call ends with all its frames, as
at 0 Hz, and the bearings stay exact. In the offline engine harness
(`tools/digi_test.cpp`, `--offset`) +-1.5 kHz loses nothing, +-2.5 kHz one
frame of a 39-frame call (that harness runs faster than real time, so its
AFC timing is not the live one). Talker spans and `valid()` are reported
as each frame is decoded (the frame's end + 1.5 ms of filter delay in
stream time); a late join's talker starts at its first frame and is named
~0.25-0.5 s later, within the host's 6 s frame wait.

## `decoder --file`

```
plugins/m17/build/decoder --file x.cf32 --rate 48000 [--audio x.wav] [--offset HZ]
plugins/m17/build/decoder --file scene.cf32 --rate 48000 --channels 5 --uca 0.12
```

Prints each event with its time (`[0.420 s] Call: ZL1ABC → M17-M17, voice
(Codec 2 3200), CAN 0`, `Text from ...`, `Position from ...`, `Packet ...`,
`Call ended: ... (39 frames, end of stream)`), voice states as `(voice)`,
then the summary: valid frames, the facts, the talkers with their spans
(and bearings with --uca), the table, map points and the audio written.
`KRAKEN_M17_DUMP=1` writes one line per decoding attempt to stderr
(`M17-TRY t= kind= pol= grid= scale= center= err= chk= ok=`), refused
acquisitions (`M17-ACQ`), EoT (`M17-EOT`) and late joins (`M17-LATE`).
`KRAKEN_CODEC2_LIB=none` runs without voice.

## Real recordings

No real IQ recording of M17 was found (2026-12-04). The one public sample,
SigIDWiki's "M17 RF Protocol" page, is 30 s of receiver AUDIO as MP3,
uploaded 2021-09 (IQ library `m17/sigidwiki__M17_10m`, private content).
It does not decode, and what it shows is limited:

- As it is, nothing: the receiver's de-emphasis (-11 dB at 1.2 kHz, -19 dB
  at 3 kHz) and a sample clock that drifts ~240 ppm within the 30 s close
  the eye (kurtosis at the symbol instants 2.7; four levels give 1.64).
- Resampled onto its own 4800 Hz clock line and equalized (41-tap T/2 FIR,
  trained on the stream sync word, then decision-directed; eye judged on the
  184 non-sync symbols: MER 14.7 dB, kurtosis 1.61), then FM-modulated back
  to IQ: the stream sync word is exact in 704 of 738 frames, the LICH's
  Golay words pass (no correction needed in a third to a half of the
  attempts), the LICH counter runs 0-5 in order and the link setup data
  assembled from the LICH passes its CRC with TYPE = stream, voice, Codec 2
  3200, no encryption. So the polarity, the dibit mapping, the randomizer,
  the interleaver, the Golay code, the LICH layout and the LSF CRC are
  confirmed on a real transmitter - by the plugin's dump and by a separate
  check written from the spec alone.
- The stream PAYLOAD fails in every frame (re-encode disagreements median
  36-40, the limit is 26), in the separate spec-only check just the same
  (27-35 errors a frame), and no variant tried fits (tap order, output
  order, the 12 rotations of P2, no puncturing, P1, a 164-bit layout with a
  CRC, every pair of K <= 5 polynomials). Its callsign field is also
  little-endian base-40, with the broadcast address in the other field -
  not the specification's layout. A transmitter of 2021 with an early frame
  format, in other words: the recording can't settle whether the plugin
  reads the convolutional code and P2 as today's transmitters send them.
  That rests on the specification's vectors and on a second encoder written
  independently from the specification (below).

A recording of a current transmitter, when someone takes one, goes into
the IQ library (`~/krakensdr_iq_library`) and its result here.

## A second encoder, written independently (2026-12-04)

`tools/m17_gen.py` and the decoder have one author, so their agreeing
shows one reading of the specification to be self-consistent, no more. A
reviewer therefore wrote an encoder of its own from v2.1.1 of the
specification before opening the plugin's generator, coding layer or this
file (job scratch, not in the repo; it asserts the spec's CRC vectors, the
address example, the 12 rows of the Golay generator matrix and three
interleaver entries). Result: on identical input the two encoders' symbol
streams are identical - 120 link setup / stream frames, 10 packet frames,
10 BERT frames, both preambles, the EoT - and the decoder decodes that
encoder's transmissions exactly (voice 3200 and 1600 + data bit for bit
against the library's own decode, text and GNSS META, extended callsigns,
packets up to 823 bytes, BERT with injected errors, signed streams,
encrypted streams muted; also at 12 dB with +1.5 kHz, inverted IQ, 0.6x
and 1.4x deviation). Two readings of the text agree on the convolutional
code, the three puncture patterns, the interleaver and the randomizer;
neither was checked against another implementation or a current
transmitter.
