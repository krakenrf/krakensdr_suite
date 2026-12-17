# VFO audio

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

**🔊 VFO audio - any number of VFOs heard at once (`src/signal_processing/audio_mixer.cpp`, the speaker toggle on each VFO card):**
- The user's request (2026-10-17): the "Audio Src" radio button became a
  speaker toggle next to each card's D0 / D1 ... title - green with sound
  waves = heard, red with a cross = muted - and several VFOs can be heard at
  once. `DecimatorInstance::audio_out` (atomic, per VFO) replaced
  DecimatorManager's single `fm_decimator_id`: `setAudioVfo` /
  `setAudioVfos` / `audioVfoIds` / `primaryAudioVfo` (the first VFO heard in
  LIST order, -1 = none - where one VFO stands for "the one you listen to":
  the beamforming readout, the recorder's band VFO -1, independent mode's
  CH following the VFO's tuner). New VFOs start muted; the first VFO is
  heard on a fresh start; removing the LAST VFO heard makes the first one
  left heard (as the single source moved before) - not when every VFO had
  been muted
- Server-side mix, ONE audio stream: the pipeline queues an FM work item
  per VFO heard per block (`DecimatedFMWorkItem::vfo_id`, queue cap 20 per
  VFO); the FM thread feeds each into its OWN `AudioMixer::Channel` - an
  `FMDemodulatorRobust` (demodulator, filters, levels and its 48 kHz ring),
  rate and demod taken from the VFO block by block (so the old
  `fm_demod.setDemodulatorMode / setInputSampleRate` calls in the control
  handler are gone), its squelch (FFT / beamformed FFT / Digital, the old
  FM-source code per VFO) and Digital demod (`pull_voice` of its decoder);
  the 40 ms audio timer (`build_audio_message`) reads every channel's ring
  (each with its own initial fill, exactly as the single source's) and SUMS
  them, soft-limited above 0.95 (tanh) - one VFO open at a time (squelch)
  plays at its own level - into one Opus encoder (32 kbit/s VBR, as
  before): the page's player is unchanged. No VFO heard = encoded silence
  (the stream keeps flowing). A channel not fed for `IDLE_MS` 3 s leaves
  the mix (it comes back with the next block); a VFO muted is dropped at
  once (`retain()`); FM:0 drops them all. `FMDemodulatorRobust` makes its
  Opus encoder lazily now (only `get_opus_packet` uses it - the live
  channels and the recorder's demodulators never encode)
- Commands: `AUDIO_VFO:<id>:0|1` (the toggle; `is_query_command`, every
  page gets `decimator_info`), `SET_FM_DECIMATOR:<id>` kept = hear only
  that VFO (older pages / scripts); `decimator_info[]` carries `audio` and
  still `is_fm_source` (= audio, for pages from before). Persisted in the
  DECIMATORS snapshot's head: list positions "0,2", "-1" = none (was one
  position; an older kraken_doa reads the first, "-1" as the first VFO; an
  old "1" loads as only the second VFO). `ControlHandler::set_audio_vfos` /
  `listen_only` (thread-safe, no snapshot save: the continuous scanner
  listens only to the VFO it locks - `audio_before_` is put back at stop)
- UI (kraken_doa.html, `decSpkRender` / `setVfoAudio` / `toggleVfoAudio`,
  `decAudioOn(d)` = `d.audio`, older receivers `is_fm_source`): an inline
  SVG button `#dec-spk-<id>` (`.dec-spk.on` #4caf50 / `.off` #ef5350,
  aria-pressed, a tooltip), shown at once and confirmed by the receiver's
  decimator_info; refreshed in place (not part of updateDecimatorList's
  structure check). The top bar's audio off (its speaker button, crossed while off - an ON / OFF switch until 2026-11-18) dims them (`.mute-all`, said in
  the tooltip); clicking a muted speaker while it is off switches the audio
  on too. The page's volume is the top bar's Volume value bar beside that
  button (this page only: `uv` -> `audioEngine.setVolume`; drag in the box,
  or the mouse wheel, 5 % a notch; dimmed while the audio is off but still
  adjustable - *sidebar.md*, "Top bar and rail", 2026-11-18). Demod
  Digital = listen (2026-12-16, below): entering Digital makes the VFO
  heard; the card's Demod list back to the demod it had before Digital
  mutes it again if it was muted then, the bandwidth kept (`digDemodBefore`
  in the globals block, set by `setDecimatorDemodMode` on entering Digital,
  localStorage `kraken_dig_demod_before`). Until 2026-12-16 the decoder
  tab's 🔊 Listen did this (Digital + heard; "🔊 Listening" clicked = back
  to the demod before, heard or muted as it was then; nothing remembered =
  WBFM on a VFO >= 150 kHz, else only muted). It only muted it until
  2026-10-22: the RDS plugin's SCA
  audio had no way back to the station's WBFM but the card's Demod list,
  which also reset 400 kHz to 240 kHz (the 92 kHz SCA gone). That list
  (`decDemodPicked`) now keeps the bandwidth too when it goes back to the
  remembered demod; any other demod gets its usual bandwidth as before
  (saved frequencies / the assistant call `setDecimatorDemodMode` as
  before). Test: job scratch 8e472af8 t_listen.py (headless Edge, real
  clicks, the rds playback on a test build: 35 checks). The spectrum title lists the VFOs heard ("D0
  NBFM, D2 AM"). The recorder's band VFO default reads "The VFO you listen
  to (the first 🔊)"
- USB / LSB / CW (2026-11-27, asked with the morse plugin: a keyed carrier
  - A1A, ARDF on 80 m, CW beacons - is inaudible in AM / FM): new
  `DemodulatorMode` values after DIGITAL (the older ones keep their numbers;
  the VFO snapshot stores names, an older receiver reads them as WBFM).
  `SsbDemod` (`signal_processing/ssb_demod.*`, used by `FMDemodulatorRobust`
  and Voice to Text's tap): the VFO's samples to SSB_RATE 12 kHz (msresamp,
  UP as well - a 2 kHz CW VFO worked at 2 kHz first and a 1.2 kHz pitch
  aliased), a complex band-pass (Kaiser low-pass shifted to the band's
  centre, -6 dB at the edges: USB 200 .. 2800 Hz above the VFO frequency,
  LSB below, CW +-width / 2; tap i takes x[t - (n-1-i)], so its phase runs
  with m - i - the first version had USB and LSB swapped), the real part
  (CW: times the BFO at the pitch first); a hang AGC (2 ms attack, 0.25 s
  hang, 0.5 s release) whose gain stops at NOISE_REF 12 x the noise floor's
  rms (a 20 ms power minimum-follower rising ~2 dB/s) - an empty channel
  plays ~12 dB under a signal. Then the usual resampler to 48 kHz (from 12
  kHz), gain 1.5 like AM. The VFO's frequency is the carrier's: the page's
  widths on picking USB / LSB 6 kHz (+-3: the voice on its side), CW 2 kHz.
  `CW_PITCH:` (300 - 1500 Hz, 700) / `CW_WIDTH:` (100 - 2000 Hz, 500):
  receiver-wide (every CW VFO), clamped (`set_applied`), persisted
  (cw_pitch / cw_width), replayed; `FMDemodulatorRobust::set_cw` bumps a
  generation, each CW demodulator rebuilds with its next block. The card
  of a CW VFO has Pitch / Filter rows (`.dec-cwp` / `.dec-cww`, the globals
  `cwPitch` / `cwWidth` from the sync commands); `setDecimatorDemodMode`
  rebuilds the card when CW comes or goes (set in place, neither the echo
  nor decimator_info showed a change and the rows stayed). Also: the legacy
  DEMOD_MODE, saved frequencies (USB / LSB / CW, scan widths 6 / 2 kHz), the
  AI assistant's demod argument and its default widths, Voice to Text,
  the recorder's names. Tests (job scratch 018198a8 tmp/ssbt, tmp/e2e):
  tones at 2 / 6 / 12.5 / 48 / 240 kHz VFOs land at the right audio
  frequency; responses -6 dB at the edges, CW 500 Hz -63 dB 400 Hz off,
  200 Hz -64 dB 200 Hz off, the other sideband 67 - 103 dB down; a keyed
  carrier through CW: marks over gaps = the S/N in the filter (19.5 / 10.2 /
  3.5 dB at 50 / 40 / 30 dBHz - no pumping); end to end on a TEST build with
  the fake heimdall, the Opus stream decoded: 20 / 20 (USB / LSB / CW tones,
  wrong side silent, pitch / width echoed, clamped, refused, replayed, a
  1400 Hz pitch in a 1 kHz VFO), restart keeps the VFO's CW and the
  settings; the page in headless Chromium 10 / 10 (the list, 2 / 6 kHz,
  the rows, a pitch typed on one page shown on another, no errors)
- USB / LSB tuning bars (2026-11-30, the user's request): a USB / LSB VFO's
  bar shows only its sideband's half - USB the VFO frequency .. + bw / 2,
  LSB - bw / 2 .. the VFO frequency (`vfoSide` / `vfoSpanMhz` in the
  globals block), on the spectrum (drawBox), the waterfall's overlay and
  the independent-mode panes. The edge on the VFO frequency is the dial:
  no width handle there (its hit rect off the canvas; panes `noL` / `noR`
  in paneHit) - a press there tunes the bar; the outer edge's drag is the
  usual one (centre held, width + 2 x the movement = the edge follows the
  pointer). Test (scratch e2e/t_side.py, headless Chromium on the TEST
  build): NBFM / USB / LSB box against the VFO frequency's pixel, the
  waterfall's box, an outer-edge drag of 20 px moving the edge 20 px, a
  dial-side press tuning - 7 / 7; the panes not run (no independent mode
  in the fake heimdall used)
- Sideband marks (2026-11-30, the user's request "a line with a different
  colored backstop ... so we can instantly tell if its LSB or USB"): on the
  dial edge of a USB / LSB bar a 3 px line with 7 px backstops at its top
  and bottom pointing into the pass band - "[" in --warn-t #f4c170 for USB,
  "]" in --spec-t #c7aff5 for LSB, over a 5 px --s0 outline (the VFO colours
  include orange, gold and purple) - and the name in that colour just
  OUTSIDE the bar beside the line (after "D0" it ran across an LSB bar's own
  line on a narrow bar). `drawSidebandMark` / `drawSidebandLabel` /
  `SB_COLOR` in the globals block; the spectrum's and the waterfall's boxes
  carry `side` / `dialX`, so their pan redraws (saved boxes) mark them too
  and leave out the dial-side edge handle. Test (scratch e2e/t_mark.py): the
  pixel on the dial edge is the sideband's colour (USB / LSB), not on NBFM,
  no page errors - 4 / 4, screenshots checked
- The band-edge stop (2026-12-01, the user's report: "we stop short of the
  edge on the backstop side"): every clamp of a VFO's offset assumed the
  bar covers +-bw / 2 (`maxOffsetHz`), so a USB bar stopped half its width
  short of the band's lower edge, an LSB bar of the upper. Now
  `vfoOffsetRange(d, band, bw)` gives [lo, hi] from the bar's drawn span
  (`vfoSpanMhz`; USB: lo = -band / 2, hi = band / 2 - bw / 2) and
  `clampOffset` / `vfoSnapOffset` (takes [lo, hi] or the old +-number) use
  it at every site: the bar drag, click to centre, the typed frequency, the
  frequency display's digits, an edge drag's re-fit, the pan resync, the
  independent panes (paneMoveVfo, a pane edge drag, a typed frequency's
  pane, a saved frequency's pane) and a saved frequency's "fits without a
  retune". `maxOffsetHz` is left for nothing but its own comment's sake.
  Test (scratch e2e/t_clamp.py, headless Chromium on the TEST build, band
  1.92 MHz, VFO 200 kHz): click far out / typed frequency stop at -860 /
  +860 kHz (NBFM), -960 / +860 (USB), -860 / +960 (LSB); a real drag of a USB
  bar puts its dial on the band's left edge and stops its outer edge at the
  right one - 9 / 9; the panes not run. Found with it: the spectrum's dashed
  VFO-frequency line (drawn after the bars) ran 1 px through the middle of a
  sideband mark - left out for USB / LSB, whose mark is that line
- LATENCY CONTROL (2026-10-23, the user's report: "when CPU usage is high
  the audio starts to lag ... and never recovers" - heard late against the
  spectrum for good). Three buffers only ever grew: (1) each channel's
  48 kHz ring (`FMDemodulatorRobust`, 1.36 s) - a stalled FM thread made it
  underrun, the backlog then came in a burst and stayed; full, `write`
  drops the NEWEST samples, so it stayed 1.36 s late; (2) the audio timer
  on Linux: uSockets reads the timerfd's expiration count and runs the
  callback ONCE, so every 40 ms tick a busy loop missed was a packet never
  sent (the ring grew by it); (3) the page's worklet queue (kept up to
  10 s; packets arrive in bursts whenever the page's main thread - which
  decodes the Opus - is busy, or the network hiccups). Fixes: the timer
  ticks at 20 ms and sends the packets due by the steady clock on EVERY
  platform (was Windows only; <= 3 per tick, a clock > 200 ms late
  restarts); `get_audio_buffer`: a ring that held more than
  `AUDIO_TRIM_ABOVE` 0.2 s before every read of a 2 s window
  (`AUDIO_TRIM_WINDOW_READS` 50) drops down to `INITIAL_FILL_TARGET` 0.1 s,
  crossfaded over 5 ms (`AudioRingBuffer::skip` / `readable`, consumer
  side; stdout "Audio: N ms of late audio dropped"), and an underrun plays
  what is left faded out and buffers 0.1 s again (it used to play on at the
  empty edge - a gap at every dip); the worklet (kraken_doa.html
  `setupWorklet`): a Float32Array ring (5.5 s; `splice(0,128)` of an Array
  moved the whole queue every quantum) with the same rule - the least it
  held over 3 s above floor + 0.1 s is dropped to the floor (crossfaded over
  one quantum), > 2 s ahead at once; the floor (150 ms) adapts to STALLS in
  the packets' arrival (an underrun after an arrival gap > 120 ms and < 5
  s: +50 ms, a second within 60 s straight to that gap, max 1 s; -25 ms per
  calm minute) - not to a sound card a little faster than the receiver's
  clock. Measured (job scratch b2542a52: `t_ring.cpp` = the real
  fm_demodulator / ring_buffer in virtual time, the old and the new
  sources; `gen_worklet_test.py` = both pages' worklet code in headless
  Chrome under the same scenarios + the new one in a real
  OfflineAudioContext): server ring old / new, latency at the end - FM
  thread stalled 0.8 s 796 / 100 ms, timer loop busy 0.5 s 599 / 100 ms,
  receiver clock +0.2 % 357 ms and growing / <= 207 ms, -0.2 % 303 gap
  packets / 2 rebuffers, steady and 60 ms jitter identical (117 / 114 ms,
  no trims); worklet old / new - page busy 1.5 s 1517 / 237 ms, tab frozen
  6 s 6037 / 117 ms, sound card 0.1 % slow 479 ms growing / <= 291 ms,
  periodic 300 / 700 ms network stalls the old one's latency after 3 gaps
  (old: 1 gap), steady identical (197 ms)
- Tests (job scratch 46eef211, test build on 5708x, fake heimdall with FM
  tones 1 kHz at -300 kHz and 2.5 kHz at +500 kHz - `--f2 / --tone2`):
  t_ma.py decodes the real Opus stream (libopus via ctypes) and measures
  both tones: D0 only / both (level = sum, not halved) / D1 only / none
  (silence, packets flowing) / D1 squelch closed / SET_FM_DECIMATOR / FM:0
  (no packets) + FM:1 / restart restores "0,1" / an old "1|" snapshot / the
  last VFO heard removed / unknown VFO refused - 23 / 23; t_ma2.py DoA off
  (fm_only, one channel) and beamforming on (incl. a 10 kHz VFO's bursty
  FD-DAS output) - 5 / 5, no ring under- / overruns; t_ma_ui.py (headless
  Chromium, real clicks): speakers green / red with the right icons next
  to the title, no radio buttons, title, another client's change followed,
  audio-off dimming + click-to-hear, Listen, an older receiver's
  is_fm_source - 22 / 22
- **Demod Digital = listen** (2026-12-16, the user: "If we're in Digital
  Demod mode, digital voice listen should be activated by default", "do we
  even need the 'Listen' button? If we want to listen to the digital audio,
  we just select the demod mode as 'Digital'"). `vfoMakeHeard(id)` (the
  VFO's 🔊 on - `setVfoAudio`, which switches the top bar's Audio on too -
  or only the top bar's Audio when the VFO is heard already) is the one
  place: `setDecimatorDemodMode` calls it when it puts a VFO into DIGITAL
  from another demod, and a decoder table's choice row (a DAB programme,
  RDS) calls it for a VFO in Digital already. Every caller of
  `setDecimatorDemodMode` is a user's action - the card's Demod list
  (`decDemodPicked`), `sfTune` (a saved frequency, the saved-frequency tags
  and rows, a Signal ID label or row, the editor's Tune) and the choice
  row; no timer or message handler calls it. A VFO already in Digital and
  muted (its speaker, another page, the receiver) stays muted - "by
  default", not forced - and a reload un-mutes nothing. Receiver-driven
  entries (saved-frequency scan, trunk following, the assistant) set the
  demod in the receiver and are unchanged. `decDemodPicked`: back to the
  remembered demod = the bandwidth kept and, if the VFO was muted before
  Digital, `AUDIO_VFO:<id>:0`; any other demod = audio as it is, the mode's
  bandwidth. The decoder tab's Listen button went; its row's voice text
  says why the voice is not heard (*digital-decoders.md*, *The tab row
  without Listen and Mode*). Page only: `SET_DECIMATOR_DEMOD:` /
  `AUDIO_VFO:` as before (tests: there)

