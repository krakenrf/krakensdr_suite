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
