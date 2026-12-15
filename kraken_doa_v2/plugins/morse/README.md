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

Speed 3 - 50 WPM, found by itself from the marks (dot = u + b, dash = 3u +
b, the gap in a letter u - b: the detector's lengthening b cancels out), also
for codes of one mark kind (MO is all dashes, MO5 has five dots). Each
transmission is read at its own speed: a fox that sends its next ID at
another speed (a PicCon controller set anywhere from 3 to 31 WPM) is read
as if heard for the first time, and the table shows the speed of the ID
read last. Letter and
word gaps follow the sender, including Farnsworth timing (letters fast,
gaps stretched - tested from 18/8 to 20/5 WPM: the gaps are learned from the
first word or two, and a word gap of several seconds doesn't end the
transmission). Hand keying with +-12 % timing jitter reads cleanly. Repeater
IDs (FM, once per ID, 10 - 20 WPM) and PicCon-style fox / beacon
controllers (FM MCW, 3 - 31 WPM, with or without Farnsworth) are covered -
results below.

**FM foxes with a tune** (a PicCon-style controller keying a handheld FM
radio: carrier up, a melody, the callsign once at ~20 WPM on an AF tone, a
CTCSS sub-tone under all of it; ID - tune - ID, tune - ID, ID - tune or ID
alone): the ID is read in any order, from the first cycle (a slow ID right
after the tune: see below), with or without
CTCSS. The tone is taken only on keying evidence - a pitch whose marks have
Morse's lengths and whose gaps are quiet - so a tune's notes are never the
tone, and the tone that read a clear word stays over the tune and the next
bursts. The tune ends a transmission (no Morse is read in it). A word
less than a word gap (7 dots at its own speed) from a tune has an
uncertain edge - the tune's last note may be its first letter - unless
its pitch settles it (the transmission began at the locked pitch and the
tune does not touch the word): it is "cut", and so is a word the tune's
start broke off (its last letters may be missing). A cut word, or one
that is the start or end of a known callsign, never names a transmitter.
The cost: a fox that sends its ID less than a word gap after its tune
(10 - 15 WPM, a 0.45 s pause) is named mostly from its second burst on,
once its pitch is locked (10 WPM: 26 % in the first cycle, 52 % by the
second; before 50 / 63 %). At 3 - 6 WPM a word gap is 1.4 - 2.8 s, longer
than a controller's pause after its tune: such a fox's first burst is not
named, and its later ones not always (20 - 56 %: results below).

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
clearly - a repeater IDs once; a second sighting counts only when it began
after the first one ended, not the same word read on a second channel).
**One transmitter per carrier**: a callsign one letter (added, lost or
changed) from a transmitter named on the same carrier (within 25 Hz, the
same sub-tone, or read at the same time on another channel) is that
transmitter read two ways - the one sighted more often is its name. A name
from one sighting is provisional: when the other reading is sighted more
often, the provisional one is forgotten (`host.talker_forget`: its row and
bearings go, event "X was Y read wrong - forgotten"); a single sighting one
letter from a name sighted twice names nothing. ARDF codes keep their own
rules (they are each other's prefixes). The marks of the word that names a
transmitter count too, as far as the receiver still has their samples (up
to ~28 s back; 1.25 s from a receiver that keeps only its default): a
repeater's single ID gets its bearing from the whole word. Its DoA comes from exactly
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
down, and inside a burst SEGMENTS that end at a frequency or
envelope-mix step (someone keying up on top) or a sub-tone change (one
appearing, vanishing or changing: another transmitter took the carrier
over). What no segment can show: a gap-0 handover between two transmitters
with the same sub-tone and the same carrier (within the tracker's ~30 Hz;
the level starts no segment) - in the reviewer's 100 handover scenes 2
are such, and they hold 342 of the 356 packets that went to the wrong fox
or mixed two (the rest: 5 at a 40 Hz handover, 9 around sub-tone
splits); and a second transmitter keying up 10
dB under the first on the same sub-tone (+0.4 dB of level; 142 of 157
mixed packets in its 57 overlap scenes). An ID read in a segment
attributes that segment to its transmitter: `kp::Talker` packets back to
back (<= 0.24 s, `bw_hz` the carrier's occupied width, kept 1.5 kHz clear
of any other channel's carrier) from the segment's start to its end, 20 ms
clear of its edges - the plugin asks the receiver to keep 30 s of the VFO's
samples for that (`host.keep_stream`; 14.4 MB at 24 kHz with 5 antennas),
so an ID at the end of a 20 s tune gives the whole tune its bearing. Only a
segment that began at a carrier-up the channel saw, with no other channel's
carrier near it since, goes back to its start; any other gets the last
1.25 s before the ID, as before - one a step began (someone keyed up on
top, or left) may still hold whoever keyed up, and one the channel's start
began had the carrier up before it could see. The reach also stops after
any word keyed in the segment before the ID that was not read as this
callsign (two or more letters - a tune's notes read as Morse are single
letters): foxes taking turns in one segment, or an earlier ID garbled, are
not taken for this one. And only a confirmed callsign reaches back - read
twice, or again within 30 minutes, and no callsign one letter from it named
on the carrier or heard in those 30 minutes: a callsign read once may be a misreading (K1ABCE for K1ABC), so
its first sighting gets the last 1.25 s, and the rest of that burst follows
when a second sighting confirms the name while the receiver still keeps it
(an ID, tune, ID fox: at its second ID). A receiver that keeps less
(a wide VFO; an older kraken_doa: its default 1.5 s) gives as far back as it
keeps - 1.25 s on an older one. No samples are sent twice for a transmitter
(its marks first, then its carrier; a channel handing it to a clearer one). The transmitter is on the air from carrier-up (when its ID is
in the burst's first segment) to carrier-down. An ID at the very end of a
burst (its carrier down less than ~0.6 s after it, before the word is
decoded) still names the closed segment: its packets (from its start,
as above), the burst counted, the transmitter off the air at once. A
step stops the packets
until an ID confirms the transmitter again. The tune before an ID in the
same burst gets its bearing once the ID is read (the receiver keeping 30 s);
a burst WITHOUT an ID gets none - unless *Whole carrier +
next bursts* is chosen (opt-in) and the burst is **presumed**: the channel's last two bursts
were both named by that transmitter's own ID, the new one is within 12 Hz,
6 dB and 1.5 Hz of sub-tone of the last one (a CTCSS sub-tone measured on
both - without one, nothing is presumed), no other transmitter was ever
named within 1.5 kHz, and the last burst ended within 15 minutes. A burst
no ID named breaks the run (foxes taking turns are never presumed), and a
clean ID of another transmitter in a presumed burst ends it at once. **An
alike transmitter within ~15 Hz on the same sub-tone (and within 6 dB) is
taken for the fox for a whole burst** - measured: a second fox 14 Hz from
the first, same sub-tone and level, taking turns after the first one sent
twice in a row, gave its tune the first one's bearing (83 packets, 44 deg
off); at 18 Hz it was not presumed. Nothing in the signal tells two such
foxes apart, so presumption is not the default. A1A, A2A and FM keyed together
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
| FM bearing | Whole carrier (default: from carrier-up - up to ~28 s back, as far as the receiver keeps -, through the tune, to carrier-down - once an ID named it) / Whole carrier + next bursts (also a fox's next bursts from carrier-up when carrier, level and sub-tone match - a lone fox's tune; two alike foxes taking turns get mixed up) / Marks only |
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
carrier is up; the channel's in a whole gap, once the carrier's frequency
is measured) for two frames in a row. Where a tune played is kept across
tones (at a new tone found again over the kept frames) for the word-gap
rule above. A
carrier tracker per channel (+-3.5 kHz) gives the bursts and segments the
whole-carrier bearing uses, and the sub-tone (a discriminator line 60 -
260 Hz). Its AFC looks only +-31 Hz (half the lowest sub-tone: a sub-tone's
comb lines around an FM carrier are stronger than the carrier and pulled it
off - and pulled two channels onto one line, which then stayed: 7.6 % CPU
after an hour), a channel is not replaced by a nearby line before its
carrier has been up 1 s (its sub-tone measured), and a line inside a held
FM carrier's occupied width is that carrier's sideband, not another
transmitter - while that carrier's own line is there (a channel off the
air, held up by the next fox's carrier next to it, hid two sprint foxes
otherwise). An FM carrier under a strong sub-tone is one carrier: its
spectrum is a comb of lines a sub-tone apart (at 624 Hz deviation on 94.85
Hz the carrier's own line is weak and the 5th pair the strongest), so the
finder follows each comb out over gaps of up to 3 missing lines (Bessel
zeros) and puts the channel at the comb's mirror centre; once the carrier's
sub-tone is measured its occupied width (99 % of its power) is its own, a
line whose mirror around it is as strong is its sideband, and its comb is
remembered for 6 s (the lines fade for seconds after carrier-down and a
squelch tail adds a pair). On such a carrier the tone is the
discriminator's line - the AM search over the channel's spectrum is off
there (the comb's pairs, and the tone's products with the sub-tone, key
along with the ID) - and a tone that keys the discriminator is this
carrier's when its sidebands rise with it or its carrier line drops with
it (FM scales every line by J0). The noise the carrier detectors work
against is a low quantile of the finder's blocks inside the passband (a
strong FM signal fills the blocks around it); a channel learns its own
ratio to it only while that noise has been steady for a second (within 1
dB) - a strong FM fox coming up raises it 8 - 9 dB at 80 dBHz, a channel
that learnt its ratio then sat ~1.8 dB under the real noise and its
tracker went up in the pause after the fox.

CPU (offline `decoder --file`, user + sys time, a desktop x86 core; not
measured on a Pi): 0.4 - 0.7 % of real time with one keyed carrier, 2.2 %
with a PicCon-style FM fox with CTCSS (101 s file; the discriminator views
and the carrier tracker), 2.7 % over an hour of a two-fox CTCSS file
repeated 36 times - flat: one channel the whole hour (an earlier version
gathered duplicate channels on one carrier and reached 28 %), 1 - 4 % with
3 - 8 carriers. Memory: 6.8 MB peak with one carrier, 9.7 MB with the
6-transmitter sprint scene.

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

### Results: a strong sub-tone (2026-12-15)

The job's regression kit (4,210 runs per decoder: held-out seeds, the
baseline beside this version; transmissions named):

| Group (held-out seeds) | before | now |
|---|---|---|
| FM foxes, CTCSS 67 - 254.1 Hz at 300 - 800 Hz deviation, 3 - 31 WPM (384) | 133 (34.6 %) | 167 (43.5 %) |
| random scenes over all of it, VFO 12 - 48 kHz (288) | 155 (53.8 %) | 185 (64.2 %) |
| speed pairs, no / weak sub-tone (2,552) | 1,366 (53.5 %) | 1,387 (54.3 %) |
| the README's claims (472) | 391 (82.8 %) | 415 (87.9 %) |
| talker packets more than 30 Hz off the true carrier | 1,736 | 106 |

Named FM rows that show "FM <tone> Hz": before 390 of 1,960 in the pairs
(1,292 empty), now 1,911 of 2,125. The real recording of a fox with a 94.85
Hz sub-tone at 624 Hz deviation: one channel at its carrier, named as FM
788 Hz at 9 WPM by file (2.4 MS/s and 48 kHz) and at a 24 / 48 kHz VFO, with
no text from its comb lines (before: 25 channels, junk text, not named at
48 kHz). Not met: a 12 kHz VFO reads its callsign as two words (a tune seen
inside the ID); runs naming a wrong ID rose in the pairs with a weak
sub-tone and a tune (21 -> 34, mostly a first letter added or changed at
the tune / ID boundary).

### Results: speed 3 - 31 WPM and a speed change (2026-12-16)

The common test kit: 4,210 runs - pairs of transmissions at 3 - 31 WPM
(fresh and after another speed), sequences of 6 - 10 transmissions,
sub-tones, a 50 - 70 dBHz envelope, two real recordings (16 paths),
the 2026-12-06 PicCon matrix as a regression set, false alarms; every
scene on development seeds and on held-out seeds that no rule was tuned
on. Before = main (2ff11dea), after = this version (3f328b40):

| | Before | After |
|---|---|---|
| a fresh single ID named, 3 / 4 / 5 / 6 / 8 WPM | 0 / 22 / 62 / 62 / 81 % | 66 / 62 / 72 / 69 / 84 % |
| ... 10 / 13 / 16 / 20 / 25 / 31 WPM | 81 / 84 / 84 / 81 / 88 / 34 % | 84 / 88 / 91 / 84 / 91 / 94 % |
| of the second transmissions a fresh decoder names, lost after another one (dev / held-out) | 24.7 / 23.4 % | 9.5 / 7.5 % |
| the table's WPM is the speed just read, <= 8 / > 8 WPM | 80.9 / 99.4 % | 97.5 / 99.0 % |
| transmissions named: pairs / sequences / sub-tones / envelope / recordings | 52.5 / 52.0 / 33.5 / 52.6 / 62.5 % | 66.2 / 57.1 / 37.2 / 63.7 / 75.0 % |
| the PicCon regression set: named | 83.4 % | 83.7 % (43 transmissions lost, 46 gained) |
| runs publishing an ID not sent: pairs / sequences / sub-tones / envelope / recordings / PicCon set | 29 / 5 / 2 / 4 / 0 / 9 | 20 / 7 / 10 / 6 / 2 / 7 |
| CPU time of the kit's timing files (least of 3 runs) | 1 | 0.86 - 1.10 |

Held-out alone: fresh IDs 3 - 31 WPM 62 / 56 / 62 / 56 / 75 / 81 / 88 / 88
/ 81 / 94 / 94 % (before 0 / 25 / 50 / 56 / 75 / 81 / 81 / 81 / 81 / 88 / 44 %),
lost after another transmission 7.5 % (23.4 %), the PicCon set 81.8 %
(82.8 %).

Not reached. A fresh ID is named 95 % of the time at no speed (the misses
at 3 - 8 WPM are mostly with a weak sub-tone; with none, 75 - 100 % by
generator). An ID after its tune is named from the second burst on in
20 - 80 % (3 - 31 WPM), not 90 %. Each group loses some transmissions it
named before - 4 - 8 % of them (the recordings 2 of 16), gains
outnumbering them in every group: mostly an ID right after its tune with
a letter in front or its first letter changed - the tune's last note, at
the ID's own pitch, read into the ID ("TWW9PBI" for WW9PBI at 10 WPM) -,
and a variant chosen with a speed taken from tune notes that smears a 13
WPM ID's dots ("OTP"). Some were named wrong: the new wrong IDs are one
letter off, most often in front. The CTCSS cases (a sub-tone's product
taken as the tone, the table's Mode) are a separate change's.

### Results: the tune / ID boundary (2026-12-06, round 3)

The reduced PicCon matrix: orders tune,id and id,tune,id x CTCSS 0 / 100 /
162.2 Hz x tones 500 / 800 / 1000 / 1500 Hz x 10 / 15 / 21 / 25 WPM x
deviation 0.5 / 0.85 / 3 kHz x 70 / 55 / 50 dBHz, 10 seeds, 3 cycles each
(8,640 runs; a 0.45 s pause between the tune and the ID). Before = round
2, after = now:

| | Before | After |
|---|---|---|
| runs that published an ID not sent / still list it at the end | 195 (2.26 %) / 166 (1.92 %) | 87 (1.01 %) / 66 (0.76 %) |
| ... ID after the tune (tune,id) | 143 / 120 | 55 / 40 |
| ... 10 / 15 / 21 / 25 WPM (published) | 92 / 61 / 19 / 23 | 31 / 31 / 5 / 20 |
| a letter in front (T, E) / first letter lost / first changed | 68 / 47 / 29 | 7 / 24 / 19 |
| IDs read / runs that named the ID | 75.4 % / 84.8 % | 76.5 % / 83.8 % |
| tune,id at 10 WPM: named in cycle 1 / by cycle 2 / at all | 50.1 / 62.8 / 69.7 % | 26.3 / 51.9 / 64.5 % |
| tune,id at 15 WPM: named in cycle 1 / at all | 55.1 / 79.2 % | 39.5 / 78.5 % |

21 and 25 WPM and id,tune,id name as before (+-1 %). The pause after the
tune at 0.2 / 0.45 / 0.85 / 1.5 s (a 10 % sample, 3,434 runs): wrong IDs
still listed at the end 21 / 15 / 11 / 11 before, 11 / 8 / 4 / 9 now;
runs named 85.5 / 83.4 / 87.7 / 88.3 % before, 81.1 / 83.2 / 87.2 / 88.2 %
now (at 0.2 s the rule holds the most IDs back: tune,id 76.7 -> 67.7 %).
The reviewer's sets: e1 48/48 bursts (44 before), no wrong packet; e3
349/378, no wrong packet or name; e7 wrong names in 6 / 4 scenes of 160
(ever / at the end; 9 / 7 before), 238 bursts named (241). The real
recording and its rebuilds, the two- and three-fox scenes, the false
alarms and the playback entries: as before or better (every fox in the
turn-taking scenes named, none of the 4 packets that came while no fox was
on, the morse-piccon entry through the decoder engine 6 of 6 seeds).

Not reached: no wrong ID at the end and <= 0.2 % published. Of the 66
runs still listing one, 51 listed one before too (49 the same reading):
a tune note close to the ID's pitch (inside the key observable's +-125
Hz) right before an ID whose pitch is already locked - a T or E in front,
the first letter changed -, and misreadings at 50 - 55 dBHz with no right
reading one letter away to set them right (44 of the 51 at 50 / 55 dBHz).
15 are new (12 tune,id; 4 at 25 WPM losing a last letter). e7's are
tunes at the ID's own pitch more than a word gap before it and single
garbled readings (SL1XX, S4ZZZ, EK1ABC).

Two foxes keying at once, 40 Hz apart, the second 6 dB under the first
(h2's over_d40_g-6): the first is named, its bearing 2.3 deg off, 6 of its
25 packets come while the other is on - one carrier to the tracker, with
no step to split it. Not handled.

### Results: after an independent review (2026-12-06)

A reviewer's scenes, each packet sorted against the generator's truth
(ok / wrong transmitter / mixed / nobody on the air / older than the host
keeps / longer than allowed): bursts named, wrong + mixed packets, scenes
with a wrong name ever published / still listed at the end. Before = the
plugin before the PicCon work, then the first PicCon version, now:

| Set (scenes) | Before | First PicCon version | Now |
|---|---|---|---|
| e1 ID at the end, carrier tail 0 - 1.5 s (12) | 0/48 named | 42/48, on the air through the gap with tails <= 0.5 s | 44/48, 0 wrong; the transmitter is never left on the air past its burst (before: 30 - 42 s with tails <= 0.5 s) |
| e2 two foxes taking turns, offsets, gaps, sub-tones (100) | 0/400, 22 wrong, 6 wrong names | 234/400, 2013 wrong + 28 mixed, 8 wrong names | 253/400, 345 wrong + 11 mixed (of 15,063), no wrong name |
| e3 one fox, CTCSS x C/N0 (126) | 99/378, 167 wrong, 28 wrong names | 298/378, 137 wrong, 4 wrong names | 349/378, 0 wrong, no wrong name |
| e4 doubling, a voice on top (57) | 2/189, 54 wrong, 18 wrong names | 58/189, 188 wrong + 39 mixed, 2 wrong names | 112/189, 0 wrong + 157 mixed, no wrong name |
| e5 presumption cases (54) | 0/270, 54 wrong, 18 wrong names | 179/270, 0 wrong | 197/270, 0 wrong (with presumption: 523 wrong - the alike-fox hole above) |
| e6 handover to a fox 10 dB weaker (48) | 0/96 | 8/96, 579 wrong, 25 wrong names | 71/96, 0 wrong + 2 mixed, no wrong name |
| e7 random single foxes (160) | 110/480, 222 wrong, 32 wrong names | 234/480, 104 wrong, 7 wrong names, 11 packets older than the host keeps | 241/480, 124 wrong, wrong names 9 ever / 7 at the end, none older than the host keeps |

What is left, explained: of e2's 356 wrong + mixed packets 342 are in 2
scenes - a gap-0 handover between two foxes with the same sub-tone and
level, 0 / 20 Hz apart (within the tracker's ~30 Hz: nothing in the
signal changes) -, 5 at the same handover 40 Hz apart and 9 (2 - 4 a
scene) around the split of the three gap-0 handovers to another sub-tone.
e4's mixed: 142 of 157 are a second transmitter keying up 10 dB under the
fox on its sub-tone, 0 or 300 Hz away (+0.4 dB of level, no step); the
other 15 (5 a scene, 40 / 100 / 2000 Hz away) come before the mix step
is seen. e6's 2 are at a 0.2 s overlap. e7's wrong names are single
garbled readings with no right one on the carrier to set them right
(SL1XX for DL1XX, EK1ABC, S1CD, ...): naming only after two sightings
would remove most (3 of 160 left, measured on an earlier build) but name
180 instead of 232 bursts of 480 and never a repeater that IDs once - not
built. e1's 4 misses are the second burst of each 162.2 Hz scene: the
ID's K right after the tune is lost ("1ABC", a cut word, names nothing).

Also measured: the real recording and its rebuilds at 60 / 50 dBHz - its
callsign, 87 / 88 packets, no other name; carrier and sub-tone tracking at
80 / 70 / 55 dBHz with a 32 / 12.5 / 2 kHz VFO, CTCSS 0 / 100 Hz: the
ID named in 3 of 3 runs in all 18 cells, no wrong name (the first PicCon
version: 1 of 3 with CTCSS in a 2 kHz VFO at 80 / 70 dBHz, two wrong
names);
an hour of a two-fox CTCSS file (36 repeats of 99 s): 1.00 channel in
every 100 s window after the first, 2.7 % CPU over the hour (the first
PicCon version: 2.5 channels in the first 300 s, 8 - the maximum - from
1500 s on, 28 % CPU); one CTCSS fox (101 s): 2.2 % (first version 2.1 %,
before 0.5 %);
the playback entries: every fox at its bearing (within 0.2 deg). In
morse-ardf-sprint MOH and MO5 get 2 / 10 packets (16 / 25 before): MOH's
first word starts at its carrier-up and is cut, MO5's channel is made 1.5
s into its slot, so each is read clean once in its 12 s and named on its
second ID.

The PicCon matrix again (57,600 runs: ID order x CTCSS 0 / 100 / 162.2 Hz
x tones 500 - 1500 Hz x 10 - 25 WPM x deviation 0.5 / 0.85 / 3 kHz x C/N0,
20 seeds; 3 cycles each), IDs read at 70 / 55 / 50 / 45 / 40 dBHz:

| | 70 | 55 | 50 | 45 | 40 |
|---|---|---|---|---|---|
| all | 76.8 % | 82.0 % | 82.8 % | 66.6 % | 50.9 % |
| the first PicCon version | 67 % | 74 % | 75 % | 50 % | 44 % |
| no CTCSS | 84.3 % | 89.2 % | 95.5 % | 84.8 % | 84.3 % |
| CTCSS 100 / 162.2 Hz | 75.7 / 70.4 % | 80.5 / 76.2 % | 78.3 / 74.5 % | 58.2 / 56.9 % | 30.4 / 38.1 % |
| deviation 3 kHz | 60.8 % | 62.5 % | 60.2 % | 64.3 % | 57.6 % |
| ID after the tune (tune,id) | 56.1 % | 70.4 % | 73.9 % | 55.2 % | 51.2 % |

Not solved: 751 runs (1.3 %; the first version 718) published an ID that
was not sent, 620 still list it at the end - 403 of them with the ID
right after the tune: the tune's last note at the ID's pitch joined to
its first letter (a T in front, 135), the first letter lost (188) or
changed (130). Such a reading comes back the same in every cycle, so it
is sighted as often as the right one or more, and one transmitter per
carrier keeps the wrong one. 70 dBHz still reads less than 55 in most
rows (without CTCSS 84 against 89 %); a 3 kHz deviation with CTCSS is the
weakest case (37 - 58 %).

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
from carrier-up to carrier-down (up to ~28 s back from the ID, what the
receiver keeps for the plugin): 99.9 % of a 20 s burst with the ID at the
end and of W2XYZ's burst with the ID at the start (the `morse-piccon`
entry through a test kraken_doa; before the longer stream 7 % and 85 %).
The bearing then appears when the ID is read (~20 s after the burst began
for an ID at the end), its DF list times are the samples' own. "Whole carrier + next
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
