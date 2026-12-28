# Educational mode (`EDU_DOA:`, the type 3 trailer)

Not loaded automatically. *Italic* topic names refer to the other files in
this folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`).

**Bartlett, Capon (MVDR), MEM and MUSIC side by side on every VFO's DoA
plot - `src/signal_processing/edu_doa.cpp` (`include/signal_processing/edu_doa.hpp`),
`MUSICProcessor::updateEducationalLocked` / `getEducational`, the trailer in
`MessageBuilders::build_multi_doa_message`, kraken_doa.html "EDUCATIONAL DOA":**

- The request (2026-12-16): a university customer teaching array signal
  processing wants to see the spatial spectra of several DoA estimators at
  once, as the old KerberosSDR software showed Bartlett, Capon, MEM and
  MUSIC together. Carl's decision: an **Educational mode** in the kraken_doa
  GUI that shows all of them at once so users can compare them - a
  kraken_doa setting like Bearing colours (*bearing-spectrum.md*), not a
  heimdall operating mode; heimdall is untouched
- **An operating mode in the page** (Carl, 2026-12-17: "it should be an
  operational mode, like Coherent/Sweep/Wideband/Independent. It would hide
  unnecessary things, and just show things of educational value, like the
  multiple simultaneous DoAs"). It replaced the first form, a switch in the
  MUSIC DoA box. See *The mode* below
- `EDU_DOA:0|1` is the receiver's setting:
  persisted (schema `edu_doa`, off by default), echoed, replayed to new
  pages (`is_replayed_command`), and in `system_status` as `edu_doa` (the
  key itself tells the page the receiver has the mode). Every page follows
  it; the shared state lives in the receiver (no optimistic update: the
  Mode selector sends, the echo sets it). Allowed during a playback (nothing
  reaches heimdall; not in `playback::refuse`)
- Each VFO's DoA plot draws the four methods, with a dot at each
  method's peak (MUSIC on top; no line to it since 2026-12-22). The scale
  is the panel's **Fit | Linear | dB** (`eduScale`, per browser, localStorage
  `kraken_edu_scale2`): **Fit** (the default since 2026-12-23) draws each
  method so that its lobe can be seen (`eduFitR`): a broad one (-3 dB
  width over 25 deg) in power from its minimum, so a method that varies by
  a few dB still has a clear direction; a sharp one (under 5 deg) as
  1 - (dB below its peak / its range)^3, blended between. Plain dB was
  tried first and is not enough: MUSIC falls ~40 dB within a degree of a
  simulated 20 dB source, a needle on a polar plot also in dB. Levels are
  read on the bearing graph beside it. **Linear**
  (the default before) does the same in power, what Coherent mode does for
  MUSIC - a simulated 20 dB source made MUSIC a needle there, "far too
  thin" beside the dB graph; **dB** draws each below its own peak down to the floor
  `eduFloor` (the lowest level of the methods shown, to the next 10 dB,
  -10 .. -60 dB; the rings labelled in dB). Until 2026-12-17 the plot was
  dB with a fixed 40 dB range: Carl found "all the DoA graphs look almost
  like circles, with no definitive direction unlike in normal coherent
  mode" - a method that varies by a few dB round the circle (Bartlett on a
  small array, Capon / MUSIC at low SNR or with multipath) stayed on the
  rim. Reproduced on the rig (433.9 MHz, UCA 0.294 m): one weak signal
  plus a weaker second gave Bartlett 9 dB, Capon 9, MUSIC 13 from peak to
  minimum; Linear shows all four lobes on the bearing. Under the plot (`.edu`, shown
  only with `body.edu-on`): the legend (a chip per method: its line and
  name; a click hides / shows that method on every plot - per browser,
  localStorage `kraken_edu_hide`), the Fit | Linear | dB chips, the same curves
  over the bearing in dB (its floor `eduFloor` as above, the grid every 5 dB
  down to -20, else 10 dB; the
  whole circle for a UCA / custom array; a ULA's half-plane - the one its
  Direction keeps, the front for Both - centred on its axis; labelled in
  the DoA Angles convention, Compass or Unit circle), a table (each
  method's peak bearing, the main lobe's -3 dB width, the strongest other
  local maximum and its level), the caption "Eigenvalues · MUSIC: k sources
  (set | Auto, estimate e)" and the covariance's eigenvalues as bars in dB
  below the largest (the signal subspace MUSIC used light, the noise
  subspace dark)
- Everything operational keeps using MUSIC only (by construction: the
  extras live in `MUSICProcessor::edu_`, and the only reader of
  `getEducational()` is `build_multi_doa_message`; `pseudospectrum` is
  unchanged). Checked by inspection (2026-12-17): the DoA log, the web
  mapper and the 8081 DoA page read `capture_doa_record`
  (`doa_logger.cpp`: `getPeakAngleWithConfidence` / `getPseudospectrum`);
  the map DF (`rdf_mapper.cpp`), DoA per talker (`talker_doa.cpp`:
  `spectrumFromCovariance`, which has no extras), the beamformer's steering
  (`data_receiver.cpp`), Voice to Text's lobes (`voice2text.cpp`), the AI
  assistant / MCP (`ai_mcp.cpp`), the status dashboard read MUSIC;
  bearing colours (`bin_doa.cpp`) has its own estimator on
  `azimuthSteering`; bearing history takes the rows of `capture_doa_record`

## The mode (EDUCATIONAL MODE in the script)

- **Not a heimdall mode.** heimdall runs Coherent; the page shows
  "Educational" when `opMode === 'coherent' && eduOn` (`opSelValue`), so
  the ~40 `opMode === 'coherent'` paths need no change and an older page
  just sees Coherent with the extras. `eduModeSync` (from `applyOpModeUI`
  and `eduApply`) sets `body.mode-edu` and the selector
- **Choosing it** (`setOpMode('educational')`): `EDU_DOA:1` (the echo
  switches every page - a teacher's choice moves the students' pages too),
  DoA on (`tdo`) if it was off, the right-hand pane opened if it was closed,
  and `OPERATING_MODE:coherent` if the receiver was in another mode.
  **Choosing any other mode** sends `EDU_DOA:0` first. A mode change made
  elsewhere (heimdall's page, the assistant) leaves `EDU_DOA` as it was:
  the page shows that mode, and back in Coherent it is Educational again
  (outside coherent the setting costs nothing: there is no MUSIC)
- **The option is greyed** with the reason on generic RTL-SDRs ("needs a
  KrakenSDR") and when the receiver's `system_status` has no `edu_doa` key
  ("needs a newer kraken_doa"); allowed on the Wideband variant (its array
  has DoA)
- **What goes** (`.edu-hide`, one CSS rule `body.mode-edu ...`): the boxes
  Station, Web Mapper, Saved Frequencies, Trunk Following, Signal ID,
  Continuous Scanner, Experimental, Debug Playback; the rail's Decoders,
  Transcription and Drive mode; the VFO card's trunk line, Digital decoder
  (tick, list, state) and Transcribe; the right-hand pane's Map and Both
  tabs and the map (`rpApply` shows MUSIC DoA whatever tab is stored), the
  bottom panel unless it shows Bearings; the rail button and the pane's
  heading read "Array Lab" (2026-12-22; "DoA" and "MUSIC DoA" before: it
  shows the receivers and every method). Only hidden: a decoder that runs keeps running
- **What stays**: the top bar, the spectrum and waterfall, the VFOs
  (frequency, bandwidth, demod, audio, squelch - it holds the DoA),
  MUSIC DoA with the array settings, Beamforming, the IQ recorder (IQ for
  MATLAB and the like), Display, Bearings, the assistant, the footer
  (Open Heimdall: the calibration and the cross-correlation). MUSIC DoA has
  an "Educational" row there (its `?` explains the four methods) and the
  state line (`.sb-note`, hidden while empty: "Needs DoA on", "Waiting for a
  DoA frame")
- **The right-hand pane** is 55 % wide by default in the mode (42 %
  otherwise; a dragged width is kept in both): the methods' panel needs the
  room
- Test (job 9b1c532d, scratch `em/t_em.py`, 31 checks): from fresh
  settings, DoA off, choose Educational -> DoA on, saved, the list above
  hidden / kept, the pane, a second page (phone) follows, a reload keeps it,
  back to Coherent restores everything, Educational -> Wideband turns it
  off, an older receiver greys the option; no page errors

## The lab (2026-12-21: the university's workflow)

The customer's second letter asked for a lab in which students see each
stage: synchronisation (estimating lags, phases, amplitudes from the noise
source) and calibration (applying them) under their own control, the
noise statistics of the bare receivers, DoA during every step (also
uncalibrated - "precisely what makes the experiment educationally
valuable"), a virtual source made from per-channel phase offsets, more
methods (ESPRIT, Root-MUSIC), forward-backward averaging, spatial
smoothing, the number of sources and snapshots, and the covariance's
magnitude, phase and eigenvalues. Carl (2026-12-21): "start implementing
the educational mode", in the plan's parts A (DoA through calibration, the
covariance), B (a Calibration lab relaying heimdall's manual calibration,
with a sample-alignment view), E (virtual source), C (receiver statistics),
D (heimdall: lags shifted by a timed sample-clock offset, Carl's "scramble
the lags by randomizing a PPM shift"), F (parametric methods). Choices made
without his answer (the plan's open questions): the lab's own Manual mode
switch (choosing Educational doesn't change heimdall's saved mode); the
amplitude compensation is applied in kraken_doa only (heimdall measures
gain but doesn't correct it - calibration.md); scramble defaults +-100
samples at 50 ppm; isolating the inputs with the noise source off needs
50 ohm terminators (said in the help).

**A. DoA through the calibration** (`doa_music_held`, `doa_logger.cpp`):
MUSIC is held while the noise source is on (`doa_is_calibrating`) unless
Debug or Educational mode is on. Those frames are marked as before
(`setNoiseInput`, `isResultNoise`): the DoA log, map DF, web mapper,
Bearings, Voice to Text, the assistant and DOA_value.html skip them; only
the page draws them. The trailer's flag 4 says so and the polar plot says
"Noise source" (amber, top left). Talker DoA and the bearing spectrum keep
their own gates.

**A. The covariance**: flag 8 of the trailer carries MUSIC's R (after
forward-backward averaging, trace normalisation and the temporal average;
M x M row-major, f32 re / im; 200 bytes at M = 5). Under the eigenvalues,
"Covariance R": two grids, the magnitude scaled to a mean diagonal of 1
(with equal channel powers the off-diagonal cells are the pairs'
coherence) and the phase in degrees (a cyclic hue, faded where the
magnitude is small), each cell labelled (`eduDrawCov`). The eigenvalue
caption adds N = snapshots x length (the Snapshots / Snap length
sliders). Forward-backward averaging was already a switch (MUSIC DoA, ULA
tab). Test (`em/t_a.py`, 11 checks): Coherent holds the DoA with the noise
source on, Educational runs it (the phase history grows ~5 / s), flag 4 set
and the label drawn, R Hermitian with trace 1, every off-diagonal |R| 1.00
with the noise source, the grids drawn, N in the caption, the flag gone
with the noise source off (one signal on the antennas: |R| 0.98), no page
errors.

**B. The Calibration lab** (`edu_cal.{hpp,cpp}`, page "CALIBRATION LAB"):
a sidebar box (`data-sb="edu-lab"`, Educational only) and the "Receivers"
card at the top of the DoA pane (collapsible, localStorage `kraken_edu_rx`).
- `EDU_CAL:<action>` (mode:manual|auto, noise:1|0, check, lag, phase,
  full, apply, clear, scramble[:max], cancel, shift:s1,s2,...; restart
  until 2026-12-22):
  a page's own socket only (as `ANT_BIAS:` - not the replay, the assistant,
  scanners), only in Educational mode, refused during a playback and while
  one is in flight; never persisted or echoed. Sent on the lab's own
  connection to heimdall (`link_main`, open while the mode is on; that
  being down, on one opened for the command) with `get_status` right behind
  it, so the reply goes out with the state after it; the answer to every page as `{"edu_cal_reply":{action, ok,
  message, seq, reply}}` (reply: heimdall's JSON, e.g. a scramble's
  samples)
- **A click's delay** (2026-12-22): heimdall answered in ~20 ms, but the
  page waited for its next 2 Hz status, read from the shared socket once a
  second at worst, and flipped the switch back meanwhile: 480 - 890 ms on
  the rig. Now the state comes with the reply and the switch keeps the
  position clicked: 40 - 60 ms, never back (`em/t_click.py`); the buttons
  grey only when an answer takes over 250 ms. heimdall no longer writes its
  settings file on a mode change (nothing of it is saved; slow on an SD card)
- The state: heimdall's 2 Hz status from the lab's connection (the shared
  socket, `educal::ingest`, while that is down), its calibration members copied as they are
  (`KEYS`: calibration_mode, noise_source, manual_calibration, channel_lag,
  channel_lag_state, channel_measured, channel_comp, cal_check, lag_shift,
  channel_sample_corr_ppm, ...), to the pages as `{"edu_cal":{state:
  ok|none|old, playback, busy, heimdall:{...}}}` while Educational mode is
  on (at most every 150 ms); a connecting page gets the last one
- The box: a state line (Manual / Automatic · heimdall's calibration state
  · noise source; the running step and its seconds; "measuring" while a
  Measure runs), the Manual and Noise source switches, the steps Measure
  (check_calibration: estimates, applies nothing), Sync samples (the lag
  servo), Calibrate phase, Apply measured (the last measurement; heimdall's
  8092 `apply_calibration` - the 8070 page dropped its button on
  2026-12-17, in this workflow it is step 6), Clear, Scramble lags (part
  D), Restart heimdall; each enabled only when heimdall would take it, its
  title saying why not. A table per channel: the lag (samples behind CH0,
  green when converged), the measured phase and gain against CH0, the
  phase correction in use. Every control drawn from heimdall's state; the
  reply under the table
- The sample alignment (Receivers card, `eduAlDraw`): a row per channel,
  each sample a square, the row offset by the channel's lag; sample 0 of
  each row filled with the channel's colour (heimdall's Phase History
  colours), so the zeros stand in one column when the lags are 0. The view
  zooms out to fit the largest lag (numbers in the squares while they are
  >= 14 px, a band with a mark below 4 px); the rows move smoothly to each
  2 Hz report (a 0.3 s exponential, `eduAlFrame`, 30 frames / s at most,
  only in the mode with the card open)
- Test (`em/t_lab.py`, the real heimdall on the fake librtlsdr, FAKE_LAG
  0,40,-25,90,10, real mouse clicks, 27 checks): the box only in
  Educational, its state line, steps disabled with the noise source off,
  the switch turning heimdall's noise source on, Sync samples running and
  converging (the view slid 30/-19/68/8 -> 0 in ~6 s), Calibrate phase /
  Clear / Measure / Apply measured each seen in heimdall's own status,
  refusals said (unknown action, outside Educational), Restart heimdall
  (a new heimdall, uncalibrated), the phone layout, no page errors. With
  part D merged (33 + 1 checks, the rig on the lag-shift worker's fake
  librtlsdr): Scramble lags shifted 92.9 / 38.6 / 47.4 / 58.8 samples,
  the reply listing them, heimdall's lag monitor kept `channel_lag`
  numeric (it was null after a converged step before), the view followed
  within 0.04, Sync samples brought them to 0.01

**E. The Simulation box** (`EDU_OFFSET:`, `MUSICProcessor::setEduOffset`, page "SIMULATION"; the
Virtual source box until 2026-12-23):
the letter's step 10 - user phase offsets after calibration - plus the
amplitude compensation heimdall leaves out (it measures gains, never
corrects them).
- **The virtual source is gone** (2026-12-23, on the user's word: confusing
  beside the simulated signal, not needed). It put a bearing's steering
  phases on the received noise source - unlike the simulated signal a test
  of the calibration itself. A chosen bearing now comes from Simulated only
- Phase errors, gains: R <- D R D^H after the temporal average (so switching has
  no tail; `covariance_avg_` keeps the receiver's own R), then trace 1
  again; D_i = 10^(-gain_i/20) e^{j phi_i}. Every estimator and the
  covariance grids see it
- One state for every VFO (`g_edu_offset`, a new VFO copies it), not
  persisted or replayed - an experiment starts from none; Educational mode
  off switches it off; refused outside the mode
- Frames with offsets are marked like noise-source frames (`result_noise_`):
  the DoA log, bearing history, map, web mapper, Voice to Text, the
  assistant and the 8081 page skip them (8081 serves them with Debug on, as
  it does noise-source frames); trailer flag 16 says so and the plot reads
  which (amber). The beamformer still steers by
  every frame's peak (as it did by the noise source's): with a simulated
  signal it points at that bearing
- **The simulated signal and its multipath** (2026-12-22; `EduOffset` in
  `music_processor.hpp` has the formulas). Up to 4 paths, each a bearing, a
  level and a phase against the direct path and a coherence rho (1 = an
  echo, 0 = another transmitter). Direct + paths make C = v v^H + sum |g_k|^2
  (1 - rho_k^2) a_k a_k^H, with MUSIC's own steering columns (chirality,
  the array calibration, the array offset). No received sample is used:
  `simulateCovarianceLocked` puts a random sample covariance of SNR x C + I in place of the snapshots'
  (complex Gaussian; Wishart by the Bartlett decomposition, as many degrees
  of freedom as the frame had samples: the scatter of a real estimate for
  M^2 random numbers a frame), so forward-backward averaging, smoothing,
  Sources and Averaging act on it as on a real one. Blocks from heimdall
  still pace it (heimdall must run); the squelch doesn't hold it
  (`eduSimulated()`); a 3D array gets the horizon's steering. The spectrum,
  the audio, the lag graphs and the histograms stay the receiver's
- The command: `on=1;err=0|1;bearing=<deg|none>;sim=0|1;snr=<dB>;phase=..;
  gain=..;paths=<deg>:<dB>:<phase>:<rho>|...`; the state echoes all of it,
  `on` = something is in effect (`activate()`)
- The page box: Signal (Received / Simulated), Bearing
  (in the page's angle convention - `binDoaShown` converts to MUSIC's
  azimuth both ways), SNR, Multipath rows (Add path), Phase errors (a
  switch that keeps the values, an input per channel), Error σ + Random
  (Gaussian, CH0 stays 0), Zero, Correct gains (heimdall's last measured
  gains; disabled without one or on a simulated signal), a state line.
  Every control drawn from `{"edu_offset"}`; the plots show the true
  bearings dashed and say Simulated / Phase errors / Gains corrected
- `em/t_sim.py` (22 checks): one click to a bearing with the squelch shut;
  20 dB on 5 antennas gives 27 dB between the eigenvalues; a second path at
  rho 0 = two large eigenvalues, both bearings found; at rho 1 one
  eigenvalue, not both found; a ULA with 4-element smoothing finds both
  again; never on the 8081 page
- The lesson of the phase errors: random ones smear the simulated bearing;
  on the antennas they move the real one (a calibration error, as the
  letter asks)
- Test (`em/t_e.py`, Python fake, real clicks / keys, 22 checks): the box,
  Simulated at 45 -> MUSIC 45.0 (compass), typed 200 -> 200, a CH2
  error moves it, Zero back, Random, Correct gains disabled without a
  measurement, a bad number refused, flag 16, the 8081 page holding while
  offsets are on (updating without), a second page synced, leaving the
  mode switches it off, refused outside, phone layout, no page errors.
  First run found the compass convention: 45 read 315

**F. ESPRIT, Root-MUSIC, spatial smoothing** (`edu_param.{hpp,cpp}` from
the numerics worker - its header holds the conventions, citations and the
UCA accuracy table; `MUSICProcessor::eduParametricLocked`; trailer flags
32 / 64; `EDU_SMOOTH:`):
- Estimates from MUSIC's R (signal dimension = MUSIC's): ULA - TLS-ESPRIT
  and Root-MUSIC; UCA with 5+ elements and one source per 2 phase modes -
  UCA-ESPRIT (nominal circle: no array calibration). Shown azimuths (the
  array offset added); ULA forward / backward keep their half, Both sends
  each with its mirror (flag 2, drawn faint, in brackets). A root outside
  the unit circle with no real direction: flag 1 clear, drawn hollow,
  "~" in the table. UCA r > 0.3 λ: flag 4, "≈" on the row (worst
  noise-free bias 0.88° at λ/2 spacing, RMSE ~0.6°; 0.06° at 0.3 λ)
- **Root-MUSIC on a UCA or a planar custom array** (2026-12-23; until then
  ULA only, its chip shown but never a marker on a UCA):
  `root_music_fourier` - the null spectrum over MUSIC's own steering as a
  Fourier series in e^(j theta), the roots nearest the unit circle
  (Ruebsamen & Gershman 2009); a custom array's hidden half is left out.
  Radius up to ~1.3 wavelengths (order 32), not for 3D arrays. Checked with
  60 random scenes each (4, 5, 8 elements, 2048 snapshots): 5 elements,
  r 0.425 wavelengths, one source: RMSE 0.26 / 0.020 / 0.002 deg at 0 / 20 /
  40 dB; two 70 deg apart 0.32 / 0.029 / 0.003. 0.4 ms a frame there on x86,
  2.4 ms at the largest radius (Pi estimated 4-6 x)
- A legend chip whose method has no estimate (UCA-ESPRIT with more than one
  source on 5 antennas, ...) is dimmed, the reason its tooltip
  (`eduChipsNa`)
- The page: a marker per source on the polar plot's rim and the linear
  plot's top edge (ESPRIT a violet diamond, Root-MUSIC an orange
  triangle), rows in the table (every source's bearing, the root quality
  in the title), legend chips to hide them
- Spatial smoothing (ULA only, Educational only): `EDU_SMOOTH:<L>` (0 off,
  2..8; persisted and replayed, a new VFO copies it). The average of the
  overlapping L-element subarray covariances (forward-backward too when FB
  average is on), trace 1; Bartlett / Capon / MEM, a MUSIC curve (trailer
  flag 64) and ESPRIT / Root-MUSIC from it, the signal dimension capped at
  L - 1. The eigenvalues, covariance grids and channel phases stay the full
  R's; the operational MUSIC (logger, map, 8081) is never smoothed. The ULA
  tab's "Smoothing" list (Off, M-1 .. 2 elements); the caption says so
- Test (`em/t_f.py`, 17 checks): ULA one source at 20°: ESPRIT 20.04,
  Root-MUSIC 20.03 against MUSIC 20.00; rows, chips, a chip hiding a row;
  two coherent sources at 10° / 40° (one waveform): unsmoothed MUSIC
  peaks at 316 / 7 / 44 (neither within 3° of 10 and 40), smoothing 4: MUSIC 10 / 40,
  ESPRIT 10.01 / 40.03; caption; saved and replayed to a new page; Off;
  `EDU_SMOOTH:1` refused; UCA r 0.425 λ: UCA-ESPRIT 60.7 against MUSIC 60.0,
  marked ≈; no page errors
- The worker's numbers (its tests: 880 + 262 checks, a link test against
  the real MUSICProcessor 56/56, six mutants caught): ULA RMSE at 30 / 10 /
  0 dB, one source, λ/2: ESPRIT 0.002 / 0.016 / 0.053°, Root-MUSIC 0.001 /
  0.012 / 0.044°, MUSIC interpolated 0.12°. Coherent pair 10 / 30° at
  20 dB: MUSIC on R resolves 13 % of seeds, FB averaging alone 98 %,
  smoothing L = 3 or 4 100 %. Cost per frame: ESPRIT 11 µs, Root-MUSIC
  31 µs (x86; Pi estimate under 0.2 ms)


- **2026-12-22 (review):** heimdall's 8070 page lost its manual
  controls, so the lab is the only place manual mode is set; heimdall no
  longer saves it (it starts automatic) and turning Educational mode off
  sends `set_calibration_mode auto` (`educal::leave_educational()`, from the
  `EDU_DOA:0` handler: only when the last status says manual with
  `steps_available`, not plain `--kerberos`, not in a playback; waits up to
  6 s for an action in flight). The buttons are grouped: **Lag** (Sync
  samples, Scramble lags), **Phase** (Calibrate phase full width, Clear,
  Re-apply), then Measure. "Apply measured" became **Re-apply**, enabled
  only when nothing is applied and a measurement exists (it looked dead
  right after Calibrate phase, which already applies it) - with the noise
  source off it toggles the calibration for a with / without comparison.
  Restart heimdall is gone (the relay's `restart` action too); Scramble
  lags gives fresh raw lags. The DoA pane is no longer dimmed and locked
  while heimdall is uncalibrated or calibrating in Educational mode (after
  Clear it greyed out the whole right side, the Receivers card included).
  Test `t_lab.py` 41/41 (Re-apply after Clear with the noise source off,
  no dimming after Clear, groups, no Restart, back to auto on leaving, a
  saved `calibration_mode=manual` ignored, the 8070 page without the
  controls and its `CAL_*` frames inert).

- **2026-12-22 (second review):** the Phase buttons are, top to bottom,
  **Measure Phase** (`EDU_CAL:measure`, heimdall's `measure` step: it
  replaced Measure = `check_calibration`, which stored nothing Apply could
  use), **Measure + Apply Phase Corrections** (`phase`), **Apply Phase
  Corrections** (`apply`; enabled when the last measurement isn't the one
  applied: `measurement.applied`), **Clear**. The two measuring ones need
  the samples in sync. **Scramble samples** (Scramble lags until later that
  day), its slider **Scramble by** (10 .. 10000 samples, a log scale of
  two-digit numbers, `kraken_edu_scr` in this browser) sends
  `EDU_CAL:scramble:<max>`; the reply shows heimdall's `lags`.
  Test `em/t_scr.py` 27/27

**C. The raw-sample statistics** (`edu_stats.{hpp,cpp}` from the numerics
worker - conventions, lag sign, significance in its header;
`edu_stats_service.{hpp,cpp}`; the Receivers card):
- `EDU_STATS:1`: a page wants them for 10 s (the card open, the page
  visible: renewed every 4 s, at once on opening); `EDU_STATS:0` accepted
  as a no-op (another page may still want them). Neither saved nor echoed.
  While wanted and Educational mode is on, the ingest thread copies a
  non-retuning 8091 block ~25 times a second (`FAST_MS`; less often when the
  worker would take over a quarter of a core) for a worker thread, which runs
  `edu_stats::compute` (Lmax 1024, no autocorrelation, no window) and sends
  to every page: each time `{"edu_xc":{n, channels, noise, significance, ms,
  ch:[{lag, peak, phase, l0, c[65]}]}}` (8192 samples; `c` = |c(l)| for
  l = l0 .. l0 + 64, around the integer peak; CH0 `{"lag":0}`; plus the
  whole window's trace `w0, ws, w[]`: the largest |c| of every ws lags from
  w0, in thousandths, <= ~160 points; ~3-4 KB), once
  a second instead from 65536 samples (on this rig 16384) also
  `{"edu_stats":{n, channels, noise, xcorr_lags, significance, ms, ch:[{hist_i,
  hist_q, i:{mean,std,skew,kurt}, q:{...}, clip, lag, peak, phase}]}}`
  (~12 KB). Nothing is kept; a playback's samples count too
- `{"edu_hist":{n, channels, noise, ch:[{lo, mean, std, i, q}]}}`
  (2026-12-22: the histograms came once a second with `edu_stats` and looked
  stuck beside the lag graphs): 10 times a second with `edu_xc`, counted
  over the whole block (up to 65536 samples, not the 8192 of the fast
  correlation); `i[k]` / `q[k]` = the count of byte `lo` + k, only the range
  in use (~4.6 KB at σ 16). `edu_stats` is unchanged (an older page draws
  from it) and feeds the table, kept at 1 / s so its numbers can be read; a
  newer page draws the histograms from it when no `edu_hist` comes (an older
  receiver). The page holds each panel's axes (`eduHistDraw`, `eduHistAx`):
  the byte range moves only when mean +- 4 σ is off by more than 0.4 σ, the
  height rises at once and falls 10 % per update
- **Panels of unequal height** (2026-12-22): at a low gain with the noise
  source off the signal is smaller than one ADC step, and a dongle whose DC
  offset lies between two byte values splits its one tall bar into two half
  ones: 55 - 75 % of the height at σ 0.3 - 0.6, with the same signal (at σ 3
  no difference). The bars and the Q line now each fill the panel by their
  own peak, the clipped bytes (0 / 255) don't set the scale, and the
  Gaussian is drawn as the ADC would count it (its share of each byte, σ
  less the rounding's 1/12), so it matches the bars at any σ
- **Far lags** (a scramble goes to 10000): on the noise source the
  once-a-second pass searches +-12000 samples; a channel beyond ~960 is
  then correlated as a pair with CH0 over the samples they share at that
  lag (`correlate()`, `center`), so its peak is as sharp and its graph as
  fast as a near one's, and it is followed while it moves (858 samples / s)
- The card, top to bottom (Carl, 2026-12-21): Sample alignment; the lag
  graphs (one per channel, as heimdall's Cross-Correlation graphs: |c| from
  lag 0 to the peak with a margin of 16 lags or a quarter of the distance,
  the peak's lag dashed, its title the lag and |c|, the 1/√N chance line;
  see *The lag graphs' zoom*); Phase vs CH0
  (moved from the DoA panel: the lowest VFO's phasors and 30 s history);
  Histograms (a panel per channel: I bars, Q line, the Gaussian of the same
  mean and spread, σ); the table (lag, |c|, phase, σ I / Q, skew,
  kurtosis, clipped share). These are the letter's steps 2, 3 and 5: lag,
  phase and gain estimated from the samples without applying anything -
  heimdall's Measure (check_calibration) only reports a drift verdict, and
  its stored measurement is phase-only
- **The expected phases** (the rings, the marks at the history's right end)
  only where MUSIC's bearing means something (2026-12-23): hidden on
  noise-source frames - calibrated, every channel is at 0 deg, which fits no
  bearing of a UCA, so the peak and with it the marks jumped about - and
  when the channels' mean coherence is under 0.2 (no signal; ~-6 dB SNR)
- **The lag graphs' zoom** (2026-12-22, was a fixed +-32 around the peak at
  10 / s; heimdall's page runs at 20 / s): the window eases to lag 0 .. peak
  (out 0.12 s, in 0.3 s), and between two data frames the trace glides from
  the drawn to the new lag (0.05 s), drawn at the screen's rate
  (`eduXcFrame`). Only noise-source peaks move it once there was one: the
  antennas' narrow signals correlate at many lags. The receiver keeps the
  same window, a little wider and slower (`Window`), and correlates the
  whole +-12000 for each frame while a channel is far (3.9 ms on x86, 1.1
  near). Measured (`em/t_zoom.py`, 11 checks): 24.5 frames / s, drawn at
  ~56 / s, the peak never outside the window
- The sample alignment: row i at -lag (a channel L samples behind sits L to
  the left), so the numbers line up in columns once the lags are 0. Always
  zoomed in - squares as wide as their numbers (6 on a phone, ~18 on a
  desktop) - so a far channel shows its sample numbers (e.g. 856 .. 880) and
  an arrow beside the row toward its sample 0; sample 0 filled in the
  channel's colour, CH0's 0 column dashed. The targets: the fast peaks
  (`edu_xc`, ~25 / s) on the noise source with a clear peak (|c| > 0.05 and
  8 / √N), else heimdall's `channel_lag`; the drawn position eases to them
  (0.15 s). Removed on Carl's word (2026-12-21): the squares coloured by
  the raw I values (blue / amber) and the autocorrelation graph - both
  added in the first build of part C, "not useful and annoying"; the
  zoom-out to fit the largest lag; the one-plot cross-correlation
- Correct gains (part E) takes its gains from heimdall's live
  `channel_measured` (FFT graphs on), else from these statistics on the
  noise source (rms ratio against CH0). heimdall's `measurement.channels`
  and `channel_comp` are CORRECTIONS (phase = -arg), its live
  `channel_measured` is the channel's OWN gain and phase (measured
  2026-12-23, `em/t_sign.py`: gains set to +2 / -1 / +1 / -2 dB read +2.00 /
  -1.03 / +1.00 / -2.00, phases as set). The page took it for a correction
  too: it only exists for a moment after a phase step, and a Correct gains
  clicked just then doubled the gains instead of removing them. The lab table
  shows the channel's own phase and gain, and no dB from the phase-only
  stored measurement
- Tests: `em/t_c.py` (rig, FAKE_LAG 0,40,-25,90,10, 27 checks; the
  histograms: 40 updates in 4 s, the largest gap 111 ms, every channel's
  counts = N, no axis change in 4 s, σ within 3 % of the table's, drawn from
  `edu_stats` without `edu_hist`):
  statistics arrive with the card open; antennas: |kurtosis| < 0.06,
  nothing clipped; noise source: the statistics' lags 40 / -25 / 90 / 10
  equal heimdall's `channel_lag`, |c| 0.99; the lag graphs: 29 updates in
  3 s, the largest gap 105 ms, 4 graphs, each window around its peak, the
  peaks at heimdall's lags; the alignment's targets = those peaks; during
  Sync samples (sampled every 50 ms) the largest step 2.9 samples; Phase vs
  CH0 drawn in the card and gone from the DoA panel; no autocorrelation;
  after Sync + Calibrate phase the lags 0.01 and the peaks' phases 0;
  closing the card stops them after the request runs out, opening brings
  them at once; Coherent mode none; a bad value rejected; phone layout.
  `em/t_g.py` (rig with per-device noise-source gains 0 / +3 / -2 / +1 /
  -4 dB - FAKE_NS_GAIN_DB, added to the scratch fake librtlsdr; 12 checks):
  σ ratios +2.94 / -2.07 / +0.95 / -3.97 dB; R's diagonal spread 6.9 dB
  uncorrected, 0.02 dB with Correct gains; after Calibrate phase the lab
  table reads CH1 -137.5° (heimdall's correction +137.5°) with no dB
- Cost, only while a page has the card open in Educational mode: the fast
  pass 1.2 ms per 5 x 8192 block on x86 (3 % of a core at 25 / s; ~10 %
  while a channel is far), the histograms 0.17 ms per 5 x 65536 (0.2 % at 10 / s), the
  full one 7.8 ms per 5 x 65536 once a second. Pi 4 estimated (not
  measured) 4-6 x: roughly 15 % + 3-5 % of a core, far lags at the worker's
  cap of a quarter

## Sizes (Carl, 2026-12-19: "The lower graphs are too small. I think we should be able to adjust the size of the DoA graph, and increase the font sizes. The DoA graph could be much smaller by default")

Then: "Now the DoA graph is too small. It could probably be placed side by
side with the XY plot and method text table at the same height of the two."
and "the size slider, should just be a divider that can be dragged. On
mobile, everything will just be stacked on top of each other".

- Card layout (`.doa-main`, a grid): the legend chips (`.edu-top`) over
  the DoA plot and its MUSIC line (`.doa-left`) | a divider (`.edu-div`) |
  the curves over angle and the table (`.edu-side`; the curves'
  canvas is `flex:1 1 0`, so it fills the height the square plot sets);
  under them the eigenvalues and the phases (`.edu`). Coherent mode's card
  is unchanged (the wrappers are plain blocks)
- The divider: drag (pointer capture) or Left / Right arrows (20 px); its
  position is the plot's width, `--edu-dp`, 340 px by default, 160 - 900,
  one value for every VFO's card, saved per browser (localStorage
  `kraken_edu_dp`). The curves keep at least 260 px (`EDU_SIDE_MIN`; CSS
  `min(var(--edu-dp), 100% - 270px)`)
- A card narrower than 600 px (container query; a phone) stacks
  everything: the plot at the card's width, the curves 220 px high, the
  table, the eigenvalues, the phasor and the history (it wraps under the
  phasor)
- On a plot drawn below 250 px its labels are scaled up (`PolarPlot.fk`,
  at most 1.6x; Educational only)
- Sizes: eigenvalues 84 px high, the phasor diagram 190 x 190, the history
  190 high; graph labels `EDU_FONT` 11 px, the table 13 px, captions and
  legend chips 12 px
- Found on the way: `drawBg` cleared the canvas in the 250-unit transform,
  so a plot drawn below 250 px (also Coherent mode in a narrow pane) never
  erased its right / bottom strip and the labels there smeared; it now
  clears in device pixels
- Tests (job 9b1c532d `em/t_ph.py`, 22 checks): default 340 px, side by
  side top-aligned with the curves + table as tall as the plot column,
  divider drag -120 px and far right (stops with the curves at 260 px),
  the width kept over a reload, the arrow key, the phone stacked with no
  overflow and no divider, no page errors; `em/t_em.py` 35 checks

## Channel phases (Carl, 2026-12-19: "show the phases of each channel in a graph, or graphs")

- **Receiver** (`edu_doa::channel_phases`, called in
  `updateEducationalLocked` right after `spectra`): from the same
  R = V diag(lambda) V^H, each channel's phase against element 0,
  arg R[i,0] (= arg E[x_i x_0*], degrees), its coherence |R[i,0]| /
  sqrt(R[i,i] R[0,0]), and the **expected** phase arg(a_i a_0*) of the
  steering column MUSIC peaks at (the least energy in the noise subspace -
  the M - signal_dim smallest eigenvalues - over B = V^H S; every column, so
  2D for a 3D array; a ULA's mirror column gives the same phases). R is
  MUSIC's: forward-backward averaged (ULA), trace-normalised, temporally
  averaged. Sent as flag bit 1 of the trailer: phase[M], coherence[M],
  expected[M] after MEM (NATIVE_APP_API.md 5.4). Cost: M^2 per frame plus
  one pass over B (M x N) - small beside `spectra`
- **Page**, at the end of each VFO's panel, caption "Phase vs CH0 · ○
  expected": a **phasor diagram** (one arrow per channel at its phase, its
  length the coherence, a ring on the rim at the expected phase; 0° right,
  counter-clockwise) and a **history** (each channel's phase over the last
  `EDU_PH_SEC` = 30 s as dots, fainter at low coherence; the expected
  phase as a tick on the right edge; `eduPh`, filled per frame by
  `eduPhPush`, reset when the element count changes). Channel colours are
  heimdall's Phase History ones (hue = channel x 60: CH1 yellow, CH2 green,
  CH3 cyan, CH4 blue; `eduChCol`)
- What it teaches: one plane wave puts every arrow on its ring with length
  ~1; a second source, multipath or low SNR shortens the arrows and pulls
  them off the rings; noise alone gives short arrows that wander in the
  history; a calibration error shows as a fixed offset between an arrow
  and its ring on every bearing
- Tests (job 9b1c532d, scratch `em/num/t_phases.cpp`, `em/t_ph.py`): the
  numbers against R computed directly (one wave high / low SNR, two waves,
  noise only, degenerate inputs: 0 failed); on the rig (433.9 MHz, UCA
  0.294 m) one strong signal gave measured within 0.4° of expected and
  coherence 0.98; a weak signal plus a second one coherence 0.22 - 0.65 and
  phases up to 17° off; the graphs drawn, the phone fits, no page errors

## The estimators (one covariance, one eigendecomposition)

`edu_doa::spectra(lambda, V, S, ...)` with R = V diag(lambda) V^H, MUSIC's
own eigendecomposition (`eigensolver_`, or the one `publishFromCovariance`
makes), and S = MUSIC's steering vectors:

| | P(a) | from the eigendecomposition |
|---|---|---|
| Bartlett (delay-and-sum) | a^H R a | sum_i lambda_i \|v_i^H a\|^2 |
| Capon / MVDR | 1 / (a^H R^-1 a) | 1 / sum_i \|v_i^H a\|^2 / lambda_i |
| MEM (Burg maximum entropy) | 1 / \|e1^H R^-1 a\|^2 | 1 / \|sum_i v_i[0] (v_i^H a) / lambda_i\|^2 |
| MUSIC (unchanged) | 1 / \|E_n^H a\|^2 | the M - k smallest eigenvectors |

- One product B = V^H S (M x N) gives all three; R^-1 = V diag(1/lambda)
  V^H as the brief asked - no second factorisation. e1 = the reference
  element ANT0 (element 0): row 0 of R^-1 is sum_i v_i[0] v_i^H / lambda_i
- **R is MUSIC's, exactly** (written down as asked): the frame's sample
  covariance, forward-backward averaged when that is on (ULA only),
  trace-normalised, temporally averaged with `MUSIC_COVARIANCE_ALPHA`, plus
  MUSIC's 1e-12 diagonal loading (`computeCorrelationMatrixOptimized`). The
  Digital squelch's frames: the talker covariance `publishFromCovariance`
  gets, as is. So the eigenvalues sum to ~1 and the extras see the same
  averaging, snapshots and loading as MUSIC
- Eigenvalues are floored at `EIG_FLOOR` 1e-15 x trace (a guard against
  rounding to <= 0 only - the 1e-12 loading is above it), a Capon / MEM
  denominator at `DYN_FLOOR` 1e-15 of its largest (150 dB; a MEM null would
  be an infinite peak). No extra diagonal loading: Capon shows the
  covariance as MUSIC sees it (see Knobs)
- **Normalisation of a**: MUSIC's steering columns have unit norm (1 /
  sqrt(M) per element; the array calibration changes positions and delays,
  never the modulus), so a different normalisation would only scale each
  spectrum by a constant. The page normalises each to its own peak; the
  wire carries the raw linear values
- The same output transforms as MUSIC: `applyOutputTransformsTo` (the
  half-plane mask - ULA / custom Direction - and the array offset's
  whole-bin rotation) on each of the three. The sub-bin residual is the
  same for all four (the page's peaks are the bins' parabola, as
  PolarPlot's)
- **The publish hold**: the extras are computed right after MUSIC's
  `applyOutputTransforms()` - after the hold's early return - so a held
  frame (FFT squelch closed with beamforming, Digital squelch) keeps the
  last published extras with the last published MUSIC. `publishFromCovariance`
  (the Digital squelch's DoA) computes them from its R as well
- **3D custom arrays** (azimuth x elevation MUSIC): the extras are computed
  on the same 2D grid (`steering_vectors_2d_`, 360 x 181) and each azimuth
  takes the maximum over elevation - the projection MUSIC's azimuth spectrum
  is (`marginalizeSpectrums`), so the four curves are the same kind of cut.
  The horizon cut would be cheaper (see Cost) but would compare a cut with
  a projection. Flag bit 0 of the trailer; the caption says "3D: max over
  elevation"
- Zero cost when off: `updateEducationalLocked` returns after one relaxed
  atomic load (and frees the buffers once after a switch-off);
  `build_multi_doa_message` loads the flag once per VFO and appends
  nothing

## Knobs (what exists, what was chosen)

Seen in the MUSIC DoA box: Sources (`MUSIC_SIGNAL_SOURCES`, 1 .. M-1 or
Auto), Averaging (`MUSIC_COVARIANCE_ALPHA`), Snapshots / snapshot length,
FB average (ULA), Direction (ULA / custom), the array offset. All of them
act on R or on the output, so they apply to all four methods alike - which
is what a lesson wants (more averaging, fewer snapshots, the wrong number
of sources). Sources only changes MUSIC (and the eigenvalue bars' shading).
No new knob: the beamformer's `MVDR_DIAGONAL_LOADING` (0.5 of the mean
eigenvalue by default) belongs to the beamformer and would make Capon look
like Bartlett; a Capon loading slider would be cheap (lambda_i + delta in
the same loop) but the brief allowed it only "at most" - left out, noted
as an option.

## Protocol

- `EDU_DOA:0|1` (ControlHandler, uWS thread; `CommandRejected` otherwise),
  persisted / echoed / replayed. `system_status.edu_doa` (bool)
- The type 3 frame's **trailer** (`NATIVE_APP_API.md` 5.4), only while the
  mode is on and only for VFOs with extras: u32 0x31554445 "EDU1" | u32
  count | per VFO: u32 id | u32 n | u8 M | u8 topology (0 UCA, 1 ULA, 2
  custom) | u8 half-plane (0 both, 1 forward, 2 backward) | u8 flags (1 =
  3D, 2 phases follow, 4 noise-source frame, 8 covariance follows, 16 Simulation box in effect (simulated signal, phase errors, gains), 32 estimates follow, 64 smoothed MUSIC follows) | i8 signal dimension | i8 auto estimate (-1 = set) | u16 0 | f32
  offset | f32 eigenvalues[M] (largest first) | f32 Bartlett[n] | f32
  Capon[n] | f32 MEM[n] (linear) [| flag 2: f32 phase[M], coherence[M],
  expected[M]]. Then, when an entry has flag 8, 32 or 64: u32 0x31584445
  "EDX1" | u32 count | per VFO: u32 id | u32 bytes | [flag 8: f32 R[M*M]
  re, im, row-major] [flag 32: the estimates] [flag 64: L, smoothed MUSIC]
  (NATIVE_APP_API.md has the bytes). ~4.4 KB per VFO at 5 frames / s
- Why EDX1 (review, 2026-12-21): the first build wrote those payloads inside
  each EDU1 entry; a page from before them walks the entries knowing only
  flag 2's payload, so with two VFOs it read the second entry from the
  first's R. In a block after the entries, an older page stops before it
- Why a trailer and not a new message type: the page's binary dispatch
  falls through to the type 0 FFT parser for an unknown type (an older page
  in an open tab would draw a new type as a spectrum), and a per-VFO tail
  would shift an older page's next VFO block. After the last block, a reader
  that stops after `decimator_count` blocks (every page so far, the
  documented format) never sees it. Free type numbers anyway: 2, 5, 13+ (0,
  1, 3, 4, 6, 7, 8, 9, 10, 11, 12 are taken)
- Older page on a newer receiver: ignores the trailer, ignores the
  `EDU_DOA` sync_cmd and the `edu_doa` key. Newer page on an older
  receiver: no `edu_doa` key in `system_status` - the Mode selector's
  Educational is greyed ("needs a newer kraken_doa") and choosing it does
  nothing (a stale `EDU_DOA:1` would be echoed as any unknown command, but
  no trailer comes, so the plots would stay MUSIC-only)
- Page: `eduScan` skips the frame's VFO blocks and reads the trailer before
  the blocks are applied, so `PolarPlot.updateData(spectrum, res, edu)`
  gets the extras of the same frame (the bearing history's replay calls
  `updateData` without them, so a past moment never shows today's extras).
  State used by the plots (`eduOn`, `eduHidden`) is in the globals block

## Page rules followed

- No explanations on the controls: the "Educational" row's `?` tip (MUSIC
  DoA box, in the mode only; until 2026-12-17 the switch's) says what each
  method is and what to look for; the legend chips, the plots and the table
  headers have `title`s. No emoji; no browser dialogs
- Colours: the panel's CSS uses tokens only (`theme_palette.py --check`
  OK); the canvases use the tokens' hexes (s0 well, l1 grid, t6 labels, t2 /
  l4 the eigenvalue bars). The four curves are **data colours** (not
  palette, *theme.md*): Bartlett #c58a00, Capon #4a8fe0, MEM #25a07a, MUSIC
  #c55553 (the plot's own MUSIC colour), with dash patterns (long dash,
  solid, dotted, thick solid) so they are told apart without colour.
  Contrast (scratch colours.py): on the plot well (--s3 #171c23) 5.7 / 5.1
  / 5.2 / 3.9, on the panel (--s2) 6.1 / 5.5 / 5.6 / 4.2, on white 3.0 /
  3.3 / 3.3 / 4.4 - they read on a light background too, though the page
  has one (dark) look: its canvases are drawn in fixed colours
  (*theme.md*, "Not a light theme for the page"), so a light system
  preference changes nothing here. Colour-blind (Machado 2009,
  deuteranopia): MEM / MUSIC are the closest pair (OKLab 0.057) - the dots
  vs the thick solid line keep them apart
- Phone width: the panel stacks under the plot, the canvases take the
  card's width, the table's cells don't wrap and fit 390 px. Desktop: the
  plot's container-query size leaves 450 px for the panel
  (`body.edu-on .doa-display .dp`)

- Computed for every MUSIC result (the DSP thread, under MUSIC's lock: ~8 a
  second per VFO in the end-to-end test), sent at the type 3 rate (5 Hz).
  MUSIC's block and the extras are read by two locked calls, so in a rare
  frame they are one MUSIC update apart - invisible on a display, and why
  the page takes the extras' peaks from their own curves

## Cost

`edu_doa::spectra` against MUSIC's own noise-subspace step on the same grid
(scratch `bench_edu.cpp`, i7-11800H, `-O3 -march=native`, measured at a load
average of ~100 on 16 threads - other workers' builds - so upper bounds; an
earlier run at load ~34 gave about half):

| M | grid | extras / frame | MUSIC's step / frame |
|---|---|---|---|
| 2 | 360 (azimuth) | 17 us | 7 us |
| 5 | 360 | 32 us | 12 us |
| 8 | 360 | 59 us | 36 us |
| 2 | 360 x 181 (3D custom) | 3.4 ms | 1.6 ms |
| 5 | 360 x 181 | 8.5 ms | 4.6 ms |
| 8 | 360 x 181 | 11.2 ms | 9.1 ms |

- At ~8 MUSIC results a second per VFO: an azimuth array costs ~0.03 % of
  an x86 core per VFO; a Pi 4 (not measured: estimated 5-10x slower per
  core for complex double products - Cortex-A72, 2-wide NEON doubles) ~0.1-
  0.5 %. Negligible
- A **3D custom array** is the exception: ~7 % of an x86 core per VFO, a Pi
  4 estimated at roughly a third to two thirds of a core per VFO (MUSIC's
  own 2D grid costs about half that again). Levers if it matters: compute
  the 3D extras only at the send rate (5 of the ~8 a second), or on the
  horizon row only (1/181 of the work, but then a cut, not MUSIC's
  projection). Not done: the mode is an opt-in display for a lesson, and 3D
  arrays are rare; Carl to decide
- Off: one relaxed atomic load per MUSIC result and per VFO per type 3
  frame. The end-to-end test counts calls with a gdb `dprintf` on
  `edu_doa::spectra`: 0 in 10 s with the mode off (before it was ever on,
  and again after a page switched it off), 80 in 10 s with it on

## Tests (2026-12-17, the job's scratch folder `wb/`; not in the repo)

- **Numeric** (`numtest/`: `test_edu.cpp` links the real
  `music_processor.cpp` + `edu_doa.cpp`; `cases.py` is an independent numpy
  implementation - its own steering vectors from the geometry, R^-1 by
  `np.linalg.inv`, MEM from row 0 of R^-1, its own mask / offset / 3D
  projection): 39 cases - 12 named ones (UCA 5 / 8: one source, two at
  25 and 40 deg, a coherent pair, Auto sources; ULA 4 / 5: both / forward
  with an offset / backward; 2D and 3D custom arrays), 24 random Wishart
  covariances across topologies and M = 2..8, 3 cases from IQ through `processDecimatedIQ` (R from the frame's
  tap). Each known-covariance case also calls `edu_doa::spectra` with a
  phase-rotated eigenbasis. Tolerance 1e-3 dB below each curve's own peak;
  worst differences 4e-12 (MUSIC), 3e-14 (Bartlett), 3e-13 (Capon), 6e-12
  (MEM) dB. **Mutants** (9, each must fail the suite): Capon with lambda
  for 1/lambda, MEM on ANT1, MEM without the inverse, MEM's reference row
  conjugated, Bartlett with 1/lambda, V^T for V^H, a 1e-3 eigenvalue
  floor (hidden loading), no output transforms on the extras, 3D mean for
  max - all 9 caught. The conjugated row survived the first version: Eigen
  returns eigenvectors with a real first element, so conj(v_i[0]) =
  v_i[0]; the phase-rotated basis catches it
- **End to end** (`e2e/run_edu.py`): a fake heimdall (a coherent 5-element
  UCA, r 294 mm, 433.9 MHz, receiver noise 6 per I/Q; sources are
  independent 20 kHz noise bands at the VFO, +100 kHz) -> the TEST
  receiver under gdb -> a WebSocket client and two headless Chromium pages.
  39 checks, all pass. Measured (Sources = 1 for one source, 2 for pairs;
  medians over 50-75 frames; "dip" = the deepest point between the two
  peaks below the weaker peak):

| scene (eigenvalues 2 / 3 below the largest) | Bartlett | Capon | MEM | MUSIC |
|---|---|---|---|---|
| one source at 30 (-34 / -34 dB) | 30.0, -3 dB width 48.6 | 30.0, 1.0 | 30.0, 0.2 | 30.0, 0.2 |
| 0 / 25, amplitude 20 (-7 / -37 dB) | one lobe at 12.5 | 0.1 / 24.9, dip 12 dB | 0.0 / 25.0, 33 dB | 0.0 / 25.0, 34 dB |
| 0 / 40, amplitude 20 (-3 / -36 dB) | one lobe at 20.1 | 0.0 / 40.0, 21 dB | 0.0 / 40.0, 40 dB | 0.0 / 40.0, 43 dB |
| 0 / 25, amplitude 6 (-8 / -26 dB) | one lobe at 12.4 | 1.0 / 24.0, 3 dB | 0.0 / 24.8, 26 dB (96 % of frames) | 0.0 / 25.0, 29 dB |
| 0 / 40, amplitude 6 (-3 / -25 dB) | one lobe at 20.1 | 0.1 / 39.9, 11 dB | 0.0 / 39.9, 32 dB (97 %) | 0.0 / 40.0, 38 dB |

  This UCA's Bartlett lobe is ~49 deg wide at -3 dB (r / lambda = 0.43),
  so neither pair separates; Capon separates both, with a shallow dip at
  25 deg and the lower SNR, and pulls its peaks ~1 deg towards each other
  there; MEM and MUSIC separate both with deep nulls (MEM showed a single
  lobe in 3-4 % of the frames at the lower SNR). The page's table on the 0 / 40 pair (Compass
  convention, 360 - azimuth): Bartlett 340.4 deg, -3 dB width 80.7 deg (the
  merged lobe); Capon 0.0 / 2.0; MEM 0.0 / 0.3; MUSIC 0.0 / 0.3, each with
  the other source as the next peak at 320 deg
- The same run checks: no trailer and no computation while off; the
  trailer's fields; `EDU_DOA:2` refused; the legend hides / restores a
  method (localStorage); a second page at phone width (390 px, the
  comparison fits the card) follows a switch clicked on the first, both
  ways; the setting survives a receiver restart (file, replay,
  system_status, a new page); main's page on the new receiver with the
  trailer on draws its plot with no errors; the new page given a
  system_status without `edu_doa` says "an older kraken_doa"; no page
  errors. Screenshots: dark desktop, phone, the emulated light preference
  (identical: the page has one look), Bartlett hidden, mode off, the old
  page
- Not run: a Pi (no measurement there, estimates above), real hardware
  (another worker had the bench), MinGW / zig syntax checks (neither is
  installed on the dev machine; the change adds no platform code), a real
  older receiver build (simulated through the page's status handler)
