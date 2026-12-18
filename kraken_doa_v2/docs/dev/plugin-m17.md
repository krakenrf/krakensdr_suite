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

Late join: a stream whose LSF was not received collects the 40-bit LICH
chunks (counter 0-5) of its own frames; only when a superframe's six pass
the link setup CRC are the callsigns, TYPE and META taken. Until then the
voice state is "joined late - waiting for the link setup", with no talker
and no voice (the TYPE might say encrypted). Its talker span then starts
at its first frame - or, when an identity chunk received before disagrees
with the link setup found, at the first frame after that whose identity
chunk agrees. Which frames belong to the stream is the next section.

### One continuous stream (review 2026-12-04)

Talker identity and clear / encrypted are facts about ONE continuous
stream, so the receiver keeps, per transmission, its last good frame L
(sync timing, frame number n with the end-of-stream bit masked, LICH
counter c). A stream frame F continues L after k slots iff

- (a) k = round((p_F - p_L) / 1920) is 1..25 (MAX_SLOTS: the 1 s gap) and
  |p_F - p_L - 1920 k| <= 5 + k/4 samples (the grid's window, plus +-100 ppm
  of clock over k frames);
- (b) n_F = n_L + k (mod 2^15); a trusted signed stream may jump to 7FFB
  (its Authentication Frame);
- (c) c_F = c_L + k (mod 6).

An LSF is a reference too: the spec has a stream's first frame carry
frame number 0 and LICH counter 0, one slot after the LSF, so the LSF
counts as frame 7FFF, counter 5 - slot k after it expects number k - 1 and
counter (k - 1) mod 6 (the end-of-stream bit masked; a signed stream's 7FFB
as everywhere). A transmitter that starts elsewhere goes the candidate way
below: a new transmission, named from its own LICH. (Until the second
review the number and counter were free after an LSF: another station's
frames landing on the LSF's grid continued it - 1-4 encrypted frames
played under the LSF's callsign in 18 of 24 of the reviewer's scenes.)
A frame taken only at the grid's grade (27-30 re-encode errors)
must continue the stream or the candidate, else it is refused. A frame at
the search grade (<= 26) that continues neither is not played and not
credited to L: it is held as the CANDIDATE first frame of a new
transmission, and the next stream frame G decides:

- G continues L (k counted from L, F's slot included): F was a bad frame
  (a wrong frame number or a Golay-miscorrected counter); it is dropped,
  the stream goes on, voice resumes with G;
- G continues F: the break is confirmed. L's talker ends at L's end, a new
  transmission starts AT F with F's and G's chunks as its own, link setup
  unknown ("joined late"), named once six of its own chunks pass the CRC;
- G continues neither: L ends at its last good frame, F is dropped, G is
  the candidate. No G within 25 slots: L ends by the 1 s rule.

So a break costs the old stream nothing after L and the new one nothing (it
starts at F); a single bad frame costs that frame only. An LSF always
starts a transmission; EoT and the end-of-stream bit end one.

Every state a stream frame can meet, and what is checked there - no state
judges continuity with a condition switched off (`slots()` has no skip:
every reference sets timing, number and counter together, an unset one
matches nothing):

| state when the frame comes | what is checked |
|---|---|
| a stream (from its LSF, a frame taken, a late join, a confirmed break) | (a), (b), (c) against the last frame taken, or the LSF as frame 7FFF / counter 5 |
| a candidate held (with or without a stream) | (a), (b), (c) against the stream, else against the candidate (no signed exception for a candidate) |
| a SUSPECT stream | the same (a), (b), (c); the frame is not played and not credited |
| after a confirmed SUSPECT | a new transmission, link setup unknown, its reference the last frame taken (all three); named only from its own CRC-passing superframe |
| nothing live: the first frame of a file, after EoT, after the end-of-stream bit, after the 1 s end, after a packet LSF or packet, after BERT | nothing to continue: the frame starts a transmission joined late - not played, credited to no one until its own LICH names it (a packet or BERT transmission is never continued by a stream frame) |

Packet frames and BERT frames carry no identity: a packet's content is
shown under its LSF's station only as a whole that passes the packet CRC
(a frame counter out of order: "frames missing"), and its talker span runs
from the LSF over the packet frames that follow within 1 s - a residual
the packet layer leaves no way to check. BERT frames name no one.

Time. Every time decision is made in stream time (sample positions), never
by where the host's input blocks end. The 1 s rule (GAP) is applied at each
frame handled, before anything else: a stream frame, LSF, packet or BERT
frame starting more than 1 s after the live transmission's last frame ends
it first (`gap_end()`); a candidate more than 1 s old is dropped the same
way. With nothing coming, the same rule is applied at a horizon that no
frame still to be decoded can start before (the decode window, the queued
decodes and the expected next frame accounted), so a transmission ends at
the same point in the event order whatever the block size. Event
timestamps, and the host's dropping of a repeated event within its
dedup time, still follow the host's clock (block-granular offline: the
plugin can't change them); everything else - the events the plugin
raises, facts, talker spans, the table, map points, dump lines and audio -
is identical for blocks of 1 to 65536 samples
(`tests/blocks.py`).

The link setup (from the LSF, or from the stream's own LICH) is trusted
only within that continuous stream. Every LICH chunk accepted is compared
with the trusted link setup's chunk of the same counter, on the identity
only: chunk 0 = DST bytes 0-4; chunk 1 = DST byte 5 + SRC 0-3; chunk 2 =
SRC 4-5 + TYPE masked (its byte 14, META[0], is not compared); chunks 3-5
(META, CRC) carry no identity. The TYPE identity (`type_identity()`) is
every bit but those that only say what META holds:

| layout | identity | not identity |
|---|---|---|
| v2 (bits 12-15 zero) | packet / stream (0), data type (1-2), encryption type (3-4), CAN (7-10), signed (11), reserved (12-15); bits 5-6 when encrypted (the key length) | bits 5-6 when the encryption type is 00 (the META type: text / GNSS / extended callsign) |
| v3 draft (bits 12-15 non-zero) | payload (15-12), encryption (11-9), signed (8), CAN (3-0) | META kind (7-4) |

Each value is masked by its own layout, so clear and encrypted never
compare equal. A chunk that differs makes the stream SUSPECT from that
frame on: no voice (that frame's own included), the talker span frozen at
the frame before it, facts untouched. The next superframe that passes the
CRC settles it: the same identity - it was a Golay miscorrection, voice
resumes and the held span is reported through (it comes late by about one
superframe, within the host's 6 s frame wait); another identity - the
suspect frame began another transmission: the old talker ends at the frame
before it, the new transmission starts AT it with the chunks received since
as its own (named at once when they make a CRC-passing superframe). (Two
further steps of the first design - confirm at a second differing chunk or
after 12 slots, clear when the same counter's chunk next agrees - changed
no test result when removed, mutants below, and were deleted.)

A difference in META or in the TYPE's META bits is the same call: one
talker span; each superframe's META is read under that superframe's own
META kind (text / GNSS round robin, the spec's "simple round robin manner").

Bounds (zero failures over the envelope, `tests/continuity.py`):

- H1: no frame of an encrypted transmission reaches the audio when the
  stream breaks between it and the one before by (a), (b) or (c). A TYPE
  that changes mid-stream without any break (the spec forbids it: "Only
  the META field may change ... all other LSD fields shall remain
  constant") is muted at the first frame carrying a chunk that differs:
  with nothing lost, at most 5 frames (a change right after a chunk-2
  frame when only TYPE differs; 2 frames when it falls on a superframe
  boundary, the reviewer's s05d: frames 18 and 19 played, muted from 20);
  each identity chunk lost adds up to 6.
- H2: no frame is played as, or credited to, a callsign whose link setup
  was not received in its own continuous stream (the same allowance for a
  takeover that continues all of (a), (b), (c)).
- H3: no talker span contains another station's slot or extends past its
  stream's last good frame (spans end at the last frame credited) - with
  the mirror of the allowance above: frames of an UNNAMED run of the
  station before (each decoded as a candidate or joined late, credited to
  no callsign) that the next station continues in all of (a), (b), (c) can
  lie at the start of the next station's span. Nothing on the air says
  whose they are: the run and its successor are one continuous stream, and
  when the successor's LICH names it (`trust_lich()`), its span begins
  after the last identity chunk of the stream that disagrees with the link
  setup found - so it takes the run's frames after the run's last decoded
  identity chunk that differs. Bound: two stations differ in SRC (chunk 1
  or 2) or, with the same callsigns, in TYPE (chunk 2), and both chunks
  come every 6 frames: at most 5 of the run's frames with nothing lost, up
  to 6 more for each of those chunks lost in a row. It is not otherwise
  bounded: a run whose differing chunks are all lost goes in whole, as far
  back as the run's own first frame (the run lasts while its frames keep
  continuing it, each within 25 slots; the identity history keeps the last
  64 identity frames, about 128 frames). The cost: rows of one talker's
  bearings - the other station's bearing for those frames. Never audio
  (frames of an unnamed run are not played, and naming plays nothing
  afterwards) and never a named station's frames (a span never starts
  before its own transmission's first frame, `tx_.start`, and a frame
  credited to a callsign belongs to an earlier transmission). The path
  needs both (i) a run that is unnamed when decoded - a transmitter that
  does not start at frame 0, counter 0 after its LSF (against the spec), a
  station joined late and not named yet (its first 6-19 frames, Y2), or a
  run after a confirmed SUSPECT - and (ii) a successor whose LSF was lost
  and that continues the run in all three: the residual below, ~2e-5 a
  takeover at a random moment of a 10 s call, ~3e-8 with unrelated
  numbering - times the chance of (i) at that moment. `continuity.py`
  allows exactly this case (frames of the run's tail, every decoded line
  of them unnamed, the successor continuing all three) and counts them;
  a frame credited to a named station inside another's span, or an
  unnamed run the successor does not continue, still fails. Considered and
  not done: starting a named late join's span at the first frame of the
  six chunks that passed the CRC would cut the bound to the chunks equal
  in both stations (chunk 0 with the same destination, META chunks when
  both are zero: at most 3 frames), but every late join named after more
  than one superframe would lose its own early frames from its bearings:
  with Y2 at median 6, 90 % 9, max 19 frames, at least 0 / 3 / 13 of its
  own frames - a sure cost on every slow late join against a bound on a
  path of ~2e-5.

The residual - the one path that is open: a frame of another station B that
continues L's timing, number and counter. Transmitters number from 0 one
slot after their LSF, so for B's frame to carry the number and counter L's
successor would, B's numbering must run in step with L's stream: B keyed up
at the same frame boundary as L's own transmission, within the timing
window of +-(5 + k/4) samples (~0.1 ms). That is the only case: the LSF
reference above closes the one where no stream frame of L was decoded,
which until the second review needed timing alone (p ~ 11 / 1920 = 0.6 %).
For a B keying up at a random moment of a 10 s call of L, the chance is ~11
samples in 480000, ~2e-5 a takeover; for a B whose numbers are unrelated to
L's (a relayed stream), timing 0.6 % x counter 1/6 x number 1/32768, ~3e-8.
Even then the chunk comparison mutes it within the bound of H1. The
envelope's adversarial takeovers build exactly this path on purpose (Y2
below).

### META text

Text is shown only from blocks all received since the text last changed,
each of them twice. A change is recognised when a block's count (v2: the
control byte's high-nibble mask; v3 draft: its block count) differs from
the stored blocks' or a block differs from the one stored in its place; the
stored blocks are then dropped. A change whose new blocks fall only where
no block of the old text was received since its own change can't be seen
(nothing in a block names its message); receiving each block twice makes a
mixture rare: on the model with 20 % changes a superframe and 10 % frames
lost, 1256 of 14163 v2 texts shown were never sent with "once", 23 of 6361
with "twice"; at 5 % / 5 %, 119 / 8050 against 1 / 6293; at 2 % / 2 % 9
against 0 - for one superframe more of delay (v2 2.0 -> 3.7 superframes
mean, v3 2.7 -> 3.8 at the harshest setting). The spec doesn't expect the
text to change within a transmission at all. A text is reported once per
change; GNSS and extended callsign data likewise, each compared with its
own last value (a round robin reports each content once).

Text and SMS are UTF-8 (the spec): shown through `kp::wire::clean_text`
(the SDK's: malformed sequences, overlong forms, surrogates, code points
past U+10FFFF and a character cut off at the end are dropped, as are C0 /
DEL / C1 controls) without the bidirectional embedding / override /
isolate controls (U+202A-202E, U+2066-2069), which would reorder the text
around it; zero-width characters and right-to-left text are kept. The text
ends at its first NUL (v3 pads with NULs); trailing spaces (v2's padding)
are trimmed. Each case and what it shows: `tests/utf8_text.py`.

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
| LICH | each Golay word <= 3 corrections, <= LICH_MAX_ERR 8 over the 4 words, counter <= 5 | |
| grid grade (27-30) stream frames | must continue the stream or the candidate: (a) timing, (b) frame number, (c) counter | "One continuous stream" |
| MAX_SLOTS | 25 | a stream continues across at most 1 s of slots (the end-of-call gap) |
| continuity timing | +-(5 + k/4) samples at k slots | the grid's +-3 window + 2, and +-100 ppm of clock |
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
counters out of turn are not credited on the grid (each is held as a
candidate and dropped when the next frame continues the stream: no break,
one talker); J on the grid, frames with 28 coded bit errors (the grid's
grade) are taken when they continue the stream and never when their
counter is out of turn; K on the grid, frames that continue the stream
(number and counter right) but carry 40 coded bit errors in the payload
are not taken (the continuity check alone would let them through: the
grid's MAX_ERR_GRID loosened to 60 survived A-J and is caught only by K).
20 mutants (each threshold too loose and too tight, the LSF CRC and the
grid grade's continuity check removed) each fail at least one of A-K.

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
5. **Late join**: the plugin keeps the newest chunk of each counter value
   and takes the link setup data when all six pass the LSF CRC (chunks of
   two superframes whose META differs fail it; the next full set is tried),
   then announces the call "(joined late)". That other callsigns or another
   TYPE in the same stream are another transmission is not a choice: the
   spec says "Only the META field may change during a transmission ... all
   other LSD fields shall remain constant". That sentence conflicts with
   its own META round robin in the v2 layout, where the META type lives in
   TYPE's bits 5-6: the plugin's identity leaves those bits out ("One
   continuous stream").
6. **Talker**: the SOURCE field is "the station transmitting"; a source
   that is no callsign (reserved, broadcast, extended addresses) names
   no talker, gets no map point and no table row (its text is still an
   event, its position a fact). The extended callsign data's originator /
   reflector go into the label and facts; a GNSS point is filed under the
   originator when it is a callsign, else under the source when that is
   one (when the extended callsign data arrives after the position, the
   point moves to the originator). An address's leading spaces are characters of it (" AB" is 40 x
   "AB", another station): they are shown as '_' (not in the M17 alphabet),
   so two addresses never share an id.
7. **Scrambler and AES** streams are muted alike (the scrambler seed is a
   key the receiver doesn't have); the voice state says which.
8. **Authentication and signature frames** (FN 7FFB-7FFE, FFFF) are
   reported (signer, destination, time) but never played and the signature
   isn't verified (no keys).
9. **META text**: when to show it (the spec: "It is up to the receiver"):
   "META text" above - all blocks received since the text last changed,
   each twice. The padding is the spec's (v2 spaces; the v3 draft NULs).
10. **TYPE readings**: a TYPE is read in the v2 layout when its top nibble
    is zero, else in the v3 draft's. A reading counts only when it is valid
    under its own layout (v2: the reserved bits zero - "Reserved bits shall
    be set to zero by the transmitter"; v3: a defined payload, encryption
    and META code); both can't be valid at once. Voice plays iff a valid
    reading says unencrypted voice; a TYPE with no valid reading is shown
    as "unknown TYPE 0x...." and not played. The review's 0x2015 (v2 AES
    with reserved bit 13 set) is not valid v2, and its v3 reading - voice,
    clear, GNSS META, CAN 5 - is valid: it plays, which is right. Over all
    65536 values (`tests/unit.cpp`): v2 valid 4096, v3 valid 3360, both 0,
    neither 58080; the 256 v2 and 160 v3 clear voice values play, the 5952
    encrypted under a valid reading are muted.
11. **GNSS** of the v1.x specification (degrees + 1/65536, not in v2.1.1)
    is read too, told apart from v2's metric layout by which one gives valid
    fields; out-of-range fields are NaN (unknown), not zero.
12. **Packets**: the spec's protocol identifiers (v2.1.1: 00 raw .. 06
    Winlink); SMS (05) and APRS (02) as text, others hex. (07 "TLE" was
    named here before: it is not in v2.1.1.) A packet with a missing frame
    (counter gap) or a bad CRC is reported as broken, not shown.
13. **Signature**: the spec's warning "when the Signer Callsign differs
    from the originator of the stream" is in the Signature fact ("NOT the
    originator ...").
14. **BERT**: the spec's receiver (sync on 18 good bits in a row, resync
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
2.03 %. The continuity rules of the review (2026-12-04) against the code
before them, interleaved, best of 12 on a loaded machine: noise 1.20 / 1.25
%, a voice stream 1.40 / 1.43 % (within the measurement's spread).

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

Again after the review (174b8ca1, a fresh TEST build, all three entries):
every Check passes (the seven talkers at their bearings to 0.1 deg, the
text, position, SMS and the encrypted call); silence over ZL5EEE, the SMS
and ZL7ENC; the takeover's "Grüße 73 € - taken over" arrives intact at the
page. `m17-takeover` against the decoder before the review, in turn in the
same receiver (3 rounds each): the old one sends 0.08-0.24 s of ZL7ENC's
encrypted frames to the page as audio (peak 0.42-0.64, the window starting
at 3.4 s of the loop where ZL7AAA's audio has ended) and shows the text as
`Gr\xC3\xBC...`; the new one 0.00 s, the text intact. With the VFO 1.5 kHz
off, a call whose first stream frame falls on the host AFC's step after the
link setup frame loses that frame (both versions: 75 of 76); the new code
counts it as lost ("1 lost": its slots are counted from the LSF), the old
one didn't - the playback driver's string comparison reports that as a
difference.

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
acquisitions (`M17-ACQ`), EoT (`M17-EOT`) and late joins (`M17-LATE`),
and what became of each stream frame and transmission (the tests in
`plugins/m17/tests` read these, sample positions in input samples):

- `M17-SF a= fn= cnt= k= disp= src=`: a stream frame at sync a, its
  number, LICH counter, slots since the last good frame (0 = the first),
  and its fate: `voice` played (when someone listens), `muted` (encrypted,
  data, no codec), `late` (link setup not known yet), `suspect`, `auth`
  (a signed stream's tail), `data`, `cand` (held as a new transmission's
  candidate first frame), `none`; src = the callsign it is credited to;
- `M17-SPAN id= a= b=` / `M17-SPANEND id= b=`: a talker span as reported;
- `M17-SUSPECT a= cnt=`, `M17-CLEAR a=`, `M17-CONFIRM a=`: an identity
  chunk that contradicts the link setup, and how the next CRC-passing
  superframe settled it;
- `M17-BREAK a=`: a break confirmed by the next frame (a new transmission
  from its candidate first frame);
- `M17-FRAME kind=LSF|PACKET|BERT a= b=`: a frame other than a stream
  frame, taken;
- `M17-EVENT dedup= text`: every event the plugin raises, before the
  host drops repeats (the host does that by its own clock - block-granular
  offline, wall time live - so the printed events can differ with the
  block size where these lines do not).

`KRAKEN_CODEC2_LIB=none` runs without voice.

## Tests (`plugins/m17/tests/`)

Run from that folder with `/usr/bin/python3` (numpy); each exits 1 on a
failure; `--dec` takes another decoder build, `--out` the work folder.
Run each at its defaults; continuity.py also at `--seed 1001`, `2001` and
`3001`, each with and without `--enc2` (300 scenes a run). The defaults
cover: continuity.py 300 scenes from seed 1; clear_calls.py 6, 7, 8, 10,
15 dB (60 calls at 8 dB, 10 at the others); text_rule.py 60 streams;
round_robin.py 40 streams; blocks.py 38 files (12 continuity scenes, 9
generator modes, 7 stream gaps, 6 gaps before a packet / BERT, 4 calls with
frames lost; `--n 25` makes it 51); utf8_text.py and sources.py their fixed
cases.

| test | what |
|---|---|
| `run_unit.sh` | `unit.cpp`: CRC / Golay / convolutional / address vectors, the TYPE table over all 65536 values, `chunk_identity_equal`. The TYPE validity counts reuse the decoder's own formula: a regression test, not an independent check of the specification (that was the reviewer's 60 boundary TYPE values) |
| `continuity.py` | H1-H3 over a random envelope of scenes (stations taking over with and without LSF, the first station in 30 % an LSF + 0-5 of its frames only, frames lost, Eb/N0 8-20 dB, offsets, TYPE changes, adversarial takeovers that continue the timing / number / counter); the mirrored allowance of an unnamed run continued in all three, counted; H3 also: where stations overlap, no span contains a slot in which another station's frame was decoded; Y2 (frames until a late join is named; a station of which a whole superframe was decoded must be named) |
| `clear_calls.py` | Y1: clear calls with nothing changing, by Eb/N0: what is lost and why, SUSPECT frames and episodes, calls split, false end-of-stream bits; 8 dB over 60 calls (12000 frames) to measure the SUSPECT rate |
| `text_rule.py` | the text rule: the decoder against its model; fails on any text shown that was never sent |
| `round_robin.py` | Y3: META round robin (text / GNSS / extended callsign) is one call. Its model mirrors the decoder's CRC window: a regression test, not an independent check of the specification (that was the reviewer's encoder, `cmp_encoders.py`) |
| `blocks.py` | the time rule: the plugin's events (before the host's dedup), facts, talkers, table, map, dump lines and audio identical for input blocks of 480 (the reference), 1, 7, 4800, 65536 and random 1..65536 samples (`KRAKEN_FILE_BLOCK`, `plugins/SDK.md`), on continuity scenes, every generator mode, transmissions 0.9-1.6 s apart without an end, and calls with 5-24 frames lost; also that a frame more than 1 s after everything before it is never held as a candidate and that up to 24 frames lost keep one call |
| `utf8_text.py` | what is shown for each kind of UTF-8 / control input, SMS |
| `sources.py` | who a talker, map point and table row are filed under (non-callsign sources, originators, leading spaces) |

`--enc2 FILE` (continuity.py) also draws scenes from a second encoder
module with the same interface as `scene.Enc`.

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

### A user's DM32 (Lyra firmware) recordings, 2026-12-07

Submissions kept in the IQ library's `m17/` and `dstar/` folders (private
content, not catalogued; short names = the four characters after the date
in the submission's id): 2.4 MS/s cu8, one antenna, 146.55 MHz, the
signal ~-0.1 kHz off the centre (`--offset -100`). `m17_3c69` (decoder =
M17, reported "audio OK but extremely low level compared to other digital
modes from same radio") and `m17_ca69`, one stream each; `dstar_30ca` is
the same radio in D-STAR, `dstar_7305` an Icom ID-5100 in D-STAR.

Frames (`KRAKEN_M17_DUMP=1`, `--raw`): LSF CRC good, 189 and 257 stream
frames, frame numbers continuous to the end-of-stream frame, LICH counter
0-5 throughout, nothing lost or suspect, every frame played; re-encode
disagreements per stream frame mean 0.03 / max 1 and 0.33 / max 12. TYPE
0005: Codec 2 3200, not encrypted. A current transmitter's payload
(convolutional code, P2, interleaver, randomizer) therefore decodes
cleanly - what the SigIDWiki sample above could not settle. Bit order:
decoded as sent the audio has speech-like pitch tracks (59 % / 52 % of 20
ms frames voiced, median step 0.037 / 0.034 octave; the round trip below
0.032); with the bytes reversed, the bits reversed in each byte or every
bit inverted it comes out 15-32 dB louder with 22-97 % of its energy above
2 kHz (speech through the codec: 2 %).

Voice level, stage by stage (2026-12-15, plugin unchanged since the user's
r1235 / 66ea018; host voice path unchanged since it was written). Active
level = rms over the 20 ms frames within 30 dB of the loudest; speech band
= the same after a 300-3400 Hz band-pass; dBFS, full scale = 1.0. Round
trip = a public-domain speech recording scaled to -20 / -40 dBFS active ->
`m17_gen.py --audio` (the system libcodec2 1.0.1's encoder) -> `decoder
--file --audio`. Host output = `tools/digi_test.cpp --voice` (the real
`DigitalDecoder`: AGC, x6 interpolation, FIFO; 48 kHz).

| stage | m17_3c69 | m17_ca69 | dstar_30ca (same radio) | dstar_7305 (ID-5100) | round trip -20 | round trip -40 |
|---|---|---|---|---|---|---|
| Codec 2 frame energy (`codec2_get_energy`; 32 levels -10.0..38.4 dB): median / p90 | -10.0 (the floor: 52 % of frames) / 7.2 dB | -10.0 (53 %) / 7.2 dB | - | - | 19.7 / 36.9 dB | -0.6 / 16.6 dB |
| plugin output: active / speech band / peak | -44.1 / -49.6 / -23.8 | -44.7 / -49.6 / -18.8 | -33.7 / -35.8 / -10.0 | -18.9 / -23.1 / -1.0 | -19.5 / -19.4 / -4.6 | -39.8 / -39.3 / -22.2 |
| share of the energy below 300 Hz | 79 % | 69 % | 44 % (most below 50 Hz) | 61 % (most below 50 Hz) | 3 % | 3 % |
| host output: active / speech band | -17.5 / -22.5 | -17.5 / -22.8 | -14.3 / -16.4 | -10.0 / -13.9 | -8.5 / -8.7 | -16.3 / -15.5 |

Other voice plugins on the library's recordings, plugin output speech band
-> host output speech band: DMR -29.7 / -20.7 -> -13.0 / -14.9, NXDN -26.1
-> -14.8, P25 Phase 1 -39.3 / -37.9 -> -17.6 / -17.2, P25 Phase 2 -20.3 ->
-11.0, YSF VW -34.5 / -33.4 -> -14.0 / -14.5 (host figures partly from a
port of `push_voice`, which matches `digi_test` within 1 dB).

What this shows:
- Our chain keeps the level: the round trip comes out within 0.7 dB of
  what went in, the plugin's audio equals the library's own decode of the
  same frames (correlation 0.9995 / 0.997; the rest is Codec 2's rand()),
  and every voice plugin goes through the same host path (one AGC for all,
  no per-mode gain; the page's volume is one gain).
- The radio encodes quiet, bass-heavy speech in M17: half its frames sit at
  Codec 2's lowest energy level, its speech band is ~30 dB below speech
  encoded at -20 dBFS (10 dB below speech at -40 dBFS) and 14 dB below the
  same radio's own D-STAR; 69-79 % of the energy is below 300 Hz (speech
  through the same codec: 3 %).
- The host's AGC (target 0.18 rms, gain 0.5-30, frozen below 0.002 rms)
  lifts it by ~28 dB, but 32-38 % of its 40 ms blocks are under the gate
  and 33-45 % would need more than the cap, and the level it measures is
  mostly sub-300 Hz energy: at the speaker this M17 is ~6 dB under the same
  radio's D-STAR, 5-12 dB under the other modes' recordings and 14 dB under
  the -20 dBFS round trip.

No code change: the cause is the transmitter. The options, measured with
the `push_voice` port (speech band at the host output, M17 DM32 /
the others): an AGC cap of 100 -20.6 / +0-2 dB; a 300 Hz high-passed AGC
detector -21.6 / +0-3 dB; both -18 / +1-5 dB, pauses and the codec floor
lifted by up to 10 dB; a fixed +20 dB gain on M17 -16 (= the radio's
D-STAR), but speech encoded at -20 dBFS then has 15 % of its samples over
full scale for the limiter. The radio's M17 microphone level (Lyra
firmware) is the place to fix it.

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

## Review 2026-12-04

The same review fuzzed the decoder and built scenes of its own; what it
found and what was done. Each rule is above; each test is in `tests/`
(scenes drawn from an envelope, half of them from the reviewer's encoder)
or in the job's scratch where named. Mutants: a copy of the sources with
one rule step removed must fail the named test; a step whose mutant
survived was deleted.

| finding | rule now | proof |
|---|---|---|
| A1 frames decoded at the grid's timing read up to 5 samples past the data (ASan aborts on 43 of 50 fuzz files, on plain calls at 6-8 dB) | one readability test, `Receiver::readable(p)`: every sample a frame decode, level refit, EoT check or fit reads lies in the data; a frame that can't be read yet waits | a sanitizer build (ASan + UBSan + `_GLIBCXX_ASSERTIONS`) clean on the reviewer's 100 fuzz files, every mode and catalogue signal, 20 calls at 5-10 dB (the old sources abort on the 11 below 7.9 dB), a call cut at each of 1921 offsets, blocks of 1 / 7 / 480 / 4800 / 65536 samples (the same frames at each; the events and their order were not compared then - the second review found them to differ, F2 below); FER unchanged |
| A2 / B1 t1: a clear station's tail and an AES station's LSF lost - 5 encrypted frames played as Codec 2 under the clear station's callsign | "One continuous stream": (a) timing, (b) frame number, (c) counter; a break is a new transmission joined late, decided by the next frame | `continuity.py` H1 (0 failures, 300 scenes); the reviewer's t1 at gaps 0 / 0.2 / 0.6 s: nothing of ZL8ENC played, its call "encrypted (AES-128) (joined late)" |
| s05d: TYPE turns AES at a superframe, 0.20 s played | each identity chunk compared with the link setup (identity mask above); a difference mutes at once (SUSPECT) | H1's TYPE-change cases; s05d: frames 18-19 played, muted from frame 20 (the chunk with TYPE), a new talker from there |
| B2 s08b / t1 / t2 / t5: spans over the other station's frames; error-free frames of B refused on the grid; after an incomplete late join B's talker started at A's first frame | spans end at the last frame credited; a frame out of turn is held as a candidate, not refused; a new transmission's span starts at its own first frame (or the first agreeing chunk) | H2, H3 (0 failures); thresholds I and J; s08b / t2 / t5: each span from its own station's first frame to its last |
| t6: a text / GNSS round robin became 8 spans and repeated "joined late" | TYPE's META bits are not identity; each superframe's META read under its own kind | `round_robin.py` (40 streams, 0 failed); t6: one span, the text and position once |
| B3 t9: a text no one sent ("AAAA...DDDD") | "META text": blocks all received since the last change, each twice | `text_rule.py` (decoder = model on 60 streams; 0 texts never sent); t8 shows both texts, t9 only the first (the second's block 0 is never sent) |
| B4 t7: UTF-8 shown as `\xC3\xBC` | `kp::wire::clean_text` + the bidi controls removed | `utf8_text.py` (14 cases + SMS, table above); t7 "Grüße 73 € SP5"; the page in debug playback |
| C1 0x2015 (v2 AES, reserved bit 13) read as v3 clear voice and played | "TYPE readings": only valid readings count; encrypted under any valid one = muted; none valid = "unknown TYPE" | `unit.cpp` over all 65536 values: v2 valid 4096, v3 valid 3360, both 0, neither 58080; 256 + 160 clear voice play, 5952 encrypted muted. 0x2015 is valid only as v3 (voice, clear, GNSS, CAN 5): played, which is right |
| C2 text and positions filed under non-callsign sources that get no talker | a source that is no callsign gets no talker, no map point, no table row (its text stays an event, its position a fact); a position is filed under the originator if it is a callsign, else the source if it is one - also when the extended callsign data comes after the position in a round robin (the point moves) | `sources.py` (broadcast / zero sources, originators before and after the position) |
| C3 leading spaces stripped from talker ids | an address is shown with its leading spaces as '_' (not in the M17 alphabet) | `sources.py` (" ZL1AB" and "ZL1AB": two talkers) |
| C4 generator: packet TYPE data type 01, GNSS radius without validity | data type 0 in packet mode; the radius not written (the generator has no radius input, so its validity bit stays 0 and the field 0) | the reviewer's `cmp_encoders.py`: 182 checks, 0 differ |
| C5 the "spec leaves a choice" list | items 5, 9, 10-12 corrected (above); 07 TLE dropped from the packet types; the signer warning added (13) | - |
| C6 tests only in job scratch | `tests/` (table above) | - |

Y1, clear calls with nothing changing (`clear_calls.py`; 10 calls of 200
frames per point, 60 calls at 8 dB; offsets within +-1.5 kHz; per point:
frames decoded, played, and where the rest went - not decoded, bad frame
dropped as a candidate, held in SUSPECT, call not yet named):

| Eb/N0 | sent | decoded | played | not decoded | bad frame | SUSPECT | unnamed | SUSPECT episodes / 1000 | calls split |
|---|---|---|---|---|---|---|---|---|---|
| 6 dB | 2000 | 1908 | 1758 | 92 | 47 | 68 | 35 | 5.2 | 0 |
| 7 dB | 2000 | 1976 | 1926 | 24 | 14 | 25 | 11 | 2.0 | 0 |
| 8 dB | 12000 | 11986 | 11905 | 14 | 14 | 42 | 25 | 0.42 | 1 (a false end-of-stream bit) |
| 10 / 15 dB | 2000 | 2000 | 2000 | 0 | 0 | 0 | 0 | 0 | 0 |

SUSPECT is a rate, not a floor: a miscorrected identity chunk (Golay
decodes 4+ errors to a wrong word) holds the voice until the next
CRC-passing superframe clears it. At 8 dB: 5 episodes holding 42 of 11986
frames decoded (3.5 in 1000), all cleared, no span split by one; the
second review measured 5 episodes holding 33 of 13483 (2.4 in 1000) over
60 s calls, likewise all cleared. 2000 frames (the first version of this
test) can't show a rate of that size - it showed 0. The test fails above
1 % of the decoded frames in SUSPECT at 8 dB, 3 % at 7 dB, 5 % at 6 dB,
and on any SUSPECT or split at 15 dB.

A frame whose end-of-stream bit is decoded wrong (a stream frame has no
CRC; the convolutional code is its only protection) ends the call there:
its next frames are a late join, named after 6 - a second span. One in the
12000 frames at 8 dB; counted ("false EOS") and not held against the split
limit, since the decoder can't tell it from a real end.

What the continuity rule costs (measured by the second review, `sens.txt`:
the same files through the decoder before the rule (b4c64a1d) and with it
(c9951f33), 6030 voice frames per point; valid frames unchanged):

| Eb/N0 | voice frames played before | with the rule |
|---|---|---|
| 5 dB | 62.6 % | 45.7 % |
| 6 dB | 89.6 % | 84.3 % |
| 7 dB | 98.65 % | 98.20 % |
| 8 dB | 99.80 % | 99.23 % |

and per event inside one call (`a1_yield.txt`, `a1_collfade.txt`):

| event | cost |
|---|---|
| a transmitter restarting or skipping its frame number; a timing jump of 6 samples or more; a duplicated frame; two or three bad frames in a row | ~5 muted frames (the late join until named) and a second talker span |
| one bad frame (wrong number or counter) | that frame only |
| a 40 ms simulcast echo at -3 dB | 34 of 60 frames played (43 before the rule); at -6 / -10 dB all 60 |
| two stations alternating within fades of 1-4 frames | followed by neither (nothing played or credited) |
| an end-of-stream bit decoded wrong | the rest of the call joined late: 5-6 frames muted, a second span |

These are the accepted price of H1-H3 (an encrypted or other station's
frame is never played or credited because the stream broke), not tuned.

Y2, frames until a station joined without its LSF is named: median 6, 90 %
9, max 19 (474 stations; 6 = one superframe, the least). Indistinguishable
takeovers (the new station continues timing, number and counter: 83 of the
212 adversarial changes, built on purpose): of their 119 frames before the
first differing identity chunk, 23 were played or credited to the station
before - the residual above.

Mutants (each must fail its test; `mutants_p2.py` in the job scratch):
each of (a), (b), (c) removed, the number and counter free again after an
LSF (continuity.py), the 1 s rule judged at the block's end instead of the
horizon, and not at a stream frame, an LSF, a packet frame or a BERT frame
(blocks.py), the chunk comparison removed, the identity
mask widened over the encryption bits, the talker start taken from the old
stream (continuity.py); the grid grade without the continuity check (the
threshold tests' I and J, with the 20 threshold mutants); "the next frame decides" removed and G counted without F's
slot (clear_calls.py); the superframe's clear and its confirm of a SUSPECT
(clear_calls.py, continuity.py); the text rule's three steps (text_rule.py);
the position's move to a later originator, the '_' for leading spaces and
the callsign test on the source (sources.py).
Three steps were deleted because no test caught their removal: confirming
a SUSPECT at a second differing chunk, after 12 slots, and clearing it when
the same counter's chunk next agrees.

Proven by code reading only: the table rows of C2 (`sources.py` checks
talkers and map points), the signer warning, the TLE removal.

## Second review 2026-12-04

The second pass confirmed every finding above fixed and found four more.

| finding | rule now | proof |
|---|---|---|
| F1 after an LSF the frame number and counter were free: B's frames on the LSF's grid continued it - 1-4 encrypted frames played under A's callsign in 18 of 24 scenes, B's clear frames credited to A | the LSF is frame 7FFF, counter 5 ("One continuous stream"); the list of states and what each checks; `slots()` has no skip left; the residual figure is the open path's | the reviewer's 32 lsfgrid scenes (`attacks1.py` `lsf_then_enc_on_grid` 24, `_clear_b` 8): 0 encrypted frames played, 0 frames credited to the LSF's station; continuity.py's envelope with an LSF + 0-5 frames as the first station; the free-number mutant killed |
| F2 the 1 s gap was judged once per input block: events depended on the block size | every time decision in stream time: `gap_end()` at each frame, `tick()` at a horizon no frame can start before ("Time") | `blocks.py` (6 block sizes, 1 s gaps before streams, packets and BERT); the reviewer's takeover fuzz kind (25 files of 60 s), the catalogue (each station's file and each entry's sum) and the reviewer's 37 scene files: identical; mutants killed: the block-end tick, no `gap_end()` at a stream frame, an LSF, a BERT frame. The one in the packet path is there by code reading: packet frames are decoded only on the grid after their own LSF (the packet sync word is BERT's inverted), so it meets no other transmission and its mutant can't be told apart |
| F3 the doc's Y1 floor at 8 dB was a sample of 0, the continuity rule's price unstated | Y1 as a rate over 12000 frames; the price tables (Y1) as accepted trade-offs; the README says when voice pauses | clear_calls.py; its longer 8 dB run found one more kind of split - an end-of-stream bit decoded wrong (1 in 12000 frames) - now counted and listed with the price |
| F4 tests that could not fail | H3 checks the slots of overlapping stations; text_rule.py fails on a never-sent text; round_robin.py and unit.cpp's TYPE counts are marked as regression tests | the tests table |

