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
| 6 - 12 kHz | FM MCW at a small deviation (its sidebands reach +-2 - 4 kHz); several foxes a few hundred Hz apart. Both real recordings of a PicCon-style fox are named at 12 kHz too, but its tune notes reach past +-6 kHz: 24 kHz is the width for one |
| 24 - 32 kHz | a PicCon-style FM fox (an ID tone at ~1.4 kHz deviation, a strong sub-tone, tune notes up to 4.5 kHz deviation); every fox of a set even when their crystals are a few kHz apart |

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
controllers (FM MCW, 3 - 31 WPM, with or without Farnsworth) are read, but
not every transmission is named - how often, by speed and sub-tone, is in
the results below.

**FM foxes with a tune** (a PicCon-style controller keying a handheld FM
radio: carrier up, a melody, the callsign once at ~20 WPM on an AF tone, a
CTCSS sub-tone under all of it; ID - tune - ID, tune - ID, ID - tune or ID
alone): the ID is read in any order, from the first cycle (a slow ID right
after the tune: see below), with or without
CTCSS. The tone is taken only on keying evidence - a pitch whose marks have
Morse's lengths and whose gaps are quiet - so a tune's notes are never the
tone, and the tone that read a clear word stays over the tune and the next
bursts. The tune ends a transmission (no Morse is read in it). Where the
tune ends is judged by sound runs: every 64 ms spectrum frame of the
discriminator is quiet, sound at the ID's pitch or a line at another
pitch - a note, held at one pitch through two frames (a mark's edge or a
key click lasts one) - and frames with sound and no quiet frame between them are one run;
a run with another pitch in it is the tune's, all of it - so a note at
the ID's own pitch played right before or after the tune's other notes is
the tune's last (or first) note, not a mark, at any speed. A word with the
tune's notes in it is "cut", and so is a word the tune's start broke
off. (Not on an AM tone or a carrier keyed with its marks: there the
discriminator holds no tune.) A cut word never names
a transmitter it has not named before; one that is the start or end of a
known callsign names it only once read more often than that callsign (then
the callsign, one letter longer, was the misreading and is forgotten).
A sub-tone is no tune: no line of its comb, at any order, is taken for
another note (94.8 Hz at 620 Hz deviation reaches past the ID's tone), the
rest of the channel's spectrum is judged in a gap of the ID against the
other gaps (a channel that moves onto a second fox 300 Hz away sees its
comb's lines at new places, not a tune).
The tune is looked for again whenever the keying's levels turn valid
(a slow ID after its tune: the tune's last note at the pitch is not its
first letter).
Measured (results below): a fox whose ID follows its tune is named from
the second burst on at 56 - 96 % depending on speed, its first burst at
43 - 100 %; a tune's note close to the ID's pitch can still add or change
a letter at 3 - 5 WPM.

**A second look at each FM word.** The start of an ID is read while the
decoder is still learning the signal (its levels turn valid about three
marks in), so a slow ID's first letter could come out lost, cut or with a
tune note in front of it (K1ABC read A1ABC, 1ABC or EK1ABC). Once a word of
three letters or more from an FM transmitter is complete, the decoder reads
its start again from the last 48 s of the channel's discriminator, with the
word's own pitch, levels and speed: a mark counts as the word's only at its
pitch (within 3 Hz), a dot or a dash long, with the carrier up, and with
quiet on every pitch right before it and after it (a tune's note at the ID's
pitch has another note next to it). Where that quiet cannot be measured -
the word's marks too weak over its gaps for a level, or no room under the
marks for a note to show - no mark is added in front of the word: the look
can then only confirm the first reading (a mark the first reading has stays
unless a test measures it as not the word's). The new reading replaces the
first one only when the rest of the word reads the same, the look reached a
word gap, the carrier's start or another sound before it, and every mark of
it is the word's own; otherwise the word stays as read. A new reading takes
no packets from the transmission around it. Words on a keyed carrier (A1A)
or an AM tone (A2A) are left as read, unless the discriminator keys the tone
too.

Measured against the build before it on 1,500 FM foxes drawn for the check
(three transmissions each, 3 - 31 WPM, with a tune or not): foxes that get
a wrong ID at some time 22 -> 3, transmissions named 4,145 -> 4,216 of
4,500, none lost, no named transmission with fewer bearing packets, packets
sent to an ID not sent or outside its transmission 1,750 -> 93. It costs
the decoder 7 - 9 % more CPU time and 1.6 MB per carrier followed. The
tables and what is not met: *Results* below.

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
its first sighting gets its carrier from the word's first mark on (at 3
WPM a 6-letter ID is 25 - 30 s: what is older than the receiver keeps is
left out), and the rest of that burst follows when a second sighting
confirms the name while the receiver still keeps it (an ID, tune, ID fox:
at its second ID). A receiver that keeps less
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
pitch keys with Morse's two mark lengths. On a carrier keyed with its
marks (A1A / A2A keyed) a pitch must also show its sideband pair in its
marks: in such a carrier's gaps the channel's discriminator hears whatever
else is in its band (an FM fox 5.5 kHz away took an A2A beacon's tone
every word gap). A tune is seen live, 64 ms spectrum frames one frame
late, by the sound runs above (the noise per bin from the last 3 s of
frames with the carrier up), and by another note in a gap of the tone (the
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
MORSE_FDEBUG=1 plugins/morse/build/decoder --file fox.cf32  # one SECOND line per FM word read again (MORSE_NOSECOND=1: the second look off)
```

`tools/morse_gen.py` writes one transmitter per file: A1A, A2A (continuous or
keyed carrier), FM (continuous or keyed carrier); any text, WPM, Farnsworth,
word gap, hand-keying jitter, key edge shaping, drift; one on-air period or a
cycle, `--ardf classic|sprint --fox N` for the IARU codes and timing (the
`--slot` / `--period` override shortens a test loop); `--piccon ORDER` for
a PicCon-style FM fox (tune and ID, CTCSS), `--wpm-each 20,6,3` for a
speed set anew between its transmissions.

Debug playback (`tools/testsignals.json`): `morse-ardf-sprint` (five foxes
in turn a few hundred Hz apart + a CW beacon, 60 s),
`morse-mixed-emissions` (an A1A beacon, an FM fox and an A2A finish beacon
keying at once, 30 s), `morse-piccon` (two PicCon-style FM foxes taking
turns, 60 s) and `morse-piccon-slow-subtone` (one such fox with a strong
94.8 Hz sub-tone, its ID at 20, 6 and 3 WPM after its tune, 101 s).

### Results

The job's regression kit: 4,210 runs, every scene generated, decoded and
scored against the generator's truth - pairs of transmissions at 3 - 31
WPM (fresh and after another speed), sequences of 6 - 10 transmissions,
CTCSS 67 - 254.1 Hz at 300 - 800 Hz deviation, random scenes over all of
it (VFO 12 - 48 kHz, 50 - 80 dBHz), two real recordings of a PicCon-style
fox (by file and through kraken_doa's decoder engine at VFO 12 / 24 / 48
kHz), the claims below as a regression set (the playback entries, the
ARDF codes, the PicCon matrix, two foxes taking turns), false alarms;
development seeds and held-out seeds no rule was tuned on. The table: the
held-out half (2,105 runs). Before = main (2ff11dea), merged = the strong
sub-tone and the slow-speed work put together, round 1 = 6a3bd470, round 2
= 8c09bf52, round 3 = c5d6b4c7 (its first build's column: the dev doc),
round 4 = the final code (round 3 with the second look, b1317091);
transmissions named, runs that published an ID not sent:

| Held-out seeds | Before | Merged | Round 1 | Round 2 | Round 3 | Round 4 |
|---|---|---|---|---|---|---|
| pairs (2,552 transmissions) | 53.5 %, 21 wrong | 67.0 %, 24 wrong | 89.3 %, 44 wrong | 93.8 %, 42 wrong | 96.3 %, 3 wrong | 96.4 %, 1 wrong |
| sequences (574) | 51.9 %, 0 wrong | 59.9 %, 2 wrong | 85.4 %, 3 wrong | 89.9 %, 2 wrong | 94.3 %, 2 wrong | 96.2 %, 0 wrong |
| CTCSS cells (384) | 34.6 %, 1 wrong | 49.0 %, 7 wrong | 76.3 %, 7 wrong | 82.6 %, 4 wrong | 90.9 %, 1 wrong | 93.2 %, 0 wrong |
| random scenes (288) | 53.8 %, 1 wrong | 73.6 %, 1 wrong | 87.8 %, 2 wrong | 91.7 %, 0 wrong | 95.5 %, 1 wrong | 96.2 %, 0 wrong |
| real recordings (8 paths) | 5 | 6 | 8 | 8, every one "FM <tone>", its speed, on its carrier, no side text | 8, as round 2 | 8, as round 2 |
| regression set (472) | 82.8 %, 5 wrong | 86.0 %, 2 wrong | 94.1 %, 3 wrong | 94.1 %, 4 wrong | 95.3 %, 5 wrong | 96.0 %, 3 wrong |
| false alarms (63) | 0 | 0 | 0 | 0 | 0 | 0 |
| a fresh ID, 3 / 4 / 5 / 6 / 8 WPM | 0 / 25 / 50 / 56 / 75 % | | 81 / 75 / 81 / 88 / 88 % | 88 / 88 / 94 / 88 / 94 % | 88 / 88 / 94 / 88 / 94 % | 88 / 88 / 94 / 88 / 94 % |
| ... 10 / 13 / 16 / 20 / 25 / 31 WPM | 81 / 81 / 81 / 81 / 88 / 44 % | | 94 % each | 94 % each | 94 % each | 94 % each |
| tune then ID at one speed, 2nd transmission on, 3 / 4 / 5 / 6 / 8 WPM | 0 / 32 / 35 / 64 / 64 % | | 56 / 60 / 84 / 64 / 96 % | 60 / 80 / 86 / 80 / 80 % | 86 / 100 / 95 / 100 / 100 % | 93 / 100 / 96 / 100 / 100 % |
| ... 10 / 13 / 16 / 20 / 25 / 31 WPM | 68 / 53 / 72 / 67 / 80 / 51 % | | 96 / 86 / 88 / 74 / 84 / 65 % | 96 / 86 / 100 / 77 / 72 / 81 % | 84 / 98 / 100 / 95 / 80 / 89 % | 100 / 100 / 100 / 98 / 80 / 89 % |
| the table's WPM is the speed just read, <= 8 / > 8 WPM | 83.9 / 99.5 % | | 99.4 / 100 % | 99.4 / 100 % | 100 / 100 % | 100 / 100 % |
| talker packets more than 30 Hz off the carrier | 1,736 | | 30 | 19 | 57 (one run) | 57 (the same run) |
| talker packets outside their carrier span or to an ID not sent | 510 | | 632 | 546 | 632 (in 9 runs; round 2 in 50, before in 27) | 31 |
| CPU time, the kit's timing files (least of 3) | 1 | | 0.49 - 0.67 | 0.67 - 1.08 (the machine at a load of 17 on 16 cores during the run; median over all runs 0.94) | 0.46 - 0.58 (median over all runs 0.85) | 1.07 - 1.09 x round 3 (two kit scenes back to back on an idle machine, least of 5) |

The held-out half as a whole (4,270 transmissions in these five groups):
named main 2,343, round 2 3,934, round 3 4,072, round 4 4,100; runs that
published a wrong ID 28 / 52 / 12 / 4; talker packets 81,129 / 159,011 /
217,885 / 219,552, of them outside their carrier span or to an ID not sent
0.63 / 0.34 / 0.29 / 0.01 %. Round 4 against round 3: no transmission lost
(28 gained), no named burst with fewer packets. (The development half was
run on round 3's first build only: the dev doc.)

Per fox - how often a transmitter gets a wrong ID - on two sets of 300
foxes each (three transmissions each, 3 - 31 WPM, tune or not), drawn for
round 3's final check; no rule was tuned on them (five foxes of the first set
were traced while the last rules were written, the second set was decoded
by no build before). First set / second set:

| Per fox, 2 x 300 foxes | Main | Round 2 | Round 3 |
|---|---|---|---|
| foxes with a wrong ID at any time | 10 / 9 | 7 / 8 | 6 / 4 |
| ... still listed under it at the end | 10 / 8 | 7 / 4 | 2 / 4 |
| transmissions named (900 each) | 34.3 / 37.9 % | 86.7 / 88.4 % | 91.7 / 91.9 % |
| foxes never named | 156 / 148 | 13 / 7 | 7 / 8 |
| packets per first naming | 18.1 / 19.8 | 18.9 / 17.1 | 53.3 / 51.1 |
| named transmissions with no packet | 0 / 0 | 2 / 1 | 0 / 1 |
| packets to an ID not sent or outside its span | 103 / 93 | 267 / 296 | 325 / 441 |
| ... as a share of all talker packets | 0.83 / 0.68 % | 0.59 / 0.68 % | 0.58 / 0.79 % |
| packets more than 30 Hz off the carrier | 703 / 850 | 0 / 0 | 0 / 0 |

The same on the set of 150 foxes the rules were developed against (two of
its foxes were traced and their causes cured in the last pass: its 0 is not
what an unseen fox gets - the table above is):

| Per fox | Main | Round 2 | Round 3 (c5d6b4c7) |
|---|---|---|---|
| foxes with a wrong ID, all / <= 6 WPM (70) / > 6 WPM (80) | 4 / 4 / 0 | 4 / 3 / 1 | 0 / 0 / 0 |
| ... with a tune before the ID at <= 6 WPM (62) / no tune (21) | 4 / 0 | 3 / 0 | 0 / 0 |
| transmissions named (450) | 35.1 % | 85.6 % | 93.3 % |
| foxes with all three named / never named | 33 / 78 | 105 / 5 | 126 / 0 |
| packets to an ID not sent or outside its span / off the carrier | 299 / 714 | 209 / 41 | 0 / 41 |
| packets per first naming / later naming | 16.3 / 38.6 | 15.1 / 72.1 | 51.9 / 71.7 |
| named transmissions with no packet | 0 | 3 | 0 |

(Round 2's text from here.) The development half gives the same picture (pairs 51.5 -> 95.5 %, 8 -> 7
wrong). Every CTCSS cell names more fresh IDs (now 4 - 6 of 6 per cell,
before 0 - 4) and shows "FM <tone>" on its row in 168 of 173 named rows (before 26 of 79).
The real recordings (a fox with a 94.85 Hz sub-tone at 624 Hz deviation, 9
and 20 WPM): named, one channel on the carrier, no text from comb lines,
at 2.4 MS/s, 48 / 24 kHz by file and at a 12 / 24 / 48 kHz VFO, each row
"FM <tone>" and the speed read (before: 5 of these 8 paths named, none at
12 kHz, the 9 WPM one shown as "A1A" or with no mode and with side text).

The `morse-piccon-slow-subtone` playback entry offline (its scene at six
noise seeds, 5 antennas): the bearing 130.0 deg every time, the row's
Mode "FM 790 Hz"; all three IDs (20, 6 and 3 WPM) named at five seeds
(round 1: four), one at the sixth (seed 10: the tune read as text, the 20
WPM ID as "?QRS" and the 3 WPM one as "A7QRS"; round 1 named two there);
no text from the tune at three seeds (round 1: none; "D" at five). Round
3: all three named at seeds 6, 7 and 11, two at 8, 9 and 10 (15 of 18
IDs; round 2 16), no text from the tune at any seed. In the receiver's own
debug playback (kraken_doa, real-time, 2 runs each): all three IDs named
in every run; the morse-mixed-emissions beacon MO named in every run at 13
- 18 s as "A2A keyed carrier 1020 Hz" (round 2: once of five by 20 s,
its row flipping to the FM fox's 800 Hz next to it).

**Round 3 (c5d6b4c7).** After the first build: another pitch
counts for the sound runs only once it holds through two frames (a
mark's edge splatters the tone into a line at another pitch for one frame,
and a run turned tune on it - the real recording's loss and the Farnsworth
and 25 WPM losses); a word's speed comes from its own marks (a letter read
at a unit guessed from one kind of mark is read again once the
transmission has both, and a mark long only at a unit taken from a tune's
notes starts a new transmission instead of ending one); a frame with the
tone's own line at its marks' level is no gap for the tune detector; and a
provisional name's packets start at its word's first mark on every path.
Measured on that code: the tables above (the kit's held-out half,
the per-fox sets); both real recordings named on every path with their
mode, speed and carrier and no side text; the first namings whose packets
cover under 80 % of their word 8 of 134 on the 150-fox set (round 2 109 of
129, main 53 of 65); live in the receiver's own playback (4 runs per
entry) every row PASS, the beacon MO "A2A keyed carrier 1020 Hz" and the
slow sub-tone fox's three IDs in every run; the PicCon fox's first
sighting 18 packets in 10 of 10 runs (round 2: 6 in 8 of 8), and once in
those 10 the entry's second fox was named at its second ID only (20
packets, not 107; round 2: never in 8).

**Round 4, final code (b1317091): the second look.** Round 3 with the
second look at each FM word (*What it decodes*). Checked against round 3 on
data the look was not developed on - five sets of 300 FM foxes (three
transmissions each, 3 - 31 WPM, tune or not; no fox of sets 5 and 7 was
shown to anyone working on the code, of sets 2, 4 and 6 a few, four and one
were traced as cases):

| Set | Foxes with a wrong ID, ever / at the end | Transmissions named (900) | Packets to an ID not sent or outside its span |
|---|---|---|---|
| 7 | 6 / 3 -> 1 / 1 | 833 -> 842 | 260 -> 18 |
| 5 | 5 / 4 -> 2 / 1 | 828 -> 840 | 345 -> 75 |
| 6 | 3 / 1 -> 0 / 0 | 828 -> 848 | 408 -> 0 |
| 4 | 4 / 3 -> 0 / 0 | 829 -> 840 | 296 -> 0 |
| 2 | 4 / 4 -> 0 / 0 | 827 -> 846 | 441 -> 0 |
| all, 1,500 foxes | 22 / 15 -> 3 / 2 | 4,145 -> 4,216 (92.1 -> 93.7 %) | 1,750 -> 93 |

No transmission round 3 names is lost and no named transmission gets fewer
packets, in any set; the same gains with the input in 10 ms blocks (sets 5,
6, 7), close to what the receiver hands a plugin live. With the look
switched off (`MORSE_NOSECOND=1`) set 7 reads as round 3 in every run. FM
IDs keyed 0 - 0.35 s after carrier-up (1,296 files, 5 - 22 WPM, 40 - 50
dBHz): none worse, 16 better. A tune whose last note is at the ID's pitch,
a dot long, 0.45 - 1.2 s before a 3 - 6 WPM ID (432 scenes): none worse, 17
better (right namings 553 -> 576, wrong ones 99 -> 86). The kit's held-out
half: the table above. Live in the receiver's own playback (2 runs per
entry): every row PASS, the PicCon fox's first sighting 18 packets, the
slow sub-tone fox's three IDs in both runs. The two real recordings: named
on every path as before.

**Not met (final code).** Wrong IDs are fewer, not gone: of the 1,500
foxes of the round-4 check 3 get a wrong ID at some time and 2 keep it to
the end (round 3: 22 and 15). Two of the three are misread inside the word
(22 and 25 WPM) and one is a 5.7 WPM ID keyed at carrier-up; in all three
the second look read the sent ID and did not take it - it decides a word's
start only (a reading that differs in the word's body is left alone), and
within 5 dots of the carrier's rise it can only confirm the first
reading. It also only confirms where it cannot measure quiet around a
mark: a signal whose marks are not 6 dB over its gaps in the audio band,
or with under 8 dB between them (the 20 WPM real recording is one: named
as before, by the first reading alone). In the scenes with a tune's last
note at the ID's pitch 86 of 662 namings are still wrong (EK1ABC, A1ABC:
the first reading's, round 3 99 of 652). At the receiver's live block
sizes fewer words get a second look than in the test files' long blocks
(never more); the gains above were the same at 10 ms blocks. Against main
the held-out half loses 29 transmissions main named (pairs 10, sequences
8, CTCSS cells 2, random scenes 2, the regression set 7; 1,786 gained) and
69 named bursts get fewer packets than from main (round 3: 35 and 72). The
orchestrator's mix_real sequence: its 5 WPM transmission is not named
(round 3: nor its 6 WPM one; the cause found in round 3: its first mark
cut by a replay after a tone change). Fresh IDs are named 88 - 94 % per speed, not 95 %; tune then
ID at 25 and 31 WPM 80 and 89 %. Not run: a Pi (the look's cost and the
decoder's timing there), the MinGW and zig compile checks (neither tool on
the dev machine; the look's code is standard C++), the kit's development
half in full on the final code (its sub-tone, sequence, random-scene and
regression groups were: the dev doc). The details and the causes:
`docs/dev/plugin-morse.md`.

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
