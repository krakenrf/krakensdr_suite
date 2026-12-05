# Morse code / ARDF foxes (`morse`)

Decodes Morse code from every keyed signal in the VFO and names each
transmitter, so the KrakenSDR gives a bearing per transmitter - made for
**ARDF** (amateur radio direction finding, "fox hunting"), where several
transmitters take turns on one frequency and each one's bearing is what
matters. Also reads CW beacons, ordinary hand-sent CW and FM fox
transmitters built from a handheld radio and a controller (PicCon-style:
carrier up, a tune, the callsign once in Morse, CTCSS under all of it) - an
FM transmitter's bearing comes from its whole carrier, tune included.

Pick **Morse code / ARDF foxes (CW, MCW)** as a VFO's decoder (category
*Amateur radio*; manual only - it doesn't run in Auto detect). Tune the VFO
to the fox frequency; every carrier within +-12 kHz of the VFO centre (or the
**Passband** option's width) is followed on its own. How wide:

| VFO | What it gets |
|---|---|
| 1 - 2 kHz | one keyed carrier (A1A) on its own - neighbours 1 kHz away stay out of the VFO's audio, squelch and DoA plot. An MCW tone's sidebands (A2A, FM) are outside it: nothing decodes (the `VFO` fact says so) |
| 2.5 - 3 kHz | also A2A with a 1 kHz tone (2 x the tone + 0.5 kHz) |
| 6 - 12 kHz | FM MCW (its sidebands reach +-2 - 4 kHz); several foxes a few hundred Hz apart |
| 25 - 32 kHz | every fox of a set even when their crystals are a few kHz apart |

To listen, set the VFO's Demod to **CW** (A1A: the carrier heard as a tone
at the CW pitch through the CW filter, both on the VFO's card), **AM** (A2A)
or **NBFM** (FM MCW).

The bearing per transmitter doesn't depend on it: its DoA packets are filtered
to 200 Hz around its own carrier in any VFO. A narrow VFO matters for what the
VFO itself does - its audio, its squelch, its own DoA plot. The plugin
measures the passband it really gets (where its input's noise ends) and
ignores anything beyond it (the resampler's images of a strong carrier).

## What it decodes

| Emission | What it is | Keyed on |
|---|---|---|
| A1A | the carrier switched on and off (CW; ARDF on 80 m, CW beacons) | the carrier |
| A2A | AM: a continuous carrier with the AF tone keyed, or the carrier keyed together with the tone (ARDF on 2 m) | the tone's sidebands, detected coherently against the carrier |
| FM MCW | FM with a keyed AF tone (the CW ID of FM fox transmitters), also between the notes of a tune and over a CTCSS sub-tone | the discriminator's tone, or its sideband pair when too weak for the discriminator |

Speed 4 - 50 WPM, found by itself from the marks (dot = u + b, dash = 3u +
b, the gap in a letter u - b: the detector's lengthening b cancels out), also
for codes of one mark kind (MO is all dashes, MO5 has five dots). Letter and
word gaps follow the sender, including Farnsworth timing (letters fast,
gaps stretched - tested from 18/8 to 20/5 WPM: the gaps are learned from the
first word or two, and a word gap of several seconds doesn't end the
transmission). Hand keying with +-12 % timing jitter reads cleanly. Repeater
IDs (FM, once per ID, 10 - 20 WPM) and PicCon-style fox / beacon
controllers (FM MCW, 5 - 20 WPM, with or without Farnsworth) are covered -
results below.

**FM foxes with a tune** (a PicCon-style controller keying a handheld FM
radio: carrier up, a melody, the callsign once at ~20 WPM on an AF tone, a
CTCSS sub-tone under all of it; ID - tune - ID, tune - ID, ID - tune or ID
alone): the ID is read in any order, from the first cycle, with or without
CTCSS. The tone is taken only on keying evidence - a pitch whose marks have
Morse's lengths and whose gaps are quiet - so a tune's notes are never the
tone, and the tone that read a clear word stays over the tune and the next
bursts. The tune ends a transmission (no Morse is read in it) and a word
touching it is "cut", and so is a word the tune's start broke off (its
last letters may be missing): a cut word, or one that is the start or end
of a known callsign, never names a transmitter.

## ARDF

The IARU Region 1 ARDF Rules, Part B (2025) - the rules used worldwide with
minor national variations (the USA ARDF Rules, 2024, follow them):

| Format | Transmitters (code) | Timing | Keying |
|---|---|---|---|
| Classic (28.2) | MOE, MOI, MOS, MOH, MO5 = foxes 1 - 5 on one frequency; MO = finish beacon on another | each fox one minute of a 5-minute cycle; the beacon continuously | 8 - 15 WPM |
| Sprint (S6.3, S6.4) | two loops of MOE ... MO5 (slow 10 WPM, fast 15 WPM), S = spectator control, MO = finish beacon | each fox 12 s of a 1-minute cycle | 10 / 15 WPM |
| Foxoring (F28) | low-power foxes | continuous | 8 - 15 WPM (beacon) |

2 m: 144.500 - 144.900 MHz (Region 1), A2A, modulation depth 70 - 80 %
(T2.8); 80 m (3.510 - 3.600 MHz) is A1A (T2.6). The KrakenSDR tunes from 24
MHz: 80 m needs an upconverter. Transmitters must be within 50 ppm (+-7 kHz
at 144 MHz), and different units of one set really are a few hundred Hz
apart - the decoder gives each carrier its own channel.

What the decoder does with them:

- **Names each fox** by its code (`MOE` = Fox 1 ... `MO5` = Fox 5, `MO` =
  Finish beacon, `S` = Spectator): one perfect, clearly keyed word is enough
  for MOE ... MO5, else the code twice in the transmission - or once, when
  the cycle is known and that fox is due now (a 12 s sprint slot holds only
  three words); the code must be most of the transmission's words ("S", dots
  only, four times). A fox that
  switches off in the middle of its code (MOS cut after two dots reads
  "MOI") is not taken for another fox. A callsign the fox sends ("MOE MOE DE
  W1XY") is noted in its row; the fox keeps its code as its ID.
- **On the air / off the air** events per transmission, the time each fox
  is on, how often it repeats, and the **cycle** from the foxes heard in
  turn: the `ARDF` fact reads e.g. `classic, 60 s per fox, cycle 5:00; on
  the air: MOI; next: MOS in 0:42`, and the table's Next column says when
  each fox is due - also one not heard yet, once two others place the
  cycle (`due now` = its slot has started but it isn't decoded yet).
- **A bearing per fox from its own marks only** (below).

## ID separation

Every transmitter is a talker: an ARDF code, else a callsign it sends (twice
in a transmission, again within 30 minutes, or once when perfect and keyed
clearly - a repeater IDs once). The marks of the word that names a
transmitter count too, as far as the receiver still has their samples (the
last 1.2 s): a repeater's single ID gets its bearing from its last letters. Its DoA comes from exactly
its own key-down samples: each mark becomes `kp::Talker` packets (<= 0.24
s each, the mark less half the detector's lengthening and a margin at both
ends) on its carrier's channel - `freq_hz` = the carrier, `bw_hz` 200 Hz for
A1A / A2A (the carrier is on during the marks), the sideband pair for narrow
FM, 12 kHz for wide FM. Once a transmission is known to be MOE, every
following mark is checked against the code's next element (dot or dash and
the gap before it) and only a mark that fits is used: the next fox starting
on the same frequency at the minute, a level jump of 8 dB, or anything in
the gaps never lends its samples to MOE. A transmitter heard on two channels
(a strong fox leaking into a neighbour) belongs to the clearer one.

**FM: the whole carrier** (option **FM bearing**, default *Whole carrier*).
An FM fox's carrier is on through its marks, its tune and the gaps, so its
bearing can come from all of it. Each channel follows its carrier: up /
down, and inside a burst SEGMENTS that end at a level, frequency or
envelope-mix step (someone keying up on top). An ID read in a segment
attributes that segment to its transmitter: `kp::Talker` packets back to
back (<= 0.24 s, `bw_hz` the carrier's occupied width, kept 1.5 kHz clear
of any other channel's carrier) from as far back as the receiver keeps
samples (1.25 s before the packet is sent) to the segment's end, 20 ms clear
of its edges. The transmitter is on the air from carrier-up (when its ID is
in the burst's first segment) to carrier-down. A step stops the packets
until an ID confirms the transmitter again. The tune before an ID gets no
bearing (only the last 1.25 s before the ID's end) - unless *Whole carrier +
next bursts* is chosen (opt-in) and the burst is **presumed**: the channel's last two bursts
were both named by that transmitter's own ID, the new one is within 12 Hz,
6 dB and 1.5 Hz of sub-tone of the last one (a CTCSS sub-tone measured on
both - without one, nothing is presumed), no other transmitter was ever
named within 1.5 kHz, and the last burst ended within 15 minutes. A burst
no ID named breaks the run (foxes taking turns are never presumed), and a
clean ID of another transmitter in a presumed burst ends it at once. Two
foxes alike in carrier (12 Hz), sub-tone (1.5 Hz) and level (6 dB) taking
turns after one of them sent twice in a row are confused (the second one's
tune got the first one's bearing in the test) - nothing in the signal tells
them apart, so presumption is not the default. A1A, A2A and FM keyed together
with its carrier (a burst shorter than 2 s) keep the bearing from their
marks.

Talkers are listed in the 🗺 Map's 📡 DF panel as *Morse transmitters*
(averaged over the **DoA per transmitter** option, default 10 s; kept for
**Keep transmitters**, default 6 h - foxes come back every cycle).

## Options

| Option | Values |
|---|---|
| Keying | Auto (per carrier: carrier or tone, whichever keys clearer) / Keyed carrier (A1A) / Keyed tone (A2A / MCW) |
| Tone (Hz) | empty = found by itself; or the AF tone, 250 - 2700 Hz (a voice or a second tone confusing the search) |
| Passband | +-12 kHz (default) / 5 / 2 / 1 kHz / 500 / 200 / 100 Hz around the VFO centre: only carriers in it are decoded - narrow it to one transmitter |
| Signal gate | Auto / 8 / 12 / 16 / 20 / 30 dB: the S/N (the key's on and off levels apart) a signal needs to be decoded at all. 12 dB already keeps voice and fading noise from making text; weak foxes need Auto |
| FM bearing | Whole carrier (default: from as far back as the receiver keeps, through the tune, to carrier-down - once an ID named it) / Whole carrier + next bursts (also a fox's next bursts from carrier-up when carrier, level and sub-tone match - a lone fox's tune; two alike foxes taking turns get mixed up) / Marks only |
| DoA per transmitter | 3 / 10 / 30 / 60 s |
| Keep transmitters | 1 / 6 / 24 h |

## Output

- Table: ID, kind (Fox 1 ... / Finish beacon / Spectator / Callsign), MHz,
  emission (`A1A`, `A2A 1000 Hz`, `A2A keyed carrier 1020 Hz`, `FM 800 Hz`),
  WPM, S/N (the key's two levels apart), Fit % (the median timing fit of
  its last 20 words - a confidence), on the air, repeats every, next.
  Details: callsign, frequency, transmissions, DoA packets ("its whole
  carrier" or "its own marks"), first heard.
- Facts: `VFO` (the measured passband, with a hint when it is too narrow
  for an MCW tone), `Carriers`, a `Carrier N` line per carrier (frequency, emission,
  speed, S/N, keying / pause / idle, its transmitter), `Text N` (the last
  160 characters decoded on it, `|` between transmissions, the word in
  progress at the end; a word whose timing fits badly - < 75 % of its marks
  and gaps within the tolerances - or with a letter that is no Morse
  character in **lowercase**: Morse has no case, so lowercase = uncertain),
  `Timing N` (the raw timing as measured: dot length and speed, dash and
  the three gaps in dots - 3, 1 / 3 / 7 by the book -, the last word's fit,
  S/N and d': a false decode shows up there first), `ARDF`.
- Events: a transmitter on / off the air; the text of other transmissions
  (a line per 64 characters or per transmission - only when it is Morse
  text throughout: its marks and gaps fit, several letters, and at least 30
  % of them mix dots and dashes - so voice, pulse trains and noise make
  none).
- Valid frames (the Digital squelch): every mark used for a transmitter's
  DoA, and every clean word of three or more letters in a Morse-like
  transmission. `squelch_hold_s` 2.5 (a slow word gap).
- Raw log (Logging "Log All"): `CW <MHz> <wpm>wpm q<quality> <text> [<code>]`
  per word.

## How it works

`rx.cpp` (details in its header): a 4096-point finder over the 32 kHz input
finds the carriers - narrow lines over the local noise, in 3 spectra running,
not a sideband (AM and FM sidebands come in pairs of equal power around
their carrier: the most symmetric centre is the carrier, also when it has no
line of its own - FM keyed with its carrier). Each carrier gets a channel
(mixed down, 16 kHz, its first second taken from a backlog). Four observables
every 4 ms, each low-passed to +-125 Hz (a carrier 400 Hz away is > 70 dB
down): the carrier; the AM tone coherently detected; the FM discriminator's
tone; the tone's sideband pair - each in five variants (coherent 8 - 64 ms,
then averaged). Over the last 6 s each one's levels are split in two
(Otsu); the clearest (largest distance over spread, d') that keeps within
half a dot keys the channel, with the guards an FM carrier needs (its
carrier dips while the tone is on). When a channel's levels turn keyed, its
last 3 s are decided again, so a transmission's first marks are read. The
Morse layer turns the debounced key into marks, letters and words as they
happen.

FM foxes with a tune: each channel keeps its last 4 s of samples. A line in
its spectrum (an AM sideband pair, or the discriminator's) is a candidate
pitch; its observables are rebuilt from the kept samples and it becomes the
tone only when they key like Morse (several marks under 0.9 s, short gaps)
and its gaps are quiet (no other note there - a tune plays on between its
notes). Then the last seconds are read again with it, so the ID's first
letters are not lost. Two pitches keyed alike (FM's sidebands at the tone
+- the sub-tone, a tune's note keyed along): the one with the stronger
discriminator line in the marks. The tone that read a clear word stays for
its carrier's burst, and over the next bursts of the same carrier unless a
pitch keys with Morse's two mark lengths. A tune is seen live, 64 ms
spectrum frames one frame late: another note in a gap of the tone (the
discriminator's spectrum while the discriminator reads the keying and the
carrier is up; the channel's in a whole gap) for two frames in a row. A
carrier tracker per channel (+-3.5 kHz) gives the bursts and segments the
whole-carrier bearing uses, and the sub-tone (a discriminator line 60 -
260 Hz).

CPU: 0.4 - 0.7 % of real time on a desktop x86 core with one keyed carrier,
1.8 % with a PicCon-style FM fox (tune and CTCSS: the discriminator views
and the carrier tracker), 1 - 4 % with 3 - 8 carriers (offline `decoder
--file`; not measured on a Pi). Memory: 6.5 MB peak with one carrier, 9.4
MB with the 6-transmitter sprint scene.

## Testing

```bash
make -C kraken_doa_v2/plugins PLUGIN=morse
python3 plugins/morse/tools/morse_gen.py fox.cf32 --ardf sprint --fox 2 --mode am --seconds 60
plugins/morse/build/decoder --file fox.cf32
# several foxes at known bearings: plugins/sdk/tools/uca_scene.py SCENE.json scene.cf32, then
plugins/morse/build/decoder --file scene.cf32 --channels 5 --uca 0.12
MORSE_DEBUG=1 plugins/morse/build/decoder --file fox.cf32   # per channel: levels, words, transmissions
```

`tools/morse_gen.py` writes one transmitter per file: A1A, A2A (continuous or
keyed carrier), FM (continuous or keyed carrier); any text, WPM, Farnsworth,
word gap, hand-keying jitter, key edge shaping, drift; one on-air period or a
cycle, `--ardf classic|sprint --fox N` for the IARU codes and timing (the
`--slot` / `--period` override shortens a test loop).

Debug playback (`tools/testsignals.json`): `morse-ardf-sprint` (five foxes
in turn a few hundred Hz apart + a CW beacon, 60 s) and
`morse-mixed-emissions` (an A1A beacon, an FM fox and an A2A finish beacon
keying at once, 30 s).

### Results: PicCon-style FM foxes (2026-12-05)

Generated foxes (`tools/morse_gen.py --piccon`: an ID once around a tune, FM
MCW, with and without CTCSS), and a real recording of one such fox (not in
the repo). Before = the plugin before this work, after = now:

| Test | Before | After |
|---|---|---|
| ID orders id / id,tune / id,tune,id / tune,id, CTCSS 0 / 100 / 162.2 Hz, tones 500 - 1500 Hz, 40 - 70 dBHz (57,600 runs) | IDs read 44 / 39 / 33 / 24 / 11 % at 70 / 55 / 50 / 45 / 40 dBHz; 7,677 runs named an ID that was not sent | IDs read 67 / 74 / 75 / 50 / 44 % (without CTCSS 84 / 91 / 95 / 80 / 79 %, with a 100 Hz sub-tone 51 / 56 / 57 / 28 / 12 %); 718 runs named an ID that was not sent (a letter added, lost or wrong at an end: TK1ABC, E1ABC, K1ABK) - not solved |
| the real recording | a wrong ID named, 9 packets | its callsign named, 87 packets from 0.73 s before the first ID's end to carrier-down |
| reconstructions of it at 60 / 50 dBHz (3 seeds each) | nothing named | named, 88 packets, no other event |
| the same at 45 / 40 dBHz | nothing named | named in 1 and 2 of 3 runs (a few packets), never a wrong ID |
| one fox, 30 s bursts (15 s tune, then the ID), 60 / 50 dBHz | nothing named | named in the first cycle (11 of 12 runs; the 12th in cycle 3) |
| the same at 45 dBHz | nothing named | without CTCSS named (cycle 1 - 2); with CTCSS 162.2 Hz not named (letters lost) |
| 2 - 3 foxes taking turns on one frequency (0 / 40 / 300 Hz apart, same or different CTCSS), and overlapping | over-scenes pulled to 26.8 deg off, packets while the other fox was on | every bearing within 0.3 deg, no packet while another fox's carrier is on |
| false alarms: noise, carriers, AM tone, ELT, swept beacon, FM with CTCSS only, FM tune only, AM / NFM voice | 0 | 0 events, 0 packets |
| the `morse-piccon` playback entry offline / through the decoder engine (6 noise seeds) | nothing named | both named at 59.9 / 200.0 deg, both named in 6 of 6 |

With "Whole carrier" a fox gets its bearing from the burst its ID is in,
1.25 s back from the ID (what the host keeps) to carrier-down: with the ID
at the end of a 20 s burst that is about 7 % of the burst; with the ID at
the start (the `morse-piccon` entry's W2XYZ) 85 %. "Whole carrier + next
bursts" carries the fox into its next bursts (99.9 % of 9 of
10 bursts from the third cycle in those tests) only when its CTCSS is measured: two foxes alike in frequency,
level and CTCSS are indistinguishable, and the presumption then gives the
second fox's tune the first one's bearing.

### Results (2026-11-27)

Decode matrix, 24 s files at 45 dBHz unless noted - the right fox named
every time:

| Signal | Words right | Notes |
|---|---|---|
| A1A 12 / 25 / 40 WPM | 6/6, 11/12, 22/22 | the miss is the last word, cut by the file end |
| A1A 5 WPM | 2/3 | |
| A2A MOE 10 WPM, MO 8 WPM, MO5 15 WPM | 5/6, 5/5, 6/7 | |
| A2A keyed carrier MOI 12 WPM | 6/7 | |
| FM 3 kHz dev, FM 5 kHz dev (800 Hz tone), FM keyed carrier | 5/5, 7/7, 4/5 | |
| hand keying +-12 % (A1A, A2A) | 7/7, 4/5 | |
| drift 10 Hz/s; 8 kHz off the VFO centre | 5/6, 5/5 | |
| Farnsworth 18/10 WPM | after the first word | the gaps are learned from the first few |
| A1A 30 dBHz | 4/6 | ID confirmed |
| A1A 27 dBHz | 2/5 | ID confirmed, some letters wrong |
| A2A 33 dBHz / 30 dBHz | 2/4 / none | |
| narrow FM 33 dBHz | 4/6 | |

Repeater IDs and PicCon-style controllers (FM MCW at 42 - 45 dBHz):

| Signal | Result |
|---|---|
| repeater ID once, carrier up around it: W1XYZ/R 20 WPM, DE K2ABC/R 15 WPM, VE3XYZ 10 WPM | each decoded at 100 % fit, a talker with a bearing from its last letters |
| "DE K1ABC FOX" FM, 1 kHz-class tone: 5 / 13 / 20 WPM | read right, K1ABC a talker |
| the same, 800 Hz tone at 3 kHz deviation (its first sidebands nearly vanish), 8 WPM | the speed right, 2 letters wrong in 40 s (fit 95 %) |
| Farnsworth 18/8, 15/10 | right from the second letter |
| Farnsworth 13/5, 20/5, MOE 15/5 (A2A) | the first word or two in single letters, then right |

Narrow VFOs through the real decoder engine (`digi_test --vfo-rate`), a fox
on the VFO centre with CW beacons 1.2 and 2 kHz away: A1A named at 1, 2, 3, 6
and 12 kHz (the neighbours from the width that holds them); A2A with a 1 kHz
tone from 3 kHz, nothing at 1 - 2 kHz (with the `VFO` hint). The same test
found two foxes muting each other: a carrier exactly two tones below an A2A
fox and that fox's carrier made an equal-power "pair" around its lower
sideband - fixed (a centre with one pair must be about as strong as the pair).

Options: Passband +-1 kHz keeps one of two transmitters 2.4 kHz apart; Signal
gate 12 dB removes all text from AM voice and still decodes a 30 dBHz fox (20
dB gates it off); Tone 1500 on a 1500 Hz A2A fox gives 3 dB more S/N than
Auto, a wrong tone decodes nothing.

False alarms, 120 s each: noise, AM voice, a bare carrier, a steady AM tone,
a swept-tone ELT, a keyed swept-tone beacon (periodic pulses) - 0 events, 0
valid frames, 0 talker packets.

Bearings (`uca_scene.py`, 5-element UCA r = 0.12 m, scene SNR 8 dB):

| Scene | Truth | Decoded |
|---|---|---|
| sprint: MOE, MOI, MOS, MOH (-6 dB), MO5 + CW beacon | 30, 100, 170, 240, 310, 200 | 29.9, 100.0, 169.8, 240.3, 309.9, 200.1 |
| mixed: A1A beacon, FM fox, A2A keyed-carrier finish beacon (-4 dB) | 60, 150, 290 | 59.9, 149.9, 289.8 |

The `morse-ardf-sprint` playback entry as `make_testsignal.py` builds it,
with the noise the playback adds (its `noise_rms`): 29.9, 100.0, 170.1,
239.8, 310.0, 199.9; without noise 30.0, 100.0, 170.0, 240.0, 310.0, 200.0.

The sprint scene through kraken_doa's real decoder engine (`tools/digi_test`,
a 48 kHz VFO resampled to the plugin's 32 kHz over the plugin pipe): the
same six transmitters, the same table and `sprint, 12 s per fox, cycle
1:00`. Classic timing, A1A at 36 dBHz with hand keying, 330 s: each fox on
for 58 - 60 s, `classic, 60 s per fox, cycle 5:00`, every next slot
predicted to the second.

Real recordings: an SDRplay demo of the 40 m CW band (125 kS/s) - readable
QSO text from several stations at 13 - 26 WPM, each on its own carrier; a
KiwiSDR recording (12 kS/s, receiver AGC) and a PI4 beacon (4-tone FSK) -
garbled text, no events or talkers.

Not done: a Pi CPU measurement, a live debug playback in the browser (the
`morse-piccon` entry was played through a TEST kraken_doa and read over its
API: both foxes at their bearings in 3 runs of 3 minutes after the last
fixes, one fox missed in a run before them), the
Windows (MinGW) and glibc (zig) syntax checks (neither compiler on the
development machine), a real ARDF fox recording (none at hand - one would
be the next test).

## Sources

- IARU Region 1 ARDF Working Group, *Rules for Championships in Amateur
  Radio Direction Finding, Part B* (2025): 28.2 (classic codes and cycle),
  S6.3 / S6.4 (sprint codes, speeds, 12 s slots), F28 / FT2.6 (foxoring),
  T2.6 / T2.8 (80 m A1A, 2 m A2A 70 - 80 %, 8 - 15 WPM, 50 ppm).
- ARRL, *USA ARDF Rules* (8 July 2024): the same codes and cycles; 2 m A2A.
- ITU-R M.1677-1, *International Morse code* (characters, the 1 / 3 / 1 / 3
  / 7 unit timing).
- Written from those texts and measurements; no other decoder's code was
  used.
