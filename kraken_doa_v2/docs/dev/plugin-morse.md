# Morse / ARDF plugin

Not loaded automatically. *Italic* topic names refer to the other files in
this folder (index: `README.md` here, or the table in
`kraken_doa_v2/CLAUDE.md`). User-facing description, the ARDF rules it
follows, the current test numbers and the sources: `plugins/morse/README.md`;
the earlier rounds' numbers are at the end of this file.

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
  (`flush_pending`; since 2026-12-06 the whole word, within
  `stream_reach_s()`); Farnsworth 20/5: letter gaps of 27 dots were cut as word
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
  1140 Hz) and its ID read "IN". A transmission with no clean word yet may
  change its observable (a clause "`BAD_WORDS` 2 bad words in a row", for
  an A2A fox at 1500 Hz stuck on a TONE variant that read nothing in an
  intermediate build, changed no kit or reviewer result when off in either
  round, and was deleted)
- A candidate's failed checks count (and back it off 6x) only once its kept
  samples cover `CAND_WINDOW_S` (an A2A fox at 33 dBHz failed thrice in its
  first 2.5 s and was looked at again 4.5 s later)
- Tunes live: each 64 ms discriminator / channel spectrum frame is judged
  one frame late against the keyed tone; two frames in a row with another
  note make a TUNE span (trimmed of the tone's on-runs at both ends - the
  next ID's first mark). In a span the key is held off and the transmission
  ends; a word with a span in it is CUT and ends its transmission (round 3:
  no margin - `TUNE_TOUCH`, 1 unit clamped to 4 - 15 ticks, deleted; the
  word-gap rule below covers a word near a span. A margin of one spectrum
  frame was tried and reverted: a word cut next to a span ends its
  transmission, and the rest of the ID a letter gap later came out as a
  new, clean word - B4LMN for KB4LMN, D6EFG, TE3FOX: 5 new wrong names in
  the first 1,004 runs of the reduced matrix. The h2 scene it was for,
  turns_3_d0_same, names every fox with the replay limit below). The channel's spectrum (view 1, sideband pairs
  around the channel's centre) counts only from where the frame's carrier
  segment settled (`frame_centred`, `Segment::settled_abs`): a second fox
  120 Hz from the first made a +-359 Hz pair 22 dB over its background in
  its 0.36 s of bare carrier - a two-frame "tune" touching its ID (the
  morse-piccon entry through the engine lost W2XYZ in 2 of 6 seeds). The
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
  after a Farnsworth sender's word gaps, split DE. A replay never goes back
  into a transmission that read a clean word (`clean_until_`): since round
  3 that limit is the end of its last mark - it was the tick its end was
  decided, a word gap or more later, and a second fox keying up in that
  time on another pitch lost its first letter to it (h2's turns_2_d0_diff:
  "T2XYZ", the burst unnamed)
- Carrier tracker per channel (+-3.5 kHz filter): up / down with
  hysteresis against the noise the finder measures; inside a burst
  SEGMENTS that end at a frequency or envelope-mix step (thresholds
  the larger of the fixed step and `CHANGE_SIGMAS` x the measure's own
  spread - an FM tone moves the mean frequency) or at a sub-tone change
  (`SEG_TONE`: the discriminator over the last ~4 frames, `SUBTONE_SHORT_A`,
  against the segment's mean; the segment's pitch gone - its 3 bins'
  power under `SUBTONE_GONE` -10 dB of the segment's mean there, for
  `SUBTONE_CHANGE_FRAMES` 4 frames -, or a new pitch `SUBTONE_GONE` over
  the mean at one pitch for `SUBTONE_APPEAR_FRAMES` 8 frames; back-dated by
  the window's decay. A first version compared the readings only: a
  voice's 100 - 140 Hz pitch and the last burst's sub-tone kept in the
  short window made 680 false splits in 286 single-fox scenes, now 3, in
  a voice tune over a carrier without a sub-tone); each segment's carrier,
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
  (MOH, MO5) got no channel. The 1 s of carrier also covers the sub-tone's
  measurement: a separate guard (`SUBTONE_FRAMES`, 0.5 s of carrier before
  a near replacement, and before a sub-tone split test) changed nothing
  in e2, e3, e6, e7 or the channel churn when set to 0 and was deleted -
  the comb's lines stopped replacing channels with the AFC fix below (new
  channels per CTCSS-100 scene of e3: 418 -> 78 in 18 scenes)
- Carrier AFC: the strongest line within `AFC_BINS` (2 bins, 31 Hz - under
  half the lowest sub-tone). It searched +-10 bins: an FM carrier's comb
  lines (67 - 254 Hz out, stronger than the carrier) pulled it off, and
  the reviewer's e6 got 579 packets of the wrong fox. It also pulled two
  channels onto one line, which were never removed (seven channels at one
  frequency after 991 s, CPU 3.7 -> 12.1 %): with +-2 bins, and no new
  channel within `MIN_SEP_HZ` of another, that no longer happens - a
  dedupe pass (two channels within the AFC's reach: one shadowed) changed
  nothing on the 1 h repeated file, 5 repeats of the CPU file or the h2
  scenes when switched off, and was deleted
- A held FM carrier's occupied width (`fm_half_width`: up `HELD_S`, FM by
  its keying, sub-tone or observable): a finder line inside it, at least
  `MIN_SEP_HZ` out, is its sideband (tone +- sub-tone products, the tune's
  notes), not a carrier; a younger channel inside it is shadowed (the
  reviewer's e2_o100_g0.3_l-3_c100 named a "W2XYG" at -1170 Hz from the
  other fox's marks). Only while the channel's own carrier is a line in
  the finder's spectrum, or a sub-tone comb's centre (`held_fm_hw`): in
  the morse-ardf-sprint entry MOE's channel, off the air, was held up by
  the next fox's carrier 500 Hz away, measured its width (12.5 kHz) and
  keying, and MOS and MO5 never got a channel (y4: no bearing; now 14 / 10
  packets at 169.9 / 310.0 deg)
- The finder's passband follows each 500 Hz block's 10 % quantile
  (`BLOCK_LOW_Q`), the noise is the passband blocks' 25 % quantile
  (`NOISE_BLOCK_Q`): the blocks' medians, which a strong FM signal on the
  centre fills, ended the passband early and set a too-high floor (70
  dBHz read less than 55)
- The tune test's spectra reach `TUNE_HI_HZ` 3.5 kHz (a PicCon tune's 3080
  Hz note); in the discriminator a note must be a line, `LINE_OVER` over
  the bins `LINE_NB` (62 Hz) away on both sides: a keyed tone's onset
  spreads smoothly over hundreds of Hz below it, 20 dB over a strong
  signal's floor, and the ID's first dash after a tune became a "tune"
  (K1ABC read "T1ABC", cut, at 70 dBHz). In the channel's spectrum (view
  1) of a carrier with a sub-tone each bin's background is its median
  over the frames with the carrier up only: after a pause of more than the
  3 s window the frames were the noise's, and a strong carrier's sub-tone
  comb past `COMB_MAX_HZ` (its 3rd - 8th lines, up to 56 dB over the noise
  at 80 dBHz) was a "tune" between carrier-up and the ID's first mark,
  which was cut (W2XYZ read 2XYZ in every burst but the first; mutant
  "all frames": IDs read at 80 dBHz 68.2 -> 63.8 %, 576 runs). Without a
  sub-tone all frames: a weak A2A carrier's tracker drops in and out, and
  the reviewer's a2a_moe_33 (MOE at 33 dBHz) went from 10 packets to 0
- Decoder (`decoder.cpp`): an FM channel whose carrier stays up through the
  marks (a segment >= `FM_HOLD_S` 2 s; FM keyed with its carrier and A1A
  keep mark packets) is "whole carrier" (option `fm_bearing`, default). An
  ID read in a segment attributes the segment: packets back to back
  (`PACKET_S` 0.24 s, `bw_hz` the FM width) from as far back as the host
  keeps (`CARRIER_BACK_S` 1.25 s; since 2026-12-06 `host.stream_reach_s()`
  of a 30 s stream: the segment's start, below) to the segment's end, `SEG_EDGE_S` 20 ms
  clear of its edges, the band kept `CLEAR_HZ` 1.5 kHz from every other
  channel's carrier (>= `CLEAR_MIN_HZ` 1 kHz; an A2A beacon 5.5 kHz from an
  FM fox sat inside its 12 kHz and pulled it 1 deg); on the air from
  carrier-up when the ID is in the burst's first segment, off at
  carrier-down; a level / frequency / mix step stops the packets until an
  ID confirms again. `fm` is sticky per channel (a second carrier on top
  upsets the observables, not the carrier; non-sticky flapped and attributed
  packets while another fox was on). An ID whose segment closed at
  carrier-down before the word came out (a tail under ~0.6 s) sends that
  segment's packets, counts the burst and takes the transmitter off the air
  (before: on the air through the gap, the burst never counted). Mark
  packets (`emit`) are clipped to `PENDING_S` like `flush_pending` (a
  channel started from the backlog sent marks 2.4 - 3.9 s old; both now
  `stream_reach_s()`). A replay
  ends a transmission and starts it again in one report
  (`MorseEvents::tx_abort` + `tx_start`): that end takes nobody off the air
  (a continuous beacon got two "on the air"). A transmission's first mark
  that touched the visibility start has no length in the speed estimate
  ("S" from t = 0 read "TTT": its cut first dot made the dots dashes)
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
  the price is cycle 2 of a lone fox (only its ID's last 1.2 s and on;
  since the 30 s stream its whole ID burst - only the bursts without an ID
  stay without a bearing).
  The hole no signal feature can close: two foxes alike in all three, one
  sending twice in a row before the other (the pres kit's "none" scene: 83
  packets of the second one's tune at the first one's bearing, 44 deg off) -
  hence opt-in, and H2 holds only for the default
- ID safety: a cut word names nothing new (it confirms an ID named before);
  a word whose code is the start or the end of a known callsign's (its
  first or last marks lost: "M2XYZ" for W2XYZ) is a cut word - ARDF codes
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
- Naming invariant (D1): ONE TRANSMITTER PER CARRIER. A second sighting
  counts only if it began after the last one ended (`heard_`: Sighting e /
  n - not the same word on a duplicate channel). A callsign within one
  letter edit (`one_edit`) of a named transmitter on the same carrier
  (`CARRIER_TOL_HZ` 25 Hz, same sub-tone state) or whose naming word
  overlaps it in time (a sideband channel read it too) is that
  transmitter: the one with more sightings is the name (`reconcile`); a
  single sighting next to a name sighted more names nothing; two readings
  each sighted once are both provisional (before, the first one named and
  the second was held back: e7_035's wrong first reading kept 148 packets,
  now 77 until the right one was read again); a
  provisional name (one sighting) that the other reading outnumbers is
  forgotten (`forget`: table row, `talker_forget`, `heard_`, event "X was
  Y read wrong - forgotten"). So wrong names can be PUBLISHED (a garbled
  single sighting) but should not REMAIN: the kits count both (h1y2
  "ever published" / "listed at the end"; the reviewer's ev.py
  `wrong_ids` / `wrong_end`). ARDF codes keep their rules. "Two sightings
  before any name" was measured, not built: reviewer's e7 wrong-ID scenes
  8 -> 3 of 160, bursts hit 232 -> 180 of 480, and a repeater that IDs
  once is never named
- Tests (scratch, job 5422ca20 `tmp/w_morse/`: `kit/` - today.py, y1.py,
  y3.py, pres.py, h1y2.py, h2.py, h3.py, y4.py (the README's tables),
  y5.py, e1.py, piccon_entry.py, e2seeds.py, vfonoise.py, sprintbis.py
  (y4's playback entries with packets per fox, several builds); `mut.py` threshold mutants,
  `run_mut.py` / `run_mut2.py`, `mut3.py` (round 2), `out_mut*/report.txt`;
  `rev/` the independent reviewer's scenes e1 - e7 and its ev.py (truth
  per packet: ok / wrong / mixed / nobody / old / long), with revset.py,
  revtab.py, reg2.py, regs2.py, segcount.py, chcount.py; round 3:
  h1y2.py `--orders / --wpms / --pauses / --sample`, redcmp.py,
  h1kinds.py, cycles.py, mutcmp_r3.py, repro.py (one run by its key),
  run_kits_r3.sh, revwrong.py; `out_*/` the
  saved outputs, the commit in line 1). Numbers in the plugin README. The
  user's recording and its rebuilds (`recon_C_sN`, the recording's
  parameters measured, re-synthesised at C/N0 60 / 50 / 45 / 40 dBHz) are
  not in the repo (a real station's callsign)
- Not met (the 57,600-run matrix, h1y2.py, round 2 at eab3a26f; round 1
  in brackets): 751 runs (1.3 %; 718, before the PicCon work 7,677)
  published an ID that was not sent, 620 still list it at the end
  (`kit/h1kinds.py`): 403 with the ID right after the tune - the tune's
  last note at the ID's pitch joined to the first letter (T in front:
  135), the first letter lost (188) or changed (130), the rest elsewhere
  in the word. The same misreading comes back every cycle, so D1's
  "the reading sighted more often" cannot overrule it; what would is
  the tune / ID boundary itself (a note at the ID's pitch ending the tune
  is no Morse mark). IDs read 76.8 / 82.0 / 82.8 / 66.6 / 50.9 % at 70 /
  55 / 50 / 45 / 40 dBHz (67 / 74 / 75 / 50 / 44); without CTCSS 84.3 /
  89.2 / 95.5 / 84.8 / 84.3 %. 70 dBHz still under 55 in most rows; the
  weakest case is 3 kHz deviation with CTCSS (37 - 58 %)
- Round 1's unpinned constants, mutated again after the round-2 fixes
  against the reviewer's sets (`out_mut3/run_old.log`, `m5_*`): `HELD_S` =
  0 - e7 bursts named 232 -> 223 (kept); `FM_HOLD_S` = 0 - e7 228, 70 ok
  packets fewer (kept); `FM_SEEN_S` - inf: e7 231; 0.5 s: e7 wrong names
  at the end 7 -> 8, ever 9 -> 10 (e3 +3 bursts) (kept);
  `LEVEL_STEP_DB` - 20 dB or the level step off: no wrong / mixed packet or
  name changes anywhere (e2 - e7, h2, the regression signals), only ok
  packets (e4 -19 of 5727 off, e7 +49 at 20 dB) - nothing safety pins it
  (a stronger transmitter keying on top is also a MIX step; e6's -10 dB
  scenes don't need it): deleted in round 3 with its code (the segment
  cause SEG_LEVEL; the level is still measured for each segment). `BAD_WORDS` = 99 changed nothing in either round: deleted. The
  other thresholds each change a kit's result when mutated
  (`out_mut/report.txt`, `out_mut3/report.txt`).
- Round 3, the tune / ID boundary (`out_r3/`). CAUSE: the key
  observable is pitch-selective (+-125 Hz around the tone), but nothing
  made the tone the ID's pitch when the ID began. 409 wrong first
  namings re-run with debug: 265 came before the receiver was at the
  ID's pitch - 152 in cycle 1 (no lock), 96 later, where the lock did
  not carry because the locking word came out after carrier-down
  (`lock_seg_` 0, so no `soft_locked`) - the pitch was acquired 1 - 2 s
  into the ID, the ID read again from the kept samples, and the tune
  spans found again only over the kept frames and only after two mark
  frames (the tune right before the first mark was no tune there): a
  note within +-125 Hz of the pitch keyed as a mark (960 Hz before a
  1000 Hz ID: the T in front). 144 came at the right pitch (a note at
  it). FIXES: the lock is carried when the word comes out after
  carrier-down (the burst's segment by the word's end); the word-gap
  rule (`edge_uncertain`: a tune - `tunes_any_`, found at any tone -
  less than `WORD_UNITS` 7 dots at the word's own speed before its first
  mark or after its last: the word is cut, `Word::edge`, names nothing
  new, may confirm a known ID (D1); the pitch settles it when the
  transmission began at the established pitch (`pitch_established`,
  `Word::pitch_known`) unless the tune is within a frame of the word
  (`FRAME_TICKS`); a word cut only for its edge still locks); at a new
  tone the kept frames are judged twice (the first pass learns the mark
  level, so the second finds the tune before the first mark) and the
  spans from before the kept frames are kept (carving the new tone's
  marks out of them left frame-long pieces in the letter gaps: h2 lost
  W2XYZ); the channel view after settle; the replay limit at a clean
  transmission's last mark. Tried and reverted: a frame margin on the
  in-span cut (above); "a mark is audio at the pitch" as its own test
  (a mark whose discriminator line peaks off the pitch is none): more
  IDs named, but 800 Hz IDs' own marks judged off-pitch - 3 new wrong
  names in the 10 % sample. (c) "the span ends with the last tune note"
  was not changed (the span is already trimmed of the tone's runs at
  both ends). DELETED: `TUNE_TOUCH`, `LEVEL_STEP_DB` (with SEG_LEVEL);
  NEW: `WORD_UNITS` 7 (Morse's definition), `FRAME_TICKS` (NS / TICK)
- Round 3 results (reduced matrix, 8,640 runs: tune,id + id,tune,id x
  CTCSS x 4 tones x 10 / 15 / 21 / 25 WPM x 3 deviations x 70 / 55 / 50
  dBHz x 10 seeds; `kit/redcmp.py`, `h1kinds.py`, `cycles.py`): wrong
  IDs published 195 -> 87 runs, still listed at the end 166 -> 66;
  "a letter in front" 68 -> 7; tune,id at 10 WPM named in cycle 1
  50.1 -> 26.3 %, at all 69.7 -> 64.5 % (the cost of the word-gap rule);
  pause 0.2 / 0.45 / 0.85 / 1.5 s (10 %): at the end 21 / 15 / 11 / 11 ->
  11 / 8 / 4 / 9. NOT MET: 0 at the end, <= 0.2 % published; e7 <= 2
  wrong-name scenes (6 / 4). What is left is in the README
- Round 3 mutants (`out_r3/mut9/report.txt`, 450 keys: the 10 % sample at
  10 / 15 WPM; r3k = the build, wrong IDs ever / at the end, runs named,
  tune,id named in cycle 1): r3k 9 / 8, 81.1 %, 32.3 %. Pinned:
  `edge_uncertain` off 27 / 25; the touch exception off (pitch settles
  even a touching tune) 23 / 22; one pass at a new tone 16 / 14. Yield,
  not safety: without the pitch exception 4 / 4 but 71.1 % named; a word
  cut for its edge not locking 7 / 6, 70.4 %; no lock after carrier-down
  6 / 6, 74.9 %; spans not truncated (none kept from before) 7 / 7, 75.6 %,
  10.6 %. NOT PINNED on this sample: `WORD_UNITS` 3 - 9 / 7, 82.7 %, 56.7 %
  (the same safety, more IDs in cycle 1 - Morse's 7 kept as the
  definition, not tuned); the edge looked up in `tune_` (this tone's
  spans only) 9 / 8, 36.4 %; `frame_centred` and the replay limit change
  nothing here (single foxes) - they are pinned by the engine run of the
  morse-piccon entry (W2XYZ missed in 2 of 6 seeds) and h2's
  turns_2_d0_diff (the second W2XYZ unnamed)
- Not done: a Pi, MinGW / zig syntax checks (neither on the machine), a
  browser look at the PicCon entry (E2 played it through a TEST kraken_doa
  and read its API: both foxes named at their bearings, 3 of 3 runs)

**A 30 s stream: the whole ID burst (2026-12-06):**

- Why: a PicCon fox sends a 15 s tune and its callsign at the END; the
  host kept 1.5 s of samples, so only the ID's last ~1.2 s got a bearing
  (6.8 % of K1ABC's 20 s burst in the `morse-piccon` entry). The plugin
  now asks for `KEEP_STREAM_S` 30 s (`host.keep_stream`, *doa-per-talker*
  "Late packets"; granted 30 s at 24 / 32 kHz with 5 antennas, less on a
  wide VFO) and reaches back `host.stream_reach_s()` (grant - 2 s; 1.25 s
  from an older kraken_doa, which never answers - the plugin then works
  as before). The unnamed marks wait `max(PENDING_MIN_S 3 s, reach)` for
  the word that may name them; the carrier's packets reach as far.
- `seg_from`: a named segment's packets start at its start (+`SEG_EDGE_S`)
  only when it began at a carrier-up the channel saw (`SEG_UP`,
  `up_seen`) and no other channel's carrier within the clear band
  (`clear_bw` / 2 + `CLEAR_HZ`) was up since; else at the last
  `STREAM_DEFAULT_REACH_S` 1.25 s before now, as before. Found by the
  reviewer sets: e4 (a voice keyed up 10 dB under an FM fox's second ID:
  the step-begun segment held the voice) and h2's `over_d40_g6` (two foxes
  40 Hz apart overlapping: the second fox's channel started mid-overlap,
  SEG_START, and 34 packets over the first fox's carrier, 4.9 deg off) -
  both pinned: with the whole segment always (cd63b9ae) e4 mixed 157 ->
  503 packets, e6 2 -> 12, e2 12 -> 16; with only the step rule
  (7b783d79) h2 34 violations.
- No samples twice per transmitter: `Transmitter::sent` (sorted [a, b)
  spans, pruned at reach + 1 s, 4096 at most); every packet (marks, the
  carrier, a channel handing the transmitter to a clearer one) is cut
  around them (`unsent`) and recorded (`mark_sent`). Without it the
  marks went out first and the whole carrier (FM learnt late) again: e3
  dup 53, e7 230 packets (cd63b9ae); with it 0.
- Results (offline, reviewer sets, packets; base = 1ab83ecb plugin with
  the 1.5 s host, new = c4ac1311; `kit/cmp.py`): e1 ok 260 -> 4040, mean
  coverage 0.059 -> 0.998; e2 14602 -> 21557, wrong 347 = 347, mixed 12 ->
  14 (one more 0.24 s grid packet at a zero-gap same-frequency handover in
  two scenes - the same packet base sends), nobody 0, edge 9 = 9, coverage
  0.354 -> 0.538; e3 28167 -> 35652, dup 3 -> 0, 0.719 -> 0.903; e4 5733 ->
  7809, mixed 157 -> 155, 0.250 -> 0.355; e6 4381 -> 5053, mixed 2 = 2;
  e7 6870 -> 12275, dup 39 -> 0, wrong 108 -> 213 packets (24.9 -> 48.8 s):
  only in the 6 scenes whose ID is misread (the same wrong names as base:
  the right transmitter's whole burst under a misread name, ID separation
  unchanged), 0.183 -> 0.323. Everywhere: old 0, long 0, bursts hit and
  transmitters named unchanged.
- Through a test kraken_doa (`morse-piccon`, 190 s; base 3 runs, new 3
  runs at 7b783d79 + 1 at c4ac1311): every named burst K1ABC 6.8 % ->
  99.9 %, W2XYZ 5 - 85 % -> 99.9 %, both at 60.0 / 200.0 deg, late 0, gap
  0 - 1, no extra talker; the bearing comes when the ID is read (report lag
  up to 20 s). A cycle whose ID the decoder did not read gets nothing (no
  presumption between foxes this alike): 2 bursts of 18 in base, 4 of 24
  new, on a loaded machine (the offline sets name the same bursts before
  and after). The new plugin on the older kraken_doa: as base (6.8 / 85 %,
  ring 1.5 s, no log line).

**Round 2 of the 30 s stream (review, 2026-12-06): a confirmed name, keyed
words, the first burst:**

- *Only a confirmed name reaches back over the whole segment* (`confirmed(c,
  ta, te, sure)`). Sure: a callsign read twice in the transmission, or again
  within `CALL_MEMORY_S` (30 min), or the reconciled reading of a name sighted
  more often; an ARDF code read twice; a cut word of a callsign heard before
  on the channel - and in every case no rival (`rival`: no other name one
  letter away named on the carrier, no callsign one letter away heard within
  `CALL_MEMORY_S`). A provisional name (its first sighting) gets the last
  1.25 s, as before the 30 s stream; what the whole segment would have
  reached is kept (`Transmitter::prov`, 8 at most) and sent when a sighting
  confirms the name, as far as the host still keeps it (`send_prov`, cut by
  `unsent` - nothing twice). Why: a misread callsign (K1ABCE, G4MET, EK1ABC)
  took the right transmitter's whole burst under the wrong name: e7 wrong
  108 -> 213 packets in round 1. The rival check: EK1ABC (the tune's last
  note at the ID's pitch joined in front) is read every cycle, as often as
  K1ABC, and was confirmed by its own count (e7_085: 48 wrong packets; with
  the check 6, base's).
- *The reach stops at keying* (`ChanState::keyed`: words of `KEYED_LETTERS` 2+
  letters fitting `KEYED_QUALITY` 0.5+, not "DE"): `seg_from` starts after
  the last such word before the naming word that was not read as this
  callsign - foxes taking turns in one segment, an earlier ID garbled. A
  tune's notes read as Morse are single letters (the recording's tune: F, T)
  and don't stop it; with single letters counted T_s0 lost 8 of its 87 right
  packets. On its own (every name sure) the stop takes H_d0_g0.1_al1's other
  carrier inside packets 20.9 -> 14.1 s and T_s0's 87.7 -> 80.8 s (base
  80.7); V_d0_l+0 (9.5 s) needs the confirmed-name rule. With both rules no
  scene of the sets below changes when the stop is removed - the reviewer's
  cases all had a provisional name - so its mutants are measured on the
  every-name-sure build (`r2/mmut2.py`: 3 of 4 change a result; "a keyed word
  of this callsign stops too" changes none).
- Results (offline; base = the 1.5 s host, round 1 = c4ac1311, round 2 =
  this plugin; packets):

  | set | base ok / wrong | round 1 | round 2 | coverage base / r1 / r2 |
  |---|---|---|---|---|
  | e1 | 260 / 0 | 4040 / 0 | 3087 / 0 | 0.059 / 0.998 / 0.761 |
  | e2 | 14602 / 347 | 21557 / 347 | 20461 / 347 | 0.354 / 0.538 / 0.507 |
  | e3 | 28167 / 0 | 35652 / 0 | 34470 / 0 | 0.719 / 0.903 / 0.874 |
  | e4 | 5733 / 0, mixed 157 | 7809, mixed 155 | 7097, mixed 157 | 0.250 / 0.355 / 0.306 |
  | e6 | 4381 / 0 | 5053 / 0 | 5101 / 0 | 0.440 / 0.509 / 0.509 |
  | e7 | 6870 / 108 | 12275 / 213 | 10967 / 118 | 0.183 / 0.323 / 0.286 |
  | review's 37 scenes | 263 / 1226 | 2691 / 1401 | 995 / 1226 | other carrier in packets 294.3 / 337.0 / 294.3 s |

  The real recording keeps its 87 packets (3.58 - 24.34 s). Bursts hit and
  transmitters named are unchanged everywhere; h2's 5 violations are base's.
- *The first burst's cost*: a fox heard for the first time gets its whole
  burst only when it is confirmed while the receiver still keeps it - an ID,
  tune, ID fox at its second ID (e7 / the `morse-piccon` W2XYZ, offline: "W2XYZ
  confirmed: its first sighting's segment back to ..."), a tune, ID fox not
  at all: e1 (one fox, bursts a minute apart) 0.998 -> 0.761 coverage, its
  first burst of four at the old 1.25 s. Through the test kraken_doa
  (`morse-piccon`, 3 runs): K1ABC's first burst 6.8 - 7.0 %, every later one
  read 99.9 % (5 of 6; one cycle unread); W2XYZ's first 85.3 % / unread /
  99.9 % (85.3 %: named at its first ID, nothing confirmed it in that
  burst; unread: its first ID read cut at the step from K1ABC's carrier, the
  second, read once, not clear enough to name alone - base's rule), every later one
  99.9 %; late 0, gap 0, no extra talker, both at 60.0 / 200.0 deg. At 100
  kHz (grant 12.5 s): K1ABC 52.8 % of each named burst (the reach 10.5 s of
  20), the decoder's queue dropped 0.
- *Unread tune-first IDs* (the 30-min run of round 1: K1ABC unread in 13 of
  30 cycles, 6.8 % in 2): the text the decoder shows for them is the
  callsign's tail read clean and its head garbled and flagged cut - "tabc",
  "mabc", "t1abc", "a1abc", "ke" - K's first dash joined to the tune's last
  note at the ID's pitch (800 Hz) or lost in it, so the word starts at the
  tune's end with no word gap before it. A cut word names only what the
  channel named before, and "tabc" is two letters from K1ABC (no reconcile).
  The playback loops the same samples, so what differs between cycles is the
  decoder's state at the tune-to-ID step (where the carrier's level and the
  tone tracker sit when the last note ends). The same join gives e7_085's
  EK1ABC. Not chased.

**A strong sub-tone: one FM carrier (2026-12-15):**
- Asked for: a PicCon-style FM fox with a strong CTCSS sub-tone (a real
  recording: 94.85 Hz at 624 Hz deviation, index 6.6; ID tone 788 Hz) was
  not seen as one carrier. The finder started channels on comb and sideband
  lines (25 channels on the 48 kHz copy, 17 - 22 on its rebuilds), read their
  levels as A1A / A2A keying and printed junk text from them; the fox was not
  named, or named with no Mode. Rule (P3): an FM transmitter is ONE carrier -
  one channel at the comb's centre, keyed on the discriminator's tone, one
  table row, one talker, within +-30 Hz of the true carrier.
- Causes (MORSE_FDEBUG lines on the rebuilds and the recording):
  - the comb chain (`Receiver::finder`) went at most 8 lines out from the
    strongest line; at index 6.6 that is the 5th pair (474 Hz out), the chain
    held one side and the centre came out 3 lines off ("C-359" for a carrier
    at -71 Hz, the first channel at -358 Hz). Now the chain walks both ways
    over up to COMB_MISS 3 empty positions (Bessel zeros: J1 and J3 are ~0 at
    6.6; 2 split the real comb at 7.04 s) within COMB_SPAN_HZ 3 kHz, refits
    a + k sp as it goes, and the centre is the grid position with the best
    mirror score (sum of min(p[c-d], p[c+d])) - FM is power-symmetric about
    its carrier whatever the tones;
  - a sideband or tune line became a carrier in the carrier's first 2 s
    (`fm_half_width` waited HELD_S; the carrier's own line is absent while a
    note sounds). Now a carrier whose sub-tone is measured and whose mean
    frequency is its channel's (`subtone_carrier`, `subtone_centred`
    SUBTONE_CENTRE_HZ 40) gives its occupied width at once, a line whose
    mirror around it is as strong (within 4x) is its sideband out to
    FM_SIDE_HZ 10 kHz (a 2.6 kHz tune note at 4.5 kHz deviation: lines 7.8
    and 8.0 kHz out read junk with the first limit of 7 kHz), and the comb's
    lines are remembered COMB_MEMORY_S 6 s (they fade for seconds after
    carrier-down; a 56 Hz squelch tail added pairs 56 Hz apart, under
    COMB_MIN_HZ) - a remembered comb's centre needs one vote;
  - the AM-pair tone search over the channel's spectrum took RF comb
    products: "TONE ch1 788 -> 474" (the comb's 5th pair, which dips with
    the ID tone) and "474 -> 1262" (788 + 5 x 94.85). On a sub-tone-centred
    carrier the AM search is off; the products rule (`subtone_apart`) also
    takes any multiple of the measured sub-tone up to SUBTONE_PRODUCTS 16
    (+-SUBTONE_PRODUCT_TOL 12 Hz);
  - the check that the discriminator's tone is this carrier's wanted its RF
    sidebands at +-tone to rise with it. At index ~4 (J1 ~ 0) those bins
    hold a sub-tone line near tone / k (546 Hz on 131.8 Hz: 4 x 131.8 = 527),
    which DROPS with the tone (J0): corr -0.73, the FM view (d' 17) was
    refused and an RF product read wrong letters ("I6TSTUEE"). Now a tone
    is the carrier's also when the carrier line drops with it (corr < -0.2);
  - the table's Mode was empty when the ID was read less than a second
    before carrier-down (facts every second); `set_id` now fills Mode and
    S/N from the channel at naming, and a channel that is not keying no
    longer overwrites a row's Mode.
- The noise (worker T's report, reproduced on a 20 / 13 WPM rebuild without
  a sub-tone at 80 dBHz: carrier UP at 10.92 s after carrier-down at 10.30,
  K1ABC read Q1ABC): the finder's noise is a low quantile of its 500 Hz
  blocks inside the passband; a strong FM carrier coming up fills them and
  raises it 8 - 9 dB (noise_in 7.3e-4 against ~9.3e-5). A channel learns
  its own noise ratio against that model while its carrier is down - also
  over the 1 s backlog read at its creation, just as the carrier comes up -
  and learnt 0.66 - 0.71; once the carrier was gone its floor sat ~1.8 dB
  under the real noise and the tracker went up in the pause. Now the ratio
  is learnt only while the finder's noise has stayed within NOISE_STEADY_DB
  1 dB over NOISE_STEADY_N 16 spectra (1 s) (the backlog is read with the
  steady flag off). Tried and removed: an occupancy mask (blocks a strong
  carrier's segment covers left out of the noise and the passband walk)
  and a walk reference from unoccupied blocks - on the pause check below
  the mask put 9 carrier segments into pauses at 80 dBHz / 12 kHz and
  missed 4 IDs, and the new reference added side text on the recording; an
  absolute floor instead of a ratio held the tracker up through heimdall's
  noise-source burst; a flag keeping the backlog out of the learning
  changed no test once the steady gate was in (deleted).
- The pause check (worker scratch `scr/pause.py`: K1ABC at 20, 13, 16 WPM
  with ~8 s pauses, C/N0 50 / 60 / 70 / 80 dBHz, no sub-tone or 94.85 Hz at
  624 Hz, VFO 48 kHz and decimated to 24 / 12 kHz, 2 seeds: 48 runs, 144
  transmissions): carrier segments opened in the pauses (2.5 s after
  carrier-down to 0.3 s before the next carrier-up) base 180, now 0; IDs
  named 121 -> 144; runs naming an ID not sent 3 -> 0; one-letter raw words
  in pause windows 3 -> 3 (50 - 60 dBHz with the sub-tone, no carrier
  segment under them). Without the steady gate: 32 segments in the pauses
  (80 dBHz with the sub-tone); without the gate and with the old reference
  (the code before): 200.
- Mutants (each rule off or its value moved; the scenes: 7 rebuilds of
  the fox at 13 - 31 WPM over the four sub-tones at 300 - 800 Hz, the two
  real recordings, the kit's `subtone` group (192 runs), the pause check):
  the chain's COMB_MISS 0 (45 channels on a 67 Hz / 800 Hz fox), COMB_SPAN
  700 Hz (the 48 kHz recording not named, 47 channels), the mirror centre
  (2 fewer named, 1 wrong ID in `subtone`), the sub-tone carrier's width
  (14 channels, an ID lost), the AM search on such a carrier (an ID lost),
  the comb memory (8 channels), the remembered centre (17 channels on the
  recording), the mirror sideband rule (21 tracker ups on one fox),
  FM_SIDE_HZ 7 kHz (channels 7.8 / 8.0 kHz out read junk), the J0 clause
  (a 546 Hz tone read I6TSTUEE for WQ4XDO), the steady gate (above; the
  recording's carrier split, 0:10 on air for 0:13), the FM Mode on a
  sub-tone carrier keyed by SB ("A2A" for "FM" in `subtone`), the Mode at
  naming (an empty Mode). Deleted, no test caught them: the occupancy mask
  and the walk's new reference (worse, above), the backlog flag, the
  sub-tone multiples in the products rule, the row's Mode kept while not
  keying.
- The table's Mode on FM rows (the kit's baseline: 164 of 964 named
  `pairs` rows "FM <tone>", most empty): the row took the channel's mode
  only from the once-a-second facts, and after carrier-down that is empty;
  `set_id` now fills it at naming. The rest said "A2A <2 x tone>": at
  index ~2.8 FM's 2nd sideband pair is its strongest, the AM search took it
  as the tone and dropped the fundamental as "its own sideband"; now the
  fundamental replaces it when it keys the same Morse with a discriminator
  line PRODUCT_RATIO stronger.
- A 12 kHz VFO (the 12-14 recording, its 48 kHz copy decimated to 12 kHz,
  `--file --rate 12000`): +-6 kHz holds the ID (788 Hz at ~1.4 kHz
  deviation with the 624 Hz sub-tone: Carson ~5.6 kHz each side; only the
  tune's 4.5 kHz notes are cut) and every letter is read, but as two words
  (the callsign's first two letters, then the rest) - a tune seen in the
  sideband-pair view (view 1) at 17.92 s in the middle of the ID cut it; at
  48 kHz no tune is seen there. Not fixed. The finder's noise model under
  the fox is wrong at every VFO: the passband walk starts from the centre
  blocks, which the fox fills, stops at its edge (2 kHz) and the noise
  reads ~35 dB high (0.8 against 2.8e-4) for the whole transmission. The
  steady gate keeps the channels' ratio from learning it and the carrier
  tracker holds through it, so it did no harm measured here; not fixed (an
  occupancy mask was tried, above).


**Speed 3 - 50 WPM and a speed change between transmissions (2026-12-16):**

- Reported: a PicCon fox controller sending 3 - 31 WPM by the book (no
  Farnsworth) - "lower limit seems to be 10 WPM", "intermittent after", the
  foxes list not updated. Two faults, each found with `MORSE_FDEBUG` lines
  (`RUN` per run under `MORSE_RDEBUG`, `WORD`, `keyed` / `quiet` / `runs`
  per tone candidate).
- *The last transmission's speed decided the next one's* (`prior_`, the
  speed of the last clean word). 20 -> 6 WPM: `long_note` took every 6 WPM
  dash for a steady note (6.5 x the prior dot = 96 ticks = the dash) and
  ended the transmission at each - "SU" for A2BU. A slow prior made the
  debounce 10 ticks (a fifth of its dot), longer than a 31 WPM dot (9.7
  ticks): 4 / 5 / 6 -> 31 WPM read 67 / 33 / 33 %. `SHORT_END_S` (1 s with a
  prior) and `12 x prior` / `3.5 x prior letter` in `ongoing_gap` ended a
  transmission of a few marks in a 3 WPM letter gap (1.2 s). `estimate()`
  broke a dot / dash tie with the prior. The rule now (P1): a transmission's
  speed comes from its own marks only. `prior_` is shown (`ChanInfo` wpm,
  `shown_unit_ticks`) and nothing else; `prior_wcut_` (the last word cut)
  stays as a tie-break for a Farnsworth sender's word gap. The table row
  kept the old speed when a slow ID's word came out after carrier-down:
  `confirmed()` cleared `c.id` and the speed went to `txs_[""]`
  (`named_word` now takes the name).
- *The slow end*: `UMAX` 75 ticks (4 WPM) - a 3 WPM dot (100 ticks) had
  no estimate; now 130 (2.3 WPM, headroom under 3). `LONG_S` 1.2 -> 1.8 s
  (a dash at UMAX +5 % with the detector's lengthening is 1.6 s). The tone
  was never taken at 3 WPM: the candidate window (3 s) held one or two
  marks; a mark was at most 0.9 s, a gap in it 0.45 s. Now a mark up to
  `LONG_S`, a gap up to 0.6 s, and a candidate counts a failed check only
  once 8 s of it are kept (`CAND_LONG_S`; the spectrum frames are kept 8 s
  too, the background `frame_bg` still from the last 3.2 s). A call of
  dash-heavy letters at 3 WPM ("M1D..." - a dash 1.2 s, the gap in a
  letter 0.4 s) holds 3 marks at most in any 3 s: "keyed 1442 ... ok 1 d'
  19.7 marks 3", never taken. When the 3 s window holds valid levels with
  fewer than `CAND_MARKS` marks and the pitch's line came and went that
  often in the spectrum frames (`frame_runs`), the last 8 s are judged
  (four dashes at 2.5 WPM: 7.2 s). Not while the tone in use keys: a
  sub-tone product 200 Hz up passed in 8 s and took a 5 WPM ID over
  halfway ("?UN" for CQ8UN). Only valid levels' marks count for the gate:
  the first version counted noise's (41 "marks" at d' 2.3), the long
  window never ran, and its mutant (removing it) changed nothing. Fresh
  "id" seeds 1 - 6: 3 WPM named 6 of 6 (5 without; M1DMV never read),
  2.5 WPM read 6, named 5 (3 / 3 without).
- *Replays that reach the start*: observables kept 10 s (`WIN_TICKS`),
  samples 9 s (`HIST_TICKS`); the levels window stays 6 s (`STAT_TICKS`).
  A variant switch at 4 WPM replayed only 6 s and read "E5WHV" for S5WHV.
  A replay when an observable turns valid goes back to `END_S` before where
  its keying began (`keying_start`, not into a tune) - not further: 3.6 s
  before, a 15 s tune's notes at the ID's pitch were read into the ID. A
  switch inside a transmission only when the replay reaches its start (or
  the observable in use saw no further back). A tone change looks for the
  tune over all kept frames (`find_tunes`, 8 s; 3 s missed it before a slow
  ID: "SV6HN" read with the tune's notes). The observable in use stays
  valid with one mark fewer (a Z's two dashes alone in the 6 s window cut
  the second: "MI2VLA"). The margin `END_S` before the keying start is
  not pinned by a test (7 x `UMAX` changed none). No replay starts before
  the end of a tune, nor before the end of a mark that began within a
  spectrum frame of it (P2: a note right after the tune's others, at the
  ID's pitch, is the tune's last note); what came before that start is
  known. The longer replay had read that note into the ID in a falling
  31..3 sequence - "TS1TP" at 9 WPM, "ES1TP" at 5 - where the P1-only build
  read S1TP; without "known" a 4 WPM sequence (V9NCQ) named 0 of 6, every
  first word cut as unseen.
- *What a replay cannot reach is cut*: the transmission's first word is cut
  when the observable saw less than min(6 dots, `END_S`) before it, judged
  when the word ends (at its own speed - when the replay began it had
  none). "K4DQ" (KK4DQ's
  first K lost behind the kept samples after a tone flip to a sub-tone
  product) was named before. A replay gives no word of a transmission that
  ended before (`given_until_`: "LUN", "DUN" after CQ8UN).
- *A short ID at 31 WPM on a fresh decoder* (carrier up 2.5 - 4 s, one
  word; named 1 of 6 before, while the same samples after an earlier
  transmission were named 15 of 22): the candidate check (`quiet_gaps`)
  wants `QUIET_FRAMES` spectrum frames (80 ms) wholly inside the gaps - a
  31 WPM letter gap (116 ms) holds one at most, a gap in a letter none:
  "quiet 1149: marks 7 gaps 1: too few frames", and the tone was never
  taken before carrier-down. After a transmission the tone is locked and
  no candidate check is needed - hence the difference. Now too few whole
  frames are topped up with frames that are mostly one gap in one piece
  between two marks, judged with the whole ones (the discriminator's view;
  the channel's spectrum over whole gaps only). The kit's 16 fresh 31 WPM
  id scenes (dev seeds): named 15, read 16 (before 4 / 4; without the
  partial frames 4 / 4; judging the partial frames on their own 14 / 15).
- *Each rule against a test* (a build with the rule moved back or removed,
  run on the scenes that showed it; deterministic, so any change counts).
  Caught: `UMAX` 75, `LONG_S` 1.2, the prior back in `long_note`, the
  debounce, the end of a transmission and the unit (extra stray words in
  5 / 3 WPM sequences), a failed check counted after 3 s (4 WPM fresh
  read 83 -> 67 %), `CAND_MARK_S` 0.9, `CAND_GAP_S` 0.45 (2.5 WPM: one ID
  lost), no partial frames, partial frames of any shape, a 6 s ring,
  switches that cannot reach the start, no keying start, the replay
  through a tune, no mute of given words, no hysteresis on the levels,
  no first-word cut and a 6-dot one without the `END_S` cap, the tune
  search over 3 s, the old row fields, the long window removed or gated
  on all marks (2.5 / 3 WPM: 4 IDs lost), allowed while the tone keys
  (CQ8UN pairs: 3 lost, "RQ8UN" published), without its frame gate (the
  long window evaluated 42 and 15 times in the kit's timing files, 0
  with it), the replay floor and its "known" start (above). Removed, as
  no test changed without them: the tune search again when the levels
  turn valid, ending the old tone's transmission at a tone change with
  levels not valid yet, the in-progress mark at the stream's start as
  "unseen", judging partial frames apart from whole ones. Not pinned:
  the `END_S` margin before the keying start; `prior_wcut_`'s tie-break
  (main's rule, kept).
- *Measured* (the common kit, 4,210 runs, development and held-out seeds;
  numbers in the README's results). Better than main: fresh IDs at every
  speed (3 WPM 0 -> 66 %, 31 WPM 34 -> 94 %), a transmission lost after
  another one 24 -> 8 %, the table's speed at <= 8 WPM 81 -> 98 %, more
  transmissions named in every group, CPU time as before.
- *Not met*: the harm bounds. Every group loses 4 - 8 % of what main
  named (gains outnumber the losses in each), and the sequences, the
  sub-tone cells, the envelope and the recordings publish more wrong IDs
  (7 / 10 / 6 / 2 against 5 / 2 / 4 / 0). The losses are mostly at the
  tune / ID boundary: (1) the tune's last note at the ID's own pitch,
  with the controller's pause after it, read into the ID - "TWW9PBI" for
  WW9PBI at 10 WPM, "H1TP" for S1TP at 4 WPM. Main ended a transmission 1
  s after its last mark when a speed was known from an earlier one (P1
  removes that) and so lost the note on its own; by P2 as written ("a
  note is followed at once by another pitch, a mark by a gap quiet on
  every pitch") the tune's LAST note is a mark - what tells it is that
  it follows another pitch at once. Ending a transmission at a mark
  that begins within a frame of a tune's end would do it where no
  replay is involved (only replays do it now); a 2026-12-06 attempt with
  a margin on the tune's span cut a real first letter (KB4LMN read
  B4LMN). (2) A smoothing variant chosen with the unit of tune notes
  read as Morse ("O", "T" at 26 WPM before a 13 WPM ID): its span is too
  long for the ID's dots - "OTP" for S1TP. Main's prior (the last ID's
  speed) kept that variant out. (3) A fresh ID after its tune, read
  whole and right, not named: the replay now reaches the tune (main's
  started after it and never saw one), so the 2026-12-06 rule - a word
  near a tune is cut unless its pitch is known - cuts it (a 20 WPM
  V6HN: "EDGE word V6HN 4.48..6.95 tune 3.10..4.05 pitch 0"; main: no
  EDGE line, named). A replay that starts past the tune's last note
  (keying_start's floor) knows where the ID begins; letting such a word
  through is the proposal, not tried. Fresh IDs with a weak sub-tone stay at
  33 - 50 % at 3 - 6 WPM (the sub-tone's products: the sub-tone work's).


**The strong sub-tone and the slow speeds together; an independent review (2026-12-16):**

- The two pieces of work above, merged, then finished against the harm
  bounds and a reviewer's findings. Every cause below was found with
  `MORSE_FDEBUG` lines (`MORSE_TDEBUG` adds the tune check's frames:
  `tunefr`, `bg gaps`, `rise`); every rule has a mutant run on the
  scenes that showed it (the list at the end).
- *A tune inside every slow ID under a strong sub-tone* (the reviewer's
  A1; the real recording's 94.85 Hz at 624 Hz). The tune check's channel
  view (view 1: pairs of the channel's RF lines) judged a frame in a gap
  of the ID's tone against the median of the last 3.2 s of frames. At 3 -
  9 WPM most of those frames are marks, and in a mark the tone's FM takes
  the sub-tone's comb down by J0 of the tone's index (788 Hz at 1.4 kHz:
  -9.6 dB); in a gap the comb is back whole, so its 5th pair (474 Hz, past
  the 260 Hz the check leaves out) stood 9.1 dB over the median - "tunefr
  ch1 8.70 view 1 off 1 k 30 (469 Hz) x 39.1 dB bg 30.0 dB mark 30.8 dB",
  "TUNE ch1 from 8.71 (view 1)" - and K1ABC at 9 WPM was read K1 + BC
  (fresh IDs at 3 - 8 WPM: 0 of 15 named, base and the merge). Rule: on a
  carrier with a sub-tone, a frame in a whole gap is judged against the
  other whole-gap frames only (`frame_gap`, `frame_bg(..., gaps)`); a
  tune's notes change every half second, so each bin holds one in few gap
  frames, under their median. The randomized test (`tunetest.py`: E with
  a sub-tone always, 3 - 31 WPM, tune,id and id,tune,id) counts tune spans
  found at the ID's tone that start inside the ID: development seeds 1 - 60: 1 run with such a span (s=37, a 18.7 WPM
  id,tune,id, a span at 11.53 s in view 1; named all the same), 52 of 60
  named, no wrong ID; held-out seeds 1001 - 1030: 3 runs with a span, 25
  of 30 named, no wrong ID (before the rule: 2 of 20 runs had one, seeds
  1 - 20).
- *A fresh ID after its tune cut by the edge rule* (the merge's class 1:
  a 20 WPM V6HN, "EDGE word V6HN 4.48..6.95 tune 3.10..4.05 pitch 0"). The
  replay now reaches the tune, and its floor (`keying_start`) already
  starts it after the tune's last note and after a mark touching it: a
  word a word gap from a tune but not touching it has no uncertain edge
  any more. Rule (P2): a word is cut for a tune only when the tune touches
  it (within one spectrum frame); a word with the tune's notes inside it
  is cut as before.
- *The tune's last note joined in front of the ID* (class 2: "TWW9PBI"
  for WW9PBI at 10 WPM, "H1TP" for S1TP at 4 WPM) and *a unit taken from
  tune notes* (class 3: "OTP" for S1TP at 13 WPM). Only replays left that
  note out; live, it was read into the ID after the controller's pause,
  and its 0.5 s length made the unit a slow sender's, whose long smoothing
  smeared the ID's dots. Rule (P2, live too): a mark that begins within a
  spectrum frame of a tune's end (a tune found at this tone) is the tune's
  last note - no keying until the key has stayed off two spectrum frames
  (128 ms). One frame let a note at the edge of the tone's filter through
  ("ES1TP" at 6 WPM: an 884 Hz note 232 Hz under a 1116 Hz tone rose
  three times in 100 ms; at 5 WPM an 88 ms gap).
- *A slow ID's tone lost to a weak candidate* (4 WPM: "vs tone 788 d'
  0.0 same 0", a 1873 Hz candidate at d' 5.0 took the tone mid-ID, A1ABC
  read for K1ABC). The tone in use was judged over the 3 s window only,
  which at 4 WPM holds one or two marks; candidates already used the 8 s
  window. Now the tone in use is judged over the 8 s window too.
- *67 Hz at 800 Hz deviation* (index 11.9; the reviewer's B2): the FM
  veto (`corr fm/sb < 0.2 && corr fm/c > -0.2`: the discriminator's levels
  are not this carrier's) fired - "corr fm/sb -0.79 fm/c 0.48". At this
  index J0 is about 0, the lower sideband's comb lines at 51 and -16 Hz
  fall in the carrier window and the carrier's 12th comb line in the
  sideband window: both correlations are the comb's. On a carrier with a
  sub-tone centred on its channel the veto is off (its discriminator is
  this carrier's by the sub-tone's measurement).
- *heimdall's calibration burst inside a transmission* (the reviewer's
  B3: 1 s of noise 15.4 dB up, the carrier off, in the middle of an ID).
  `subtone_carrier()` is NaN while the carrier is down, so the AM tone
  search came back on, took the comb's products ("TONE ch1 788 -> 474",
  "474 -> 1262", "1262 -> 788") and each `acquire` replayed 9 s with no
  mute: "K1" given 4 times. Now a carrier keeps its sub-tone status over a
  gap of up to `SUBTONE_HOLD_S` 2.5 s (the last segment's, closed and
  settled, centred, with a sub-tone; `subtone_held`), and an `acquire`
  replay mutes every word given before (`given_word_e_`). The scene: 2
  tone changes (5 before), "K1" once.
- *The comb chain's refit unbounded* (the reviewer's C1, by reading: the
  spacing refit had no clamp, no step cap, and a line could be taken
  twice). Now each side walks at most `COMB_SPAN_HZ / COMB_MIN_HZ + 1`
  positions, the refit is kept only within COMB_MIN_HZ - COMB_MAX_HZ, and
  a line is taken once per chain. The adversarial test (`advfinder.py`:
  40 - 120 random lines, clusters 2 - 12 Hz apart, combs 15 - 59 Hz apart,
  a comb whose spacing sweeps 60 - 260 Hz, combs of every spacing on top of
  each other; 20 s each, a 60 s limit) ran in at most 2.3 s, with and
  without the bounds: by code only - no scene found made the old chain
  loop.
- *A cut word that names* (the reviewer's B4): `confirmed()` without
  `named_word`, so the row kept the last clean word's speed and Mode. Now
  both.
- *Two FM foxes without sub-tones taking turns at different pitches* (the
  reviewer's B1: 1000 / 600 Hz): the candidate at the new pitch read the
  same Morse, but neither `fm_carrier()` nor `harmonic_of` held, so the old
  1000 Hz tone kept reading the second fox through its RF sidebands - its
  row "A2A 1000 Hz". The same Morse at another pitch whose discriminator
  line is PRODUCT_RATIO stronger now takes the tone on any carrier: "FM
  600 Hz".
- Counters: `curlen_` and `uprun_` saturate (the reviewer's C3: an int
  overflowed after 99 days of a constant spur).
- Tried and not kept: only the discriminator on a carrier with a
  centred sub-tone (no sideband-pair or AM-tone keying there, P3 read
  strictly): a stray "X" and "KE" gone from the mixed sequence, but one
  67 Hz / 800 Hz ID lost ("1ABC") and the playback entry's 3 WPM ID read
  "V7QRS"; the lock check by `fm_read()` instead of `fm_carrier()` (the
  sub-tone worker's suspect for the wrong IDs): no change on any targeted
  scene - `fm_carrier()` kept, now with the held sub-tone.
- Mutants (each rule removed or its value moved, on the targeted scenes:
  the falling / rising / mixed / slow 3 - 4 WPM sequences of the real
  recording's model, with no, the recording's and a 250 Hz-deviation
  sub-tone, 67 Hz and 254.1 Hz at 800 Hz, the reviewer's calibration /
  two-fox / pitch-change scenes, the new playback entry at two noise seeds;
  `tunetest.py` seeds 1 - 20; the kit's falling sequence). Caught: the gap
  background (6 of 8 IDs lost in the falling sequences, 6 in the rising,
  all 3 at 3 WPM; tunetest: tunes inside 2 IDs), `BG_GAP_FRAMES` 1 (a stray
  "U" in the mixed sequence) and 12 (as without it), the old edge rule
  (the first ID lost at 3 and 4 WPM, rising sequence and slow scenes), the
  tail rule (stray "T", "T K" in the mixed sequence and the playback
  entry, one ID fewer), its hold at one frame ("ES1TP" at 5 WPM), the tone
  in use on 3 s only ("A1ABC" at 4 WPM in three sequences, "1ABC" at 5),
  the FM veto on sub-tone carriers (67 Hz / 800 Hz: junk "TINEEENTVIE",
  nothing named; one 254.1 Hz ID lost), B1 (the second fox's row "A2A
  1000 Hz"). Only together: the sub-tone hold and the replay mute (each
  alone leaves the calibration scene's text as it is - the hold keeps the
  tone, 2 changes instead of 5; the mute keeps the replays quiet; both
  removed: "K1" given 4 times and a stray "T"). By code only: B4 (no scene names through
  a cut word any more - the edge rule cuts few) and the comb chain's
  bounds (C1, above).
- Measured (the common kit, base = main 2ff11dea): 4,210 runs, both seed sets
  (`$J/wI/final_6a3bd470/cmp_*.txt` in the job). Transmissions named,
  held-out seeds, base -> merge (f00a865d) -> this: pairs 53.5 -> 67.0 ->
  89.3 %, sequences 51.9 -> 59.9 -> 85.4 %, CTCSS cells 34.6 -> 49.0 ->
  76.3 %, random scenes 53.8 -> 73.6 -> 87.8 %, regression set 82.8 ->
  86.0 -> 94.1 %, real recordings 5 -> 6 -> 8 of 8, false alarms 0.
  Development seeds: pairs 51.5 -> 79.2 -> 92.6 %, sequences 52.0 ->
  65.5 -> 83.4 %, CTCSS 32.3 -> 49.2 -> 75.3 %. Bounds against base:
  H3 met (CPU 0.40 - 0.67 on the timing files, median run 0.90); H1, H2
  and H4 not (below). Y5 (16 real-recording paths right) and Y6 (the
  row's speed: <= 8 WPM 80.9 -> 99.7 %) met; Y1 - Y4 improved but under
  their 95 / 90 % targets. Packets more than 30 Hz off the carrier: 3,522
  -> 103 (P3 wants 0).
- Not met: 
  - H1 (no group more wrong IDs than base): held-out pairs 21 -> 44 runs,
    sequences 0 -> 3, CTCSS 1 -> 7, random 1 -> 2; development pairs 8 ->
    23, CTCSS 1 -> 4. Against the merge the CTCSS cells hold (7 -> 7) and
    the pairs grow (24 -> 44) with 567 more transmissions named. Kinds
    (both seed sets, new only): a letter added after a slow ID (25), one
    in front (25), the first letter changed (23), other (11). Three causes
    seen on development keys: (a) an "E" read where the carrier drops
    after a 3 - 5 WPM ID - the word ends 50 ms before the carrier detector
    sees the drop, the discriminator the source (`dev|seq|kind=rise|...|s=1`:
    "WORD H9DPZE 5.02..31.60", "CSTATE 2->1 t 31.65"); `piece_of` then
    keeps the four right readings after it from naming. (b) A tune note in
    front of a 4 WPM ID after a short pause, with no tune found at the ID's
    pitch in that transmission (`dev|seq|kind=const|sub=real|wpm=4|s=1`:
    "EI0HLW", no TUNE line between carrier up and the word). (c) A span at
    twice the CTCSS (406 Hz, 206.5 Hz CTCSS, view 1, 4.04 - 4.48 s)
    taken for a tune touching a 5 WPM ID's first letter: the tail rule
    drops the dots after it ("I4HAJ" for H4HAJ,
    `dev|pairs|...|sub=weak|prev=5|next=8|s=2`). Not fixed: each needs a
    rule of its own and a kit rerun past this round's time.
  - H2 (each group loses <= 1 %, fewer than it gains): lost / gained,
    both seed sets: pairs 63 / 2,024 (1.2 %), sequences 57 / 431 (4.9 %),
    CTCSS 23 / 348 (3.0 %), random 11 / 232 (1.9 %), regression 18 / 128
    (1.9 %). In the regression set: the second of two foxes 300 Hz apart
    taking turns (W2XYZ) read in pieces and never named at all 4 seeds,
    and single 21 - 25 WPM PicCon cells.
  - H4 (no burst with fewer packets than base): 415 named bursts with fewer
    packets; packets outside
    their carrier span or to another ID 867 -> 1,165.
  - Y1 (fresh ID >= 95 %): 75 - 94 % held-out; Y3 / Y4 the same picture
    (tables in the README).
  - By code only: C1's bounds (an adversarial finder test passes before
    and after), B4. Not changed, noted: C2 (centres held 6 s: one matched pair
    about a remembered centre is enough, so two other foxes placed
    symmetrically about it can pass as its sidebands - by reading; three FM
    foxes 5 kHz apart give the outer two no channel, base and new alike),
    C5 (`keyed_at`, `frame_runs` and the finder chain allocate per call;
    CPU is within H3).

**The harm side: a second fox, wrong IDs, DoA packets (2026-12-16, round 2):**

- *The second of two foxes 300 Hz apart never named* (regression set
  `twofox df=300`, every seed; main named it). Cause: F's comb memory
  (`rx.cpp` "a comb's lines fading after carrier-down", `COMB_MEMORY_S` 6 s)
  kept the first fox's comb, and so its channel and centre, for 6 s after
  its carrier-down. The second fox, keyed 1.3 s later, was read on that
  channel (its carrier 300 Hz off the centre) until the memory ran out; then
  the channel moved onto it - in the middle of its ID. The channel view's
  spectrum is the mixer's: after the move its own carrier and a comb line
  stood at +-297 Hz, ~30 dB over bins that had held noise, and `live_tune`
  saw "another note" (`TUNE ch1 from 26.96 (view 1)`): W2XYZ read W2XK + Z.
  Without the comb memory (F's mutant `m_combmem`) a channel of its own
  opens at 22.46 s and the ID is named. The lines at +-297 Hz are 3 x the
  second fox's 100 Hz sub-tone: its comb's third order. Fix: (c) below -
  the channel view skips every order of the comb - cures it (scene: W2XYZ
  named; `twofoxtest.py`, the second fox -700 .. +700 Hz away, seeds 1 -
  10: round 1's build 8 of 10, this 10 of 10; mutant: 10 of 10 kept by the
  rule below, 8 of 10 with both off). A second rule, a background taken only
  from frames mixed at the judged frame's centre, cured it too; with (c) in,
  its mutant changed no run of the quick set, no seed of the randomized
  test and no scene, so it went. The comb memory itself stays (C2 below).
- *(a) A letter added where the carrier drops* ("H9DPZE" for H9DPZ, 3 WPM,
  the discriminator the source). Tick by tick: the tone level rose 12 ticks
  before the carrier detector called the drop; `fm_valid` held back only 6
  ticks before it (the click), so a 6-tick mark passed and read as a dot.
  Fix: before the drop of a held carrier (up `HELD_S`) `fm_valid` holds back
  `EDGE_TICKS`, as after carrier-up, looking only as far as the carrier is
  decided (a first version that waited for 24 decided ticks everywhere held
  back `live_tune`'s newest frames: a tune unseen, "ITI I T A4XDO" for
  WQ4XDO). Mutant: "H9DPZE" back.
- *(a') A name sighted once blocking the right one* (`decoder.cpp`
  `piece_of`): H9DPZ is a piece of H9DPZE, so each later reading was a cut
  word, uncounted, and named nothing - four right readings lost. Now a
  piece's sightings count; once they are two or more and outnumber the
  name's, it is read as a callsign and `reconcile` forgets the name one
  letter away (the one sighted more often is the name). Mutant (with the
  carrier-drop rule off too): H9DPZ never named after H9DPZE; with it, named
  from the third transmission on.
- *(b) A tune note in front of a slow ID* ("EI0HLW" for I0HLW, 4 WPM, a
  strong sub-tone). No tune was found in that transmission: the levels
  turned valid 0.7 s into the ID, and `live_tune` judges nothing while they
  are not valid; with no tone change, `find_tunes` (run at a tone change)
  never looked again. T had removed the search at valid levels as caught by
  no test; it is back, before the replay. Scene: I0HLW named in 6 of 6
  transmissions (3 read EI0HLW before); mutant: EI0HLW back. A variant that
  looked only at the frames passed over (keeping the tunes found before)
  lost the first K of a 3 WPM KK4DQ: not taken.
- *(c) A comb line taken for a tune* ("I4HAJ" for H4HAJ: 413 Hz, the 2nd line
  of a weak 206.5 Hz sub-tone, 9 dB over the gaps' median in one gap,
  touching the ID's first letter). The A1 rule judged the comb against the
  gaps; it does not keep a line that varies out. Now `frame_skip` skips, in
  the channel view, every order of the comb (a bin within one bin's width
  of n x the sub-tone): the carrier's own lines are no other note, at any
  order. Mutant: "I4HAJ" back.
- The kit's `--quick` set (dev seeds, 256 runs), round 1's build -> this:
  258 runs, 18 changed: 13 more
  transmissions named, 2 wrong IDs fewer (V6HNE, WQ4XDOE), 5 packets
  outside their span fewer; 3 runs lost one transmission each (a 254.1 Hz
  sub-tone's tune then a 20 / 5 WPM ID, one random scene with tune notes
  taken for tones) - all three to the tune search at valid levels (its
  mutant names them). Rule A's randomized test (`tunetest.py`, seeds 1 -
  40): a tune found inside an ID in 0 runs, with the comb-order skip off in
  1 (s=37).
  Round 1's scenes (`mut.sh`): the playback entry clean at both seeds
  (K7QRS 3 of 3, "FM 790 Hz"; before: "D" from the tune, "FM 960 Hz",
  U7QRS).
- *The regression set's other losses* (dev keys; held-out keys not looked
  into): the first WX6EX of a PicCon cell at
  50 dBHz is read whole but not named: the first sighting names only when
  clear, and the keying observable's d' was 5.3, under `CALL_DPRIME` 6
  (main named it); JM7RR's first ID loses its J at the tune's end; EV8QZ
  and R4EHL at a tune deviation of 3 kHz read a transmission in pieces.
  Not fixed (the tune / ID boundary at 3 kHz deviation).
- *H4, the packets* (held-out seeds, round 1's build against main): every
  packet the kit counts outside its carrier span or to another ID (632)
  goes to an ID that was not sent - a wrong ID's (H1); none of a right ID
  starts before its carrier-up or ends after its carrier-down (`h4split.py`).
  The 170 named bursts with fewer packets than main: 131 are the first
  sighting of a name, which is provisional (seg_from: only the last 1.25 s
  of carrier until a second sighting confirms it; main sent the marks'
  packets from the first word), 3 were named later, 36 later bursts: e.g.
  a tune's notes read as a word ("JT") in the burst before its ID, which
  seg_from takes for another transmitter's keying (packets only after it:
  13 instead of 83).
- *T's and F's rules whose mutants round 1's scenes did not catch*, each
  through the kit's `--quick` set: 258 runs per mutant against round 1's build on
  the same runs (`wI/q/`; `f_v_side7` is the same edit as `f_n_side`).
  Changing no run there and no scene - deleted: the word-cut tie
  carried between transmissions (`t_no_wcut_tie`), the `END_S` cap on the
  first-word cut (`t_firstword_cut_6u`), the mute after an ended
  transmission (`t_no_given_mute`), the emission taken when a name is
  given (`f_m_mode`; the once-a-second facts give it: the real recordings'
  rows still read "FM 787 / 788 Hz"). Values no run pins (the rule kept,
  its own mutant caught): `COMB_MEMORY_S` 6 -> 2 s (`f_v_mem2`; the memory
  removed, `f_m_combmem`, gives 8 side lines in the fall scene) and
  `COMB_MISS` 3 -> 2 (`f_v_miss2`). Kept, with the run that needs them:
  the held sub-tone centre (`f_m_held`): no run of the quick set changed
  and it was deleted, but the final run's orchestrator scene ct67_800 (a 67
  Hz sub-tone at 800 Hz deviation, 13 / 13 / 20 / 9 WPM) then showed 3
  carriers instead of 1 - restored after the final run (below);
  `t_long_no_runs` (pairs, gen=m, tune then ID, 31 WPM then 3 / 5 / 10:
  6 transmissions lost), `t_no_reach` (pairs, gen=m, ID only, 5 WPM: the
  ID lost), `t_cand_gap045` (env s=4009: 3 side lines), `f_n_side` /
  `f_m_mirror` (32 / 44 side lines: env s=5004, seq const 9 WPM, subtone
  94.8 Hz), `f_v_steady3` (env s=4009: 2 side lines), `f_h_fmsub` /
  `f_m_fmsub` (the pairs' weak sub-tone 5 then 3 WPM: "A2A keyed carrier"
  for FM), `f_v_centre10` (seq fall: 4 more packets, none out of span - a change,
  not a loss), `f_m_combmem` (above).
  The first-word cut itself (`t_no_firstword_cut`) changed runs the other
  way: without it the 3 WPM KK4DQ sequence (seq const, sub-tone real) is
  named in 4 of 4 transmissions instead of 2, the sprint playback gets 28
  packets more, and no run or scene publishes a wrong ID - its own case
  ("K4DQ", round 1) no longer arises; deleted.


- *Round 2's final run* (8c09bf52, the full kit; held-out seeds, main ->
  round 1 -> this). Wrong-ID runs per 100 named transmissions: pairs 1.54
  -> 1.93 -> 1.76 (21 -> 44 -> 42 runs), sequences 0 -> 0.61 -> 0.39 (0 ->
  3 -> 2), CTCSS cells 0.75 -> 2.39 -> 1.26 (1 -> 7 -> 4), random scenes
  0.65 -> 0.79 -> 0 (1 -> 2 -> 0), regression set 1.28 -> 0.68 -> 0.90 (5
  -> 3 -> 4; two of them main's too, the mixed-emissions playback's
  JO0VVV). Not at main in the pairs, sequences and CTCSS cells. The
  wrong IDs left (seq, CTCSS, regression set) are all the start of a slow
  ID after its tune: a tune note read as a first letter (IQ0UNH, TQ8FFD,
  EO4KG, IG5YJW, EI9VKY - 3 - 10 WPM, three of five under a 162.2 / 67 Hz
  sub-tone at 3 WPM) or a first letter changed or lost (E2LMR, T9BMA,
  M2RG). A cure would need the tune's end found when the tune's last note
  is at the ID's pitch and no other note is near it - (b) covers it only
  when the levels turn valid during the ID. Transmissions main named and
  this did not: pairs 43 -> 22, sequences 26 -> 22, CTCSS cells 12 -> 9,
  random scenes 7 -> 6, regression set 12 -> 10 (2.12 %, over the 1 %
  bound; twofox df=300 now loses one seed of four, held s=1002, its cause
  not looked into - a held-out seed). DoA packets outside their span or to
  another ID 510 -> 632 -> 546, every one to an ID not sent; named bursts
  with fewer packets than main 170 -> 160: 123 a name's first sighting
  (provisional), 4 named later, 33 later bursts (17 with 10 or more fewer,
  most in one random sequence, s=100112, where tune fragments read as
  words in the burst start `seg_from`'s packets after them - round 1's
  rule, not round 2's).

- *After the final run*: its orchestrator scene ct67_800 showed 3
  carriers where round 1 showed 1. The held sub-tone centre, deleted above,
  was the cause (restored: 1 carrier); with it back the quick set is
  unchanged run for run (527f5e10). Its held-out half of the kit against
  8c09bf52: 6 runs changed, all CTCSS cells - 2 transmissions fewer named
  (317 -> 315; 31 WPM cells lose a third transmission), one wrong ID more
  (S3ECY, 254.1 Hz at 800 Hz deviation, 3 WPM), 15 packets more outside
  their span, 9 -> 0 packets off the carrier. A trade between two held-out
  costs and a scene's extra carriers, left for the next round to settle
  (cause not looked into: held-out seeds). The two-fox randomized test (`twofoxtest.py`,
  the second fox -700 .. +700 Hz away): development draws 1 - 10 round 1 8,
  this 10; held-out draws 1001 - 1010 main 9, round 1 6, this 7 (lost at
  +580, +500, -400 Hz; not looked into - held-out draws). Rule A's
  randomized test: a tune found inside an ID in 0 of 60 development draws
  (round 1: 1) and 2 of 30 held-out (round 1: 3). The review's cal scene
  gained a "?" side line at 7.15 s (its IDs as before).

**The tune / ID boundary judged by sound runs; a provisional name's packets
(2026-12-16, round 3):**

- *Causes.* Of round 2's 68 kit runs with a wrong ID (18 foxes), class A
  (marks added in front of the ID: "TWW9PBI", "EI9VKY") was the tune's last
  note at the ID's own pitch, keyed with no other note near it: every older
  rule looked for another pitch next to a mark (`live_tune`, gap frames
  only) or a tune's end within a frame (the tail rule), and a note at the
  pitch followed by the ID's pause passed both. Class B (the ID's first
  marks lost, the rest named as a callsign: "A4IFL" for T4IFL, "E2LMR" for
  Z2LMR) was the reverse: a tune span reaching into the ID (the edge rule
  cutting a word a tune touched, a 3 s noise estimate read low on a new
  burst), or no replay at a tone change from a tune note to the ID's tone
  (`acquire`: the levels at the new tone not valid yet, nothing re-read -
  T4IFL at 5 WPM read "VIFL").
- *The judge* (`run_frame`, `run_class`, `run_noise` in rx.cpp; one
  function live and in replays, prototyped in numpy first, P2): each
  discriminator frame is quiet, sound at the ID's pitch (its harmonics and
  sub-tone products) or another pitch (a line 4x over its neighbours 4
  bins away, 13 dB over the noise, within 12 dB of the tone's own line in
  a frame that holds it and past its keying splatter, 110 Hz). Consecutive
  non-quiet frames are a run; a run with another pitch in it is tune, all
  of it - a note at the pitch followed or preceded at once by another
  pitch is the tune's, whatever its length or speed. The noise per bin is
  the 20 % quantile of 3 s of carrier-up frames / 0.223 (exponential
  power); frames within EDGE_TICKS of carrier-up or -down are not judged.
  The prototype on 300 foxes at 55 - 80 dBHz: 0 class A, 0 class B, 0 of
  6,224 marks misjudged; it degrades under ~55 dBHz (45 - 55: 4 noise-like
  A, 1 B in 150). Thresholds swept there: other pitch at 10 dB misjudged 16
  marks, 13 and 16 dB none; sound at 7 dB took 718 pause frames as sound.
- *Where the judge does not run:* on a carrier keyed with its marks (A1A /
  A2A keyed: in its gaps the discriminator is a neighbour's - the
  morse-mixed-emissions entry's beacon MO read its marks as "tune" for the
  FM fox's 800 Hz next to it and named nothing at 3 of 4 offline seeds)
  and on an AM tone (its dips make broadband discriminator noise: the AM
  emission, the ARDF foxes and a real A2A recording ran "tune" in every
  word). AM is told by the tone's sidebands: coherently against the
  carrier their level is the pair's (an AM pair adds), within 2 dB; an FM
  pair cancels (3.4 - 17 dB under it on FM foxes with a sub-tone).
- *Deleted:* the tail rule (`TAIL_HOLD`, `tune_end_near`: a mark within a
  frame of a tune's end held off; removing it named 2 more transmissions
  on the 68 runs, lost none) and the uncertain word edge (`edge_uncertain`,
  `tunes_any_`, `Word::edge`: no run changed). Kept, each with a mutant
  that changes runs: the keying_start floor's frame margin (T9BMA came back
  without it), `find_tunes` at valid levels (+2 / -1), the `acquire`
  replay at a tone change (T4IFL at 5 WPM), live_tune's discriminator
  view - deleted in 3cfa5752 and back in 869460a7: where the judge does
  not run (a weak sub-tone can make the envelope key too), a 31 WPM T4IFL
  read "T" in front without it.
- *Neighbour's tone on a keyed carrier (live):* in the receiver's own
  playback the mixed-emissions beacon MO flipped between "A2A keyed
  carrier 1020 Hz" and "FM 800 Hz" every 1 - 2 s (main too): when its 3 s
  window held its word gap its tone's d' was 0 ("vs tone 1020 d' 0.0") and
  the FM fox's 800 Hz, keyed in the beacon's channel discriminator only,
  took over. On a keyed carrier a pitch now needs its sideband pair in
  most of its marks' frames (`pair_in_marks`): MO's row stays A2A, named
  in 4 of 4 live runs of this build, first bearing at 13 - 18 s (main 18 -
  21 s), 78 - 92 packets (main 76 / 86).
- *Packets:* a provisional name (first sighting) on a whole-carrier FM
  channel gets its carrier from its word's first mark to now (`seg_from`;
  main's 1.25 s): a first sighting in the morse-piccon entry gets 18 packets
  live (main and round 2: 6). Nothing older than the host's reach (28 s
  granted) is sent: `emit` clips to it, so a 3 WPM ID longer than that
  loses only its start's packets. `seg_from` logs which clause set its
  start (debug).
- *forget()* took the name by reference to the `txs_` key it erased (ASan:
  heap-use-after-free in 2 of 43 sanitizer runs; main and round 2 too):
  by value now (b470b455), results unchanged on those runs.
- *Results* (869460a7, the full kit, 4,210 runs; main / round 2 / this):
  transmissions named 4,587 / 7,881 / 7,963; runs publishing a wrong ID 49
  / 68 / 21; the right ID's packets within its carrier span 153,723 /
  307,791 / 410,955; packets outside a span or to an ID not sent 867 / 946
  / 529 (two 3 WPM wrong IDs, YQ4XDO and K4DQ, get 200 of the held-out
  quick set's). Held-out per group: README. A per-fox set of 150 foxes
  (foxset.py, a seed nobody tuned on): wrong-ID foxes 4 / 4 / 1,
  transmissions named 35.1 / 85.6 / 90.9 %, no named transmission without
  a packet (round 2: 3). Live (worker P's rig, 2 runs per entry): every
  entry PASS; MO named 4 of 4, K7QRS's three IDs 4 of 4, a first sighting
  18 packets (6 before). Block size (KRAKEN_FILE_BLOCK 1 / 4093 /
  random): names and wrong IDs identical on 12 runs, packets 1,125 - 1,145
  (round 2: 895 against 834 at 4093). H3: CPU 0.56 - 0.77 of main's on the
  timing files.
- *Not met (first build).* (1) The real 2026-12-14 recording is lost on every path (Y5 3
  of 8; round 2 8): the sound runs take the ID's last dash ("TUNE run from
  22.03 (other pitch at 22.21)", the word ending 0.25 s early, its last
  letter misread) - with the judge off it is named. (The cause first
  written here, "its fox keys the tune at once after the ID", was wrong:
  the recording has no tune after the ID. The cause was one edge frame -
  cured in fd3785a0 by a note holding its pitch, below.) A span from the first other pitch only and a
  mark on at a span's start running on did not cure it (tried, measured,
  reverted). (2) The regression set loses 26 held-out transmissions round
  2 named (gains 12): all Farnsworth FM runs (13/5, 18/8, 20/5 WPM) and an
  FM ID at 25 WPM - the judge sees another pitch in a plain keyed FM tone
  ("TUNE run from 3.97" in a scene with no tune; frames at a mark's edge,
  not looked into further) - and the first transmission of many PicCon
  tune,id cells at 10 - 25 WPM (round 2 named them with 5 - 15 packets).
  (3) The slow-subtone entry offline: all three IDs at 3 of 6 seeds (round
  2: 5); at seeds 8 and 10 the first (20 WPM) ID is read whole right after
  its tune but flagged cut (no tune span overlaps it - `keying_start`'s
  floor touching its first mark). (4) Fresh IDs 88 - 94 %, not 95 %; H1,
  H2 and H4 FAIL against round 2 and main in the groups the README lists.
- *Second pass (fd3785a0): a note holds its pitch.* The cause of (1) and
  (2) above was not a tune after the ID (the recording has none: from
  22.23 s the audio is quiet until the carrier ends) but ONE frame: a run
  turned tune on a single frame with a line at another pitch, and a mark's
  edge is such a frame - the tone only partly in it, so its own line is
  low and the 12 dB "busy" bound lets the splatter through (at the
  recording's last dot, 22.20 s, a line at 688 Hz 145 Hz deviation; at
  22.216 a key-up thump, 336 Hz). Every mark's edges show the same; at
  Farnsworth and fast speeds there is an edge in every frame. A tune note
  holds one pitch for its length (the shortest, 0.35 s, covers 4 whole
  frames); an edge, a click or a thump does not hold one through the
  next frame. So another pitch counts only once it holds +-2 bins
  (NOTE_BINS) through NOTE_FRAMES = 2 frames in a row; the run is then
  tune from its first frame as before. Prototype (300 foxes, 6,151
  marks): N = 1 two foxes with ID marks in a tune run, N = 2 - 5 none and
  no class A, N = 7 one class-A fox and 24 tune frames missed. N = 3 costs
  nothing there either; 2 leaves two frames of margin for a note's line
  dropping under the sound threshold in one of its frames. With it, two
  rules the judge had made needed: a replay that starts at a tune's end
  (the keying_start floor) no longer flags the ID's first mark cut (the
  quiet between them was seen - PicCon tune,id first transmissions
  waited for the third), and a candidate keyed in the same Morse as the
  tone and n / m of it (n, m <= 4) is the ID's own to the judge (a weak 25
  WPM FM fox locked on its 2400 Hz third harmonic: its 800 Hz fundamental
  "another pitch" in every dash; same keying alone took a second fox's
  1000 Hz and PicCon notes - "EA1ABC").
- *Second pass, measured* (round 2 8c09bf52 -> fd3785a0): both real
  recordings named on all 16 paths (FM, their speeds, no side text, the
  carriers as round 2); the regression group 444 -> 449 held-out (lost 9,
  gained 14: 1.9 %), 446 -> 458 dev (5 / 17: 1.1 %); every Farnsworth and
  emission run named; PicCon tune,id first transmissions at 10 - 25 WPM
  lost 1, gained 15. The quick kit: named 871 -> 895 (main 429), runs with
  a wrong ID 14 -> 4 (main 5), packets outside a span or to an ID not sent
  157 -> 200 (main 58; two 3 WPM wrong IDs). Not met: the regression
  group's loss is not within one point on the held-out seeds - later
  transmissions of PicCon cells where the stream reads the ID's first
  letter at a wrong speed after the tune (H as "----" at 41 WPM, its
  variant's marks 28 ms long; round 2 kept unit and variant), two cn0-50
  cells whose tone locks late; one new wrong ID (a two-fox scene,
  "EA1ABC"); and the orchestrator's mix_real scene: its 5 WPM first
  transmission is read with its first mark cut ("A1ABC", not named) and
  its 6 WPM one with "6" read in the pause after the tune and the K's
  first dash and dot lost ("T 1ABC") - round 2 names both, round 3's first
  build neither. The 150-fox set: wrong-ID foxes 2 (round 2 4, first
  build 1), transmissions named 92.9 % (85.6 / 90.9 %), none never named,
  packets to an ID not sent or outside a span 142 (209 / 58). Live (2 runs
  per entry): every row PASS, MO "A2A keyed carrier 1020 Hz" both runs;
  K7QRS's three IDs in 1 of 2 runs (the 3 WPM one missed once; the first
  build 2 of 2), K1ABC's first sighting 6 packets (first build 18).
  ASan / UBSan on 43 runs: nothing.
- *The fallback without the judge* (branch ...-nojudge: 97508fd5 with
  forget() by value and the keyed carrier's sideband rule, b6904ccd; the
  packet rule on top, 4c90cfc4): b6904ccd equals round 2 on the quick kit
  (no transmission lost or gained, 14 wrong-ID runs, 157 packets outside),
  every mycheck scene named, MO named in both live runs as "A2A keyed
  carrier 1020 Hz". The packet rule on round 2's boundary rules multiplies
  its wrong IDs' packets (quick kit 157 -> 995, the 150-fox set 209 ->
  425): safe only where wrong IDs are rare.

- *Third pass (715d34a1, c5d6b4c7).* Four rules, each from a traced
  cause, each with a mutant switch (`MORSE_NOREREAD`, `MORSE_NOLONGNEW`,
  `MORSE_NOOWNGAP`; read once, no effect unless set):
  - *A provisional name from its word (D1, decoder).* In the receiver's
    morse-piccon playback K1ABC's first sighting got 6 packets on fd3785a0
    (18 on 869460a7, decoder.cpp the same in both): its name went out on a
    segment a tone change (a step) had begun, and `seg_from`'s step clause
    gave a provisional name the later of its word's first mark and the
    last 1.25 s - "seg_from: provisional, a step began the segment - the
    last 1.25 s" in the trace, the word itself 15.71 - 19.31 s; on 869460a7
    (the same decoder.cpp) the name went out under another clause - which,
    and why rx's timing led there, not traced. Every clause now starts a
    provisional name at its word's first mark (the segment's edge if
    later): 18 packets in both live runs of the final build. Measured as a rate - first
    namings whose packets cover under 80 % of their word (its span from
    the truth: the ID's end at the carrier's end less its tail, its length
    the text's Morse units at the speed; single-ID orders): the 150-fox
    set main 53 of 65 / round 2 109 of 129 / 869460a7 11 of 133 / fd3785a0
    9 of 134 / final 8 of 134; the quick kit 219 of 242 / 365 of 420 / 44
    of 433 / 44 of 435 / 43 of 435. The offline path names on a carrier
    rise in nearly all of them, so the rate moves little there; what is
    left under 80 % is mostly fast IDs (23 - 30 WPM) whose name needs the
    word's last letter, and a few late first namings.
  - *A word's speed from its own marks (P1, the re-read).* The regression
    rows round 2 named and fd3785a0 lost were PicCon cells whose later
    transmissions read the ID's first letter at a wrong unit: an H after
    the tune, four equal marks with short gaps, read "----" at 41 WPM (a
    unit from one kind of mark: dots of a lengthening variant or dashes at
    twice the speed - a guess), the rest of the 21 WPM ID "6UZB" at its
    real unit; named only on the first transmission, 0 packets after.
    Round 2 kept that variant (2/0) through; fd3785a0's variant moves
    (2/0 -> 2/2 at 45.14 s) and the next transmission starts on the guess.
    Rule: once a transmission has both kinds of mark its unit is measured,
    and runs decided at a guessed unit that read otherwise at the measured
    one are read again from the transmission's first mark; no mark or word
    goes out twice. Mutant: the PicCon row back to "? [----]" + "6UZB" in
    both later transmissions (named 100; with the rule 111).
  - *A mark long only at the transmission's unit starts one (P1).* OL5PW
    at 3.4 WPM (the 150-fox set; TL5PW named): after its tune, tune notes
    were read as Morse at 25 WPM ("S5D", "E", "I"), and at that unit the
    O's first two dashes (1.05 s) were steady notes - they ended the
    transmission and started nothing; its third dash began "TL5PW". A mark
    of the range (shorter than LONG_S, which no transmission without a
    speed calls steady) that is long only at the transmission's unit now
    ends it and starts the next one at the following tick, read at its own
    speed. Mutant: TL5PW back. With it the 2nd transmission reads
    "AL5PW" (cut, not named): the O's first dashes are chopped by the key
    in the tune's last second - not traced further.
  - *A gap is the spectrum's own too (P2, live_tune).* CF8BQD at 3.6 WPM
    (orchestrator's 300-fox set: named right first, RF8BQD on the 2nd and
    3rd, confirmed over the right name) and V7EKV at 4.4 WPM (150-fox set:
    T7EKV): the ID's first dash, just after the key observable changed
    (SRC 0/3 -> 1/2 -> 1/1 within 0.3 s), was "off" by the new levels for
    0.6 s; live_tune took its frames for a gap and found "another note" in
    the channel's spectrum - lines at n x tone + 3 x sub-tone (1328, 2234 Hz:
    the tone's FM products with a 151 Hz sub-tone at 493 Hz deviation) -
    so the dash went into a tune. In those frames the tone's own line
    stood at 31 dB (its marks' mean 12.5). A frame whose own line is at its
    marks' mean or over is a mark the levels missed: no tune from it.
    Mutant: RF8BQD and T7EKV back. (715d34a1 had it at 6 dB under the
    mean: in the 2026-12-04 recording at a 12 kHz VFO a wideband FM tune
    note covers the tone's bins at 23 - 34 dB against a mean of 30.1, a
    tune began half a second late and one note was read as a letter in
    front of the ID - a wrong ID on both block sizes; at the mean that
    path is clean, CF8BQD and V7EKV stay right.)
- *Third pass: where each wrong ID's first mark went* (fd3785a0, then
  final):
  - V7EKV -> T7EKV (4.4 WPM): its first marks into a live_tune span from
    the tone's FM products while the new levels read them off; not cut
    because no frame of the word itself was tune. Cured (own gap).
  - OL5PW -> TL5PW (3.4 WPM): the O's first two dashes ended the
    transmission as steady notes at a tune-learnt unit. Cured (a mark
    long only at the unit). To flag it cut, the stream would have had to
    know its transmission's unit came from notes the judge had not
    called tune.
  - CF8BQD -> RF8BQD (3.6 WPM, 2nd / 3rd transmission): as V7EKV. Cured.
  - CV0EV -> V0EV (16.7 WPM, 2nd / 3rd): the word split at the C -> V
    letter gap by a live_tune frame in the channel's spectrum: a pair at
    +-531 Hz, 10 dB over its frames' median, in a true gap (the tone's
    own line 22 dB under its mean). The sub-tone is 85.4 Hz at 665 Hz
    deviation (index 7.8): its 6th comb line is at 513 Hz, more than a bin
    away, so frame_skip passes it; not proven to be the comb. Not cured;
    to flag the word cut the naming would have had to know the split came
    from a single tune detection between two letters at the ID's speed.
  - XX8P -> TX8P (5.3 WPM): three transmissions, three readings (TX8P;
    EXX8P - a tune note in front; X + X8P - split). Not cured.
  - EJ7DU -> EO7DU (6 WPM, first transmission; right on the 2nd and 3rd):
    the J's first dot lost (". ---" for ". .---") in the word after "TT"
    and "E" read from the tune; not traced further, still on the final
    build (named right on the 2nd and 3rd, the wrong name forgotten).
  - Q4BON -> EQ4BON (3.6 WPM, class A: a tune note read in front, twice):
    not traced; still on the final build.
  - NK7OO (regression, C/N0 50): the tone locks late (740 / 680 / 900 ->
    1000 Hz), the ID's first marks read while the tone is a tune note's.
    Not cured.
  - TE6TNE (regression, C/N0 50): "EE6TNE" - the tune's last weak note
    read as an E in front in the first transmission. Gone on 715d34a1
    (own gap at 6 dB under the mean), back on the final build (at the
    mean): the note's frames have the tone's line between the two.
  - EA1ABC (two foxes 40 Hz apart): "EA1ABC" at 56.52 s after the tune
    with the tone at 800 Hz - the other fox's word joined. Not traced.
  - No rule covers two or more of the remaining ones; none was patched.
- *Third pass, measured* (fd3785a0 -> c5d6b4c7; the machine at a load of
  50 - 70 on 16 cores through it, one decoder at a time while the
  orchestrator's full kit ran - the full kit did not fit the time box):
  - The 150-fox set: wrong-ID foxes 2 -> 0 (V7EKV, OL5PW gone),
    transmissions named 92.9 -> 93.3 %, foxes never named 0, all three
    named 125 -> 126, packets to an ID not sent or outside a span 142 ->
    0, named transmissions with no packet 0; at <= 6 WPM 91.9 -> 93.3 %, at
    > 6 WPM 93.8 -> 93.3 % (one transmission).
  - The quick kit (516 runs, both seed sets): named 902 -> 904 (514 runs
    shared with round 2: 897; round 2 871, main 429), runs with a wrong ID
    4 -> 4 (round 2 14, main 5), packets outside a span or to an ID not
    sent 200 -> 200; against fd3785a0 two transmissions gained, none
    lost; Y5 16 of 16 (both seed sets); Y6 371 of 371.
  - The 33 regression rows that differ between round 2 and fd3785a0:
    named 77 -> 81 (none lost), wrong-ID runs 3 -> 3 (NK7OO, TE6TNE, EA1ABC;
    TE6TNE forgotten by the end), packets outside a span or to an ID not sent 38 ->
    38. The orchestrator's five wrong-ID foxes of fd3785a0 and the
    150-fox set's two: CF8BQD, V7EKV and OL5PW right (no wrong name),
    CV0EV, XX8P, EJ7DU and Q4BON as before.
  - mycheck: every scene as on fd3785a0 - both real recordings named on
    every path (FM, their speeds, no side text), every sequence scene 8 of
    8 except mix_real: 6 of 8 (its 5 and 6 WPM transmissions, as on
    fd3785a0).
  - Live (worker P's rig, `e2e.sh`, 2 runs per entry): every row PASS;
    MO "A2A keyed carrier 1020 Hz" in both runs; K1ABC's first sighting 18
    packets in both runs (fd3785a0: 6); K7QRS's three IDs (20 / 6 / 3 WPM)
    in both runs, 243 packets each (fd3785a0: 231, and 121 with the 3 WPM
    one missed). The mixed-emissions entry lists a talker "JO0VVV" (26
    packets, the beacon's bearing) as on fd3785a0 and 869460a7: the
    playback's 30 s loop splices the beacon's "JO0" to its "VVV".
  - ASan / UBSan on the 43 runs: nothing (0 bytes). Block size (KRAKEN_FILE_BLOCK
    1 / 4093 / random:7) on 12 runs: names and wrong IDs identical,
    packets 1,125 - 1,142. Mutants on the final build: own gap off -
    CF8BQD named 100 with RF8BQD, V7EKV 011 with T7EKV; the new-transmission
    rule off - TL5PW; the re-read off - the PicCon row 100 (on: 111).
- *Not met (final).* (1) mix_real's 5 and 6 WPM transmissions (round 2
  names them). 5 WPM: the levels turn valid after the tone moved off a
  tune note (1873 -> 788 Hz at 14.88 s) and the replay's first mark is
  cut - "A1ABC cut", not named. 6 WPM: the judge's one run (152.58 -
  155.48 s, tune) ends at the tune's end; at 155.50 the levels turn valid
  and the replay reads "6" (155.51 - 155.98, 46 ms dots) in frames the
  judge calls quiet - marks of the key observable with no sound at the
  pitch -, and the K's first dash (from about 156.5 s) is in no run of the
  key: the word read is "T" + "A1ABC" (with the new-transmission rule;
  "T" + "1ABC" without). Not cured: a rule "no mark in frames the judge
  calls quiet" would have to be measured over the kit first. (2) The
  regression group (424 runs) and the full kit were not run on the final
  code in this pass; the regression rows that differ between round 2 and
  fd3785a0 were (the kit's held-out half followed: the final check below).
  (3) Wrong IDs left in the traced sets: CV0EV, XX8P, EJ7DU, Q4BON,
  NK7OO, TE6TNE, EA1ABC (above). A right name confirmed on the first transmission can
  still be replaced by a reading that differs from it only at the word's
  start right after a tune (CV0EV -> V0EV twice): the naming would have to
  know which reading saw its start whole - here, that the later reading's
  first word began a letter gap after the transmission a single tune
  detection ended, i.e. it continues that transmission and is cut. Not
  done: the same test would flag an ID that starts within a word gap of
  junk read from a tune (OL5PW's), and it was not measured. (4) mix_real
  aside, Y1 - Y4 and H1 / H3 / H4 fail against round 2 on the quick kit as
  on fd3785a0 (H3: the load).
- *The final check* (the orchestrator's own runs on c5d6b4c7, 2026-12-17,
  the machine idle; the integration worktree's build of the branch has the
  tested decoder's code and data sections byte for byte):
  - The kit's held-out half (2,105 runs), main / round 2 / the first
    build 869460a7 / final - transmissions named, runs with a wrong ID:
    pairs 53.5 %, 21 / 93.8 %, 42 / 94.8 %, 4 / 96.3 %, 3; sequences 51.9 %,
    0 / 89.9 %, 2 / 92.5 %, 2 / 94.3 %, 2; CTCSS cells 34.6 %, 1 / 82.6 %, 4
    / 90.6 %, 1 / 90.9 %, 1; random scenes 53.8 %, 1 / 91.7 %, 0 / 94.1 %, 1
    / 95.5 %, 1; the regression set 82.8 %, 5 / 94.1 %, 4 / 91.1 %, 4 /
    95.3 %, 5; the real recordings 5 / 8 / 3 / 8 of 8 paths; false alarms
    0. Against main, lost / gained: pairs 11 / 1,102, sequences 11 / 254,
    CTCSS 2 / 218, random 3 / 123, regression 8 / 67; CPU 0.46 - 0.58 of
    main's; 72 named bursts with fewer packets (the first build 84, round 2
    155). Against the first build, lost / gained: pairs 3 / 40, sequences 3
    / 13, CTCSS 1 / 2, random 0 / 4, regression 0 / 20, real 0 / 5.
  - Packets outside a span or to an ID not sent, the same four builds: 510
    / 546 / 215 / 632, in 27 / 50 / 10 / 9 runs, 0.63 / 0.34 / 0.10 / 0.29 %
    of all talker packets. The provisional name's rule on every path gives
    a wrong first reading its whole word, and a misreading made the same
    way in every transmission is confirmed and gets the carrier: five
    wrong names take 553 of the 632, one of them (a 10 WPM ID's first dot
    lost in five of six transmissions) 197. Off the carrier 1,736 / 19 / 57
    / 57 (one run).
  - Per fox, two sets of 300 (the README's table; five foxes of the first
    were traced in the third pass, the second was decoded by no build
    before): foxes with a wrong ID at any time main 10 / 9, round 2 7 / 8,
    final 6 / 4 (fd3785a0 on the first set: 5); still at the end 10 / 8, 7
    / 4, 2 / 4 (fd3785a0: 3). The 150-fox set's 0 is not what an unseen fox
    gets. On the first set, the final code against fd3785a0: one wrong-ID
    fox cured, two new wrong first readings (both forgotten by the end;
    not traced), four foxes gain a transmission, three lose one. On the
    second set the four wrong-ID foxes: three never named right - the ID's
    first mark lost, or a mark added, in every transmission; one of them at
    3.2 WPM with 264 of the set's 441 packets to an ID not sent - and one
    named right first and misread from its second transmission on (its
    first dash lost).
  - mycheck: as the worker's (mix_real 6 of 8, every other scene and the
    real recordings named). Live (the rig, 2 runs per entry, then 6 more
    of morse-piccon on this build and on round 2): every row PASS; MO "A2A
    keyed carrier 1020 Hz" in both runs; K7QRS's three IDs in both runs
    (244 / 243 packets); K1ABC's first sighting 18 packets in 8 of 8 runs
    (round 2: 6 in 6 of 6); W2XYZ named at its first ID with 107 packets in
    7 of 8 runs and once at its second ID only (49 s, 20 packets, the kit
    decoding beside that run; round 2: 6 of 6).

**The second look: an FM word's start read again (2026-12-17, round 4):**
- Why: every wrong ID left after round 3 on the FM foxes was the ID's
  START. The stream's levels turn valid ~3 marks into the ID and the start
  is replayed with what it knew then, so a tune's last note at the ID's
  pitch joins the word (EQ4BON, TF5UZN, ET7MRD), its first mark is lost
  (V0EV, G0JO, TX8P) or read as another (3V9BB, MF0FQI, EO7DU, EM0ARX,
  TM6TED). An offline prototype (job e4d82b8e, `proto/secondlook.py`)
  decided a whole word's start again with the word's own values frozen and
  cured 17 of the 19 known cases with no harm on 250 controls; this is its
  port (`secondlook.cpp` / `.hpp`), with the review's corrections below.
- What it does, once per word of 3 letters or more read on an FM
  transmitter: `SRC_FM`, or the tone / sideband observable on a carrier
  whose keying the discriminator has read or that has a sub-tone (a 3 WPM
  ID can be read on the AM tone while the discriminator is vetoed for
  minutes) - there only if the discriminator's pitch is the stream's tone
  or half of it within 10 Hz (`SL_FM_TONE_HZ`) or the discriminator keys
  the word clearly: its clearest line's d' 5 or more (`SL_FM_DPRIME`). An
  A2A fox after an FM one on the same channel kept the receiver's FM flag
  and its words were looked at: its discriminator lines lie 300 Hz and more
  from its tone, at d' 2.5 - 3.4 (noise); FM IDs give 10 - 31, and the tone
  relation alone kept out FM foxes whose stream tone on the sideband
  observable was 43 - 450 Hz off (P7PKY, RV0GR: a transmission each). Keyed
  carriers (A1A) and AM tones (A2A) get no new reading - unless the
  discriminator keys the AM tone too (an A2A transmitter with incidental FM,
  the reviewer's `fmamifm`: d' 5.6 - 6.1; the receiver labels that carrier
  FM itself):
  - The window: 40 dots + 0.3 s before the word's first mark to 4 dots
    after its last or the carrier's drop, whichever first (`SL_LOOKBACK_U`,
    `SL_AFTER_U`: fewer than the 5 dots the stream waits before it gives a
    word), within the history's last 48 s. No carrier: the channel's power
    per tick 6 dB under the word's own (median over its span) - noise alone
    is >= 10 dB under it at the envelope's lowest C/N0, 50 dBHz.
  - The pitch: of the 3 strongest discriminator lines 300 Hz apart in the
    tone range (ONE transform over the word's span, its last 2^17 samples
    (8.2 s) at most - a keyed oscillator adds up coherently over all its
    marks, a tune's 0.4 s note does not; in Welch segments a note became the
    clearest candidate and EQ4BON stayed), the one whose levels are clearest
    over that part (d', the plugin's `levels_of`). The variant: the
    clearest whose smoothing is under half a dot. Threshold: the levels'
    middle.
  - The marks after the 2nd give the word's u / b again (least squares,
    dot = u + b, dash = 3u + b, gap = u - b); each mark's pitch (its own
    spectrum, +-300 Hz, 0.49 Hz bins).
  - The walk back from the last mark. No evidence is not evidence against:
    each test of the mark before gives "the word's own", "not its own"
    (measured) or "cannot tell". The carrier's drop between it and the
    mark after it ends the walk - start seen unless that mark starts at the
    carrier's rise; then a gap of 5 dots or more (`SL_WCUT`) - start seen;
    then a mark not the word's on any measured test - start seen: wrong
    length (dot +-0.5, dash +-1.2 dots), a gap after it that is no gap of a
    letter or between letters (1 dot +-0.6, 3 +-1.5), more than 3 Hz (or a
    quarter of its own resolution) off the word's pitch, or sound beside it
    (below); else "cannot tell" on any test - the walk stops, the start NOT
    seen. No evidence is not evidence for either: a mark the stream's word
    does not have (one the walk would add in front of it) joins only if
    every test MEASURED it as the word's own; a mark the stream has is
    dropped only on a measured "not own" - for it the stream's own reading
    stands in for a missing measurement. A walk that ends for lack of history, at its own reach (40 dots),
    or at a mark that starts with the carrier's rise (its length is not its
    own) has not seen the start either: no new reading.
  - Quiet on every pitch (`SL_AUD_LO` / `_HI`, `SL_QUIET_*`): a note is
    preceded or followed at once by sound at another pitch; a mark of the
    code has quiet on every pitch on both sides (or carrier-up before it).
    Measured in the discriminator's audio, 300 - 3000 Hz (the sub-tone's
    band left out): the mean power of the half dot before the mark (a
    quarter dot off its edge, down to the mark before it) and of the gap
    after it, over their clean ticks only - the carrier up and not in the 3
    ticks after a tick without it (the audio filters' settling) - 2 at
    least, else cannot tell. The reference: the loudest the word's own body
    shows, measured alike - the stretch before each mark after the head's 3
    and the gap before it. More than 3 dB over it: sound beside the mark
    (not its own); else quiet. Noise in a gap is not a note: only a level
    the word's own gaps never reach is. A word whose marks are not 6 dB over
    its gaps in that band (or with fewer than 3 body stretches) has no
    reference. For a mark of the stream's word: a stretch before it that
    holds the carrier's rise is quiet (its ticks after the rise settle
    longer than 3 ticks at times: R3MVZ, 16 WPM, keyed 0.05 s after
    carrier-up, C/N0 44, read N3MVZ from a right R3MVZ with 4 clean ticks
    counted), and with no reference the test is not made (the stream's
    reading stands: E6TNE, a 5 Hz deviation fox, keeps its cure). For a
    mark the walk would add: no reference is cannot tell; quiet needs room
    too - the threshold (reference + 3 dB) at least 8 dB
    (`SL_QUIET_ROOM_DB`) under the word's own marks in that band, so that a
    note would have shown (the kit's tune notes are 5 dB under its IDs:
    1500 against 2673 Hz deviation); no room: cannot tell; and the carrier's
    rise is quiet before it only with no more than the 3 settling ticks
    from the rise to the stretch's end - else its clean ticks are measured
    (carrier-up, 0.15 s of a buzz at 1360 Hz, a dot at the ID's pitch: read
    "EK1ABC" before). On a signal with no reference the look adds nothing:
    it only confirms the stream's reading or takes a measured mark off it.
  - A run no longer than the level's smoothing (2 ticks at least) is below
    what the level resolves - noise in a gap or in a mark: cannot tell. So
    is a gap that short between two runs (a dash split by a 1 - 2 tick
    dropout: A4DEF, 5 WPM, C/N0 38, the 4's dash read as 1.65 dots and a
    0.14-dot gap, "not own" by length - EDEF adopted, nothing named). The
    two runs are not joined into one mark: the level cannot tell a dropout
    from a short gap, so the walk stops there and the stream's reading stays.
  - The tests, their evidence, and what each gives without it:

    | Test | Evidence | Without it, c375f250 | Without it, now |
    |---|---|---|---|
    | quiet before the mark | clean ticks' audio vs the body's gaps | settling ticks after the rise counted; no tick: own; over the gaps' and marks' midpoint: not own | settling left out; too few clean ticks: cannot tell; not own only 3 dB over the body's loudest. Stream's mark: a stretch holding the rise is quiet. Added mark: the rise quiet only with no more than the settling ticks after it; quiet needs room (threshold 8 dB under the marks), else cannot tell |
    | quiet in the gap after | the same | no tick: own; over the midpoint: not own | too few clean ticks: cannot tell; not own only 3 dB over the body's loudest; added mark: no room, cannot tell |
    | quiet, the word's reference | marks 6 dB over gaps, 3 body stretches | no reference: no test (+1 for every mark) | stream's mark: no test (its reading stands); added mark: cannot tell |
    | split | the gap between two runs | a 1 - 2 tick gap: the run before judged by length and gap fit, not own | a gap no longer than the level's smoothing: cannot tell |
    | pitch | the mark's own spectrum, +-300 Hz | not measured: not own | cannot tell |
    | length | the mark's run (FM observable, carrier up) | a 1-tick run in a gap: not own (start seen); a mark at the rise or at the window's start: start not seen | a run no longer than the level's smoothing: cannot tell; otherwise unchanged |
    | gap fit | the gap's length | always measured; a long gap with the carrier down in it: word gap, start seen | carrier-down tested first: start seen only if the mark after it does not start at the rise |
    | the last mark (tail) | pitch and length | pitch not measured: no reading | unchanged (no reading) |
    | the rest reads the same | the stream's letters after its first 3 marks | (a letter not Morse: no reading) | unchanged |
    | FM test | pitch = tone (or half), or d' >= 5 | no tone: d' alone; no pitch: no look | unchanged (the tone and source at the block's end: below) |

    The invariants: inside the stream's word no quiet test says "not
    quiet" where the stream read the word right (`qneg` in the debug line);
    no mark joins the word in front on a test that measured nothing.

  - A new reading is taken only if (1) its start was seen, (2) every mark of
    it is the word's own - the same tests on its LAST mark too (a tune note
    after the ID), (3) the stream's letters after those holding its first 3
    marks equal the new reading's last letters (the head is what is in
    question, not the body). Otherwise the word stays as the stream read
    it. A new reading replaces the word's text, code and first mark (so the
    provisional name's packets start at the ID's real first mark). A
    reading equal to the stream's ("same") changes nothing - the look
    decides a word's start, not its end. A new reading takes no packets
    from its transmission (decoder.cpp): a cut word read anew counts as
    that reading only where it is a name counted on the channel (it
    confirms, as a cut word may); else decoder.cpp gets the stream's word -
    a 28.6 WPM fragment of an ID re-read as four letters that are not the
    ID went into the channel's keyed words, taken for another
    transmitter's keying, and the named ID's packets began after it (79 ->
    9). And a name made sure by a sighting read anew gets, in a segment a
    step began, no less than the provisional span from its word's first
    mark the stream's own reading would have left it (`relook_seen`: a
    sighting read anew of that name on any channel - one fox heard on three
    channels in turn): an
    ID, tune, ID fox whose first ID the stream read short by a letter - a
    piece of the name, kept as a rival that left later sightings
    provisional - had its third transmission's second ID 50 -> 35 packets
    once the look restored the letter, and a 31 WPM fox 19 -> 9.
- Faults found and their rules:
  - KV6VTX at 3.4 WPM read "UTX" -> "AV6VTX": the walk ran out of history
    - no reading unless the start was seen.
  - U0YN, 5 WPM, id, tune, id: "TYNT" -> "U0YNT": the new reading's last
    mark was the tune's (18 Hz off) - every mark is tested, the last too.
  - K1ABC (FM, keyed 0 - 0.02 s after carrier-up, 4 / 10 / 20 WPM): the
    K's first dash, cut by the carrier gate to a dot, read "A1ABC" and was
    published - a mark that starts with the carrier's rise has no length
    of its own (the start is not seen).
  - K1ABC keyed 0.05 s after carrier-up (10 WPM, the reviewer's `lead10`;
    the coordinator's grid: 8 files of 576 at leads 0.03 - 0.12 s, K1ABC ->
    A1ABC, A4DEF -> T4DEF, N7QRS -> E7QRS): the half dot before the K's dash
    reached the first tick after the rise, -6.6 dB against a quiet level of
    -9.8 - the dash "not own", the start "seen", A1ABC published. The
    settling ticks are left out now, and carrier-up there is quiet.
  - A4DEF (5 WPM, C/N0 40, the coordinator's seed): a noisy gap inside the
    "4" was over the midpoint of the word's gap and mark medians - "ADEF"
    adopted (D E F read the same), nothing named. The reference is the
    loudest of the word's own body gaps now (above); with that the walk
    stopped at a 1-tick run in the same gap, "not own" by its length - now
    below the level's resolution: cannot tell. Invariant, checked on
    every run (`qneg` in the `SECOND` line): a quiet test inside the
    stream's own word never says "not quiet" for a word the stream read
    right.
  - An ID that starts within 5 dots of carrier-up: the FM observable shows a
    short spurious mark at the rise, and the walk ends at it ("carrier
    touch": leads 0 - 0.2 s at 4 - 25 WPM; only a lead of 5 dots or more
    escapes). There the look can only confirm the stream's reading, never
    cure it.
  - PJ1S (3.8 WPM, id, tune, id): a mark at the ID's pitch (+0.8 Hz) 4.9
    dots before the second ID read "EPJ1S" (218 -> 75 packets) - the
    prototype's gap fit, removed in the first build because the fox sets
    did not catch it, is back.
  - GF4R (kit, subtone tune3, 3 WPM, tune, id): the tune's second note at
    the ID's pitch, a dot long, then the tune's last two notes and a pause
    of a letter gap: read "EGF4R" in all three transmissions (named 111 ->
    000; the prototype does the same in 2 of 3) - the quiet test. The
    stream read it right because it knows the tune.
  - All read as c5d6b4c7 reads them.
- Cut words stay cut: a first build cleared a word's cut when the look saw
  its start and end (sets 1 + 3: 1,692 -> 1,699 transmissions named). The
  case that seemed to speak against it - CA6YX read "CA6YXT" in every
  transmission, the T the tune's first note after the ID - was the 10 ms
  grid's (below), not the clearance's; the review decided against
  clearing all the same (a cut word's end may be lost) and the code does
  not clear it.
- A fragment already given: the stream sometimes gives the ID's first
  letter as a word of its own ("C" 3.7 s before "V0EV": a gap it cut as a
  word gap). That word stays as given (one letter, it names nothing); the
  look re-reads "V0EV" as "CV0EV" from the "C"'s first mark, and the
  provisional name's packets start there.
- One transmission, one sighting (`decoder.cpp` `read_again`): a callsign
  word adds to the transmission's count (2 confirm) and to the name's
  sightings across transmissions (one per word whose start is past the
  last one's end). A word the second look read anew that overlaps a
  counted word of the same name on the channel - or a word overlapping a
  counted second-look reading - is that transmission's ID read twice and
  counts nothing (every counted span of the last `CALL_MEMORY_S` kept: a
  cut word after a re-read one once took its place, and a later reading of
  the earlier span went uncaught); in the cut branch too (a re-read word that stays cut
  confirmed a name heard before by itself). Tested with `MORSE_SLDUP=1`
  (every second-look reading reported twice) and `MORSE_SLDUP=cut` (the
  copy cut): the output must equal the run without them.
- Outside the receiver: built into `rx.cpp` (first builds), the look's code
  changed which of the receiver's functions the compiler inlined, and with
  that how it contracted their floating-point sums into FMAs (the plugins'
  flags leave GCC's contraction on): with the look switched off 4 of 300
  foxes read otherwise than the build without it. Now `rx.cpp` only gains
  `Receiver::sl_view` (read only); every other function of it compiles to
  the same instructions (`objdump`, addresses normalized).
- The block partition: the receiver renormalizes per call, so its own
  reading depends a little on where the host's blocks end. The live host
  hands a plugin blocks of a few ms that vary (SDK.md, *Input*); the file
  runner 10 ms blocks by default; the kit random ones (`KRAKEN_FILE_BLOCK
  =random:SEED`). A first build ran the receiver on a fixed 10 ms grid of
  its own: that is close to live, not equal to it, and it moved readings
  the look had nothing to do with - CA6YX "CA6YXT" in all three
  transmissions, FV4MJ 79 -> 10 and T9DKS 31 -> 13 packets in a burst, and
  in set 3 ZU0DW, NL3B and LL7OHS each lost a transmission; c5d6b4c7 at
  `KRAKEN_FILE_BLOCK=320` (10 ms) does the same in every one of them. The
  coordinator's own check (c5d6b4c7 at 10 ms against the kit's random
  blocks, seven kit runs): four env scenes get 21 - 55 packets more than
  30 Hz off the carrier at 10 ms where random blocks give 0, one piccon
  scene loses a transmission (111 -> 011), one pairs scene improves (57 ->
  3 off-carrier). That dependence is the receiver's, older than the look,
  and not cured here. `SlRunner` hands the receiver the host's blocks as
  they come (as without the look) and looks at a block's words at the
  block's end. The look's window is counted from the word, but three things
  still follow where the block ends: (1) a word the stream gives before its
  window is in - less than 4 dots (`SL_AFTER_U`) and the levels' filter
  after its last mark, as for an ID with a tune right after it - is "no
  history" unless the block happens to run on past the window: at live
  block sizes (a few ms) it is not looked at, in the kit's long random
  blocks (1.4 s on average) it mostly is (the reviewer's `fox4`: the first
  ID of every transmission); (2) the channel's tone, source, smoothing and
  FM flags the look uses are those at the end of the block; (3) the ring's
  oldest sample is counted from the block's end (1 s of slack: a word
  longer than about 45 s). Live is the cautious side: shorter blocks mean
  fewer looks, never more. Holding a word until its window is in was
  weighed and not built: on 300 foxes not seen in the tuning, c375f250
  against c5d6b4c7 at the same blocks gave the same gains at the kit's
  random blocks and at 10 ms (wrong-ID foxes 5 -> 2 at both, named 828 ->
  840 and 829 -> 841, nothing lost, no burst with fewer packets - the
  coordinator's measurement): the words missed at short blocks cost
  nothing measurable, and a hold would be a new mechanism in the report
  path. A word looked at at two block sizes reads the same (the block test,
  below).
- The history (every channel from its creation, seeded from the receiver's
  9 s of kept samples): the discriminator through the receiver's own +-5
  kHz filter, int16 per sample, 49 s (1.57 MB) and the power per tick
  (49 kB) - 1.6 MB per channel, 12.9 MB at the 8 channels' limit.
- Debug: `MORSE_FDEBUG=1` prints one `SECOND` line per look (the stream's
  text -> the new one or "-", why, where the walk stopped, pitch and its
  d', history used, start seen, the stream's source and tone, `qneg` - the
  quiet tests inside the stream's own word that said "not quiet" - and
  the thread's CPU ms);
  `MORSE_SLDEBUG=1` the pitch candidates and every mark of the walk (its
  length, gap, pitch, the audio before / after it);
  `MORSE_NOSECOND=1` switches it off (the receiver called as before).
- Measured (x86 dev machine, against the round-3 final code c5d6b4c7 - the
  floor - at the kit's random blocks; the build a6e3573e unless named
  (b63c1f04 only moves the plans' set-up and reads the same, byte for byte);
  "right readings": the floor's raw words that are the sent ID, matched to
  the new build's by report time and frequency):
  - `MORSE_NOSECOND=1`: set 1 equal to c5d6b4c7 run for run in every outcome
    column (the first build's sets 1, 3 and quick kit too; this pass changed
    nothing the receiver runs without the look).
  - Sets 1 and 3 (300 + 300 FM foxes): foxes with a wrong ID at any time 13
    -> 0 (at the end 6 -> 0); transmissions named 1,645 -> 1,692 of 1,800,
    none lost, no burst with fewer packets; 1,917 right readings, none
    changed; 75 other words changed, 72 of them to the sent ID (three
    fragments: TAM -> MAM, TNT -> TTT, ATTT -> TTT). Against 7da2d6b0
    (1,699): 10 lost, 3 gained - 7 by cut words left cut (C0RVH; X9GX twice,
    C8QMB, HH4S, AW3EE twice), 2 by the carrier-touch rule (UG6VH and GM1EM
    keyed at carrier-up, their first mark a dot at the rise: 7da2d6b0
    re-read them right, the rule cannot tell a cut dash from a dot), 1 by
    the partition (O1PB, named by 7da2d6b0's 10 ms grid and by c5d6b4c7 at
    10 ms blocks, not at the kit's random blocks); gained: ZU0DW, NL3B,
    LL7OHS, the grid's losses.
  - The 150 foxes: no wrong ID (as the floor), named 420 -> 423, none lost,
    no burst with fewer packets; 471 right readings, none changed.
  - The four foxes of set 4: CA6YX, FV4MJ, T9DKS, PJ1S named and their
    packets as c5d6b4c7's, burst for burst (the first build read CA6YXT in
    all three transmissions and cut FV4MJ 79 -> 10, T9DKS 31 -> 13 and PJ1S
    218 -> 75 packets in a burst).
  - The kit's dev seeds (quick: 258 runs): wrong IDs pairs 1 -> 0, seq 1 ->
    0, regress 1 -> 1 (a 25 WPM fox the look does not reach); none lost, 4
    gained; no burst with fewer packets, packets outside a span or to
    another ID 200 -> 0; the real recordings 8 of 8 paths; 492 right
    readings, none changed. In full, subtone / seq / env / regress (619
    runs): wrong IDs seq 4 -> 1, env 2 -> 0, subtone 0, regress 2 -> 2 (the
    mixed-emissions playback and a 13 WPM seq fox: the floor's, not
    reached); none lost, 24 gained; 2,416 right readings, none changed; one
    burst with fewer packets (below, Open).
  - The 19 known wrong-ID runs (`proto/cases.tsv`): the wrong ID gone in 17,
    none worse; left: Z6BYD read Z6GYD (a mark in the word's body, which the
    look does not decide again) and RK7SU read NK7OO (its body differs from
    the new reading's: no reading taken).
  - Scenes of this pass (each fails on 7da2d6b0 and passes now): K1ABC keyed
    0 - 0.1 s after carrier-up at 4 / 10 / 20 WPM (18 files; names as
    c5d6b4c7 in every one - 7da2d6b0 published A1ABC in 9); the reviewer's
    FM fox then A2A fox (the A2A words: 10 "not FM", 2 no history - 7da2d6b0
    looked at all 12); the four set-4 foxes; the GF4R kit case; 24 tune
    scenes of my own (`w4/b/tune7`: 3 - 5 WPM, a tune note at the ID's pitch
    second or last, carrier lead 0.12 or 1.5 s, tune before the ID or
    between two: names as c5d6b4c7 or more; 7da2d6b0 loses names in 11 and
    reads 2D5WA in one); `MORSE_SLDUP=cut` and `MORSE_SLDUP=1` (the 33 runs
    below) equal to the run without them, run for run.
  - Mutants (one rule removed or moved, one build each): no touch rule - the
    lead scan's A1ABC back (9 files); no quiet test - 7 of the 24 tune
    scenes lose names, one reads 2D5WA; on the kit's 619 dev runs (subtone,
    seq, env, regress in full) it changes 2 right readings (F3IEE -> IEE,
    LC2NR -> ONR), loses a transmission and cuts a burst 27 -> 10 packets
    (on the tune scenes the test before the mark alone gives the full test's
    results, the gap after it alone the mutant's: the gap test is caught by
    nothing yet, kept because the invariant asks for both sides); no gap fit
    - PJ1S 218 -> 75 packets; the FM test's tone relation alone (d' ignored)
    - P7PKY and RV0GR lose a transmission each; no FM test - the A2A words
    reach the walk; the cost cap's pitch spectrum over the whole word
    (`SL_LINES_N` 2^20) - LL7OHS (set 3) re-read "ETLL7OHS" (not published),
    nothing else on sets 1 + 3 or the 33 runs; no `read_again` in the cut
    branch - with the cut copies, 12 of the 33 runs get more packets and one
    a transmission more (a transmission's ID confirming itself).
  - The prototype's steps removed in 7da2d6b0, each put back on the final
    code: the debounce breaks a right reading (a tune scene's ZK2MV re-read
    DK2MV - a name lost): stays out; the mark-level test changes no word of
    the kit's 619 dev runs: stays out; the "unsure" stop: changes no word of
    the kit's 619 dev runs or of the tune scenes: stays out; the gap fit:
    back (PJ1S above).
  - Block size (`KRAKEN_FILE_BLOCK` 1 / 4093 / random:7, the 33 runs): at
    every size the look names what it names at the kit's random blocks or
    within one transmission (85 - 87; 2 wrong, the two of the 19 cases),
    against c5d6b4c7 at the same size 43 - 44 named, 25 - 26 wrong; no
    transmission c5d6b4c7 names at a size is lost at it. A size against the
    random blocks moves names or wrong IDs in 0 - 3 runs, c5d6b4c7's in 0 -
    4: the receiver's.
  - Live (the playback rig, 2 runs per entry): every line PASS (32); K1ABC's
    first sighting 18 packets, W2XYZ 107, K7QRS 3 "on the air" events.
  - mycheck: as 7da2d6b0's but mix_real 7 of 8 (7da2d6b0 8, c5d6b4c7 6: its
    5 WPM event)
  - ASan / UBSan: the 8 sanitizer runs of the first pass, the GF4R case, 6
    tune scenes, the lead / reviewer / 40 s scenes and `MORSE_SLDUP=cut`
    (a6e3573e's look; the plan cache's build on the 40 s word, the
    reviewer's scene, two lead scenes and GF4R): nothing.
  - Cost: the look runs in the decoder's thread; its CPU time (thread clock,
    `MORSE_FDEBUG`) with the machine's load at 20 - 30 from other jobs (no
    idle machine and no `perf` here): a 40 s word (3 WPM, Q0QJYQ) 67 ms
    before this pass (110 ms and 28 MB at 7da2d6b0 under load), now 18 - 30
    ms (least of 5: 18); over set 3 (996 looks) median 12.6 ms, 90th
    percentile 20.3, 99th 26.7, the longest 40.2 (an 18.9 s word whose other
    looks took 20 - 29 ms: the machine's load; at 7da2d6b0's look plus the
    first fixes, under the same load: 15.4 / 22.0 / 26.3 / 28.5). Memory:
    the history 1.6 MB per channel (12.9 MB at 8); kept once per process,
    the transforms' plans (3.4 MB) and the look's sample buffer (the largest
    window's, 3.7 MB for the 40 s word); per look, freed after, the pitch
    spectrum and the observables (~1.2 MB for the 40 s word). Peak RSS on
    the 40 s scene 19.2 MB (c5d6b4c7 7.7 MB). CPU on the kit's timing group,
    back to back with c5d6b4c7: least of 3, 1.14 on the 2.4 MS/s recording
    - over the first brief's bound of 1.10 - and 1.09. What costs it: every
    channel keeps a history, tone or not - the receiver's 31-tap +-5 kHz
    filter and a phase step per sample. A channel cannot go without until
    it shows an FM tone: the look's window reaches 40 dots before the word,
    before a tone is known, and the outcomes would change. (The third pass's
    same measure, a loaded machine: 0.98 and 1.08.)
  - Open: one burst of the kit's dev runs with fewer packets (19 -> 9, a 31
    WPM fox on three channels in turn: the look re-reads "JJL" as UW1JJL on
    the first, so the third transmission's word confirms a name heard before
    and its packets follow the carrier segment, which a step began 2.4 s
    into the ID, where c5d6b4c7's first sighting took the provisional path
    from the word's first mark - decoder.cpp's, not the look's); Z6BYD /
    RK7SU still wrong in the 19 cases; the receiver's own block dependence.
- Third pass (2026-12-18; item A of the review: no evidence is not
  evidence against; measured against c5d6b4c7 on 1f725443 - sets 1 and 3
  at the kit's blocks and the 33 runs also on 41fabf91, run for run the
  same):
  - Lead grid (`w4/c/leadgrid2.sh`; FM IDs K1ABC / R3MVZ / T4QRS - dash
    first, dot first, one mark - keyed 0, 0.01, 0.02, 0.03, 0.05, 0.08,
    0.12, 0.2, 0.35 s after carrier-up, 5 / 10 / 16 / 22 WPM, C/N0 50 / 44 /
    40, noise seeds 1 - 20; harm: c5d6b4c7 names the sent ID and the build
    names another or none): 5,074 of the 6,480 files at
    41fabf91 (seeds 1 - 5, 8 - 12, 15 - 19 whole, 6, 13, 20 in part; the
    time box):

    | lead s | files | c5d6b4c7 right | 41fabf91 right | harm | cures |
    |---|---|---|---|---|---|
    | 0 | 565 | 150 | 152 | 1 | 2 |
    | 0.01 | 565 | 183 | 192 | 0 | 9 |
    | 0.02 | 565 | 216 | 222 | 0 | 6 |
    | 0.03 | 565 | 243 | 245 | 0 | 2 |
    | 0.05 | 564 | 297 | 298 | 0 | 1 |
    | 0.08 | 564 | 328 | 328 | 0 | 0 |
    | 0.12 | 562 | 339 | 339 | 0 | 0 |
    | 0.2 | 562 | 361 | 361 | 0 | 0 |
    | 0.35 | 562 | 359 | 358 | 1 | 0 |
    | all | 5,074 | 2,476 | 2,495 | 2 | 20 |

    Neither harm is the walk's: K1ABC at 16 WPM, lead 0, C/N0 44 - c5d6b4c7,
    c375f250 and 41fabf91 all publish K1ABC and U1ABC; T4QRS at 16 WPM, lead
    0.35 s - the look reads it right, but c5d6b4c7 names it from a second
    reading of the same transmission, which one transmission, one sighting
    (c375f250 too) does not count. c375f250 on the grid's first 411 files
    (seeds 1 and 11): harm 7 (K1ABC -> A1ABC, R3MVZ -> N3MVZ at 10 WPM, C/N0
    44, leads 0.03 - 0.08; T4QRS none at 0.08), cures 2; 1f725443 on 2,224
    files: harm 0, cures 8.
  - Mutants: the settling ticks counted again (`SL_QUIET_SETTLE` 0) - the
    six c375f250 harms of the grid's first files back (K1ABC -> A1ABC,
    R3MVZ -> N3MVZ, 10 WPM, C/N0 44, leads 0.03 - 0.08) and `lead10`; a
    1-tick run judged by its length again, or "cannot tell" taken as "own"
    - the coordinator's A4DEF file names nothing (ADEF / UDEF); the
    stretch holding the rise judged by its ticks again (41fabf91 undone) -
    the R3MVZ file reads N3MVZ with a loud stretch (the invariant; nothing
    is named there, by c5d6b4c7 either); the old midpoint reference -
    caught by none of these files.
  - Sets 1 + 3 at the kit's blocks: wrong-ID foxes 13 -> 0; named 1,645 ->
    1,690 (c375f250 1,692): none lost against c5d6b4c7, no burst with fewer
    packets; 1,917 right readings, none changed. Against c375f250: MT5OCS
    tx2 (3.4 WPM: a 1-tick run 2 dots before the M - now "cannot tell", was
    "not own", start seen, a cure) and TF8A tx3 (17 WPM: the half dot
    before the T holds 1 clean tick, a mark ending 0.5 dots before it -
    "cannot tell"; c375f250 measured the half dot with its unclean ticks). Both are cures of
    c375f250 the floor does not have, not harms.
  - At the file runner's default 10 ms blocks, against c5d6b4c7 at 10 ms:
    set 3 wrong-ID foxes 7 -> 0, named 817 -> 839, none lost, no burst with
    fewer packets, 936 right readings unchanged; set 1 6 -> 0, named
    826 -> 849, none lost, no burst with fewer packets, 981 right readings
    unchanged (sets 1 + 3: 1,643 -> 1,688 at 10 ms, 1,645 -> 1,690 at the
    kit's blocks).
  - The 150 foxes: 0 wrong, named 420 -> 423, none lost, 471 right readings
    unchanged. The 19 cases: 17 cured, none worse (Z6BYD, RK7SU left). The
    set-4 four, the GF4R kit case, the 24 tune scenes (none fewer, 2 more,
    0 wrong) and the reviewer's seven scenes (`fmam`, `brk`, `lead`,
    `lead10`, `fox4`, `slow`, `fmamifm`): names as c5d6b4c7's or more.
  - Quick kit, dev seeds: H1, H2, H3 (least of 3: 1.02, 0.88), H4, Y5 pass;
    492 right readings unchanged. The full kit's dev groups (subtone, seq, env,
    regress): not run this pass (the time box).
  - Block sizes (`w4/c/bleq.sh` / `bleq.py`: the reviewer's six scenes, the
    24 tune scenes and the 33 runs at 1, 109, 320, 4093, random:7,
    random:11 samples and the runner's default; 1f725443): 4,989 word
    pairs looked at at both sizes, none with another name, start, stop,
    why, pitch or d'; 903 differ in the shown tone only (the view's at the
    block's end, shown, not decided on) and 20 (one of the 33 runs,
    random:11 against every other size) in the keying source only (the
    view's at the block's end: FM against sideband, an input of the FM
    test; the outcome the same); 235 words
    "no history" at one size and looked at at another (14 scenes: fmam,
    fox4, nine tune scenes, three of the 33 runs - IDs with a tune or the
    next ID right after, whose look waits for the window at the block's
    end).
  - The quiet test's invariant (the stream read the word right - the look
    finds no stretch loud): of the grid's 1,619 looks at a word read right,
    one broke it at 1f725443 (R3MVZ above, fixed in 41fabf91; at 41fabf91
    none of 3,576); in the block test's
    1,310 looks, the 21 with a loud stretch are all of words read wrong
    (EZK2MV, EQ4BON, S3ECY, EI3ECY, ETEUIT).
  - `MORSE_NOSECOND=1`: set 1 equal to c5d6b4c7 run for run. `MORSE_SLDUP=1`
    / `=cut` on the 33 runs: equal to the run without them. ASan / UBSan
    (`lead10` at blocks of 1, 320 and 65536, `fox4` at random:7 and 1,
    `fmam`, `brk`, `slow` at 65536, `fmamifm`, with `MORSE_SLDUP=cut` and
    the walk's debug; on 41fabf91 also the A4DEF and R3MVZ files): nothing.
    mycheck: as the second pass's. Live (the playback rig, 2 runs per entry): every line PASS (32); W2XYZ 107 packets, K7QRS 3 "on the air"
    events.
  - Cost: the 40 s word's look 22 - 31 ms under load 20 - 23 (least of 5:
    22; c375f250 18 at load 22), peak RSS 19.2 MB as before.
- Fourth pass (2026-12-18; the third review: the look added a tune note
  in front of a right ID; a split dash; bursts with fewer packets. Measured
  against c5d6b4c7 on b1317091 unless said):
  - The reviewer's tune-last scenes (`rev4/gen_tunelast.py`: the tune's
    last note at the ID's pitch, a dot long, then a letter gap or 1.2 s,
    then K1ABC; 3 / 4 / 6 WPM; harm: c5d6b4c7 names K1ABC and the build
    publishes another name or none): the kit's fox deviations (ID 2673 Hz,
    notes 1500 Hz, C/N0 46 / 43, no sub-tone or 254.1 Hz; 72 files) harm 0,
    0 cured (5d702fb1 on 60 of them: 21 harmed); the ID at 850 Hz (C/N0
    50, sub-tones none / 162.2 / 254.1 Hz at 500 / 800 Hz; 108 files, the
    reviewer's 90 in them) harm 0, 6 cured; at 3 more seeds of my own (4 -
    6): 72 files harm 0, 108 files harm 0, 3 cured. (The reviewer's seeds
    and the rise scenes measured on 608e5342: b1317091 changes only where a
    confirmed name's packets begin, not a name; my seeds on b1317091.)
  - The reviewer's rise scenes (`gen_rise.py`: carrier-up, 0.1 - 0.25 s of
    a buzz at 1360 Hz, a dot at the ID's pitch, a letter gap, K1ABC; 5 / 10
    WPM, C/N0 44 / 50, 3 seeds; 36 files): harm 0, 7 cured (c5d6b4c7 names
    EK1ABC - the stream reads the dot itself). `t6`, `t7`, `tlx` (K1ABC
    named as c5d6b4c7 names it), `a38` (A4DEF named, as c5d6b4c7), `r5`
    (EK1ABC from both: the stream's own reading).
  - The third pass's lead grid at seeds 1 - 5 (1,620 files): c5d6b4c7
    right 756, b1317091 757; harm 1 - K1ABC at 16 WPM, lead 0, C/N0 44,
    where c5d6b4c7 and the build publish the same K1ABC and U1ABC (the
    receiver's own); 1 cure (41fabf91 on the same files: 4 - the added-mark
    rule's cost). The quiet invariant: none of the 1,117 looks at a word the
    stream read right finds a loud stretch.
  - Mutants: no reference taken as quiet again for an added mark - `t6`
    names EK1ABC; no room asked - `t7` names EK1ABC twice; the split gap
    judged by length again - `a38` names nothing; P's cut-word rule off
    (with the added-mark rule off too, so that the look re-reads the
    fragment) - the 28.6 WPM fox's burst 79 -> 9; the provisional span off
    - the ID, tune, ID fox 26 -> 10 packets and the 31 WPM fox 19 -> 9; the
    name's re-read mark off (the channel's only) - the 31 WPM fox 19 -> 9.
    The rise rule for an added mark: caught by none of these files (in
    every rise scene at hand the stream reads the dot itself, so no mark
    is added there).
  - Sets 1 + 3 at the kit's blocks: wrong-ID foxes 13 -> 0 (5d702fb1: 0);
    named 1,645 -> 1,690 (5d702fb1: 1,690), none lost, no burst with fewer
    packets (H4), 1,917 right readings unchanged. Against 5d702fb1: no name
    changed; 9 foxes keep a word as the stream read it where 5d702fb1 had
    re-read it into the ID (set 3: 4, set 1: 5 - words re-read into the
    sent ID 30 -> 25 and 39 -> 28), every one a cut word (the ID's piece)
    read anew before the name was counted on its channel: P's cut-word
    rule, the name given by the next word; none for lack of a reference or
    of room. 2 foxes' bursts got more packets (set 1: 10 -> 36, 4 -> 90: the
    provisional span). Of 55 looked-at words traced in 11 of those runs, 1
    had no reference and none lacked room (not counted over the whole
    sets).
  - The kit's dev seeds, the full subtone / seq / env / regress groups
    (619 runs): H1, H2, H4 pass - no transmission lost, no named burst
    with fewer packets (the 31 WPM fox's 19 -> 9 is 19 again), wrong IDs
    seq 4 -> 1, env 2 -> 0; 2,416 right readings unchanged. The quick kit:
    H1, H2, H4, Y5 pass (8 of 8 real paths), 492 right readings
    unchanged (H3 under load from other runs, not back to back: 0.76,
    0.77).
  - The 19 cases: 17 cured, none named less. The set-4 four, the
    kit's GF4R case (named 3 times), the 24 tune scenes (none fewer, 2
    more, 0 wrong) and the reviewer's seven earlier scenes: as before.
    `MORSE_NOSECOND=1`: set 1 equal to c5d6b4c7 run for run.
    `MORSE_SLDUP=1` / `=cut` on the 33 runs: equal to the run without
    them. ASan / UBSan on `t6`, `t7` (random:7), `a38`, `r5` (block 1),
    `tlx` with `MORSE_SLDUP=cut`, the 28.6 WPM fox, the ID, tune, ID fox
    with `MORSE_SLDUP=cut`, the 31 WPM fox with `MORSE_SLDUP=1`, `fox4`,
    `fmamifm`, the walk's and the decoder's debug on: nothing. mycheck: as
    the third pass's. Live (the playback rig, 2 runs per entry): every
    line PASS (32); W2XYZ 107 packets, K7QRS 3 "on the air" events.
  - The block test (the reviewer's six scenes and the 33 runs at the
    seven sizes; the tune scenes not run): 3,256 word pairs looked at at two
    sizes, none with another name, start, stop, why, pitch or d'; 20 (the
    same run, random:11 against the rest) differ in the keying source only
    and 477 in the shown tone only; 94 words "no history" at one size and
    looked at at another.
  - The two real recordings of the fox (the kit's `real` group): the 20
    WPM one has no reference on any walk (`quiet < nan`: its marks are
    not 6 dB over its gaps in the audio band) - the look adds nothing
    there and reads its ID "same" (after a word gap or the carrier's
    rise); the 9 WPM one has a reference (-43.9 dB, marks -8.3 dB: 32 dB
    of room) and reads "same". Both named as by c5d6b4c7 at every path.
- The final check (2026-12-18, the coordinator's own runs; the build of
  9807d0a0 - 7990c971 after it changes comments and docs only, its .text,
  .rodata and .data are equal - against c5d6b4c7, the floor, at the same
  blocks; the author had none of these foxes, scenes or seeds, except as
  said):
  - Per fox, five sets of 300 FM foxes (three transmissions each, 3 - 31
    WPM, tune or not) at the kit's random blocks. No fox of sets 5 and 7
    was ever shown to a worker; of sets 2, 4 and 6 a few, four and one were
    traced as cases during the work:

    | Set | Foxes with a wrong ID, ever / at the end | Transmissions named (900) | Packets to an ID not sent or outside its span | Named bursts with fewer packets |
    |---|---|---|---|---|
    | 7 | 6 / 3 -> 1 / 1 | 833 -> 842 | 260 -> 18 | 0 |
    | 5 | 5 / 4 -> 2 / 1 | 828 -> 840 | 345 -> 75 | 0 |
    | 6 | 3 / 1 -> 0 / 0 | 828 -> 848 | 408 -> 0 | 0 |
    | 4 | 4 / 3 -> 0 / 0 | 829 -> 840 | 296 -> 0 | 0 |
    | 2 | 4 / 4 -> 0 / 0 | 827 -> 846 | 441 -> 0 | 0 |
    | all, 1,500 foxes | 22 / 15 -> 3 / 2 | 4,145 -> 4,216 (92.1 -> 93.7 %) | 1,750 -> 93 | 0 |

    No transmission the floor names is lost in any set; 42 named bursts
    get more packets; foxes with all three named 1,248 -> 1,295, never
    named 27 -> 22; packets per first / later naming and the packets more
    than 30 Hz off the carrier (set 6: 89) as the floor's.
  - The same at the file runner's 10 ms blocks (the floor at 10 ms too):
    set 7 6 / 2 -> 1 / 1, named 832 -> 841; set 6 3 / 1 -> 0 / 0, 829 ->
    849; set 5 5 / 4 -> 2 / 1, 829 -> 841; none lost, no burst with fewer
    packets.
  - The three foxes left with a wrong ID are the floor's own, and in each
    the look itself read the sent ID and its rules did not take it: GP8IB
    read GP8IK (25 WPM, first transmission) and D1CZU read M1GZU (21.7
    WPM, third transmission) - "body differs", the look decides a word's
    start only; KZ3MA read AZ3MA (5.7 WPM, no tune, second and third
    transmission) - in the third the look read KZ3MA, but the ID starts at
    the carrier's rise ("carrier touch": start not seen); in the second its
    walk stopped at a "cannot tell".
  - `MORSE_NOSECOND=1` on set 7: all 300 runs equal to the floor's in every
    field.
  - The kit's held-out half (2,105 runs): H1, H2, H4 pass. Named 4,072 ->
    4,100 of 4,270 (pairs 96.3 -> 96.4 %, sequences 94.3 -> 96.2, CTCSS
    cells 90.9 -> 93.2, random scenes 95.5 -> 96.2, the regression set 95.3
    -> 96.0), none lost, 28 gained; runs that published a wrong ID 12 -> 4
    (pairs 3 -> 1, sequences 2 -> 0, cells 1 -> 0, random scenes 1 -> 0,
    regression 5 -> 3); no named burst with fewer packets; packets outside
    their span or to an ID not sent 632 -> 31, off the carrier 57 -> 57 (one
    run); the real recordings 8 of 8 paths; false alarms 0. A fresh ID per
    speed: unchanged (88 - 94 %). Tune then ID, second transmission on: 3
    WPM 86 -> 93 %, 5 WPM 95 -> 96, 10 WPM 84 -> 100, 13 WPM 98 -> 100, 20
    WPM 95 -> 98, the rest as before (25 WPM 80, 31 WPM 89). Second
    transmissions not named after another speed: 29 -> 27 of 968.
  - Carrier-up (`leadgrid3.sh`: FM IDs K1ABC / A4DEF / N7QRS keyed 0, 0.01,
    0.02, 0.03, 0.05, 0.08, 0.12, 0.2, 0.35 s after carrier-up, 5 / 10 / 16
    / 22 WPM, C/N0 50 / 44 / 40, seeds 211 - 214; 1,296 files): harm 0, 16
    cured (16 and 22 WPM, 0.01 - 0.03 s, C/N0 50: U1ABC, T4DEF, I7QRS read
    as sent).
  - A tune's last note at the ID's pitch (the reviewer's generator, seeds
    301 / 302: K1ABC at 3 - 6 WPM, the note a dot long, 0.45 / 0.8 / 1.2 s
    before the ID, C/N0 50 / 46 / 43, deviations 2673 / 1500 and 850 / 850
    Hz, no sub-tone, 254.1 Hz at 300 Hz or 162.2 Hz at 500 Hz; 432 scenes):
    none worse, 17 better; right namings 553 -> 576, wrong ones 99 -> 86
    (5d702fb1 on the same scenes: 83 worse, 20 better, 466 right, 199
    wrong - the reason for the fourth pass). The 86 are the floor's own
    readings of this scene (EK1ABC, A1ABC).
  - Cost, back to back on an idle machine (two kit scenes, interleaved,
    least of 5, at 10 ms and at random blocks): a 3.5 WPM tune, ID fox 2.12
    -> 2.29 - 2.31 s of CPU for 140 s of signal (1.08 - 1.09), a 21.7 WPM
    ID, tune, ID fox 1.22 -> 1.31 - 1.32 s for 74 s (1.07 - 1.08); with
    `MORSE_NOSECOND=1` 0.99 - 1.02. The figures taken under load (above)
    do not hold: under a load of 20 the switched-off build measured 4 - 35 %
    slower than the floor.
  - Live (the playback rig, 2 runs per entry): every line PASS (32);
    K1ABC's first sighting 18 packets, W2XYZ 107, K7QRS's three IDs in both
    runs. mycheck: mix_real 7 of 8 (the floor 6; its 5 WPM transmission is
    still not named).
  - The fourth review (independent, on 9807d0a0): its earlier scenes read as
    the floor reads them, 404 files of new probes (the note in front at new
    seeds, a letter gap near the 2-dot cut, a 5 dB carrier fade inside a
    head mark, the rise) harm 0; ASan / UBSan clean; nothing to hold the
    merge for.
- Limits (known, not cured):
  - Where quiet cannot be measured the look only confirms: a word whose
    marks are not 6 dB over its gaps in the audio band has no reference
    (the 20 WPM real recording), one with under 8 dB between its gaps and
    its marks no room. How many words that is was not counted over whole
    sets (1 of 55 traced).
  - An ID that starts within 5 dots of the carrier's rise can only be
    confirmed (KZ3MA above: read right by the look and not taken).
  - The look decides a word's start: a reading that differs in the body is
    not taken (GP8IB, D1CZU above; Z6BYD, RK7SU of the 19 cases).
  - Inside the stream's own word a missing measurement counts for the
    stream. Without a reference the look can still split a letter the
    stream read as "?" into two (reasoned; the review's 48-file probe
    found no such reading taken), and at a weak signal a dropout just
    longer than the level's smoothing is measured as a gap and can take a
    mark of the stream's off (reasoned; its fade probe found none).
  - The stretch right after the carrier's rise (the quiet test's guard and
    the 3 settling ticks: about 72 ms at 5 WPM, 116 ms at 3 WPM) is never
    measured: sound that fits inside it is not seen. The rise rule for an
    added mark is caught by no test file (its mutant passes every file at
    hand: where there is room to add a mark the stream reads the dot
    itself).
  - `relook_seen` lasts: once a name has one sighting read anew, on any
    channel, every later sure naming of it in a segment a step began gets
    its packets from the word's first mark (the floor: the last 1.25 s)
    for as long as the name is remembered. That is the span the floor
    gives a provisional name, no wider. Direction, if it is ever wanted:
    key it to the sighting that made the name sure in this transmission.
  - The block's end (above): at live block sizes fewer words are looked at
    than in the kit's long blocks, never more.
  - Not measured: a Pi (the look's cost and the decoder's timing there);
    the MinGW and zig compile checks (neither tool is on the dev machine;
    `secondlook.cpp` uses the standard library only, its one POSIX call,
    `clock_gettime` for the debug line's CPU figure, under `#if
    defined(CLOCK_THREAD_CPUTIME_ID)`).

**The plugin README's results, round by round (moved here 2026-12-16; the README
keeps the current numbers only):**

#### Results: a strong sub-tone (2026-12-15)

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

#### Results: speed 3 - 31 WPM and a speed change (2026-12-16)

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

#### Results: the tune / ID boundary (2026-12-06, round 3)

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

#### Results: after an independent review (2026-12-06)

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

#### Results: PicCon-style FM foxes (2026-12-05)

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

#### Results (2026-11-27)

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
