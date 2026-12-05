# Morse / ARDF plugin

Not loaded automatically. *Italic* topic names refer to the other files in
this folder (index: `README.md` here, or the table in
`kraken_doa_v2/CLAUDE.md`). User-facing description, the ARDF rules it
follows, every test number and the sources: `plugins/morse/README.md`.

**Morse code / ARDF foxes (`plugins/morse/`, 2026-11-27):**
- Asked for as "a Morse decoder we can use for ARDF". Facts from the IARU
  Region 1 ARDF Rules Part B 2025 and the USA ARDF Rules 2024 (the PDFs were
  read with pdftotext): classic = MOE MOI MOS MOH MO5 one minute each of a
  5-min cycle on one frequency, MO finish beacon continuous elsewhere;
  sprint = 12 s slots of a 1-min cycle, S spectator; 2 m A2A (carrier
  continuous with a keyed tone, OR keyed with it) 70 - 80 %, 80 m A1A,
  8 - 15 WPM, 50 ppm. FM MCW (US fox hunts' FM transmitters) added because
  it is common outside the IARU rules
- `sample_rate` 32 kHz (2.4 MHz / 75), `min_vfo_rate` 6 kHz, manual only
  (CW keying is too generic for Auto detect: voice and pulse trains key it),
  talkers, `squelch_hold_s` 2.5. No `fixed_freq_hz` / `lock_vfo`: ARDF
  frequencies vary by event
- `rx.cpp` Receiver: 4096-point finder (7.8 Hz bins, 64 ms hop, ~0.4 s
  average), noise per 500 Hz block, a bin's noise = the HIGHEST block median
  within +-1 kHz (a narrow VFO's filtered edges otherwise look like quiet
  spectrum and the in-band noise becomes "lines"); line >= 10 dB, local max
  over +-3 bins, >= 8 dB over 60 - 125 Hz around (keying clicks are broad),
  3 spectra running. Sidebands: every pair of equal-power (+-3 dB) lines
  votes for its midpoint; a midpoint with a line and 1 vote, or without a
  line with >= 3 votes at whole multiples of one spacing, is a CENTRE; a
  line paired around a centre at least as voted as itself is a sideband,
  and a centre is exempt from "a weaker line within MIN_SEP of a stronger
  one". Lone sideband: a line at 1 - 3 x a channel's tone from it, unless
  it is a centre itself. <= 8 channels (5 foxes + beacon + spare), 1 s
  backlog; a channel idle 30 min goes; a full table gives way to the one
  idle longest (>= 30 s), its frequency kept quiet 5 min
- MIN_SEP_HZ 400: carriers closer share a channel. Was 3000 (one channel
  per signal): sprint foxes a few hundred Hz apart in abutting slots then
  shared it, the channel couldn't retune mid-transmission and decoded the
  next fox through the wrong carrier reference. Then 250 (a channel per
  fox): foxes 200 - 250 Hz apart leaked into each other's channel through
  the observables' filter transition (in the classic test at 36 dBHz the
  ID flip-flopped between channels). 400 = past the filter's stopband edge
  (~360 Hz); a shared channel follows the next fox's carrier ("near"
  retune) after 4 finder spectra between transmissions, after 16 (1 s)
  inside one (abutting classic slots never leave a gap) - as a FRESH
  channel on the new carrier from the 1 s backlog, its tones carried over
  (retuning in place lost the new fox's first word: MOH in the sprint entry
  had one clean word in its slot). The glue sends a transmitter held by a
  vanished channel off the air. Dynamic range: no line counts 80 dB under
  the strongest bin, no level 60 dB under an observable's peak (MAX_RANGE_DB)
  - a noise-free file (the playback cache's, before the live noise) grew
  phantom carriers and keyed at -150 dB
- Channel: NCO, 96-tap LP at 32 kHz, 16 kHz (+-7 kHz). Four observables per
  4 ms tick, each the 192-tap Blackman LP (+-125 Hz) of its path once per
  tick - replaced plain 4 ms sums, whose sidelobes let a fox 700 Hz away in
  at -25 dB (a channel decoded MOH's leakage as "MOI"):
  CARRIER (z), TONE (AM, coherent: U e^-jt + conj(L e^-jt) against a ~20 ms
  carrier phase reference - +3 dB over the sideband powers; 0 for FM, whose
  first sidebands are odd), FM (discriminator d behind its own +-4.5 kHz
  filter, mixed with the discriminator spectrum's tone), SB (|U|^2 + |L|^2:
  narrow FM below the FM threshold, where the discriminator is noise).
  Variants: coherent 2 / 2 / 2 / 8 / 16 ticks, then averaged 1 / 3 / 8 / 2 /
  2 (spans 2 - 17 ticks). The first version keyed at 4 ms with 2-tick
  smoothing until the speed was known: 30 dBHz A1A never keyed (levels 8 dB
  apart, 40 noise "marks" per 4 s)
- Levels: Otsu split of the last 6 s per observable / variant; ok = contrast
  >= 4 dB, d' (contrast over the levels' rms spread) >= 4.5 (0.75 x for the
  one in use - it flipped between TONE and SB mid-word), 3 % <= p_on <= 97
  %, >= 3 marks of <= 2 s (a carrier switching on once isn't keying). Per
  observable the SHORTEST variant within 75 % of the best d' that fits half
  a dot (40 ms with the speed unknown) - the best d' alone picked 64 ms at
  40 WPM and smeared its 30 ms dots. Across observables the best d', a
  switch only between transmissions or when the current one fails, x1.2.
  Guards: CARRIER off when it correlates < -0.2 with SB (FM's carrier dips
  while the tone is on: inverted keying), FM off when it correlates < 0.2
  with SB (the discriminator follows the strongest signal in its band - it
  keyed on a CW beacon 7 kHz away). AM tone search: a pair within 3 dB
  (two foxes' carrier + sideband made a false 500 Hz "tone"), >= 5 dB over
  the median, narrow; changes after 6 consistent finds. Debounce
  max(dot / 5, span / 2) ticks, changed only between transmissions
- Lag 64 ticks; when the keyed observable turns ok on an idle channel the
  last 3 s are decided again from a fresh Morse stream (the first word was
  lost before: first ID at 8.7 s for a fox on from 1 s; 1.04 s after). The
  stream's first tick doesn't start a transmission when it is key-down (a
  replay starting inside a dash read M as A). Shadow: a channel whose own
  line has been a sideband for 4 spectra keys nothing (MOS's lower sideband
  sat exactly on MOI's carrier in the test scene - a 1 kHz tone and 1 kHz
  between the two foxes)
- MorseStream: u and b from dot / dash medians (u = (dash - dot) / 2), or
  from one mark kind and the shortest gap cluster (dashes if m >= 2.45 x the
  intra gap); word cut 5 units, or between two gap clusters >= 1.6 apart
  (Farnsworth); end = max(2 s, 12 u, 1.6 x the word cut). Words carry
  quality (marks / gaps within 0.5 / 1.2 / 0.6 / 1.5 units) and element
  counts; marks carry the gap class before them
- `decoder.cpp`: IDs - ARDF code (one word with q >= 0.95 and d' >= 8, else
  twice, or once with q >= 0.9 when a classic / sprint cycle is known and
  that fox is due within 2 s; >= half the transmission's clean words; "S"
  four times and 80 %);
  a Morse-prefix truncation of the current code is ignored; callsign
  regex (prefix, digit, 1 - 4 letters, /suffix) twice or again within 30
  min - an ARDF fox's callsign is a detail, not its ID. Attribution: after
  an ARDF ID each mark must match the code's next token (element + gap
  class; START = WORD), else suspended until a word confirms it again; a
  mark 8 dB off the running level suspends too. One channel per ID: another
  takes it only 6 dB clearer (contrast), silently - a fox goes off the air
  only when no channel holds it (a flip-flop logged off / on and reset the
  on-air time: the classic cycle read "77 s per fox, cycle 0:17"). On-air
  starts at the transmission's first mark when it is the first ID in it.
  Cycle: slot = median over fox pairs of (start_j - start_i) / (j - i),
  else the on-air times; 60 +-8 -> 60, 12 +-3 -> 12; period from a fox's own
  repeats (the shortest that repeats), else 5 slots; next = the anchor fox's
  start + (k - anchor) slots, "due now" within a slot
- Text events only for transmissions that are Morse text throughout: >= 20
  elements fitting >= 85 %, >= 4 letters, 4 distinct, >= 30 % letters that
  mix dots and dashes (a swept AM beacon read "I I S I ... TTT" with good
  timing; dots and dashes appear, but never inside one letter), >= 60 %
  clean words; ARDF transmissions none (their on / off events say it).
  Word valid() under the same test
- Review round (2026-11-27, a reviewer's comment: repeater IDs and
  PicCon-style beacons at 5 - 20 WPM with Farnsworth, a user tone /
  passband, a no-signal gate, a confidence indicator / raw timing): options
  `tone` (fixes the AM and FM tone, no search), `passband` (finder and
  channels within +-hz), `gate` (minimum contrast for ok levels); facts
  `Timing N` (MorseStream keeps running means of dash / intra / letter /
  word gap in dots), table column Fit % (median word quality), uncertain
  words lowercase in `Text N`, the word in progress shown, text events end
  "(fit N %)". Found and fixed in the tests: a single callsign ID never
  confirmed (needed twice) -> once with q >= 0.95, d' >= 6, Morse-like; its
  marks were all past the host's ring by then -> unattributed marks are kept
  per transmission and the confirming word's last 1.2 s become packets
  (`flush_pending`); Farnsworth 20/5: letter gaps of 27 dots were cut as word
  gaps and the 3.7 s word gaps ended the transmission -> one cluster of gaps
  >= 9 dots = letter gaps (cut at 1.8 x their median), every gap of the
  transmission in the estimate (the 3 s cap went), end >= 3.5 letter gaps,
  the cut and letter gap carried to the next transmission; FM 800 Hz at 3 kHz
  deviation (J1 ~ 0): the AM tone flipped between the 2nd and 3rd sideband
  pairs - odd pairs cancel in the coherent AM detector for FM (J_-k = -J_k)
  -> never tracked when an FM tone is known; a noise blip as the "dot"
  cluster gave 5.4 WPM for 8 -> marks under 0.25 x the median left out of
  the speed estimate
- Narrow VFOs (asked: "why can't we use a smaller VFO bandwidth?"): the 6
  kHz was only `min_vfo_rate` (the panel's warning; VFOs go down to 1 kHz) -
  now 1 kHz. The input's passband is measured (out from the centre while a
  500 Hz block's median is within 10 dB of the centre's; none measurable ->
  the whole input), lines beyond it are images of the upsampling to 32 kHz
  (they made a "tone" equal to the VFO width), a channel's tone search stops
  where its sidebands would leave it, the `VFO` fact gives it with a hint
  under +-1.3 kHz. Found on the way: a single-pair centre now needs its line
  >= 0.7 x the pair's power (two foxes' carriers 2 kHz apart muted each
  other through the first one's lower sideband)
- Page: `RDF_PK_KIND` morse -> `fox` (icon target, sort by name, unit mark,
  "Morse transmitter", heads ID / Fox · callsign / Marks)
- Tests (scratch, job 018198a8 `tmp/`: matrix.py, noise.py, scene/ and
  scene2/ run.sh, classic.py, real.py, e2e.py with digi_test): numbers in the
  plugin README. Real recordings from the IQ library: 40 m CW (SDRplay demo)
  reads real QSOs; nothing quoted (real people's messages stay out of the
  repo). The VOR recordings had no ident lines where the decoder looked
- Not done: a Pi, the live debug playback in a browser, MinGW / zig
  syntax checks, a real ARDF recording

**PicCon FM foxes and whole-carrier bearing (2026-12-05):**
- Asked for: read PicCon-style FM fox transmitters (a handheld FM radio
  keyed by a PicCon controller: carrier up, a tune, the callsign once in
  Morse on an AF tone, CTCSS under all of it; orders ID-tune-ID, tune-ID,
  ID-tune, ID only) from the first cycle, and give an FM transmitter its
  bearing from its whole carrier, not only its marks. Started from a real
  recording of such a fox (its callsign is a real station's and stays out of
  the repo; the tests use rebuilds of it at 60 / 50 / 45 / 40 dBHz) where the
  old decoder read the first ID wrong (a tune note as the tone) and named a
  wrong transmitter from it
- Tones by keying evidence (`rx.cpp`): a line in the channel's spectrum (an
  AM pair) or the discriminator's is a CANDIDATE; its observables are
  rebuilt from the channel's kept samples (`HIST_TICKS` 1000 = 4 s of the
  16 kHz stream, 512 KB per channel) and it becomes the tone only when they
  key like Morse (`CAND_*`: >= 4 marks <= 0.9 s, >= 2 gaps <= 0.45 s in the
  last 3 s) AND its gaps are quiet (`quiet_gaps`: frames wholly between two
  marks hold no other line within `BUSY_DB` of the pitch's own marks, at
  least `QUIET_FRAMES`; a tune keeps playing other notes in between). The
  clearest wins; against a tone that keys it needs `CAND_BETTER` x the d',
  and in a transmission that read clean words the same marks
  (`SAME_KEYING`). On a new tone the observables are rebuilt and the last
  seconds read again from the kept samples (the ID's first letters)
- Sub-tone products and neighbouring notes: two pitches keyed alike and up
  to a sub-tone's pitch (260 Hz) apart - FM's RF sidebands at tone +- CTCSS
  (638 Hz for an 800 Hz tone over 162.2 Hz read "K1ABN" for K1ABC: the real
  tone counted as a tune in the product's gaps), or a tune's note 43 Hz from
  the ID's pitch - the tone is the one whose discriminator line is
  `PRODUCT_RATIO` (2) stronger in the frames inside the marks (a running
  average let a tune note win). In an FM carrier (`fm_seen`: the
  discriminator read the keying within `FM_SEEN_S` 30 s) the same at any
  distance (a tune note keyed along with the ID); an AM tone keeps the d'
  rule (an A2A fox's discriminator is noise: the sprint's MOH stayed on a
  500 Hz product). A discriminator line whose RF sidebands differ by
  `SIDE_ASYM` (10 dB) is another carrier beating with this one, both in the
  finder's FM candidates and in a candidate's marks (`pair_in_marks`; CW
  beacons 1.2 / 2 kHz from an A1A fox decoded the fox through that beat:
  found by the README regression)
- The lock carried over bursts (`soft_locked`): the next burst of the same
  carrier (`LOCK_HZ` 12 Hz, `LOCK_CTCSS_HZ` 1.5 Hz) with the tone that read
  a clear word: a new pitch needs Morse's two mark lengths (`dot_dash`: the
  long marks `DASH_MIN` 2.2 - `DASH_MAX` 5 x the short ones) - a tune's
  notes keyed at one length took the tone in burst 2 of a lone fox (740 /
  1140 Hz) and its ID read "IN". A transmission reading `BAD_WORDS` (2) bad
  words in a row may change its observable (an A2A fox at 1500 Hz stuck on
  a TONE variant that read nothing)
- A candidate's failed checks count (and back it off 6x) only once its kept
  samples cover `CAND_WINDOW_S` (an A2A fox at 33 dBHz failed thrice in its
  first 2.5 s and was looked at again 4.5 s later)
- Tunes live: each 64 ms discriminator / channel spectrum frame is judged
  one frame late against the keyed tone; two frames in a row with another
  note make a TUNE span (trimmed of the tone's on-runs at both ends - the
  next ID's first mark). In a span the key is held off and the transmission
  ends; a word within `TUNE_TOUCH` units of a span is CUT. The
  discriminator's frames count only while the carrier is up
  (`carrier_held`: an FM fox keyed with its carrier read MM for MOE) and
  only in an FM carrier (`fm_seen`: an A2A fox's tone dips make broadband
  discriminator noise - the sprint's MOS lost its S to a "tune"); a frame
  with a mark's edge in it skips `KEY_SPLAT_HZ` (110 Hz) around the tone
  itself - its keying splatter reached 20 - 65 x the median 5 - 6 bins off
  and made the ID's first dash a tune - while its harmonics keep +-4 bins
  (a tune note 120 Hz from the third harmonic was missed at 160 Hz). A
  steady note `LONG_UNITS` dots / `LONG_S` long, never under `LONG_MIN_S`
  0.3 s, is no mark: it ends the transmission (a speed of 46 WPM learnt
  from a tune's "IEE" made every dash of the next ID a steady note; and only
  a word with dots and dashes passes its speed on). A clear word (>= 3
  letters, q >= 0.9, not cut) locks the tone for its carrier segment
  (`LOCK_S` without one). `SHORT_END_S`: a transmission of a few marks ends
  after 1 s of pause when a speed is known (a tune's junk marks carried a
  wrong speed into the ID)
- A source or variant switch inside a transmission replays it from before
  its first mark (`hard_near` clear of the visibility cut), as far as the
  6 s of levels reach; the words it gave already are read again but not
  given twice (`mute_until`, `MUTE_SLACK` 40 ms). The 3 s replay started
  inside a lone fox's ID's first dash ("U1ABC" for K1ABC) and, starting
  after a Farnsworth sender's word gaps, split DE
- Carrier tracker per channel (+-3.5 kHz filter): up / down with
  hysteresis against the noise the finder measures; inside a burst
  SEGMENTS that end at a level, frequency or envelope-mix step (thresholds
  the larger of the fixed step and `CHANGE_SIGMAS` x the measure's own
  spread - an FM tone moves the mean frequency); each segment's carrier,
  level, sub-tone (discriminator line 60 - 260 Hz) and occupied width. The
  FM observable counts only while the carrier is up (`EDGE_TICKS` from its
  edges); a mark next to carrier-up is cut when the carrier is held through
  the marks (its last burst >= `HELD_S` 2 s - an A2A beacon keyed with its
  carrier cut every word and its MO went unnamed)
- Finder combs: an FM carrier with CTCSS is a comb of lines 60 - 260 Hz
  apart (often no line of its own); a comb member picked as a carrier
  stands for the comb's centre, a channel on a comb is steered there (its
  AFC off for 10 s), and lines outside the user's passband veto nothing.
  A channel is replaced by a "near" line only while its tracker saw a
  carrier within the last second (the last tick decided up) and not by a
  line its sub-tone's multiple away (after carrier-down the averaged
  spectrum's fading comb lines replaced the channel with one on a
  sideband); a keyed carrier's channel (CARRIER observable) any time - its
  tracker is as narrow as its line, and the classic foxes +-300 Hz apart
  (MOH, MO5) got no channel
- Decoder (`decoder.cpp`): an FM channel whose carrier stays up through the
  marks (a segment >= `FM_HOLD_S` 2 s; FM keyed with its carrier and A1A
  keep mark packets) is "whole carrier" (option `fm_bearing`, default). An
  ID read in a segment attributes the segment: packets back to back
  (`PACKET_S` 0.24 s, `bw_hz` the FM width) from as far back as the host
  keeps (`CARRIER_BACK_S` 1.25 s) to the segment's end, `SEG_EDGE_S` 20 ms
  clear of its edges, the band kept `CLEAR_HZ` 1.5 kHz from every other
  channel's carrier (>= `CLEAR_MIN_HZ` 1 kHz; an A2A beacon 5.5 kHz from an
  FM fox sat inside its 12 kHz and pulled it 1 deg); on the air from
  carrier-up when the ID is in the burst's first segment, off at
  carrier-down; a level / frequency / mix step stops the packets until an
  ID confirms again. `fm` is sticky per channel (a second carrier on top
  upsets the observables, not the carrier; non-sticky flapped and attributed
  packets while another fox was on)
- Presumption (the next burst = the last one's transmitter, from
  carrier-up; opt-in, `fm_bearing` = presume, "Whole carrier + next
  bursts" - first the default, until the identical-fox scene below): only after `PRESUME_BURSTS` (2) bursts in a row named by that
  transmitter's own ID, its carrier within `PRESUME_HZ` 12 Hz, level within
  `PRESUME_DB` 6 dB, sub-tone within `PRESUME_CTCSS_HZ` 1.5 Hz, measured
  on both (within `PRESUME_WAIT_S`; none - no presumption: two foxes
  without one, alike in carrier and level, taking turns after the first
  sent twice gave the second one's tune the first one's bearing, 83
  packets 44 deg off), no other transmitter ever named within
  `PRESUME_SEP_HZ` 1.5 kHz, the gap <= `PRESUME_GAP_S` 15 min. A burst with
  no ID breaks the run (foxes taking turns on one frequency are never
  presumed); a clean other ID in a presumed burst ends it at once. Two in a
  row, not one: two foxes alike in carrier, sub-tone and level taking turns
  would otherwise hand the first one's bearing to the second until its ID -
  the price is cycle 2 of a lone fox (only its ID's last 1.2 s and on).
  The hole no signal feature can close: two foxes alike in all three, one
  sending twice in a row before the other (the pres kit's "none" scene: 83
  packets of the second one's tune at the first one's bearing, 44 deg off) -
  hence opt-in, and H2 holds only for the default
- ID safety: a cut word names nothing new (it confirms an ID named before);
  a word whose code is the start or the end of a known callsign's (its
  first or last marks lost: "S4LMN" for KB4LMN) is a cut word - ARDF codes
  are each other's prefixes (MO, MOE) and keep their own rule (the mixed
  entry's MO beacon went unnamed); a text line of only known IDs, or with a
  single 3+ letter word, makes no event. A keyed carrier's carrier-up cuts
  no word (`HELD_S`). The END of a word can be lost too: a word the tune
  broke off (flushed by the tune's start) is cut - the morse-piccon entry
  through the decoder engine named a W2XYZ broken off in its Y in 3 of 6
  noise seeds (`kit/e2seeds.py`), never offline. Cutting a word a held
  carrier's carrier-down follows was tried and dropped: a fox's ID ends at
  its carrier-down, and whether the tracker has decided that edge when the
  word comes out depends on the chunking - through kraken_doa it cut every
  K1ABC. A callsign needs one sighting with d' >= `CALL_DPRIME` (6) or two
  clean ones within `CALL_MEMORY_S`; the playback's FM d' is 4.6-5.4, and
  foxes taking turns on one frequency get a fresh channel per transmission,
  so the second sighting is looked up across channels (`heard_`, the VFO's
  clean callsigns) - W2XYZ, which sends its ID once per transmission, is
  named on its second one. The first word of a file or of a channel's first
  second is cut, so the classic test names MOE at 13 s (2nd clean word)
  where the old decoder named it at 7 s from a cut word plus one
- Tests (scratch, job 5422ca20 `tmp/w_morse/`: `kit/` - today.py, y1.py,
  y3.py, pres.py, h1y2.py, h2.py, h3.py, y4.py (the README's tables),
  y5.py, e1.py, piccon_entry.py, e2seeds.py; `mut.py` threshold mutants,
  `run_mut.py` / `run_mut2.py`, `out_mut*/report.txt`; `out_*/` the
  saved outputs, the commit in line 1). Numbers in the plugin README. The
  user's recording and its rebuilds (`recon_C_sN`, the recording's
  parameters measured, re-synthesised at C/N0 60 / 50 / 45 / 40 dBHz) are
  not in the repo (a real station's callsign)
- Not met (the 57,600-run matrix, h1y2.py): 718 runs (1.2 %, before 7,677)
  name an ID that was not sent - a letter added, lost or misread at a
  word's end (TK1ABC, E1ABC, K1ABK), 455 of them with a 100 Hz sub-tone;
  IDs read 67 / 74 / 75 / 50 / 44 % at 70 / 55 / 50 / 45 / 40 dBHz, 95 %
  only without CTCSS at 50 dBHz. A 100 Hz sub-tone's comb (lines 100 Hz
  apart through the tone's sidebands) is the weakest case; yield at 70
  dBHz below 55 dBHz is unexplained
- Mutants no test catches (each changed alone, every kit run, no result
  changed): `HELD_S` = 0, `FM_SEEN_S` = inf, `BAD_WORDS` = 99,
  `LEVEL_STEP_DB` = 20 - each was added for a failure an intermediate build
  had (a keyed-carrier MO unnamed, sprint MOS read as MOI, ...) that later
  changes also cover; kept as guards, unpinned. `FM_HOLD_S` = 0 only moves
  one weak recording's packets. The other thresholds each change a kit's
  result when mutated (`out_mut/report.txt`).
- Not done: a Pi, MinGW / zig syntax checks (neither on the machine), a
  browser look at the PicCon entry (E2 played it through a TEST kraken_doa
  and read its API: both foxes named at their bearings, 3 of 3 runs)
