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
