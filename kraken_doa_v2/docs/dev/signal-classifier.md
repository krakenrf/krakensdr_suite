# Signal ID: the signal classifier (`SIGCLASS:`, `{"sigclass"}`)

Not loaded automatically. *Italic* topic names refer to the other files in
this folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`).

With **Signal ID** on, kraken_doa labels every signal in the live spectrum
with its type ("DMR", "POCSAG", "NFM voice", "LoRa", "ADS-B", "DAB" ... the
classes of the model) at a few percent of one core. The core (detection,
features, a small MLP per view, the tracker) is `include/sigclass/sigclass.hpp`
+ `src/sigclass/`; the runtime around it is `src/sigclass_service.cpp`
(`include/sigclass_service.hpp`, namespace `sigsvc`); the page's part is
kraken_doa.html "SIGNAL ID".

## Core

`include/sigclass/sigclass.hpp` (the only public header), `src/sigclass/`:
`analyzer.cpp` (the pipeline), `channelizer.cpp` (front end + views),
`detector.cpp`, `features.cpp`, `model.cpp`, `tracker.cpp`. C++20 + pffft,
no other dependency; the same code runs in kraken_doa and in
`tools/sigclass_tool.cpp` (training features = runtime features).

- **Front end**: one 0.5 s snapshot (1.2 M samples, uint8 -> (u - 127.5) /
  127.5, mean removed). Overlap-save blocks of LONG_N = 120000 (50 ms,
  2^6 x 3 x 5^4) with 2000 samples of reach each side; their Hann-windowed
  FFTs give the fine PSD (20 Hz bins) and are reused by the views. A short
  spectrogram (1024-point frames, hop 512 = `Config::spectrogram_hop`,
  427 us) for duty, max-hold and bursts
- **Detector** (`detector.cpp`, its header comment has the full rule list):
  base bins of 160 Hz; a frequency-dependent noise floor (low percentile per
  30-bin cell, bridged across signal cells, level-corrected); continuous
  detection at 1 + Z sigma (Z 6) over box widths 1-64 bins, regions split at
  deep valleys, AM / comb / FSK-tone merges, a narrow strong peak on a wide
  region split off; bursts the mean misses from the short spectrogram (box
  widths 1-256 short bins, Gamma thresholds, family-wise false-alarm rate
  0.01); then (2026-11-20, from the training data and the debug playback):
  - pieces of one burst signal: a bursty detection inside a bursty one >= 4x
    wider and within 3 dB of its max-hold is dropped (ADS-B / DME / UAT
    pulse spectra found piecewise)
  - burst splatter: a detection >= 6 dB weaker (max-hold), <= half as wide,
    within 3 widths (30-150 kHz) of a burst's band, whose short-frame power
    correlates > 0.6 with it - or a "continuous" one under 1 dB SNR and >= 20
    dB under the burst - is part of the burst (an OOK device's keying
    sidebands: ism-six-devices went from 16 to 11 tracks, the keying pieces
    of the Acurite / EV1527 devices)
  - wide signals: under a detection >= 0.6 fs or a band-filling one, narrow
    continuous lines go when there are >= 3 of them or they are < 6 dB, wider
    continuous bumps < 3 dB go; under a band-filling one also anything < 10
    dB and bursty lines (DVB-T continual pilots fade with SFN echoes; the
    echoes ripple the spectrum by 6-8 dB). Before: a DVB-T capture gave 32
    pilot detections of 60 Hz and NO wide one (the band-fill detection has
    peak 0 dB and the max_candidates cut dropped it - now it sorts first)
  - band-fill test (when nothing covers >= 0.6 fs): autocorrelation of the
    PSD with the detections replaced by the floor, lags 25 us - 2.5 ms (was 8
    us: an uneven real floor correlates smoothly at 8-13 us), corr >
    `band_fill_corr` 0.012 AND a peak >= `band_fill_prominence` 4 x the
    median of the lags within +-25 % of it. Real captures: a 2.4 MS/s
    HackRF / heimdall FM capture had 6 / 1 false fills in 6 / 8 snapshots
    (corr 0.013-0.019 at lag 20-29, prominence 1.5-3.4), now 0; real DVB-T
    (522 MHz) corr 0.045 at 2150 samples, prominence 30. Also a fill: >= 10
    narrow lines (>= 6 dB) spread over >= 0.94 x half the band, or on one
    regular spacing >= 5 kHz (a TV signal's line-rate comb; then every
    piece narrower than 50 kHz under it goes: analog TV from 27 tracks to 1)
  - (phase 3, from the real recordings) a burst hump around a continuous
    detection >= 3 dB stronger and at most 10x narrower than the hump is
    dropped: a 2.7 dB pedestal beside a real DMR channel came out as a 42 kHz
    "burst" that the tracker then merged the channel into ("AIS")
  - IQ image (2026-11-21, after the failure analysis): the tuner's gain /
    phase imbalance puts eps x conj(x(-f)) at f, 25-40 dB under the signal at
    -f; the image carries that signal's modulation and the model named it by
    its class (in the training data the largest group of confident wrong
    labels). A detection >= 20 kHz from the centre whose MIRRORED band (-f, its
    own width) holds >= 15 dB more power than its own band in the fine PSD is
    a candidate (was: the mirror of a detection >= 15 dB stronger in mean SNR,
    +-0.5 x its bandwidth - that missed the images of a strong signal's pilot
    lines, denser than its mean, and took a real P25 control channel 1.5 kHz
    off the mirror of a voice channel 27.7 dB stronger). The analyzer then
    confirms it: the candidate's view at f and the view at exactly -f (mirrored
    fine bins, same view), the samples where the mirrored side is on (>= 0.1 x
    its 90th-percentile power), the projection of the candidate's view onto
    conj(the mirrored view) = the image's energy; an image when that holds >=
    `Config::image_share` 0.1 of the view's energy over its noise (on the
    composer's IQ imbalance up to 0.5 dB / 3 deg: images median share ~1.0;
    independent signals at a mirror 0.002-0.01; the real control channel
    0.000 - kept, p25p1 1.00 with 8 hits). Candidates in views 2-3 (wider than
    43 kHz) go without the test, as before: a wide view holds other signals,
    whose energy hides the image's share. Image candidates do not count
    against `max_candidates` (the analyzer drops the confirmed ones, then
    cuts: otherwise busy captures lost real detections to image slots).
    Synthetic regression set (below): detections at a truth's mirror band
    1357 -> 820, false labels there 61 -> 30; `SIGCLASS_DEBUG_IMAGE=1` prints
    each candidate's share
  - an irregular comb of >= 10 lines forces the band-fill test only on its
    prominence (>= 4), no longer unconditionally; a regular comb (a TV line
    comb) still forces it. A real trunked-radio site (own heimdall capture,
    30-38 carriers / spurs over 2.25 MHz, prominence 1.4-2.5) had become one
    band-filling "DVB-T2" track that swallowed its P25 channels; synthetic
    OFDM combs that need the forced path have prominence 9-16
  - (phase 4) >= 16 bursty pieces <= 60 kHz wide spread over >= 0.6 fs
    (and nothing wide) run the band-fill test with the pieces' power KEPT
    (they are the signal) and a prominence >= 5: a lightly loaded LTE / NR
    carrier (own 768 / 875 MHz captures: 29-114 pieces a snapshot, before
    nothing but `none` pieces) becomes one band-filling detection
    (prominence 5-10 at the OFDM symbol lag); an SSR 1030 band reached 4.5,
    the busy LoRa band 2.8
  - limits: a crowded HF band merges into 100-500 kHz regions; a real LTE
    carrier at low load (own 768 MHz capture) comes out as a 930 kHz burst
    plus dozens of 16-23 kHz resource-block pieces and no fill (the
    floor-replaced residual holds too little of it); with sub-LSB noise
    (own captures, 0.6 LSB) RTL spur lines 1-6 dB near the band edge are
    detected (`none` for the model)
- **Views**: 0..3 at fs / 100, 25, 5, 1 (24 k / 96 k / 480 k / 2.4 MS/s),
  the smallest with rate >= bw / 0.45. Overlap-save channelizer: per long
  block the view's M = LONG_N / D bins x a zero-phase Kaiser low-pass (flat
  to 0.4 x the view rate, >= 60 dB from 0.5 x), an M-point inverse FFT,
  the block's mixer phase restored. Measured by the core's author: passband
  +0.01 dB to 0.39 x the view rate, out-of-view tones -89 / -106 / -132 dB
  (views 0 / 1 / 2). View 3 (no decimation) mixes by a block of exact table
  phasors x the block's start phasor (vectorised; was a table lookup per
  sample: 1.85 -> 1.25 ms per wide signal)
- **Second look in view 0** (`analyzer.cpp`, 2026-11-21): the trainer keeps
  a class in a view only with >= 100 examples there, so view 1's model (96
  kHz) has no 12.5 kHz class at all (DMR, P25, P25 Phase 2, NXDN, YSF,
  D-STAR, MPT1327, NFM voice: 46-96 view-1 examples each); a narrow channel
  measured a little wider than view 0's 10.8 kHz (a shoulder of its own
  transmitter, a neighbour 12.5 kHz away, a strong signal's skirt, a low-SNR
  width) cannot be named there. A view-1 detection at most
  `Config::second_view_max_hz` 40 kHz wide is therefore also cut and
  classified in view 0, its width clamped to view 0's 10.8 kHz (as view 0
  would have seen it: the meta features and the symbol group's channel filter
  take the channel's core), unless view 1 is already >= `second_view_skip_p`
  0.99 sure. View 0's answer is taken when its class is one view 1's model
  does not have (a class native to view 1 - TETRA, AIS, VDL2, pagers, wide
  FSK - cannot be taken from it, and the generic classes exist in both), >=
  `second_view_min_p` 0.5 and more probable than view 1's best. The
  detection then reports view 0 and view 0's probabilities (the tracker's
  evidence per view and the service's `class_info(view, best)` stay
  consistent) and keeps its band. Off when the caller takes the features
  (training rows stay those of the detection's own view) and for models
  without views 0 and 1. Synthetic regression set: +23 signals right (p25p2
  +4, nxdn, ysf, aprs, acars, am, ssb, wildlife +2 each ...), no class lost;
  cost: a second pass is a view-0 feature pass (~1.5 ms here): a busy own
  capture (142.3 MHz, 32 signals) 88-90 -> 98 ms a snapshot (5 second
  passes), one narrow or one wide signal unchanged (21.6 / 29.7 ms);
  40 kHz beat 20 kHz (+12), the clamp +3; on its crowded scenes 19.5 % of
  the detections (31 % before the 0.99 skip, which lost no takes) take the
  second pass, 0.27 % take its answer. `Analyzer::Timing::second_view` / `second_view_taken`;
  `sigclass_tool classify` adds `"second_view": [passes, taken]` per
  snapshot; `SIGCLASS_DEBUG_SV=1` prints each second look
- **Features** (`features.cpp`, layout v2, hash da962d2a45310d8f, D = 1082;
  `FEATURE_LAYOUT_VERSION` 2): the v1 groups - meta 16, psd 128, env_hist
  32, env_mom 12, env_spec 128, env_spec_lo 32, if_hist 64, if_mom 8,
  if_spec 128, if_spec_lo 32, sq 40, quad 40, acf_c 40, acf_e 40, acf_f 40,
  lagprod 12, tf 12 - plus (phase 3):
  - `sym` 134, symbol-synchronous: the symbol rate = the strongest cyclic
    line of |dIF| (FSK) or of the envelope (linear modulation) against its
    neighbourhood's mean, searched over fs_v / 200 .. fs_v / 2.2 and by the
    detection's width (|dIF|: >= bw / 40 - slow wide-deviation paging; the
    envelope: >= bw / 4; both <= 1.5 bw); when the two lines disagree a clear
    (>= 12 dB) |dIF| line wins (an FSK signal's envelope lines are the
    recording's - AGC, 200 / 567 Hz lines in real YSF / DMR files); parabolic
    refinement; per block of <= 2048 symbols (<= 4096 in all, blocks evenly
    picked) the timing phase of 8 whose IF samples cluster most; then the IF
    at the symbol centres on a fixed Hz scale (64 bins over +-0.25 fs_v:
    187.5 Hz at 24 kHz), |IF| / its 90th percentile (24 bins: the
    inner / outer level ratio), the phase step over one symbol (32 bins, the
    carrier offset's turn removed: CQPSK / pi/4-DQPSK at +-45 / +-135
    degrees), 14 scalars (line strengths, rate / fs_v, log rate, rate / bw,
    harmonic and sub-harmonic lines, concentrations, level quantiles). On the
    bank: rate 4800.0 +- 0.3 Bd for DMR / P25 / NXDN96 / YSF / D-STAR, 512 for
    POCSAG, 18000 for TETRA, 2400 for NXDN48; the real files the same (after
    the envelope rule)
  - `frame_c` / `frame_e` / `frame_f` 48 each: |autocorrelation| of the
    complex view / envelope / gated IF on a LINEAR lag grid - views 0-1: 5 ms
    bins centred at 5..240 ms from the whole-view box sums, views 2-3: 22 us
    bins 0..1.056 ms from the sample-level correlations - max-pooled, minus
    the grid's median, x 8. Real files: DMR 60 / 120 / 240 ms, NXDN 80 / 160,
    YSF 100 / 200, a P25 control channel 75 / 150 / 225 (its TSDUs) - the
    bank's generators the same, except that the bank had no P25 control
    channel (180 ms LDUs only). The wide grid was also meant to split DVB-T
    (896 us) from ISDB-T (1008 us): not enough (below)
  - (layout v3, phase 4) `symseq_meta` 4 + `symseq` 2 x 1024, the LAST
    group: the symbol sequence for the learned front end - 1024 symbols at
    the `sym` group's rate and timing, the on-air ones in time order from
    the first (bursts: the on-air part), zero-padded; channel 0 = the IF at
    the symbol centre / its q90 (deviation tolerance drops out; the absolute
    scale stays in the `sym` scalars), clipped +-1.5, / 1.5; channel 1 = the
    phase step over the symbol / pi; scalars: symbols / 1024, the scale /
    fs_v x 4, the share with a phase step. On the bank the sequence's own
    autocorrelation peaks at the frame period (DMR 144 / 288 symbols, NXDN
    192 / 384, TETRA 255, YSF 480); real files the same (DMR 288 / 576 at
    0.66, a P25 control channel 360, TETRA 255)
  - the `sym` group now works on a channel-filtered copy (windowed sinc,
    cutoff 0.8 x the detection's width, per span; only for detections <
    0.5 fs_v): a neighbour channel inside the view or the view's wider noise
    corrupted the discriminator of weak real signals. Symbol-rate hit rate
    on the real files (653 detections at confirmed / own 4-FSK, TETRA,
    pager, AIS, sonde signals, within 1 % of the class's nominal rate): 62 %
    -> 65 % (DMR 0.50 -> 0.62, P25 0.52 -> 0.63, YSF 0.87 -> 0.96, TETRA
    1.00, radiosonde 0.86 -> 0.81, FLEX 0.81 -> 0.29 - its 800 Hz
    sub-harmonic now wins -, POCSAG 0, AIS 0); most misses are the own
    trunked-site captures' weak channels
  Long views (2-3) are analysed in 8 chunks of 4096 (was 16), quantiles of
  the whole-view box powers on <= 16384 of them. `sigclass_tool layout`
  prints each group's meaning; every value finite and O(1) (clamped); a
  model of another hash is refused. `SIGCLASS_DEBUG_SYM=1` prints the two
  lines per detection (debug output to stderr, any of the tools / the app:
  also `SIGCLASS_DEBUG_FILL` - the band-fill test -, `SIGCLASS_DEBUG_IMAGE`
  - each IQ-image candidate's share - and `SIGCLASS_DEBUG_SV` - each
  second look in view 0)
- **RF plausibility mask** (phase 5; model format 3): the receiver knows
  where it is tuned, and many services exist only in their worldwide
  allocations. `Analyzer::analyze(..., double centre_hz = 0.0)` (0 =
  unknown: no mask): each detection's probabilities are masked by its
  absolute band [centre + offset -+ bw / 2] before the tracker sees them -
  a class with `rf_hz` ranges is plausible only if the band overlaps one;
  a detection whose centre lies in an exclusive band (`bands`) cannot be a
  class outside that band's `only` list; generic classes (the unknown
  families, `none`, `carrier`: `generic: true`) are plausible anywhere; the
  rest is renormalised (everything masked: the generic classes keep their
  share; nothing left: unmasked, never a division by 0). `Model::rf_mask` /
  `has_rf_table`; the service passes the capture's centre (its one call);
  `sigclass_tool classify --rf HZ`, `forward --rf F --offset BW`. No JSON in
  the core and no protocol code: the table is data (`classes.json`, carried
  in the model file). The table and its basis (ITU Radio Regulations
  Article 5 worldwide allocations, the plugins' `fixed_freq_hz`;
  conservative: a class that is used outside a range anywhere in the world
  stays unrestricted):

  | class | rf_hz (MHz) | basis |
  |---|---|---|
  | ils_loc | 74.8-75.2, 108-112, 328.6-335.4 | aeronautical radionavigation: localizer 108-112 (marker beacons 75, glide path 328.6-335.4: the ILS allocations, kept for safety) |
  | vor | 108-117.975 | aeronautical radionavigation |
  | acars, vdl2 | 117.975-137 | aeronautical mobile (R) VHF (HF / satellite ACARS are other modulations) |
  | ais | 156-162.6 | maritime mobile VHF (AIS 1 / 2 at 161.975 / 162.025; the ais plugin's fixed frequency 162.0) |
  | beacon406 | 406.0-406.1 | mobile-satellite, distress beacons only (plugin 406.05) |
  | radiosonde | 400.15-406, 1668-1700 | meteorological aids |
  | wfm | 64-108.5 | broadcasting: OIRT 65.8-74, Japan 76-95, 87.5-108 |
  | dab | 174-240, 1452-1492 | broadcasting band III, L-band (Canada) |
  | dvbt (+ dvbt2, isdbt), atsc, atsc3, dtmb, analogtv | 44-88, 170-230, 470-890 | broadcasting bands I, III (no DAB part above 230), IV / V |
  | lte, nr | >= 400 | the 3GPP bands (450 MHz upward) |
  | uat | 975-981 | UAT 978 (plugin 978) |
  | adsb | 1087-1093 | 1090 MHz (plugin 1090) |
  | ssr1030 | 1027-1033 | 1030 MHz (plugin 1030) |
  | dme | 960-1215 | aeronautical radionavigation DME / TACAN |
  | all others | anywhere | PMR / digital voice, pagers, APRS, LoRa, ISM, FLARM, wildlife, radar, V.23, MPT1327, analog voice, CW, SSB, D-STAR, TETRA ... |

  Exclusive bands: 88-108 only `wfm`; 108-117.975 only `vor`, `ils_loc`
  (GBAS VDB D8PSK: generic PSK); 117.975-137 only `am_voice`, `acars`,
  `vdl2`; 406.0-406.1 only `beacon406`; 960-1215 only `dme`, `adsb`,
  `ssr1030`, `uat` (GNSS L5 / E5, JTIDS: generic noise / pulses). Every
  debug-playback entry keeps its class at its RF (checked: POCSAG at 157.95
  in AIS's range is fine - a range is not exclusive -, wildlife at 151 /
  160 / 166, LoRa at 446 / 868 / 915 / 921, the radar at 1300, DAB at
  227.36 inside both DAB's and DTV's band III)
- **Model file** format 5 (2026-12-23; backward-compatible with formats
  1–4): adds per-network OOD input z-score clamping (`f32 z_clip`; when > 0,
  clamps standardized inputs to `[-z_clip, +z_clip]` before layer 0),
  per-layer `u32 flags`, and `act = 2` (`SiLU`: `x / (1 + exp(-clamp(x, -40, 40)))`):
  - `FLAG_INT8 (1<<0)`: per-row symmetric `int8` weights (`f32[out] wscale`
    + `i8[out * in] wq`; inner loop accumulates `float(wq[i]) * x[i]` then
    scales once per row by `wscale[o]`, shrinking weights ~3.8× and speeding
    up x86 inference ~1.5× via L1/L2 cache locality with zero external deps)
  - `FLAG_FP16 (1<<1)`: IEEE-754 half-precision weights unpacked to `f32` on load
  - `FLAG_PRE_LN (1<<2)` / `FLAG_PRE_SILU (1<<3)` / `FLAG_POST_LN (1<<4)`:
    LayerNorm (`eps = 1e-5`) and optional SiLU before or after the linear projection
  - `FLAG_RESIDUAL (1<<5)`: `u32 res_back` (`1 <= res_back <= saved.size()`),
    adding `saved[saved.size() - res_back]` to the layer output so C++ natively
    runs distilled Pre-LN SiLU `ResNet-MLP` architectures (including ensembles).
  Parity numpy vs C++ (`model_io.forward` vs `sigclass_tool forward`) across
  all Format 5 flags, ensembles, and extreme OOD inputs (`±1e4`): max |dp|
  `<= 8.5e-7`, round-trip `0.00`.
- **Model file** format 4 (2026-11-22): an ensemble per view - a view may have
  up to `MEMBERS_MAX` 16 entries (fits of the same data), every one with the
  same classes (ids and names, in order; a member with other classes is
  refused, and so is a repeated view in formats 1-3); the view's probabilities
  are the mean of its members' (each with its own temperature, normalisation,
  front end and layers), before the RF mask and the tracker. `model_io`:
  `{"members": [vm, ...]}` per view, written as one entry per member (format 4
  chosen by itself), read back the same way, `forward()` averages - numpy vs
  C++ (`sigclass_tool forward`) on 3-member ensembles of the shipped model and
  perturbed copies, all four views, NaN / inf inputs: max |dp| 4.7e-6 (inputs of
  -3e38 differ, float32 against float64, in the format-3 code before as well -
  real features are clamped to O(1)). The fuzzer (`tmp/retrain/fuzz/`, ASan +
  UBSan) got a format-4 model (view 0 with three members - a Conv1D front end,
  a plain one, a "sequence not read" one -, view 3 with two, the RF table):
  every truncation, 400 000 random byte changes, hostile values in every u32
  field - no fault; every probability finite and summing to 1. Cost: one
  member 0.05 ms a signal; 5 members 4.4x one (measured 0.98 against 0.22 ms a
  signal at load ~22, i.e. ~0.25 ms at the usual load) - nothing ships one yet
- **Model file** format 3 (phase 5): format 2 + the RF table after the
  views (classes with an entry <= 4096: id, generic flag, <= 64 [lo, hi]
  f64 ranges; <= 256 exclusive bands: f64 lo, hi, <= 256 class ids;
  finite, 0 <= lo < hi, every count bounded before use); formats 1 and 2
  still load (no mask). `model_io.write_model` takes the table from
  meta["classes"] (rf_hz, generic) and meta["bands"]; `rf_mask()` is the
  numpy twin (parity at 8 frequencies x 4 views: 2.9e-7); the fuzzer got a
  format-3 model and checks every masked result sums to 1 and is finite
- **Model file** format 2 (phase 4; format 1 files still load): per view
  an optional front end after the input standardisation - 0 none, 1 Conv1D
  (sequence slice offset / length / channels, K filters x L taps, stride
  1, ReLU, max- and mean-pooled over time, the pooled values standardised;
  the MLP then reads the other features followed by them), 2 "the
  sequence is not read" (views without a front end: no zero weights for
  2048 inputs). The loader bounds C <= 8, S <= 65536, K <= 256, L <= 256,
  L <= S, the slice inside D, every product in 64 bits before allocation;
  the evaluator is a plain per-filter loop over time with the taps outside
  (vectorised). Parity numpy vs C++ (`model_io.forward` vs `sigclass_tool
  forward`, random models: formats 1 and 2, with and without front end,
  NaN / inf inputs): max |dp| 1.7e-7. The review's fuzzer
  (`tmp/review/fuzz_model.cpp`, ASan + UBSan) got a format-2 model (a
  front-end view and a not-read view): every truncation, 400 000 random
  byte changes, hostile values in every u32 field - no fault.
- **Model file** (`model.cpp` header): "KSIGCLS\0", format 1, layout
  version + hash + D, meta JSON, per view: class ids / names, temperature
  (1e-3 .. 1e3), input mean / std, Linear + ReLU layers, linear output;
  CRC-32 trailer. Python parity (`model_io.forward`) 1.7e-7 (core author)
- **Tracker** (`tracker.cpp`): association by band overlap (IoU >= 0.3) or
  close centres (narrow, width ratio <= 4); a band-filling detection joins
  the band-filling track; a detection lying mostly (`merge_overlap` 0.5) in
  a track's band envelope without matching it keeps that track alive but
  changes neither band nor class evidence. Band envelope `lo_hz` / `hi_hz`
  (public since 2026-11-20): widens at once to a detection's band, narrows
  20 % a hit toward it; a band-filling track's is the capture +-0.47 x 2.4
  MHz. After each update tracks are merged (one signal = one track): a
  track whose envelope lies >= 50 % inside one >= 2x wider is absorbed by
  it (not by a band-filling one unless the piece is bursty, < 10 dB or seen
  less than half as often; not when the wide one is >= 20x wider and >= 200
  kHz and the
  narrow one strong and continuous - a carrier on a DAB block); a wide
  transient (bursty, less than half the hits) over a lasting narrow track
  is dropped instead (a key-up click's splatter); similar widths overlapping
  >= 25 % = one channel (the one with fewer hits goes, the survivor takes
  the union band). `expire(t)` (no snapshot) and `Track::fills_band` added
  for the service. Class evidence: per view the SNR-weighted mean of the
  log-probabilities of the first `1 / alpha` equivalent full-SNR looks, then
  an EWMA with step `w * alpha` (phase 5: `alpha = 0.1`, was a plain EWMA
  `0.3`; 2026-12-23: per-look SNR weight `w` ramps linearly from `snr_min_w`
  `0.25` at `<= 0 dB` to `1.0` at `>= 20 dB`, staying `1.0` for band-filling
  detections), the track's view = the one with highest accumulated weight
  (tie-broken by hit count). After softmax, an open-set OOD confidence gate
  applies monotonic uniform mixing (`damp <= ood_max_damp = 0.34`, never
  altering `argmax`) driven by cross-snapshot Jensen-Shannon divergence
  (`JS > 0.35 nats`, slope `0.85`) and pre-mask excess free energy
  (`T * log(mean_c exp(z_c / T)) < 2.05`, slope `0.45`). Why `alpha = 0.1`: the debug playback's DMR entry (a repeater with both
  timeslots busy, then two radios in direct mode, 12 s looped) ended "P25
  Phase 1 50 %" live and "DMR 97 %" offline - not a difference of the paths
  but of where the evidence ended: per snapshot the repeater part reads P25
  in 3 of 8 snapshots (0.54-0.99), the direct-mode part DMR 0.95-0.99; with
  0.3 the last three looks decided, and the live run's 40 s end at 4 s into
  the loop, inside the repeater part
  - (2026-11-21, after the failure analysis: a correctly labelled channel was
    absorbed into a wide weak track - the recording's plateau, a key-up
    click's splatter, a packet's splatter, a receiver hump - at the first
    snapshot both had 1 hit, so the transient rule never fired, and later the
    channel's detections only kept the wide track alive as "inside pieces")
    four rules, every one with its reason:
    - **a channel's core**: a detection / track >= `min_channel_hz` 2 kHz wide
      (a modulated channel, not a carrier line - lines stay pieces of the
      signal around them: an NFM carrier, a VOR) inside a track >= 2x wider
      that holds at most `core_energy_ratio` 1.5 x its energy (energy =
      10^(SNR / 10) x width, x duty when bursty: the excess power over the
      floor) is that track's core: neither absorbed into it nor counted as
      its piece. A skirt, a receiver plateau or a key-up transient adds little
      energy to the channel inside it; a second signal adds its own (two FSK
      tones: ~2x - still one signal). Not between two bursts (pieces of one
      pulsed signal - DME, radar - found at two widths: without this DME lost
      3 of 123 synthetic signals) and not under a band-filling track
    - **a burst seen once** (1 hit) does not take a continuous narrow track
      with >= 2 hits: it waits until it repeats; the transient rule (a burst
      with less than half the channel's hits goes) then drops it
    - **a burst hump** (2026-11-24, `TrackerConfig::hump_guard`, default on;
      `sigclass_tool classify --hump-guard 0|1`): a bursty track >= 20x as
      wide as a continuous one and >= 200 kHz (not band-filling) neither
      absorbs it nor counts its detections as pieces, whatever the hits. The
      hump is an overloaded front end's clipping splatter or a key-up click;
      before, one seen twice took every channel weaker than it + 6 dB whose
      track had at most twice its hits and then lived on, the channels'
      detections its pieces - on the real KrakenSDR it emptied a band for
      minutes, in coherent mode through an overloaded channel and above all
      with tuners in turn (*Live wideband scan on the KrakenSDR* under Tests).
      The synthetic regression set below: top-1 4053 -> 4108 of 6255 (drawn
      0.627 -> 0.635), false labels 127 -> 129 per 2000 captures, no class
      lost more than 2 signals (carrier: 2 lost, 8 gained). Measured, not
      adopted: the same for BURSTY channels >= 2 kHz under a hump (a DMR
      channel with one timeslot busy is bursty and still becomes the hump's
      piece): top-1 4108 -> 4157, but false labels 129 -> 133 and ADS-B -2 of
      37 (a pulsed signal's narrow pieces then stand alone); the clipped own
      416.5 MHz recording, 8 snapshots 15 s apart: 26 -> 40 labelled
    - **a faint pedestal**: a continuous wide track under `pedestal_db` 3 dB
      of mean SNR does not take a track >= `pedestal_contrast_db` 10 dB
      stronger (its strongest look, hits and pieces, forgotten at 1 dB a
      snapshot); a modulated signal's own sidebands around its carrier are far
      denser than a faint hump. The VOR own capture (114.5 MHz: its width flips
      0.1 / 2 kHz, a ~1 dB receiver hump beside it) now ends "VOR 0.95, 3
      hits" instead of a 1-hit track
    - **looks kept**: a lasting narrow track absorbed into a continuous wide
      one seen for the first time (the same signal measured wider) gives it
      its looks - the evidence per view weighted by the looks, its hits (not
      into a burst or a band-filling track: a band-wide burst took a pager's
      evidence and DTMB / DME / FLARM lost 2-4 points)
    Each rule turned off on the synthetic regression set (below): core -52
    signals (top-1 of 6255; final code), burst seen once -19, pedestal -1,
    looks kept -1 (these three measured on the code just before the last
    two changes - the image candidacy, burst seen once only over a continuous
    channel - with env toggles since removed); `TrackerConfig::min_channel_hz`,
    `core_energy_ratio`, `pedestal_db`, `pedestal_contrast_db`;
    `sigclass_tool classify --min-channel HZ --core-ratio X` (and
    `--second-view-max HZ`, `--image-share X` for the analyzer rules)
  - **the synthetic regression set** these rules were validated on (not on
    the recordings that suggested them): 2000 composed captures of 2 s (4
    snapshots), composer seed 31 (no training set used it), 6255 signals,
    `classify --track`, scored on the last snapshot's tracks (job scratch
    `fix_core/run_syn.py`, `score_syn.py`). Shipped core -> the three rules:
    track label right 0.631 -> 0.648 (drawn 0.610 -> 0.626); false labels
    (drawn tracks with >= 2 hits overlapping no signal) 176 -> 140 per 2000
    captures, at a signal's mirror band 61 -> 30; narrow signals with two or
    more drawn tracks 3.4 -> 3.8 %; no class loses more than one signal
    (CW, FLEX, AM voice, wildlife, radar, FLARM, ACARS one each); APRS +11,
    NXDN +7.8, P25 Phase 2 +6.6, NFM voice +5.7, D-STAR +5.3, YSF +4.1
    points. The analysis' synthetic twins (6 seeds at 30 / 45 / 55 dB): NXDN
    6 / 4 / 2 -> 6 / 6 / 6, P25 6 / 5 / 5 -> 6 / 6 / 6, DMR 6 / 6 / 5 ->
    6 / 6 / 6. Detector acceptance set unchanged byte for byte
  - **wide-shift FSK tones** (2026-11-22, `merge_tone_pairs`,
    `Config::tone_merge`): with a modulation index above ~5 (ISM sensors and
    keyfobs with 50 us - 2 ms bits and tones 20-200 kHz apart, FLEX, DFM) the two
    tones are detected apart and each alone is an on / off keyed carrier (46 of
    90 real ISM FSK rows partly or wholly, 17 ended "ISM device (OOK)"). Any two
    detections - not only neighbours in frequency: pieces lie between the tones -
    that look alike (<= 400 kHz from one's lower edge to the other's upper, not
    overlapping, widths within 16x, tone power = max-hold x width within 10 dB)
    are one transmitter when (a) at burst level they share its timing: per packet
    (the short frames where either is on, gaps <= 2 frames bridged) both are on
    in it and start and end with it (within 2 frames or 10 %), for >= 80 % of the
    packet frames - two devices that merely overlap in time, two radios taking
    turns on adjacent channels do not; and (b) at sample level their powers are
    complementary: each band's |x|^2 cut from the long blocks' spectra (its bins,
    10 % raised-cosine edges, one inverse FFT of LONG_N / D per block, D the
    largest of 100 .. 2 with fs / D >= 1.25 x the wider tone - bits shorter than
    the 427 us frame are resolved, where both tones are on in every frame),
    summed over the tones' resolution, gated to the packets: the mean-normalised
    powers correlate <= -0.5 (z <= -6), each is keyed (CV >= 0.3) and their sum
    is steadier (CV <= 0.6 x either's). Two independent signals correlate ~0; a
    keyed carrier and its keying sidelobes, DSB sidebands, a Manchester code's
    two lobes correlate positively. The pair becomes one detection over the
    union band (centre: the tones' power centroid; SNR: their power over the
    union's width - not re-measured from the PSD, where a spur inside the band
    took the 98 % band); pieces inside it no stronger than the tones (+3 dB) and
    on only while it is (or continuous like it) go. At most 48 pair tests and 4
    long blocks a test per snapshot. `SIGCLASS_DEBUG_TONE=1` prints every test,
    `sigclass_tool --tone-merge 0` turns it off. Measured: the 94 ISM FSK twins
    (synthetic copies of the measured rtl_433 devices, 108 snapshots with a
    packet), snapshots where one detection holds both tones and no other piece
    23 -> 47 (+ 35 / 36 where it is also much wider: high-SNR splatter), one-tone
    pieces 31 -> 7; 150 synthetic wide-range FSK captures (`synth.py ism_fsk2`
    seeds outside the bank, 8-40 dB) whole 42 -> 105, pieces 64 -> 3; 75 pairs of
    independent devices 12.5-150 kHz apart: one detection over both 46 -> 52 (the
    6 new ones: the second device inside or at the edge of the FSK's own band).
    The v4 branch's neighbour-only, frame-level test made 0 of 26 fragments whole
  - **keying sidelobes** (2026-11-22, the burst-splatter rule widened,
    `Config::sidelobe_widths` 8): a carrier keyed with pulses of length Tp has the
    spectrum envelope 1 / (pi f Tp)^2: its sidelobes are 1 / Tp wide (half the
    2 / Tp main lobe; a group of joined ones as wide as the main lobe or wider)
    and fall 6 dB per octave of offset without end; a band d1..d2 off the carrier
    holds a mean density of 1 / (pi^2 d1 d2 Tp^2) of the main lobe's. With the
    burst's width as its main lobe (Tp = 2 / bw), a piece centred outside the
    burst's band, at most 4 x its width, within 8 widths (30-300 kHz), no
    stronger (max-hold) than that envelope + 6 dB (-10 log10(4 pi^2 d1 d2 / bw^2)
    + 6) and >= 6 dB under the burst, that comes and goes with it (short-frame
    correlation > 0.6) or is a faint "continuous" average (< 1 dB, >= 20 dB
    under it) is a sidelobe too. The old rule (at most half as wide, within 3
    widths, 30-150 kHz) missed the `ism-six-devices` playback's stray "Unknown
    OFDM 52 %" (a 13 kHz piece 57 kHz below a 16-21 kHz OOK burst, ~32 dB under
    it) and 25-45 kHz skirts 20-50 kHz off the same burst: on that scene (6 s,
    looped to 42 s, snapshots every 0.97-1.31 s) 14-22 tracks -> 9-12, every one
    of the 6 devices kept (the stray itself did not occur offline).
    `sigclass_tool --lobe-widths 0` turns it off
  - both rules on the synthetic regression set (below) with the shipped weights:
    track label right 0.649 -> 0.648 (4057 -> 4056 of 6255), false labels 140 ->
    127; FLEX -2 signals, ISM FSK and unknown FSK -1 each (every one traced: the
    tones now merged correctly into one detection, which the old weights had not
    seen whole), the sidelobe rule alone +3 signals, false labels 125; detector
    acceptance set byte-identical; `selftest` passes
  - not attempted (from the same analysis): a max-hold "burst" region that
    bridges and swallows continuous detections (a 1.4-2.2 MHz bursty region
    over a busy site's strong carriers: 416.5 MHz DMR x4, the MPT1327
    control channels of the intermodulation capture) and a band-wide level
    flutter of about +-1 dB taken for a burst
- **Cost** (`sigclass_tool bench`, i7-11800H, load ~1.5, layout v1 tool of
  commit 8b7c707 and v2 run alternately on the same three files,
  2026-11-20): fixed per snapshot 21 ms both (front end 11 ms, detector 8-12
  ms; the 34-41 ms of phase 2 were measured under load 18-30 - nothing in
  the fixed path had grown); per signal, narrow (view 0) features 1.09 ->
  1.25 ms, a typical mix of 21 signals channelize 0.29 -> 0.24 and features
  1.49 -> 1.59 ms, wide signals (views 2-3) channelize 1.85 -> 1.25 and
  features 4.5 -> 3.8 ms (8 chunks instead of 16; the rest of a view-3
  signal's cost is the whole-view pass over 1.2 M samples: box sums 1.0 ms,
  on / off runs 0.4 ms); the `sym` group 0.36 ms (view 0) / 0.46 ms (view
  3), the frame groups < 0.05 ms; model (1082-192-96-C) 0.05 ms. A Pi 5 is
  an ESTIMATE, not measured: 3-4x this machine per core -> ~70-90 ms fixed,
  ~4-6 ms per narrow signal, ~15 ms per wide one
- **Known bands** (S1, 2026-11-24; `analyze(..., centre_hz, known)`, opt-in,
  nullptr = as before): the caller passes the bands of signals whose class
  it already knows (`KnownBand {lo_hz, hi_hz, view}`, absolute RF with a
  `centre_hz`, else offsets). A detection whose band overlaps one by >= half
  the union is reported without features and probabilities (`probs` empty,
  `best` -1, `det.view` = the band's view): no channelizer, features, model
  or second look. The detector runs as before - everything up to the views
  is unchanged, so the detection's offset, width, SNR, duty, bursty and
  band-fill flags are the detector's own. `Timing::known` counts them. Not
  used with `features_out` (training rows stay complete). The service's
  policy is S1 under *Runtime*
- **Profiling scopes** (`src/sigclass/sc_prof.hpp`, 2026-11-24): `SC_PROF("name")`
  in the stages; compiled in only with `-DSIGCLASS_PROF` (otherwise empty
  macros) - the fine profile of the speed work
- **Tool** `tools/sigclass_tool.cpp`: `layout`, `features`, `classify
  [--track]` (tracks with lo_hz / hi_hz), `bench`, `view`, `forward`,
  `selftest`; `make sigclass-tool` or the one-line g++ in its header.
  `SIGCLASS_DEBUG_FILL=1` prints the band-fill test's numbers to stderr.
  `classify --track --settled 1` emulates the service's S1 on the tool's
  tracker (the snapshots of a file are its looks; the sure levels from the
  model's metadata); each line then carries `known`. `--settled 0` (the
  default) prints byte for byte what it printed before
- **Acceptance** (the core author's sets, re-run after every detector
  change, 2026-11-20): Pd 1.00 unchanged for every type and SNR (carriers,
  2- / 4-FSK, 25 k - 1.5 MHz noise blocks, 1 ms bursts, ADS-B-like pulses,
  OFDM fill, two channels); extra detections per capture down (ADS-B 10 dB
  0.17 -> 0, OFDM fill 20 dB 0.17 -> 0, 1 ms bursts 6 dB 2.50 -> 2.17);
  noise-only 1 false (narrow, -3 dB) in 40 captures as before; the debug
  playback's table-driven noise (replicated in Python) and numpy noise at
  0.7-25 LSB: 0 detections; `selftest` passes. Unchanged after the phase 3
  rules (burst hump, image, comb prominence). Not run: the MinGW / zig
  syntax checks (neither is installed on the dev machine); the changes are
  standard C++20 without platform code

## Training and evaluation

Everything in `tools/sigclass/` (numpy + scipy only; commands in its
`README.md`); bulk data outside the repo (`--work`, `$KRAKEN_SIGCLASS_WORK`).

- **Class table** `classes.json`: 51 classes = 45 signal types + 5 unknown
  families (`unk_fsk`, `unk_psk`, `unk_ofdm`, `unk_pulse`, `unk_noise`: the
  open-set sink) + `none` (`hidden: true`: a detection that is no signal -
  never shown). `merged_into`: DVB-T2 and ISDB-T are trained as `dvbt`
  ("DVB-T / T2 / ISDB-T") - with the v1 features 28 % of DVB-T went to
  DVB-T2 and 35 % of ISDB-T to DVB-T. Re-tested with the v2 linear lag grid
  (phase 3, trained apart, `train.py fit --no-merge`): still no separation -
  val / test ISDB-T 0.48 / 0.54 (0.27 / 0.35 -> DVB-T), DVB-T 0.83 / 0.76
  (0.11 -> DVB-T2), DVB-T2 0.93 / 0.66 (0.25 -> ATSC 3.0 on test); so the
  merge stays. The dtv plugin tells the standards apart itself. TEMPEST is
  no class.
  Per class: plugin, demod / VFO width (click-to-tune), occupied-bandwidth
  range (the SNR bandwidth's clamp, and the view plausibility rule below),
  burst, family, fills_band
- **Bank** `bank.py` (39 GB, 1582 clips, 4.6 h of signal after phase 3): clean,
  single-transmitter complex baseband per class from the plugins' own
  generators (run as separate programs - the GPL ism / flarm generators
  too, never copied) and `synth.py` (AM 25 / 8.33 kHz, SSB, CW, carriers,
  the unknown families kept +-5-6 % away from the known symbol rates /
  subcarrier spacings; since phase 2 also a broadcast-FM model with music /
  speech, pre-emphasis, limiter, stereo pilot and an RDS-like subcarrier,
  and generic OOK / 2-FSK ISM devices - real FM was "LoRa" for every model
  before). Seeded IDs, payloads, modes, speeds, timing. Phase 3: dmr_gen,
  dstar_gen, nxdn_gen, p25_gen and tetra_gen took an optional `--seed N`
  (without it their output is bit-identical - all 13 catalogue steps of the
  five, checksums before / after); the bank seeds every clip and sends the
  vocoder-frame voice (`ambe` / `imbe`: what radios send) instead of 30 %
  random bits; new physical-layer variants in `synth.py` - a P25 control
  channel in C4FM (p25_gen's frame sync + NID, three random TSBKs, status
  symbols: 360 symbols = 75 ms), P25 CQPSK / LSM (p25_gen's voice calls or
  control channel, the phase step of each C4FM symbol, RRC roll-off 0.2-1.0:
  on-air LSM occupies ~9 kHz), NXDN48 (2400 Bd, +-350 / +-1050 Hz,
  nxdn_gen's filter and FSW + random payload symbols - nxdn_gen frames
  NXDN96 only; a physical-layer approximation whose 80 ms periodicity is
  weaker than a real one's), VOR at measured depths (30 Hz 8-35 %, the 9960
  Hz subcarrier 18-32 %, ident 5-15 % or none: ils_gen has the nominal 30 /
  30 % only); p25p1 48 clips (24 / 12 / 12), nxdn 32 (12 NXDN48), dmr 40
  (phase 4: + 8 mobile-to-repeater clips, `synth.py dmr_ms` - dmr_gen's
  TDMA bursts with the MS-sourced voice / data sync words of TS 102 361-1;
  the bank had BS and direct-mode syncs only, and a sync pattern the bank
  never shows cannot be learned; the dmr plugin decodes them), dstar 24,
  tetra 24, vor 24; LTE / NR half lightly loaded (0.02-0.2), 40 /
  32 clips; LoRa: 2 of 5 clips sparse (24 s, a packet every 1.5-8 s). Limits:
  sfn_gen has no `--seed`; dab_gen's audio is a tone per service; analogtv
  one test card; tetra_gen's payload is the empty SCH/F every frame without
  `--traffic` (the bank uses it since 2026-11-22) and its
  output does not decode for 18 of 64 colour codes (2, 3, 5, 8, 10, 17-20,
  27, 28, 34, 38-40, 46, 52, 54: the bank uses the others); radiosondes are
  RS41 and M20 only (no generator for DFM / iMet / LMS6 / M10 / MRZ / MTS01:
  left to unknown FSK)
- **Bank additions of 2026-11-22** (after the ISM / TETRA / P25 / FM failure
  analyses; parametric, no per-device code; the earlier clips of each class
  unchanged): `synth.py ism_fsk2` (ism_fsk clips 80-239): 2-FSK with the bit
  time 10 us - 2 ms and the tone spacing 10-200 kHz drawn independently
  (log-uniform, modulation index kept to 0.5-60), NRZ / Manchester / NRZI /
  PWM-FSK (the information in the length of one tone), Gaussian-filtered (BT
  0.3-1) or hard keyed, packets of 2 ms - 1 s (preamble, sync word, payload)
  sent 1-6 times 1-50 ms apart, groups 0.1-1.5 s apart, key-up pull (+-30 kHz,
  50 us - 5 ms) and chirp (+-20 kHz/s); `synth.py ism_ook2` (ism_ook clips
  104-203): hard-keyed long pulses (te 0.4-2 ms), very short pulses (10-80 us),
  shallow keying (6-20 dB) and ASK with a residual carrier (6-12 dB), PWM /
  PPM / Manchester; TETRA all 36 clips with `tetra_gen.py --traffic` (random
  SCH/F and AACH bits in every burst - before, every normal burst was the same
  empty one: |autocorrelation| at the slot / frame lag 0.92 / 0.69, now 0.006 /
  0.004; without the switch the generator's output is sha256-identical) and a
  slow carrier drift (bank.py's `drift`: an Ornstein-Uhlenbeck frequency, rms 1-15
  Hz, 0.2-2 s); `synth.py wfm_loud` (wfm clips 48-63: a slow AGC and a hard
  limiter, 70-80 kHz deviation - real stations are detected 100-130 kHz wide).
  Tried and removed: P25 Phase 1 C4FM at 0.8-1.6 x its deviation in 35 % of the
  draws (a "wide pulse" variant seen in one public recording) - the 4-FSK systems
  differ mainly in their outer deviation (P25 +-1.8 kHz, DMR 1.08 x, NXDN96 1.33 x,
  YSF 1.5 x), so it laid P25 over the other three in the property that separates
  them best; on the synthetic val clips the confusion among the four at nominal
  deviation was 21-30 (median 27) detections over 7 fits with it, 19-27 (23)
  without (the shipped model 19); the composer is back to the +-10 % every
  constant-envelope class has (generation B of the Results below: the same
  caches with those rows dropped, `tmp/retrain/bin/drop_devwide.py`). classes.json: ISM FSK
  occupies 10-500 kHz, OOK 3-300 kHz (was 20-160 / 5-120: the SNR bandwidth's
  clamp and the evaluation's band-limited feed). Checks: the IQ measurement of
  the failure analysis (OOK vs FSK from the envelope / IF) finds 160 of 160 new
  FSK clips FSK and 95 of 100 new OOK clips keyed as meant (all 100 with noise
  added: the 5 are shallow / ASK clips without noise); the tetra decoder decodes
  composed clips (3 of 3: network, colour code, location area); 77 of the 98
  measured real FSK devices now have a bank clip within 25 % of both their bit
  time and tone spacing (was 35), 139 of 142 OOK devices (was 112). Not added:
  radiosondes without a generator (DFM, MRZ, iMet-4), dPMR
- **Composer** `scenes.py`: 0.5 s 2.4 MHz cu8 captures, 0-8 signals (+
  spurs) placed in the frequency domain (one inverse FFT): 25 % at one
  channel spacing from a neighbour, 12 % of later narrow ones ON an earlier
  one's channel +-1.5 kHz (half of them the same class: radios taking
  turns - the playback scenes have 2-5 transmitters per channel), ~11 %
  near DC, ~11 % at the band edge; SNR 55 % U(5, 25), 30 % U(-3, 45), 15 %
  U(25, 55) dB (phase 3: real narrow recordings are often 30-60 dB; the bank
  of phase 2 had a median of 15 and a 90th percentile of 25 dB per
  detection), broadcast FM 40 % at 2-12 dB, <= 40 dB between signals;
  constant-envelope FM / FSK classes their deviation x U(0.9, 1.1) and in
  30 % a 4th-order channel filter (a transmitter's tolerances: DMR's and
  P25's level sets now overlap, as on the air); bursts fully in / cut /
  absent; per signal sample-rate error,
  flat fading (static / Rician / Rayleigh, Doppler <= 100 Hz), phase noise,
  soft keying edges, 15 % multipath; receiver noise 3-40 LSB and (since the
  own off-air captures showed 0.6-1 LSB at full gain) 30 % 0.3-3 LSB, droop,
  spurs (4 % a comb every 100-300 kHz), (phase 4) in 12 % one or two
  noise-like humps 8-25 kHz wide, 3-15 dB, at 1.04-1.12 MHz from the centre
  (70 % above it: an RTL-SDR's band-edge artefacts at high gain - the own
  1290 MHz empty-band capture showed one at +1096 kHz as "Unknown OFDM";
  in no truth: `none`), IQ imbalance, DC, 8-bit quantisation after the
  noise, gain pulled down near clipping (6 % let clip)
- **Labels** (`train.py ingest`, per batch through `sigclass_tool
  features`): a detection is matched to the truths it overlaps (cover of
  the detection / of the truth's 99 % band); one dominant truth (6 dB) or
  several of ONE class labels it, else dropped; a detection near no signal
  is `none` (a detection near a wide / pulsed signal's band edge is dropped,
  not `none`: skirts, lobes, edge pilots); a piece of a wide signal in a
  view too narrow for that class (occupied-bandwidth minimum > 2 x the
  view's widest) becomes `none` - so no "DAB" on a 0.4 kHz track. Phase 3:
  a detection outside a strong truth's band (>= 20 dB) within max(2 x its
  width, 25 kHz) and >= 15 dB weaker - or at its IQ image - is dropped, not
  `none` (`near_strong`; applied to the caches on loading too). With the
  stronger composer the val set's confident wrong labels were nearly all
  such "none" detections (images, skirts) named by the strong signal's
  class: `min_confidence` could not reach 95 % precision (0.98 at 38 %
  shown); with the rule and the detector's image rule 0.81 at 76 % shown
- **Splits**: by bank clip, per class (every 10th clip test, the next val,
  the rest train: test payloads / IDs / modes never trained on); the test
  scenes also come from another composer seed
- **Trainer** (`train.py fit`, its own numpy MLP: Adam with decoupled
  weight decay 1e-4, dropout 0.2, label smoothing 0.05, class-weighted
  cross-entropy (weights (N / n_c / C)^0.75; `none` x 2.5 since phase 3), cosine LR from 2e-3, batch
  512, early stop on val macro recall; `gradcheck`: 1.7e-7). Per view the
  classes with >= 100 training examples there; one temperature per view
  (val NLL); `min_confidence` = the lowest p at which >= 95 % of the shown
  (not `none`) val labels are right
- **Classes kept out of a view** (2026-11-22, `fit --exclude-view-classes`,
  default `1:dmr,p25p1,p25p2,nxdn,ysf,dstar,mpt1327,nfm_voice,aprs`): with 59 000
  captures of the new composer YSF, APRS and NFM voice reached the 100 examples
  in view 1 (96 kHz) and the trainer took them in - but the analyzer's second
  look in view 0 takes view 0's answer only for a class view 1's model lacks,
  and that rule was validated with the 12.5 kHz channel classes absent there.
  They are kept out (their view-1 rows are not trained, as before)
- **Ensembles** (2026-11-22, model format 4): several fits of the same data
  (seeds only) averaged per view; `tmp/retrain/bin/make_ens.py` builds one from
  fits and refits `min_confidence` on the synthetic val split as the trainer
  does (averaged probabilities are softer: 0.70-0.74 against 0.80-0.83 for one
  fit), `thresholds.py` then works on it unchanged
- **Per-class thresholds** (`thresholds.py`, phases 4-5): per shown class
  the lowest p >= `min_confidence` at which its synthetic val labels are
  >= 95 % right, raised above every wrong label of it on HALF A of the own
  native captures (crc32 of the capture id even) - wrong at an identified
  signal or drawn (p >= 0.5, not hidden) where none is (`eval_real.py`'s
  `false_tracks`: own captures list every identified signal in their
  `expect` rows); 1.01 = never sure. The eval of half A runs WITH the RF
  mask (the receiver's default). Writes `min_p` into `meta["classes"]` and
  the RF table (format 3)
- **The learned front end** (phase 4, `fit --conv-views 0,1 --conv-k 32
  --conv-l 24`): per view a `ConvMLP` - Conv1D over the int8 symbol
  sequence (the caches keep it apart as `Q`, int8 x 127: 2 KB a detection;
  the other 1086 features `X` float32), im2col + GEMM, ReLU, max + mean
  over time, appended to the standardised features, the MLP; back-propagated
  end to end (`gradcheck`: conv 2.2e-8, MLP 1.7e-7). 0.25 s a batch of 512:
  ~25 min for views 0-1 of 59 000 captures. Views without it export front
  end 2 (the slice not read). Ablation options: `--drop-groups` (feature
  groups left out), `--drop-edge-none`
- **Variance** (phase 4): the real-data score of a class moves a lot with
  the training set, not only with the features: the same layout, the same
  recipe, 43 000 vs 59 000 captures gave real ISM OOK 29-33 vs 95 of 149
  (the phase 3 model: 79); dropping the `sym` groups or the band-edge humps
  changed nothing (29, 30) - more data did. Single-class real deltas of a
  few signals are within that noise

### Diagnosis of the synthetic-to-real gap (phase 3, 2026-11-20)

The phase 2 model (layout v1) against the real library, per failing class:
the real detections' features compared per feature group with the true
class's training distribution (mean |z| over the group, same view; the
held-out synthetic examples sit at 0.4-0.9), plus plain facts (detected
width, view, SNR, duty) against the bank. Four kinds of cause:

- **(a) the evaluation path** (fixed in `eval_real.py`, see its README):
  the recording receiver's DC spike inside the signal (public SDR# DMR /
  NXDN files, a P25 file whose first two snapshots hold only the spike,
  YSF: 26-35 dB lines -> "carrier 0.88"); squelch-gated files (26-82 % exact
  zeros; mean removal made a gated DC tone) and files that open with
  silence (the first 4 s: 5 distinct sample values); recordings with more
  SNR than 8 bits hold (60-100 dB) quantised with the noise under 0.5 LSB
  -> a whole-band "burst" (unknown noise / radar). Also the core: a 2.7 dB
  pedestal beside a real DMR channel made a 42 kHz burst detection the
  tracker merged the channel into ("AIS") -> the detector's burst-hump rule
- **(b) bank realism**: real narrow recordings at 30-60 dB SNR (the bank's
  detections: median 15, 90th percentile 25 dB) - TETRA at 41 dB had its
  psd / envelope / x^2 / x^4 / lag-product groups 1.9-2.6 sigma off; real
  P25 control channels framed every 75 ms (TSDUs), the bank had voice calls
  only (180 ms LDUs)
- **(c) generator artefacts**: none found - the frame lags of real DMR (60 /
  120 / 240 ms), NXDN (80 / 160), YSF (100 / 200) equal the generators';
  the fixed payload seeds don't show in a 0.5 s snapshot (payload bits are
  random per frame anyway)
- **(d) missing variants**: P25 CQPSK / LSM (all 5 such recordings ->
  P25 Phase 2: if_hist 2.4, acf_e 2.2, acf_f 2.2 sigma), the P25 control
  channel, NXDN48 (-> unknown FSK / VDL2), radiosonde DFM / iMet / LMS6 /
  M10 / MRZ / MTS01 (no generator; DFM09 sat closer to POCSAG in the low
  spectra and lags)
- and the features: a clean P25 control channel was as near NXDN as P25 in
  every v1 group (largest: envelope spectrum 2.0, IF spectrum 1.7): the raw
  IF histogram blurred the 1800 / 2400 Hz outer levels and the log lag grid
  could not see a frame period -> layout v2 (`sym`, `frame_*`, above)

### Not merged: the symbol-rate estimator v4 experiment (2026-11-21)

Branch `worktree-signal-classifier-symv4` (one commit on top of f045b13;
its copy of this file has the full tables). Read this before working on
the `sym` group or retraining for the 4-FSK family again.

- The request: the `sym` estimator finds the right rate in only ~0.65 of
  the 4-FSK detections - measured on the IMPAIRED synthetic test set (DMR
  0.67, P25 0.65), which matches real recordings (0.62, 0.63); on the clean
  bank clips it is ~1.0, so the composer's channel model already reproduces
  the failure. Misses at SNR >= 10 dB: the voice classes pick an unrelated
  weak line, the pagers a harmonic (x2, half, x3), TETRA a strong wrong line
- The estimator built there (layout v4; `tools/sigclass/sym_bench.py`
  scores it on synthetic captures with known rates, fit seed 101, test
  seed 7): coherent cyclic spectra over the whole view of the envelope,
  |dIF| and even lag products, candidates with harmonic moves and a
  run-length statistic, a fitted score and confidence with "no rate" below
  it, interpolated timing; the detector merges complementary FSK tone
  pairs. Synthetic, 4-FSK / TETRA at >= 10 dB: hit 0.88, confident-wrong
  0.41 (all target classes) -> 0.03. Real recordings: rate right 0.62 ->
  0.73, wrong 0.38 -> 0.13 (DMR 0.77, P25 0.80). Cost of the block +0.5 ms
  per narrow signal, -0.3..0.5 ms per wide one. Still poor: POCSAG (0.59 /
  0.71; 26 % of its detections are fragments - one tone of the wide-shift
  pair), FLEX, AIS / VDL2 (short bursts: mostly "no rate"), DFM (bit rate
  reported, not the chip rate)
- **Why it is not merged**: a model retrained on those features (59,000
  captures; plain and with the learned Conv1D front end reading `symseq`;
  two seeds each) is no better on real data. Real DMR 3 of 5, P25 9 of 19,
  NXDN 2 of 5 in EVERY fit - the same counts as this branch's model;
  library top-1 143 / 156 / 164 / 174 of 357 across the four fits against
  177 here; own captures 65 of 110 against 68; debug playback 27 and 26 of
  28 (DVB-T read as ATSC 3.0) against 28 and 27; sure-label precision on
  the library 0.80 against 0.91; the empty band shows one unsure label
- What it taught: (1) symbol timing was NOT the bottleneck of the real
  4-FSK rows - they did not move with a far better estimator or with the
  front end, so those failures belong to the particular recordings (look
  at them one by one before changing features again); (2) the trainer seed
  moves the real-data score more than a feature change does (ISM OOK 66-91
  of 149 between seeds, equal synthetic validation): never judge a change
  by one fit - several seeds, or an average of them, and a real benchmark
  far larger than 5 DMR / 19 P25 / 5 NXDN recordings (the local trunked
  systems, labelled by the decoders); (3) the one real POCSAG IQ recording
  is a poor witness: its channel alternates POCSAG 1200 and FLEX 1600 and
  the file carries narrow periodic artefact lines (one measurement saw a
  comb every 512 Hz in the envelope, a second an 800 Hz grid in the
  spectrum - not settled); its channels are at about -10.25 and +14.6 kHz,
  not where the index first had them

### Why the real recordings fail: the per-recording analysis (2026-11-21)

Every failing real signal of the shipped model was traced one by one
(truth from the project's decoders; how it was fed; detection; features
against the synthetic rows of its class; per-snapshot output; tracker;
synthetic twins; an experiment per cause): 38 failing rows of the public
narrowband digital recordings, 47 of the own native captures. **The
real-recording tables above understate the classifier: most failures are
in the evaluation and around the model, not in the features or the
training.** The evaluation, the tracker, the view fallback and the image
rule were fixed the same day (the next section); the rest is the work list.

- **Evaluation and truth, 44 of the 85 rows** (`eval_real.py`, the
  library's index): the 5-channel capture was read as one interleaved
  stream (0 of 8 right; antenna 0 alone 7 of 8); 14 rows of bursty voice /
  payload channels are not on air in the 4 s window that is scored; wrong
  truth rows (P25 Phase 2 voice listed as Phase 1, channels at other
  offsets, a carrier that does not exist, two tones of one FSK device as
  two OOK devices); a narrow recording placed into the 2.4 MHz band keeps
  its own floor ~1 dB above the white fill, and the detector reports that
  band as a 70-100 kHz signal (9 rows; replacing the floor outside the
  signal with flat noise makes all 9 right at 0.86-1.00); two IF-filtered
  files whose passband noise became a "noise-like signal"
- **The tracker absorbs a correctly labelled channel into a wide weak
  track** (~17 public rows end this way; also at runtime: key-up clicks,
  packet splatter, band-wide floor flutter): a narrow track inside one at
  least 2x wider is absorbed while both have one hit, and from then on the
  channel's detections only keep the wide track alive. In 12 of the 15
  DMR / P25 / NXDN rows that fail in every fit the model's own output on
  the channel is right at 0.84-1.00 per snapshot. Experiment (a channel
  >= 2 kHz wide and >= 6 dB stronger is neither absorbed nor counted as a
  piece): library confirmed top-1 177 -> 186, shown-correct 117 -> 126, own
  captures unchanged; the 2 kHz floor is needed (without it NFM carriers
  split off); side effect to check: a dPMR recording then reads NXDN 0.98
- **The 96 kHz view has no 12.5 kHz class** (no P25, P25 Phase 2, DMR,
  NXDN, YSF, D-STAR, MPT1327, NFM voice): training keeps a class in a view
  only with >= 100 examples and the composer made 46-96. A real channel
  detected wider than 10.8 kHz (a shoulder, a neighbour, three adjacent
  simulcast channels, ghost copies) is sent to a model that cannot name
  it - this, not the features, is why those rows did not move in any fit.
  Experiment (a view-1 detection 10.8-40 kHz wide is also classified in
  view 0, the more probable known class wins) plus a tighter IQ-image
  rule: channels on air at the busy local trunked sites 66 -> 77 of 81
  right; no regression on 44 synthetic single signals (not yet run on the
  impaired synthetic set or the public library)
- Detector: the IQ-image rule dropped a real control channel 1.5 kHz off
  the exact mirror of a 27.7 dB stronger one (it allows half a bandwidth);
  a max-hold "burst" region 1.2-2.2 MHz wide bridges continuous
  detections and swallows channels; a +-1 dB band-wide level flutter is
  taken for a burst; wide-shift FSK still arrives as its tone humps (FLEX
  6400 / 4, DFM, ISM FSK); the VOR's detected width flips 0.1 / 2 kHz and
  the tracker then absorbs it into a ~1 dB receiver hump
- Bank: the TETRA generator repeats an identical frame, so `frame_c` shows
  peaks of 2-4 at the slot and frame lags where real TETRA shows ~0
  (replacing that one group by the class mean turns unk_psk into tetra
  0.98-1.00); radiosonde types without a generator (DFM, MRZ, iMet-4: 6
  rows); a "wide pulse" P25 at ~1.5x the C4FM deviation (the bank allows
  +-10 %); weak broadcast FM is detected 100-130 kHz wide, the synthetic
  rows 60 kHz
- Receiver and recordings: one crowded local capture holds 34 third-order
  intermodulation products (the product of three strong channels
  correlates 0.46-0.97 with each; the DMR decoder itself syncs on some); a
  public 2.4 MS/s capture has copies of every strong carrier at +-12.5 /
  -25 kHz; LoRa packets at -7..-2 dB are below what an energy detector
  sees; NR against other OFDM at 875 MHz is ambiguous in 0.5 s
- Training noise explains 2 of the 85 rows
- What the shipped model really does on local signals: of the 81 channels
  on air in the scored windows of the busy trunked-site captures 66 are
  right (81 %); on 27 further channels identified with the decoders 23
  (P25 14 of 16, DMR 6 of 8, MPT1327 3 of 3)

### Results (2026-11-21): a fair evaluation, core fixes without retraining, global thresholds

The same weights as phase 5 (layout v3, no retraining); what changed is how
the real recordings are scored, three rules around the model (Core: the
tracker's absorption rules, the second look in view 0, the IQ-image test)
and the thresholds in the model's metadata.

- **The evaluation** (`tools/sigclass/eval_real.py`; its docstring has
  every rule; `--selfcheck` feeds synthetic signals four ways and a silent
  and a noise file: 10 of 10, and the OLD feed fails both IF-filtered
  cases): multi-channel files one antenna at a time; a row is scored only
  while on air (the library's `on_air` / `on_air_s`: an intermittent row
  needs >= 2 s on air in a 4 s window or one whole transmission; several
  windows per long capture, each row once); `classes` on a shared channel;
  a row takes the strongest overlapping track (within 10 dB of the
  strongest, then best overlap; a band-wide row only tracks >= 25 % of its
  width); narrow recordings are band-limited to the signal band plus a
  margin and filled at the level beside the signal (the recording's own
  floor and band edges are not presented as a signal), IF-filtered files
  are filled from inside their passband, leading zeros are skipped,
  `notch_dc` attenuates instead of injecting noise; confirmed / probe /
  unconfirmed per row from what the library states; false labels = drawn
  tracks on no row, per capture. The feed may remove what the recording
  device added, never clean the signal itself
- Rows scored / top-1 / family - (1) old evaluation + the core of f045b13,
  (2) new evaluation + that core, (3) new evaluation + this core:

  | set | (1) | (2) | (3) |
  |---|---|---|---|
  | own native captures | 110 / 68 / 69 | 123 / 103 / 104 | 123 / 113 / 112 |
  | ... the busy trunked sites | 57 / 30 / 33 | 83 / 67 / 69 | 83 / 77 / 77 |
  | public, decoder-confirmed | 357 / 177 / 227 | 343 / 187 / 228 | 343 / 188 / 229 |
  | ... without ISM OOK / FSK | 110 / 59 / 78 | 96 / 67 / 77 | 96 / 69 / 79 |
  | discriminator audio | 29 / 11 / 16 | 29 / 13 / 18 | 29 / 13 / 18 |
  | open set (right) | 42 of 51 | 43 of 53 | 42 of 53 |

  Confirmed per class (1) -> (3): DMR 3 of 5 -> 5 of 6, P25 Phase 1 9 of
  19 -> 12 of 15, P25 Phase 2 1 of 2 -> 2 of 5, NXDN 2 of 5 -> 5 of 5, YSF
  1 of 3 -> 3 of 3, TETRA 2 of 3 -> 2 of 3, AIS 0 of 2 -> 2 of 2,
  radiosonde 3 of 14 -> 6 of 14, ISM FSK 21 -> 22 of 98, ISM OOK 97 of 149
  (unchanged), WFM 10 of 13, DAB 9 of 9, VOR 3 of 3. **ISM is now the
  public set's weak spot (128 of its 155 wrong rows) and has not been
  analysed row by row**
- Sure labels (p >= the class's `min_p`, else `min_confidence`), right /
  wrong: own captures 61 / 0 -> 96 / 0 -> 104 / 0 (sure share 0.56 -> 0.85);
  public confirmed 78 / 8 -> 84 / 8 -> 86 / 8. False labels on single-service
  own captures 0 sure / 2 unsure throughout; the busy sites 22 / 33 (mostly
  real channels nobody identified), the intermodulation capture 4 sure
- Synthetic capture-level regression set (2,000 composed captures of 2 s,
  composer seed 31, 6,255 signals, track labels): right 0.631 -> 0.648,
  false labels 176 -> 140 (at a signal's mirror band 61 -> 30); no class
  loses more than one signal; NXDN / P25 / DMR twins at 30 / 45 / 55 dB now
  6 of 6 each (NXDN was 6 / 4 / 2). Detector acceptance byte-identical
- Strict debug playback through a TEST build, two runs: 27 and 28 of 28
  (f045b13: 28 and 27); the miss is one stray "Unknown OFDM 52 %" among
  the 14 tracks of `ism-six-devices`; DMR (73-78 %) and DVB-T (72-73 %) are
  right but unsure
- Cost per snapshot (i7-11800H, load ~3): one narrow signal 21.6 ms, one
  wide 29.7 ms (both unchanged); a busy capture with 31 signals 89 -> 98 ms
  (the second look: 19.5 % of detections on synthetic scenes take it,
  0.27 % take its answer)
- **Thresholds, now fitted without any own capture** (`thresholds.py
  --real-group confirmed`: synthetic validation + the public confirmed rows
  with crc32(entry id) even): the phase 5 values plus radar 0.863, unk_fsk
  0.992 and ism_ook 1.006 (never sure); `min_confidence` 0.82. Against the
  old recipe (which refits to exactly the phase 5 values): own captures 104
  / 0 either way; the held-out public half 44 / 5 (0.90) -> 35 / 1 (0.97),
  sure share 0.28 -> 0.21. The price: an "ISM device (OOK)" label is always
  drawn with "?" - one confidently wrong label in the fitting half does
  that (the rule is zero-tolerance per class; a precision target would be
  less blunt), and the OOK / FSK truth of the rtl_433 files is itself
  unchecked
- Still wrong on the own captures (10 of 123): 6 channels inside 1.4-2 MHz
  max-hold "burst" tracks at one crowded site (the bridging rule was not
  attempted), 1 P25 voice channel merged with the receiver's ~251 kHz hump
  comb, 1 weak DMR channel merged with a neighbour, a LoRa packet below
  the noise, a weak FM station. A dPMR recording (no class) reads "NXDN
  0.98": the model's own output on that channel - dPMR is 4-FSK at 2400
  symbols/s like NXDN48 - which the old tracker bug had hidden

### Why the ISM recordings fail (2026-11-21, the core and model of 59e465e)

The 128 failing ISM rows of the public set (52 OOK, 76 FSK; nearly all
files of the rtl_433 test corpus: one device's burst(s), 0.1-2 s, mostly
250 kS/s, rows without an offset) traced one by one, with OOK / FSK decided
from the IQ itself (envelope keyed at one frequency, or constant envelope
with two frequency levels - the measure finds 183 of the bank's 184 ISM
clips right) and synthetic twins built from each file's measured bit time,
tone spacing, packet times and SNR. Not fixed yet.

- **FSK is a real gap in the training bank: 37 of the 76 FSK rows.** Clean
  twins fail like the recordings (26 of 94 right against 22 of 98; the
  wrong twins read LoRa, unknown FSK, unknown pulses). The pass rate
  follows the bank: bits of 45-65 us (its WH24 / TPMS kinds) 14 of 25
  right, bits >= 130 us 1 of 26, modulation index above 10 3 of 24, packets
  >= 100 ms 0 of 19. 50 of the bank's 80 FSK clips are those two kinds and
  the generic ones never exceed an index of ~5.8; 40 of the 94 measured
  devices are above 5 - slow keyfobs, TPMS, tank gauges with 250-1000 us
  bits and tones 40-120 kHz apart (index 20-60). The 2.4 MHz view has no
  ism_fsk class at all (75 training rows, 100 needed): 0 of 22 real rows
  and 0 of 36 twins right there
- Fragments are the symptom of the same gap: with an index >= 5 the tones
  are detected apart (46 of 90 FSK rows partly or wholly; 12 of 16 above
  20) and each tone alone is an on / off keyed carrier - 17 FSK rows end
  "ISM device (OOK)". The tone-pair merge of the v4 branch did nothing
  because it tests only neighbours in frequency (there are pieces between
  wide-shift tones) and its 427 us frames are longer than most bits, so the
  tones are on together in a frame. Testing all pairs makes 26 fragments
  whole, but only 5 then read ISM FSK - the model does not know that signal
- **The evaluation, 38 rows**: for a row without an offset the track with
  the most hits and the largest overlap with the 250 kHz recording band is
  often a band-edge piece or splatter (rescored against the measured band:
  OOK +17 / -4, FSK +7 / -3); files under 0.5 s are one short snapshot (62
  of those 99 rows fail), files of 0.5-1 s lose their tail
- **Truth: 9 rows have the wrong class** (5 indexed FSK are keyed PWM: three
  KeeLoq, two Fineoffset; 4 indexed OOK are FSK), 14 are undetermined (no
  sample rate, clipped, too short), 5 "OOK" rows are ASK with a residual
  carrier. The one confidently wrong ISM OOK label that made the whole
  class never sure (`min_p` 1.006) is one of them: the label was right.
  With that row corrected the same threshold rule gives ism_ook 0.98 and
  ISM sure labels on the public rows go from 6 right / 1 wrong to 29 / 2
- OOK, ~16 rows: real hard-keyed devices with 0.4-2 ms pulses are detected
  wide (57 % of real OOK tracks in views 2-3, 11 % of the training rows)
  and their envelope and complex autocorrelation decay over ~1 ms where the
  bank's decay within ~0.1 ms; replacing the `frame_*` groups by the class
  mean turns 16 of 49 right, no other group more than 10. Also missing:
  pulses of 10-80 us (meter transmitters), keying depths of only 6-20 dB
- One label or two: as scored 119 of 247; with OOK <-> FSK swaps counted
  right 140 (measured truth and band: 137 -> 160 of 240); sure labels 69 ->
  80. A merge loses only the modulation hint (both start the `ism` plugin);
  it does not touch the 107 rows that end outside ISM (none 33, LoRa 19,
  unknown FSK 16, unknown pulses 15)
- These labels are fragile: another noise-fill seed flips 26 OOK rows,
  showing a burst in a full 0.5 s snapshot instead of a short one 58. Rows
  never right in any of five fits: 35 OOK, 61 FSK
- The stray "Unknown OFDM 52 %" of the `ism-six-devices` playback is a
  keying sidelobe 54-64 kHz below one device's burst: the splatter rule
  wants the piece at most half the burst's width and reaches 48-56 kHz
- The work list this gives: generic FSK devices in the bank with the bit
  time (10 us - 2 ms) and the tone spacing (10-200 kHz) drawn independently
  (index up to ~60), packets of 2 ms - 1 s with repeats, enough of them for
  the 2.4 MHz view (the 94 twins are the synthetic check: 26 right today);
  OOK with long hard-keyed pulses, very short pulses and shallow keying;
  the library's rows with their measured class, offset, width and on-air
  times; then the all-pairs tone merge and a wider splatter rule. The bank
  changes need a retrain, judged over several seeds

### Results (2026-11-22): corrected ISM truth, two detector rules, a wider bank, ensembles - the weights NOT replaced

What changed: the library's ISM truth (9 class changes measured from the IQ,
14 rows `truth: "undetermined"` - out of every score -, 236 rtl_433 rows with
their measured offset, band, SNR and burst times; `eval_real.py` honours
`truth`), the detector's FSK tone merge and keying-sidelobe rule (Core), the
bank additions (Training), all training data regenerated (Z1-Z4, 59 000
captures, test ZT 4 000, with the new detector), seven fits a generation,
averaged ensembles (model format 4). Two generations: **A** with the P25
deviation widening of the brief (0.8-1.6 x in 35 %), **B** without it (the
same caches with those rows dropped - see Training: it laid P25 over DMR /
NXDN / YSF). Every table below on the CORRECTED library; "shipped" = the model
and tool of a7f3708 re-run on it; "final tree" = the shipped weights with this
round's detector (what `sigclass.model` + the code are now). Track level; the
evaluation of 2026-11-21. Exact (family).

| set | shipped | final tree (shipped weights) | A: 7 single fits min / median / max | A: ensemble 1,2,5,6,7 | B: 7 single fits | B: ensemble 1,2,5,6,7 |
|---|---|---|---|---|---|---|
| public decoder-confirmed (336) | 193 (244) | 196 (253) | 245 / 253 / 263 | 263 (296) | 242 / 252 / 258 | 262 (290) |
| ... without the ISM classes (96) | 69 (79) | 69 | 68 / 69 / 70 | 68 | 67 / 69 / 70 | 69 |
| ... ISM (240): two classes | 124 | 127 | 176 / 183 / 195 | 195 | 173 / 182 / 189 | 193 |
| ... ISM: OOK <-> FSK swaps right | 153 | 144 | 198 / 201 / 208 | 216 | 194 / 201 / 209 | 212 |
| ... ISM: family | 165 | 175 | 201 / 206 / 211 | 215 | 194 / 204 / 211 | 208 |
| ... ISM OOK (146) / FSK (94) | 94 / 30 | 94 / 33 | 101-118 / 70-77 | 114 / 81 | 100-116 / 73-78 | 115 / 78 |
| ... half A (165, the tuning half) | 98 | 99 | 117 / 124 / 127 | 131 | 121 / 125 / 127 | 128 |
| ... half B (171, test) | 95 | 97 | 124 / 129 / 136 | 132 | 121 / 128 / 131 | 134 |
| own captures (122 of known class) | 112 | 112 | 104 / 108 / 111 | 110 | 105 / 110 / 113 | 108 |
| ... busy trunked sites (83) / single (35) / IM (4) | 77 / 33 / 2 | 77 / 33 / 2 | 70-76 / 32-33 / 2 | 75 / 33 / 2 | 71-77 / 32-34 / 2 | 73 / 33 / 2 |
| own: sure right / sure wrong | 104 / 0 | 104 / 0 | 73-103 / 0-2 | 101 / 1 | 90-104 / 0-4 | 102 / 0 |
| public confirmed: sure right / wrong | 70 / 0 | 69 / 0 | 55-68 / 0-1 | 116 / 0 | 61-95 / 0-4 | 62 / 1 |
| ISM FSK twins (94) / OOK twins (146) | 26 / 131 | 24 / 133 | 62-76 / 130-136 | 71 / 137 | 60-72 / 127-136 | 71 / 139 |
| synthetic regression set: track right / false labels | 0.649 / 140 | 0.648 / 127 | 0.640-0.645 / 114-131 | 0.648 / 102 | 0.640-0.647 / 101-140 | 0.650 / 109 |
| synthetic val / test top-1 | - | - | 0.889-0.899 / 0.866-0.875 | 0.907 / 0.883 | 0.895-0.902 / 0.870-0.883 | 0.910 / 0.886 |

- **Averaging** (item 12, judged on the tuning data only): generation A, half
  A singles 117-127 (median 124, spread 10), five 3-member ensembles 127-132
  (spread 5), three 5-member ensembles 128-131 (3); synthetic val 0.889-0.899 /
  0.9035-0.9062 / 0.9059-0.9068. Higher than the median single fit and a
  smaller spread: implemented as model format 4 (Core). The public sure share
  rose most (A: 116 right / 0 wrong against 55-68 for one fit)
- **Choice** (synthetic val + public half A only): among the 5-member ensembles
  the highest half A, then val: A 1,2,5,6,7 (131, 0.9068); B 1,2,5,6,7 (128,
  0.9097). Thresholds `thresholds.py --real-group confirmed --prec 0.95`: A
  gives `ism_ook` 0.97 and `ism_fsk` 0.99 (sure possible - a confidently wrong
  half-A ISM row no longer forces "never"), B gives both 1.01 (a half-A ISM OOK
  row wrong at p 1.00): B's ISM labels are never sure. Unknown families (B):
  unk_fsk 1.01, unk_noise 0.87, unk_ofdm 0.82, unk_pulse 0.943, unk_psk the
  global min_confidence 0.70
- **Why not shipped** (the acceptance stated before generation B's numbers
  were seen: own captures at most one row below with no sure-and-wrong label,
  non-ISM public at most one below, playback 28 / 28 in one of two runs and >= 27
  in the other, ISM / twins / public sure labels better, false labels not
  higher): A's ensemble 110 own (-2) with one sure wrong, playback 27 and 27
  (DVB-T read "ATSC 3.0" 71-74 % in both); B's ensemble 108 own (-4) and fewer
  public sure labels (62 / 1 against 70 / 0). The own-capture rows lost:
  P25 channels of the 499.8 MHz site and of the 5-antenna 142.3 MHz capture
  (to DMR, unknown PSK, none - in 1-5 of 7 fits each, both generations) and
  the 526.5 MHz DVB-T band-edge capture ("Unknown OFDM 0.65-0.82" in all 14
  fits; the shipped weights on the final tree still read DVB-T, so it is the
  training, not the detector). Not tuned on: they are test data
- **The final tree** keeps the shipped weights: with the new detector they
  give own 112 (unchanged), non-ISM 69, public confirmed 196 (+3), ISM family
  175 (+10) but OOK <-> FSK-swap score 144 (-9: whole FSK detections the old
  weights never saw), FSK twins 24 (-2), false labels on single-service public
  recordings 9 -> 6 sure, 67 -> 56 unsure, on the synthetic regression set 140
  -> 127. Strict playback through a TEST build of the final tree, two runs: 28
  and 28 of 28 (25 / 24 sure; POCSAG, DVB-T 55-69 %, wildlife or DMR /
  radiosonde unsure); `ism-six-devices` without a stray label (6 / 14 tracks,
  all ISM). Generation A's ensemble: 27 and 27. `eval_real.py --selfcheck` 10 of
  10 (shipped weights and A's ensemble), `selftest` passes, detector
  acceptance set byte-identical, `make kraken_doa sigclass-tool` without a
  warning
- **What remains weak**: P25 against DMR on the weak channels of the two P25
  sites (the new fits; the shipped weights get them); DVB-T read as ATSC 3.0 in
  the playback (both generations; known since phase 3) and the 526.5 MHz edge
  capture; the ISM rows still wrong (~45 of 240) are mostly short files read in
  one short snapshot; the public sure labels of generation B. Not in this
  round: generators for DFM, MRZ, iMet-4, dPMR
- Reproduce: `tmp/retrain/bin/` - `stage_lib.py` (the library staging),
  `frag_twins.py` / `frag_syn.py` (the fragment rates), `gen.sh` (the data),
  `truth_regen.sh` + `drop_devwide.py` (generation B), `fit.sh` / `fit2.sh`,
  `make_all_ens2.sh` (`train.py ensemble`), `evalm.sh` / `evalm2.sh`
  (eval_real + thresholds + `report.py` + twins + the regression set),
  `summary.py`, `syn_eval.py`, `fsk4_val.py`; caches kept in
  `~/.cache/kraken_sigclass/ds_2026-11-22/`; the best new models in
  `tmp/retrain/ev/e12567_thr.model` (A) and `ev/f12567_thr.model` (B)

### Experiment (2026-11-22): other classifiers on the same features - boosted trees and a tree + MLP stack are better; nothing shipped

The question: does another CLASSIFIER on the same 1,086 features and the same
synthetic rows (generation B above) do better than the per-view MLP - more
accurate, steadier across seeds, less prone to one class's data moving
another's? Left out on the user's instruction: decoder confirmation and deep
networks on raw samples / spectrograms. Nothing in the tree changed.

**Harness** (only the classifier is swapped): a scratch build of the core
dumps every detection of every evaluated capture with its features, plus the
view-0 second look of every detection that qualifies; Python applies the
second-look rule and the RF mask to any method's per-view probabilities; a
tracker-only replay mode of the tool turns them into tracks; scoring is
`eval_real.py`'s own functions and `thresholds.py`'s recipe. Validated before
use: numpy against the dumped C++ max |dp| < 1e-6 with every second-look
decision equal; with the shipped weights the library table equals
`eval_real.py`'s in every column (checked again against the table of the
round above: 663 of 663 rows the same label; the averaged model 662 of 663),
the regression set gives 0.648 / 127 and the playback emulation 28 of 28; the
in-harness MLP trainer reproduces a fit of the round above to 1.6e-6. One
method costs ~15 s to evaluate. The playback column is that offline emulation
(each entry looped 40 s at the live cadence, the service's publish rule), not
a live run.

Choices (the LightGBM configuration, stack weights, thresholds) used the
synthetic validation split and public half A only; half B and the own
captures were looked at once per finished method. Cells are min / median / max
over seeds or draws (count in the header). LGB = LightGBM 4.7.0, one model
per view, 7 leaves, learning rate 0.05, early stop on val macro recall, the
trainer's class weights; the stack averages probabilities with the weight
picked by val NLL (0.3 MLP / 0.7 LGB).

| | shipped weights | MLP single (7) | MLP 5-average (6) | LGB single (5) | LGB 3-average (5) | MLP 5-avg + LGB (5) | 1 MLP + 1 LGB (5) |
|---|---|---|---|---|---|---|---|
| synthetic val / test top-1 | .895 / .866 | .900 / .876 | .910 / .885 | .914 / .881 | .915 / .880 | .920 / .889 | .917 / .888 |
| val cross-confusions 4-FSK / OFDM / ISM | 38 / 66 / 31 | 43 / 87 / 22 | 36 / 56 / 20 | 29 / 31 / 22 | 29 / 27 / 21 | 28 / 21 / 19 | 30 / 26 / 20 |
| public decoder-confirmed (336) | 196 | 242 / 252 / 258 | 257 / 258 / 262 | 270 / 278 / 281 | 274 / 278 / 280 | 279 / 279 / 281 | 270 / 279 / 280 |
| ... without ISM (96) | 69 | 67 / 69 / 70 | 68 / 69 / 69 | 69 / 71 / 72 | 69 / 70 / 71 | 70 / 71 / 71 | 70 / 71 / 72 |
| ... ISM, two classes (240) | 127 | 173 / 182 / 189 | 188 / 189 / 193 | 201 / 207 / 209 | 204 / 208 / 209 | 208 / 209 / 210 | 200 / 208 / 209 |
| ... half A (choice) / half B (test), median | 99 / 97 | 125 / 128 | 127 / 132 | 136 / 140 | 138 / 140 | 138 / 142 | 136 / 141 |
| own captures (122) | 112 | 105 / 110 / 113 | 108 / 109.5 / 112 | 109 / 111 / 112 | 111 / 111 / 111 | 111 / 111 / 111 | 111 / 111 / 112 |
| ... P25 channels of the busy sites (50) | 49 | 43 / 47 / 49 | 45 / 46.5 / 49 | 47 / 49 / 49 | 49 / 49 / 49 | 49 / 49 / 49 | 49 / 49 / 49 |
| own: sure right / sure wrong (median; range of wrong) | 104 / 0 | 95 / 0 (0-4) | 103 / 0 (0) | 108 / 2 (1-4) | 108 / 3 (2-3) | 109 / 2 (2-3) | 109 / 2 (0-3) |
| public half B: sure right / wrong (median) | 35 / 0 | 31 / 0 | 31 / 0 | 30 / 2 | 30 / 2 | 44 / 3 | 44 / 4 |
| FSK twins (94) / OOK twins (146), median | 24 / 133 | 67 / 134 | 68.5 / 138 | 73 / 137 | 75 / 136 | 75 / 141 | 73 / 140 |
| synthetic regression set: right / false labels, median | .648 / 127 | .645 / 120 | .648 / 101.5 | .652 / 90 | .654 / 85 | .658 / 65 | .656 / 80 |
| playback emulation (28): right, sure (median) | 28, 26 | 27, 25 | 27, 25 | 28, 27 | 28, 27 | 28, 28 | 28, 28 |
| global `min_confidence` the recipe gives (median) | 0.82 | 0.81 | 0.70 | 0.73 | 0.72 | 0.64 | 0.64 |

The others (medians): extra-trees public 275, non-ISM 68, own 105,
regression set .610 / 62, 255 MB; multinomial logistic regression 225 / 68 /
108 / .633 / 124; class prototypes in the MLP's last hidden layer 252 / 70 /
107 / .637 (many rows end hidden); a family stage then a specialist per
family, MLP stages 238 (227-258) / 70 / 111 / .630, LGB stages 268 / 71 / 110
/ .639; the flat model with specialists only inside the confusable groups
(4-FSK, OFDM, ISM OOK / FSK), MLP 251 / 69 / 110 / .643, LGB 269 / 71 / 111 /
.654. DMR 5 of 6, P25 12 of 15, P25 Phase 2 2 of 5, NXDN 5 of 5 and YSF 3 of
3 on the public rows with EVERY method: those rows are not the classifier's
to win.

- **LightGBM is better than the MLP by more than the seed spread**: public
  278 against 252 (single) and 258 (five averaged), the regression set's
  false labels 85-90 against 101-120, the playback emulation 28 of 28 in every
  fit with DVB-T right, half as much seed churn (below). Almost all of the
  gain is ISM (+18 to +20 of 240); the rest of the public rows gain 2 of 96
  (radiosonde, FLEX). The own captures do not gain (111 against 108-112): the
  busy sites' P25 channels come back to the shipped weights' 49 of 50, the
  DVB-T band-edge capture reads "Unknown OFDM" in every new fit of every
  method, 5G NR reads LTE (unsure, 0.52-0.61) in the stacks
- **The stack is the best and the steadiest** (public spread 2, own 111 in
  all five draws, regression set .658 / 65, playback 28 right and 28 sure);
  one MLP + one LGB keeps nearly all of it
- **The open cost is trust**: the tree-based methods are sure and wrong on
  2-3 own rows (the averaged MLP on none) and on 2-4 public half-B rows.
  The own rows are in every fit the two MPT1327 control channels of the
  intermodulation-dominated 416.5 MHz capture, read "carrier" at 0.84-0.86;
  the public ones sit at p 0.65-0.72 - above the 0.64 the threshold recipe
  gives the stack, below the shipped 0.82: the recipe trades a larger sure
  share (half B 0.28 against 0.18) for them. A stricter precision target was
  not tried
- **The isolation test** (each method trained with and without the new ISM
  kinds, the bank's ism_fsk clips 80-239 and ism_ook 104-203; decisions
  changed on NON-ISM signals: 40,182 synthetic val rows / 96 public / own):

  | | seed alone: val / public / own | data change: val / public / own | public ISM, full -> without |
  |---|---|---|---|
  | MLP single | 2603 / 15 / 5 | 2626 / 14 / 8 | 182 -> 124 |
  | LGB single | 1246 / 3 / 5 | 1447 / 3 / 6 | 207 -> 131 |
  | family stage + specialists, MLP | 2398 / 9 / 7 | 1900 / 7 / 8 | 168 -> 121 |
  | family stage + specialists, LGB | 1022 / 7 / 6 | 1008 / 3 / 6 | 197 -> 122 |
  | MLP 5-average (against a disjoint five) | 1115 / 10 / 5 | 1331 / 9 / 6 | 189 -> 139 |
  | MLP 5-avg + LGB 5-avg | 465 / 3 / 1 | 728 / 2 / 2 | 208 -> 137 |

  For the flat MLP, taking the new ISM data away changes as many non-ISM
  decisions as a different seed does: the "unrelated decisions moved" of the
  round above (P25 to DMR, DVB-T to ATSC 3.0) was seed noise, not one
  family's data disturbing another's - and the shipped weights' own-capture
  score sits at the top of the single-fit range. An ISM specialist bolted
  onto the model trained without the new kinds is perfectly isolated (0
  public non-ISM decisions change) and recovers 5-9 of the ~58 ISM rows: the
  gain comes from the shared model routing the new kinds INTO the ISM family
  (away from unknown FSK / LoRa / none), not from the OOK / FSK split. No
  method keeps ISM's gain and leaves the rest where it was; what reduces the
  churn is averaging and trees
- **Not worth pursuing**: the hierarchy (worse on ISM, the twins and the
  regression set), specialists where needed (no gain), extra-trees, logistic
  regression, prototypes. Logistic regression still gets 108 own and 68
  non-ISM: the features do most of the work outside ISM
- **Cost**: MLP 0.05 ms per detection (3.7 MB, ~2 min to train); one LGB
  0.31-0.48 ms in LightGBM's own C++ predictor on one core of the loaded dev
  machine (view 0 is 6-8 thousand trees; 1.9-3.2 MB; 10-19 min to train),
  estimated 0.7-1.2 ms on a Pi 5 - not measured there, and against the ~0.5 ms
  the model was budgeted; 1 MLP + 1 LGB ~0.35 ms, 5 MLP + 5 LGB 1.7-2.9 ms.
  Shipping it would need a tree evaluator in `model.cpp` (a member type of
  model format 4, bounded loading, fuzzing, parity against LightGBM),
  LightGBM (MIT) as a training-only dependency, and thresholds that deal with
  the "carrier" case
- **Not tested**: XGBoost, a random forest, one-vs-rest, feature-group
  dropout; the LGB grid was small (5 configurations on view 1, 2 full
  candidates); the LGB and stack validation numbers are optimistic (early
  stopping and the stack weight used val); timings under load
- **Decision (Carl, 2026-11-24): the fast per-view MLP stays; no tree model
  or stack is built.** The gain was almost all ISM devices, and those are
  not critical - the band a signal is in already says "ISM" (the page's
  Bands bar names it). Do not reopen this without a new reason; the shipped
  weights stay as they are
- Kept in `~/.cache/kraken_sigclass/arch_2026-11-22/` (`bin/` the harness and
  the methods - paths point at the job scratch -, `src/` the dump / replay
  tool, `sets/` the cached dumps with the pinned library index, `tables/`
  the full 79-row table and the churn table, `models/` the LGB, MLP,
  averaged and stacked models) and `ds_2026-11-22/genB/` (the generation-B
  rows)

### Investigation (2026-11-24): can a look be made faster? Yes - P1-P5 adopted, S1 merged (see *Adopted* at the end)

(Written before the merge as the investigation's report; what was adopted,
and the measurements of the merged code, are in *Adopted (2026-11-24, the
speed merge)* at the end of this section.)

The question (Carl): "Is there any way to further optimize the
classification speed?", with the MLP kept as it is. Two meanings: the CPU
of one look (0.5 s of one tuner: detector -> views -> features -> model ->
tracker), and the time until a signal has its label - the service looks
every `clamp(look / 0.04, 1 s, 10 s)`, so a cheaper look is an earlier next
look once a look costs more than 40 ms (a busy band here; every band on a
Pi 5). All numbers: i7-11800H, one pinned core, thread CPU time, the
minimum over alternating rounds on a shared machine (no `perf` here, so no
cycle counts). The Pi 5 was NOT measured.

**Where a look's time goes** (the shipped core, ms):

| stage | 0 signals | 1 narrow | 1 band-filling | 8 (ISM) | 16 narrow | 25 mixed | 32 narrow (P25) |
|---|---|---|---|---|---|---|---|
| whole look | 21.9 | 23.9 | 33.8 | 62.8 | 51.9 | 102.3 | 92.8 |
| convert, long FFTs, short spectrogram | 13.7 | 13.3 | 13.4 | 13.7 | 14.1 | 13.7 | 12.4 |
| detector: noise floor, burst search, band-fill | 9.8 | 9.5 | 9.7 | 9.9 | 9.9 | 9.5 | 8.6 |
| detector: FSK tone-pair test | 0 | 0 | 0 | 9.3 | 2.2 | 9.4 | 6.1 |
| detector: per-detection measurements | 0 | 0.1 | 5.3 | 2.1 | 1.5 | 2.5 | 3.2 |
| channelizer | 0 | 0.06 | 1.4 | 5.3 | 0.9 | 6.0 | 2.2 |
| features | 0 | 1.6 | 5.3 | 23.7 | 24.7 | 66.7 | 69.2 |
| model | 0 | 0.06 | 0.06 | 0.7 | 0.8 | 1.8 | 2.0 |
| tracker | <0.01 | <0.01 | <0.01 | <0.01 | 0.01 | 0.02 | 0.04 |

A fixed ~22 ms (transforms and the detector's searches) plus 1.5-2.5 ms of
features per detection (a full-rate view-3 signal ~8 ms). The model is 2 %
of a busy look. The model reads 1,056-1,081 of the 3,134 values; the unread
ones (`symseq`, constants) cost < 0.01 ms to compute - not worth removing.

**The candidates** (commits on `sigid-speed`, base 9751af3; each its own
commit):

| | change | saving | the answers |
|---|---|---|---|
| P1, P5 | burst search: four frames' prefix sums side by side; a branch-free "any box over threshold" test per scale first (2230845, cc58392) | ~5 ms of every look (7.7 -> 2.5 ms) | bit-identical |
| P2 | tone-pair test: band powers cached per round, packet frames counted in one pass (0280c64) | 1.3-2.2 ms of a busy look | bit-identical |
| P4 | the symbol group's short Hann window from the window cache (187e076) | ~0.05 ms a detection | bit-identical |
| P3 | a branch-free `fast_atan2` and two-loop discriminators that vectorise (a204743) | 0.1-0.2 ms a detection | NOT identical: `-ffast-math` reorders the sums, the last bits of the IF move and the symbol group's rate / timing choice can flip |
| P1-P5 | together | 4.0 / 4.2 / 9.3 / 7.5 / 12-14 ms at 0 / 1 / 8 / 16 / ~30 signals = 13-18 % | as P3 |
| S1 | a track that is settled (>= 3 hits) and sure is not classified again in every look - its detection is only tracked; it is still classified in one look of four (core: an opt-in list of known bands for `analyze()`, 5926b61; service: d98a3c9) | on top of P1-P5, steady state: busy bands a further 24-36 % (27-51 % of the detections skipped) | changed, slightly: playback emulation 28 of 28, every published label the same; six own captures replayed 150 s each: 99.3 % of the published labels the same, 0.5 % different, 0.2 % missing |
| S1b | the same for every track with >= 3 hits, sure or not | a further 10-20 % | rejected: 5 % of the published labels differ, the playback loses a sure label |

Not prototyped (estimates): three quantiles from one copy in the
per-detection statistics, no reorder pass in the spectrogram's FFT, the
uint8 conversion fused into the first transform - about 2 ms together, same
answers; a spectrogram hop of 1024 instead of 512 - 3-4 ms, changes the
burst statistics. Not worth it: skipping unread features, a faster model,
the display's spectrum for the detector (wrong resolution, and the views
need the long FFTs anyway), shorter snapshots / fewer views / a lower cap on
detections (they change the model's inputs).

**Checked by the orchestrator** (an own set: 154 captures of the synthetic
regression set and the 21 own 2.4 MS/s captures, 164,047 detections;
`classify --track` and `features` compared byte for byte; scripts in
`~/.cache/kraken_sigclass/speed_2026-11-24/`): the core at P1 + P2 is
BYTE-IDENTICAL to the shipped one (features and output) and ~4 % faster on
that set; the core at P1-P5 is ~14 % faster (the minimum of five alternating
rounds) and differs in 64 of 164,047 detection labels (0.04 %; every one a
guess below p 0.6), 74 of 245,216 track rows, 134 detections cross 0.82 in
either direction, max |dp| 0.24 - that is P3; P4 and P5 alone were
bit-identical on the worker's set (1,280 snapshots) and are not separated
in the orchestrator's. The regression set scores the same with P1-P5
(0.648, 127 false labels). S1 was not re-measured; its service half was
never run in a receiver (syntax-checked only), and it touches the look loop
the multi-tuner rules of the same day changed.

**What it would mean on a Pi 5** (an ESTIMATE from the documented 3.5 x
factor, not a measurement): a look on an empty band 77 -> 63 ms; on a busy
band ~360 -> ~310 ms (P1-P5) -> ~205 ms (with S1), so the period there 8.9
-> 7.7 -> 5.1 s; with five tuners on busy bands a round 44 -> 26 s.
A one-command benchmark for a Pi (builds the shipped core and the branch's,
runs both alternately on 11 snapshots, prints the stage tables) is in
`~/.cache/kraken_sigclass/speed_2026-11-24/pkg/` (`./run_pi.sh`; eight of
its snapshots are cut from own captures: local use only).

**Open decision (then).** Recommended by the worker and the orchestrator: adopt
P1, P2, P4, P5 (same answers); P3 with them if 0.04 % of low-confidence
guesses moving is accepted (a different compiler moves more: the shipped
core built with clang 14 instead of GCC 11 changes 1 of 1,150 labels); S1
only on Carl's word, after a run in a receiver and on top of the
multi-tuner rules.

**Adopted (2026-11-24, the speed merge, branch `sigid-speedmerge`).** Carl:
"merge sigid-speed". Merged: the profiling scopes, P1-P5 and S1 (the core's
known bands and the service's policy, re-made on the multi-tuner look loop
- *Runtime*, Settled tracks). Measured against the core / service of
6eb5446 (the Signal ID branch before the merge); scripts and outputs in job
scratch `sigid3/w6/`:

- **The merge**: the core commits merged without a conflict next to the
  tracker's `erase()` and the burst-hump guard (no core file changed on both
  sides except `sigclass.hpp` / `tracker.cpp`, in different places); one
  conflict, the service's look: the prototype took the TUNER's tracker
  before the 9751af3 loop's analysis - re-made per band (*Runtime*, Settled
  tracks), with two rules the prototype did not have: a track that may not
  survive the look's expiry or the ceiling is classified, and the refresh
  count moves and restarts with its tracker
- **Same answers** (the acceptance set: 250 captures of the synthetic
  regression set, every 8th, and all 36 own 2.4 MS/s captures of the
  library - 7,399 snapshots, 168,448 detections, 275,151 track rows of
  `classify --track`; `features` on the 250 + the 29 short own captures:
  11,397 rows x 3,134 values): the merged core with P3 taken out (a204743
  reverted in a scratch copy) is BYTE-IDENTICAL to 6eb5446's - outputs and
  features. With P3 (as merged): every feature row moves in its last bits
  (median relative difference 2e-7; the largest |df| 1.94, a choice flip in
  the symbol group), 64 of 168,448 detection labels differ (0.038 %), 77 of
  275,151 track labels; 12 detections and 20 track rows cross their class's
  sure level (`min_p` / `min_confidence`) in either direction, and NO sure
  label changes its class; max |dp| 0.24. The tool with `--settled 0` prints
  byte for byte what the merged core's tool prints
- **The whole merged core against 6eb5446** (S1 is the service's; offline
  it is emulated with `classify --settled 1`):

  | | 6eb5446 | merged | merged, S1 emulated |
  |---|---|---|---|
  | synthetic regression set (2,000 captures, 6,255 signals): top-1 / false labels | 4109 / 129 | 4109 / 129 (1 carrier gained, 1 ACARS lost) | 4113 / 129 (+4 FM broadcast) |
  | real recordings, public decoder-confirmed: top-1 | 199 / 336 | 199 / 336 (0 of 663 rows differ) | 201 / 336 |
  | own captures: top-1; sure right / wrong | 115 / 123; 106 / 0 | 115 / 123; 106 / 0 | 116 / 123; 109 / 0 |

  The 4 rows S1 moves in the evaluation: two FM broadcast rows from
  "unknown PSK" to FM (right), an own DMR row from "none" to DMR (right),
  an unconfirmed ISM row from a SURE wrong "LoRa" to "none" - no sure and
  wrong label added, one removed. (The synthetic captures are 2 s: S1 can
  only act in their 4th snapshot)
- **Speed of a look, P1-P5** (the investigation's package, `run_pi.sh`
  with the two cores; thread CPU time, 6 rounds x 8 looks per file,
  alternating, pinned to the idlest core; i7-11800H at load 7.5-8.9 - the
  machine was shared; ms):

  | snapshot (detections) | 6eb5446 min / median | merged min / median | saving (min) |
  |---|---|---|---|
  | noise (0) | 22.9 / 26.5 | 17.5 / 20.5 | 24 % |
  | one narrow (1) | 24.3 / 28.6 | 18.9 / 22.4 | 22 % |
  | DVB-T (1, band-filling) | 35.4 / 41.3 | 28.6 / 33.3 | 19 % |
  | ISM 433 (8) | 67.0 / 75.4 | 51.7 / 60.0 | 23 % |
  | DMR 456.8 (16) | 54.9 / 63.1 | 43.7 / 50.5 | 20 % |
  | site 416.5 (20) | 78.5 / 90.5 | 66.4 / 76.0 | 15 % |
  | busy 142.3 (25) | 108.0 / 129.4 | 86.8 / 101.9 | 20 % |
  | P25 499.8 (32) | 95.2 / 108.7 | 79.9 / 91.6 | 16 % |

  The detector 10-24 -> 5-16 ms a look (P1, P2, P5), the features 14-20 %
  less on the busy snapshots (P3, P4); the front end, the model and the
  tracker unchanged. On top of
  this S1 skips the views, features and model of the settled tracks'
  detections in 3 looks of 4 (*S1 in a receiver* below)
- **The strict debug playback** (28 entries, 40 s each, the TEST receiver;
  S1 set by `KRAKEN_SIGCLASS_SETTLED`, the two lanes side by side, three
  pairs): S1 off 28 / 28, 28 / 28, 28 / 28 (24, 23, 25 sure); S1 on 27 / 28
  (26 sure; `uat-five` WRONG: the entry's last state had no track at all),
  28 / 28 (26 sure), 28 / 28 (27 sure). No sure label of another class in
  any run. The UAT loss did not come back in two more full runs nor in a
  traced UAT run (its label held in every state); momentary empty lists
  happen without S1 too (POCSAG 2-3 of 22-25 states, a 406 MHz beacon 1) -
  but the acceptance said 28 of 28, and one S1 run did not keep it
- **S1 at the service's cadence, offline** (`classify --settled 0 / 1` on
  the six own long captures, a 0.5 s look every 2.5 s, 120-240 looks each,
  the same IQ): 9,275 of 27,630 detections known (25-48 % per capture); the
  whole run's CPU 14-33 % less (busy 142.3 MHz 11.3 -> 8.0 s, P25 9.5 ->
  6.3 s, the 416.5 MHz site 21.4 -> 16.7 s; the front end and detector are
  in both); of 23,280 label-looks (shown labels x looks) 98.0 % the same,
  71 of another class, 385 missing, 268 extra. The 71 are on the clipped
  416.5 MHz capture (17:30): S1 held a sure label where every-look
  classification had drifted - in 60 label-looks S1's was SURE (3 the
  other way). The worst: an MPT1327 control channel (416.670 MHz, MPT1327
  in coherent mode live) held as a sure "DMR" 0.97 -> 0.80 for 25 looks
  while S1 off showed DMR 0.62 -> 0.45, then MPT1327 from look 70. The
  cause is S1's design: a refresh look moves the frozen evidence like ONE
  ordinary look (the tracker's 0.1 EWMA), so a label the next looks would
  revise moves 4 x slower - and stays known while it stays sure
- **S1 in a receiver** (two TEST receivers side by side on the same IQ at
  the same time, each with its own fake heimdall streaming the own
  recordings from the same positions - worker 2's bank; lane A S1 off,
  lane B S1 on; 150 s a job: every recording in coherent mode and in
  wideband scan on the middle tuner, independent mode with the recordings
  on the tuners, the user's layout; then the same matrix with S1 off in
  both lanes for the spread of two S1-off runs):

  | per mode: signals published in lane A / B; of their union labelled differently or in one lane only | S1 off / S1 on | S1 off / S1 off |
  |---|---|---|
  | coherent (9 recordings) | 87 / 85; 14 of 93 (15.1 %) | 81 / 80; 8 of 84 (9.5 %) |
  | wideband scan (9) | 441 / 436; 98 of 487 (20.1 %) | 448 / 432; 91 of 485 (18.8 %) |
  | independent (3 layouts) | 118 / 110; 26 of 127 (20.5 %) | 100 / 99; 31 of 115 (27.0 %) |
  | labelled with the lane's coherent class: wideband scan / independent / the user's layout (A; B) | 79 of 91, 75 of 91, 11 of 12; 81 of 95, 73 of 95, 10 of 15 | 75 of 91, 67 of 91, 13 of 17; 77 of 88, 70 of 88, 11 of 13 |
  | sure labels of another class than the other lane's / the lane's coherent class | 1 and 1 / 1 (lane A) and 0 | 0 and 1 / 0 and 1 |
  | look period, coherent: P25 499.8 / busy 142.3 / VOR 114.5 / 416.5 / 418.0 MHz (ms) | 2155 -> 1398 (-35 %) / 2473 -> 1732 (-30 %) / 1947 -> 1112 (-43 %) / 1866 -> 1564 (-16 %) / 1988 -> 1565 (-21 %) | 2186 / 2186, 2407 / 2379, ... (within 1 %) |
  | look period summed per mode: coherent / wideband scan / independent | -17.8 % / -15.9 % / -18.3 % | +0.7 % / -0.8 % / +3.2 % |
  | the sigclass thread's CPU | 3.8-4.1 % / 3.5-4.0 % | 3.3-4.1 % both |
  | first label of a signal: per job (>= 5 signals) the median over the signals both lanes label, lane B minus lane A | -2.5 .. +3.2 s (13 of 17 jobs within 0.2 s) | -5.6 .. +5.2 s (11 of 17 within 0.2 s) |

  Two overlapping tuners (INV-K's run: independent mode, tuners 0 / 1 on
  499.800 / 499.850 MHz with the same recording, 120 s, side by side): S1
  off 32 signals, 7 id / 7 tuner / 3 class changes; S1 on 34, 6 / 5 / 3. The
  replay of worker 5's live clipped wideband stream (416.5 MHz, 160 s): S1
  off / on 58 / 56 signals, 38 the same, 5 another class, 28 in one lane;
  periods 3264 -> 2763 ms (two S1-off runs on the same replay: 55 / 56,
  39 the same, 5 another class, 23 in one lane; 2985 / 2976 ms). S1 shortens the period on a busy band
  by 30-43 % in coherent mode and 16-24 % with tuners in turn (the share
  stays 4 %, so the looks per band go up as much); it does not change the
  time to a signal's first label (that is the capture round, not the
  analysis). The coherent difference between the lanes (14 signals) is
  above the one S1-off pair's (8) - one pair each, small numbers
- **Live on the KrakenSDR** (the orchestrator's two plans, 416.5 MHz, gain
  29.7 dB, a build of this branch with the real 8091 / 8092, 17:07-17:44
  NZDT, S1 off then on, back to back; receive only, no bias tee - the mask
  0 at start and end, no change we did not make):

  | | before the merge (the orchestrator, earlier that day) | merged, S1 off | merged, S1 on |
  |---|---|---|---|
  | coherent through CH0: signals labelled >= 30 % of the time | 44 | 34 | 37 |
  | wideband scan: tracks a state on tuner 2 / signals labelled | 33.8 / 110 | 20.2 / 52 | 15.2 / 31 |
  | ... of the coherent ones with the same class | 26 of 44 | 8 of 34 | 6 of 37 |
  | independent: coherent signals inside the panes with the same class | 29 of 38 | 6 of 30 | 10 of 32 |
  | bracketed (coherent CH2 -> wideband scan -> coherent CH2): labelled in coherent 1 / 2 | 39 / 41 | 23 / 28 | 19 / 22 |
  | ... the same in both coherent phases / of those the same in wideband scan | 23 / 20 | 9 / 7 | 9 / 8 |
  | look period, coherent CH0 / wideband scan / independent (median, ms) | 5792 / 2433 / 2870 | 2360 / 2300 / 1893 | 2165 / 1660 / 1449 |
  | look period, bracketed: coherent CH2 / wideband scan / coherent CH2 | 4180 / 2337 / 3992 | 3702 / 2128 / 4114 | 3514 / 1856 / 3670 |
  | the sigclass thread's CPU per phase | | 3.5-4.1 % | 3.6-4.1 % |

  The site was far quieter in the evening: coherent mode labelled 34-37
  signals through CH0 (44-55 earlier) and 19-28 through CH2 (39-41), most
  of them DMR channels on air 30-60 % of the time - the kind wideband scan
  and independent mode (one look per band a round) catch least. The
  live numbers therefore say "it runs" (labels in every mode, the share
  held, the periods), not "the merge changed the labels"; the offline and
  fake-receiver comparisons on the same IQ above and below are the ones
  that do. S1 shortened the multi-tuner periods by 13-28 % and the coherent
  ones by 5-11 % here (the site's settled share is small: DMR p is often
  under its 0.82 sure level)
- **The acceptance for S1 on by default** (stated before the
  measurements), item by item: (1) the strict playback keeps 28 of 28 with
  the same sure labels - NOT met: 27 of 28 in one of three S1 runs (no sure
  label of another class in any); (2) no sure-and-wrong label that S1 off
  does not have - met in the real-recording evaluation (S1 removes one)
  and in the fake receiver's matrix (0), NOT met on the same IQ at the
  service's cadence (the clipped 416.5 MHz capture: an MPT1327 control
  channel held as a sure "DMR" for 25 looks); (3) the A/B counts per mode
  within what two S1-off runs differ by - wideband scan and independent
  mode within, coherent mode above (14 against 8 signals, one pair each);
  (4) the period on a busy band at least 20 % shorter - met (30-43 % in
  coherent mode, 16-24 % with tuners in turn). So: **P1-P5 are on (they are
  the core); S1 is merged but OFF** (`SETTLED_SKIP = false` in
  `sigclass_service.cpp`; `KRAKEN_SIGCLASS_SETTLED=1` turns it on for
  tests). With it off the service passes `analyze()` an empty known list
  and the look is the merged core's full look. Before S1 is tried again:
  a refresh look weighted as the looks it stands for (*Runtime*, Settled
  tracks), then this acceptance again

### Results (2026-11-20, phase 5, the weights still shipped)

The phase 4 weights (no retraining), now model format 3 with the RF table,
per-class thresholds refitted (`thresholds.py --prec 0.95` on the synthetic
val split + half A of the own captures, evaluated WITH the RF mask, false
labels included: 16 classes with `min_p`), the tracker's evidence over ~10
looks (alpha 0.1), the one-hit rule and the page's per-track sure level.
Before = commit 6d51b53's model (layout v2, no mask possible in its core) /
the phase 4 model (as shipped then: unmasked, old tracker).

- **(a) debug playback, strict**: 6d51b53 27 / 28, phase 4 26 / 28, now
  28 / 28 in the second full run (26 sure; DMR 80 % and DVB-T 71 % unsure)
  and 27 / 28 in the first (APRS: no track). `dmr-repeater-and-direct` three times live: DMR 0.92,
  0.94, 0.92 (phase 4 live "P25 Phase 1 50 %"; the cause and the fix are in
  Core / Tracker); FLARM right (its one-hit "ISM device (FSK) 52 %" piece
  is no longer published); DVB-T right (72-81 %, unsure). APRS: in 2 of 7
  live runs of the entry no track at all at the end (offline 0.99, the
  other live runs 0.98-0.99): not explained - see "still weak"
- **(b) own native captures** (110 signals): top-1 65 / 67 -> 68 (62 %;
  unmasked 66), family 70 / 70 -> 69, shown correct 52 / 60 -> 61. The mask
  fixed the FM station at -600 kHz (FM 3 -> 5 of 6: "LoRa" is implausible
  in 88-108 MHz) and the false ILS label on the DME capture's band-edge spur
  (+1128 kHz, ils_loc 0.88 SURE unmasked with the phase 4 thresholds);
  the 1290 MHz empty band shows no label (the same spur cannot be ILS at
  1.29 GHz). False labels (drawn, p >= 0.5, at no identified signal):
  single-service captures 0 sure / 2 unsure (a one-hit ISM FSK piece at
  433.88 MHz; an "Unknown OFDM 0.58" band-edge artefact at +1097 kHz on the
  DME capture); the busy trunked-site captures (`mixed/`: P25 / DMR /
  MPT1327 sites) 40 sure / 49 unsure on channels their `expect` rows don't
  list - mostly real transmitters the decoders didn't identify, reported
  apart and not used to fit thresholds
- **(c) library, decoder-confirmed** (357; 201 of 338 entries have a
  centre frequency): top-1 157 / 170 -> 177 (50 %; unmasked 171), family
  220 / 219 -> 227 (unmasked 218), shown correct 102 / 108 -> 117. Masked vs
  unmasked rows: FM 8 -> 10 of 13, ISM FSK 19 -> 21, LoRa 2 -> 3, P25
  family 12 -> 13; DMR 3, P25 9, NXDN 2, YSF 1, TETRA 2, radiosonde 3, ISM
  OOK 97 of 149
- **(d) synthetic** (XT, unmasked): unchanged from phase 4 - top-1 0.855,
  family 0.874
- **Trust** (sure = p >= the class's `min_p` or `min_confidence`; track
  level; own half B and the library are test data):

  | | sure right | sure wrong | precision | sure share | false labels (single-service captures) |
  |---|---|---|---|---|---|
  | 6d51b53, own half B | 31 | 6 | 0.84 | 53 % | not scored then |
  | phase 4, own half B | 38 | 0 | 1.00 | 54 % | (unmasked) 1 sure (ILS on a spur), 1 unsure |
  | now, own half B | 39 | 0 | 1.00 | 56 % | 0 sure, 1 unsure |
  | 6d51b53, library | 102 | 41 | 0.71 | 40 % | - |
  | phase 4, library | 69 | 8 | 0.90 | 22 % | - |
  | now, library | 78 | 8 | 0.91 | 24 % | - |

  The library's 8 sure-and-wrong now: ISM FSK as ISM OOK (current cost,
  fineoffset, Honda remote, two KeeLoq), as unknown OFDM (Jansite TPMS), as
  LoRa (Insteon 915 MHz); ISM OOK as unknown FSK (ELV WS2000)
- **Checks**: selftest passes; detector acceptance unchanged; parity
  formats 1-2 1.9e-7, the RF mask 2.9e-7 (8 frequencies x 4 views); the
  fuzzer with a format-3 model (every truncation, 400 000 byte changes,
  hostile u32 fields; every masked result finite and summing to 1): no
  fault
- **Still weak**: the APRS entry's intermittent live miss; real ISM FSK
  (21 / 98) and the ISM FSK <-> OOK swaps that the thresholds cannot catch
  (they are confident); the busy-site captures' unidentified channels (the
  library lacks the truth to score them); LoRa, SSR and NR confidence on
  the own captures; the learned front end (off) - all as in phase 4

### Results (2026-11-20, phase 4)

Layout v3 (hash cf9d37c1ca7226ea, D = 3134 incl. the 2048-value symbol
sequence), model format 2, 1086(+seq not read)-192-96-C per view, 3.8 MB,
`min_confidence` 0.82 plus per-class `min_p` for 16 classes
(`thresholds.py --prec 0.95`: am_voice 0.99, atsc3 0.87, beacon406 0.98,
carrier 0.95, cw / unk_pulse / wildlife 1.01 = never sure, ism_fsk / ism_ook
/ unk_fsk 0.98, lora 0.92, unk_noise 0.97, unk_ofdm 0.93, unk_psk 0.96,
vdl2 0.99, wfm 0.87). Trained on 43 000 captures (X1 24 k, X2 16 k, X3 3 k
wide), test XT 4 000. "Before" = the committed 6d51b53 model (layout v2)
with its own tool on the same library state; real tables at track level.

**The learned front end does NOT ship.** Trained with it (Conv1D 2 x 24 ->
32 filters, max + mean pooled, views 0-1; `fit --conv-views 0,1`) the model
was no better on real data than the same data without it: native 65 vs 67
of 110, confirmed 158 vs 170 of 357; the 4-FSK rows identical (DMR 3 / 5,
P25 9 / 19, NXDN 2 / 5, YSF 2 / 3, native P25 16 / 34, DMR 12 / 21);
synthetic 0.841 vs 0.855; playback 26 / 28 both (it got DMR right and DVB-T
wrong, the shipped one the reverse). Its code stays (layout v3 sequence,
format 2 front end, trainer) - sound, tested, and off in the shipped model
(every view: front end 2, the sequence not read). What it learned is real:
on bank clips and real recordings the most excited filters fire once per
frame - DMR every 288 symbols (and 144: the 30 ms slots; real DMR control
channel: 288 / 144 exactly), P25 voice 396, a real P25 control channel 360
(75 ms TSDUs) on the same filter (f25) that fires on the bank's P25,
NXDN 192, TETRA 255. Why it doesn't help yet: the real 4-FSK signals the
model misses are mostly the ones whose sequence is unusable - the symbol
rate is found in 62-65 % of the real 4-FSK detections only (own trunked-site
captures: weak channels, neighbours), and with a wrong rate the sequence
is noise; where the rate is right the plain features already separate the
systems. Next step there: timing recovery that holds at low SNR (a
matched-filter / Gardner loop on the channel-filtered signal instead of the
|dIF| line), then retrain with the front end.

- **(a) debug playback, scored strictly** (`pb_strict.py`: the entry's own
  class or the class it is merged into - the old table accepted any class of
  the plugin and counted "ATSC 3.0" on the DVB-T entry right): before 27 / 28
  (DVB-T as ATSC 3.0 68 %; sure 25), after 26 / 28, sure 23, unsure 3.
  Fixed: DVB-T (DVB-T / T2 / ISDB-T 78 %), radiosonde 35 -> 85 %, wildlife
  66 -> 85 %. Wrong: DMR (the repeater + direct-mode entry ends "P25 Phase 1
  50 %", DMR 36 %; the offline emulation of the same entry: DMR 97 %),
  FLARM (a one-hit "ISM device (FSK) 52 %" piece next to the three FLARM
  tracks, which are right). Target 28 / 28 not reached
- **(b) own native captures** (110 signals): top-1 65 -> 67 (59 -> 61 %),
  family 70 -> 70, shown correct 52 -> 60. Fixed: LTE 768 MHz (none 0.99 ->
  LTE 0.95: the burst-comb band fill), NR 875 (72 none tracks -> one NR track,
  but p 0.23: hidden), the empty 1290 MHz band shows nothing, DME 0.53 ->
  0.65. Not fixed: SSR 1030 (none 0.43), LoRa 921.8 (now a hidden
  band-filling track, p 0.19), FM 98 MHz -600 kHz still "LoRa 0.62", VOR
  (unknown OFDM 0.46), ISM 433 (FSK, 0 / 3)
- **(c) library, decoder-confirmed** (357): top-1 157 -> 170 (44 -> 48 %),
  family 220 -> 219, shown correct 102 -> 108. Rows exact (family): DMR 3
  (5) -> 3 (3), P25 9 (14) -> 9 (12), NXDN 2 (3) -> 2 (3), YSF 2 (3) -> 2
  (3), TETRA 3 -> 2 of 3, POCSAG 1 -> 1, FLEX 2 -> 1 of 2, AIS 0 -> 0 (family
  2), ACARS 1 -> 1, VDL2 0 -> 0, radiosonde 3 (11) -> 3 (11) of 14, ISM OOK
  79 (103) -> 95 (110) of 149, ISM FSK 23 (39) -> 19 (33) of 98 (still
  worse than phase 2's 28), ISDB-T 0 (none) -> 0 (none), LTE 1 -> 3 of 5,
  NR 0 -> 1, LoRa 1 -> 2 of 4, FM 9 -> 8 of 13, DAB 9 / 9. Probe-only 23 ->
  27 %, disc_audio 31 -> 31 %, open set 82 -> 80 %
- **(d) synthetic** (XT, test clips): top-1 0.855, top-3 0.942, family
  0.874; per view 0.888 / 0.824 / 0.868 / 0.734 (not comparable 1:1 with
  phase 3's 0.875 on VT: other composer seed contents - the band-edge
  humps, the MS-sourced DMR)
- **(C) trust: how often a SURE label is right on real data** (track level;
  sure = p >= the class's `min_p` or `min_confidence`; unsure = 0.5 .. that;
  hidden = < 0.5, `none` or no track; thresholds set on the synthetic val
  split + half A of the own captures - crc32 of the capture id even -, half
  B and the public library untouched):

  | | sure right | sure wrong | precision | unsure right / wrong | hidden | sure share |
  |---|---|---|---|---|---|---|
  | before, own half A | 21 | 0 | 1.00 | 0 / 1 | 16 | 55 % |
  | before, own half B | 31 | 6 | 0.84 | 5 / 3 | 25 | 53 % |
  | before, library | 102 | 41 | 0.71 | 32 / 45 | 135 | 40 % |
  | after, own half A | 22 | 0 | 1.00 | 1 / 1 | 14 | 58 % |
  | after, own half B (test) | 38 | 0 | 1.00 | 1 / 7 | 24 | 54 % |
  | after, library (test) | 69 | 8 | 0.90 | 76 / 59 | 143 | 22 % |

  Before, the sure-and-wrong own captures were all 4-FSK called YSF (5 x
  P25, 1 x DMR) and one P25 called unknown FSK; on the library 41, 30 of
  them ISM (OOK / FSK swapped, OOK as unknown pulses / OFDM). After (the
  library's 8): APRS as noise-like, ISM FSK as unknown OFDM (Jansite TPMS,
  oil watchman), ISM OOK as unknown OFDM (Acurite 3-in-1), a P25 site as FM
  broadcast (an off-channel 2.4 MS/s capture), a P25 Phase 2 as unknown PSK,
  an M10 radiosonde as FM broadcast, a wildlife collar as unknown pulses.
  Without the per-class thresholds (min_confidence only) the library's sure
  labels were 0.80 right at 38 % sure: the per-class `min_p` buys 0.90 at
  22 % (the ISM classes need 0.98)
- **Cost** (load ~1.7, the 6d51b53 tool alternated with this one, 2026-11-20):
  fixed per snapshot 21 ms both; features per narrow signal 1.25 -> 1.44 ms
  (the channel filter + the sequence), typical mix 1.61 -> 1.84, wide 3.84
  -> 3.99 ms; model 0.05 ms per signal (the front end would be 0.15-0.17 ms:
  1.5 M multiply-adds); model file 3.7 -> 3.8 MB. Pi 5 (an ESTIMATE, not
  measured: 3-4x this machine per core): ~70-90 ms fixed, ~5-7 ms per
  narrow signal, ~15 ms per wide one
- **Checks**: `sigclass_tool selftest` passes; detector acceptance
  unchanged after every phase 4 rule (Pd 1.00, extras as before, noise-only
  1 in 40); parity numpy vs C++ on random format 1 / 2 models 1.7e-7 and on
  the trained models over 2 400 real cache rows 4.9e-7 (front end, not-read
  and plain views); the fuzzer (ASan + UBSan, now also a format-2 model with
  a front-end view and a not-read view): ALL DONE, no fault
- **Still weak, and the next steps**: (1) symbol timing at low SNR (above),
  then the front end again with the MS-sourced DMR and P25 control-channel
  clips it now has; (2) ISM FSK on real files (rtl_433 corpus 19 / 98: the
  bank's two FSK device kinds + the generic ones don't cover the real
  deviations / bit rates - more generic FSK devices from published device
  parameters); (3) LoRa: real packets come out as a band-filling or `none`
  track - the burst-comb fill now also fires on a busy LoRa band; (4) NR /
  SSR / VOR confidences on the own captures; (5) a 1-hit transient track
  can show a "?" label (FLARM): the service could publish a track only from
  its 2nd hit; (6) the real-data variance between training sets (ISM OOK 29
  - 95 of 149 for equal recipes): an ensemble or averaging several seeds
  would make the shipped model's real behaviour less of a draw
- Commands: `train.py gen` X1 / X2 / X3 / XT as in the README; `train.py
  fit --data X1,X2,X3 --test XT --hidden 192,96 --epochs 40 --none-weight
  2.5 --conv-views none`; `thresholds.py ... --prec 0.95`; `eval_real.py`;
  scratch `trust.py`, `pb_strict.py`, `rs_hit.py`, `filt_probe.py`

### Results (2026-11-20, phase 3: the model of commit 6d51b53)

Model 1082-192-96-C per view, 3.7 MB (was 2.84), `min_confidence` 0.81
(95 % of the shown val labels right at 76 % shown); views (classes) 24 kHz
32, 96 kHz 22, 480 kHz 17, 2.4 MHz 22. Trained on 59 000 captures (V1-V4,
0.44 M detections; 0.26 M of train clips), tested on 4 000 of another seed
(VT, test clips only). Real tracks: the tracks of the last 0.5 s snapshot
of 4 s (track level). "Before" = the phase 2 model with the v1 tool of
commit 8b7c707 on the SAME (new) evaluation path and library state.

- **(a) debug playback through the real TEST pipeline** (28 entries, 40 s
  each): 28 / 28 right (25 with the label at the transmitter, the 3 whose
  expected frequency is the VFO centre between channels - AIS, ISM, FLARM -
  have every channel track right); 28 sure, 4 unsure, 0 wrong (phase 2: 32
  sure, 0 unsure). Unsure: radiosonde 35 % (both sondes), wildlife 66 %,
  DVB-T labelled ATSC 3.0 68 % (the table accepts any DTV class; with the
  v2 model trained unmerged it was DVB-T 86 %). One-track-per-transmitter
  check (`frag_test.py --pb`, 30 entries): 1.02 tracks per channel, 22
  exactly right (phase 2: 1.05, 23)
- **(b) own off-air captures, native bytes** (110 expected signals - the
  library now has own DMR / P25 / MPT1327 / NFM captures): top-1 57 -> 65
  (52 -> 59 %), family 70 -> 70, shown correct 47 -> 52. DVB-T 18 -> 19 /
  19, DMR 12 -> 12 / 21 (8 not detected: weak), P25 10 -> 16 / 34 (wrong:
  YSF 5; 9 not detected - in the 5-antenna 142.3 MHz capture the expected
  channels show only as 1.2-1.4 kHz lines; its phase 2 "detections" were
  the false band-filling track), MPT1327 5 / 7, NFM 4 / 7, FM broadcast 3 /
  6 (3 weak ones "LoRa"), ISM 433 0 / 3 (ISM FSK), LoRa / LTE / NR / SSR /
  VOR none (hidden)
- **(c) library, decoder-confirmed** (357 signals): top-1 135 -> 157 (38 ->
  44 %), top-3 54 -> 61 %, family 196 -> 220 (55 -> 62 %), shown correct 75
  -> 102. Rows (exact / family, before -> after): DMR 1 / 5 -> 3 / 5, P25
  4 / 11 -> 9 / 14 of 19, NXDN 0 / 1 -> 2 / 3 of 5, YSF 1 / 3 -> 2 / 3 of
  3, TETRA 1 / 1 -> 3 / 3 of 3, POCSAG 0 / 1 -> 1 / 1, FLEX 1 / 2 -> 2 / 2,
  AIS 0 / 2 -> 0 / 2 (ISM FSK), ACARS 1 -> 1, VDL2 0 -> 0 (of 1), radiosonde
  3 / 9 -> 3 / 11 of 14 (the bank's types only), ISM OOK 65 / 77 -> 79 /
  103 of 149, ISM FSK 28 / 51 -> 23 / 39 of 98 (WORSE: to ISM OOK 17, none
  16, unknown FSK 13), FM 9 -> 9 of 13, DAB 8 -> 9 of 9, ISDB-T 1 -> 0 (none).
  With the phase 2 path the same model had DMR 0, P25 6, NXDN 1. Probe-only
  13 -> 23 %, unconfirmed 7 -> 7 %, disc_audio 17 -> 31 %, open set 84 ->
  82 % labelled unknown / none / below `min_confidence`
- **(d) synthetic test** (VT: new composer - more strong signals, IQ
  images, deviation tolerance - so not comparable 1:1 with phase 2's B2
  0.867): top-1 0.875, top-3 0.950, family 0.891, macro recall 0.819 /
  precision 0.791 (49 classes); per view 0.873 / 0.898 / 0.881 / 0.760
  (family 0.886 / 0.908 / 0.897 / 0.830); by family exact / family: fsk
  0.80 / 0.85, pulse 0.84 / 0.89, am 0.83 / 0.87, ofdm 0.83 / 0.84, psk
  0.89, fm 0.93, none 0.91; top-1 vs SNR 0.59 (< 0 dB), 0.78 (0-5), 0.86
  (5-10), 0.89-0.95 (>= 10). Weak: radar 0.38 (-> SSR 1030), unknown FSK
  0.26 (-> APRS), am_voice 0.40, cw 0.59. The first v2 fit without the
  near-strong / image rules: top-1 0.840, `min_confidence` 0.98 at 38 %
  shown
- **Unknown vs ISM** (item of the brief): ISM OOK -> unknown pulses and ISM
  FSK -> unknown FSK stay errors in the exact score; the family score counts
  them right (OOK and pulses are one family, FSK one) - the honest answer
  for a device the bank lacks. No class definition changed
- Where it stands, and why: P25 / DMR / NXDN on real files are about half
  right now (DMR 3 / 5, P25 9 / 19, NXDN 2 / 5; native P25 16 / 34 and
  DMR 12 / 21) - the rest go to YSF / unknown FSK (deviation tolerance makes
  the 4-FSK systems overlap in level; the frame lag is the separating cue
  and it is weak in 0.5 s); radiosondes other than RS41 / M20 have no
  generator; real ISM FSK got worse (19 % from 29 %); LTE / NR at low load
  and LoRa / SSR in the own captures are still hidden as none
- Commands: `tools/sigclass/README.md` ("Train the model"): `train.py gen`
  V1 (24 000, seed 11), V2 (16 000, 12), V3 (3 000, 13, `--classes` of the
  wide ones), V4 (16 000, 14), VT (4 000, 2: test); `train.py fit --data
  V1,V2,V3,V4 --test VT --hidden 192,96 --none-weight 2.5`; `eval_real.py`
  (before: `KRAKEN_SIGCLASS_TOOL=<the v1 build> eval_real.py --model <phase
  2 model>`)

## Runtime (`sigclass_service.cpp`)

- **Tap** (`sigsvc::on_packet`, data receiver thread): right after the AI
  assistant's capture hook in the packet parser - every packet passes there,
  heimdall's and a debug / recording playback's alike, retuning and
  noise-source ones included. Cost while no capture is armed: one relaxed
  atomic load per packet (`sigsvc::armed()`); armed, a mutex nobody else
  holds and a `memcpy` of one channel's bytes (32 KB a 16384-sample packet)
  into a buffer sized once (2 x `sigclass::NOMINAL_SNAPSHOT_SAMPLES` = 2.4
  MB, allocated on the first capture). When it has the 1.2 M samples (0.5 s)
  it waits `TRAIL_PACKETS` (3) more clean packets - heimdall's noise flag
  trails the samples by up to 2 packets (*bearing-spectrum.md*) - then hands
  the snapshot to the worker. Aborts (the worker decides what next): a
  noise-source packet (also stamps the time: parked), a retuning packet or a
  change of that channel's header frequency (> 1 Hz: a retune - 500 ms
  `SETTLE_MS` before the next capture), a change of the channel count, the
  channel gone. A stream gap restarts the snapshot (the data receiver's
  `stream_gap`: a byte resync on a bad magic / header, a reconnect, a switch
  to / from a playback). Packets heimdall drops for a slow client are not
  visible in the stream (it has no sequence number)
- **Worker thread** `sigclass` (`sigsvc::start()` from main, joined by
  `sigsvc::stop()`; idle on a condition variable while off): pick the tuner
  and its centre, arm, wait (timeout `CAPTURE_TIMEOUT_MS` 4 s: "no data from
  the receiver"), `Analyzer::analyze` (uint8 snapshot, 2.4 MHz), the
  tuner's tracker `update`, publish, rest. Every path that takes no snapshot
  (settling after a retune, a capture ended by a retune or a channel-count
  change, no data) still runs the trackers' expiry, the band filter and a
  publish (`age_out`) - a stream of retunes closer than a capture (~1 s:
  the saved-frequency scan's 0.5 s dwell, the discrete scanner, a long drag)
  used to freeze the list with the old band's tracks in it. Which tuner:
  coherent mode - the CH selector's antenna (`active_channel`) at
  `coherent_tuner_hz()`; wideband scan, independent mode and generic
  RTL-SDRs (one channel too) - the BANDS in turn at `exact_tuner_hz(ch)`
  (*Tuners in turn* below: tuners within 1 kHz of each other are one band,
  a band's first look comes first, a retuned tuner settles on its own).
  The centre is the exact request when
  the snapshot's header frequency (float32, ~64 Hz exact near 1 GHz) is
  within 2 kHz of it, else the header's. Labels are absolute Hz, so they land
  on the stitched wideband-scan spectrum and on each pane by themselves
- **CPU budget**: `CPU_SHARE` 4 % - the cycle period (capture + analysis +
  rest) is the analysis time (exponential mean, weight 0.3) / 0.04, clamped
  to `MIN_PERIOD_S` 1 .. `MAX_PERIOD_S` 10 s (`rules::Budget`; the rest
  is taken before the next look, once its band is known). With tuners in
  turn a band's FIRST look may skip the rest (a debt, at most
  `FIRST_LOOK_DEBT_LOOKS` 8 looks' analysis, paid back by the next periods,
  each at most doubled) - see *Tuners in turn*. Coherent mode never takes a
  look early; its periods are the old rule's except while a debt brought
  from a multi-tuner mode is paid back (each at most doubled). The debt and
  the budget's clock stay over a disable and a mode change: toggling Signal
  ID buys no analysis beyond the share + the cap (INV-G). The state carries
  `analyze_ms`, `period_ms` (the planned period, a debt included), `duty`
  and `looks` (snapshots per tuner since the switch-on / mode change; the
  page ignores it). No thread priority change: the code
  base has no portable per-thread helper (`kproc::lower_own_priority` lowers
  the whole process on Windows), so the budget is the only limit
- **Settled tracks (S1, 2026-11-24; `SETTLED_SKIP` - OFF by default: its
  acceptance failed, see *Investigation: can a look be made faster?*,
  Adopted)**: when on, before each look the
  band's settled tracks go to `analyze()` as known bands (*Core*, Known
  bands) - their detections are found and tracked but not channelized,
  featured or classified; each is still classified in one look of
  `KNOWN_REFRESH` (4) of its band, so its evidence keeps moving. A look
  then costs little more than the detector, the budget's period shrinks
  with it (the CPU share stays 4 %), and new signals get looks sooner.
  `KRAKEN_SIGCLASS_SETTLED=0 / 1` overrides the default (read once, when
  the worker starts: A/B tests); the model-loaded line says which. The
  rules (`known_bands` in the worker, its comment has the reasoning):
  - per BAND: the band's tracker (the one that moves with the band,
    `rules::regroup`; tuners on one band share it)
  - settled: >= `KNOWN_HITS` (3) hits, a class, p >= its class's sure level
    (`min_p`, else `min_confidence`, else 0.7). A guess is classified in
    every look (S1b - every track with 3 hits - was rejected: 5 % of the
    labels moved and the playback lost a sure label)
  - only a track that surely survives the look: the expiry inside the
    update (tuners in turn: the clock moves at most `EXPIRE_STEP_S` a look;
    coherent: by the wall time since the previous look) and the 180 s
    ceiling, each with `KNOWN_MARGIN_S` (10 s) to spare - else its detection
    would come back as a new track without evidence
  - the refresh turn: classified when (looks + its id) % 4 == 0; `looks`
    counts the tracker's looks, moves with it (a regroup, a lead change)
    and restarts with it (a mode change, a disable, the calibration pause,
    a fresh tracker for a slot - their tracks go too). So each track is
    classified in exactly one of any 4 consecutive looks of its band,
    whatever the restarts, regroupings and lead changes; the id spreads a
    band's refreshes over its looks
  - what a known detection carries: the detector's measurements and the
    track's view, no probabilities. The tracker's rules read only those
    and the hits - none reads a detection's class: the hump guard
    (bursty, widths), the core rule (the width, the energy from SNR x
    width x duty), the pedestal rule (SNR), the merges and the absorption
    (hits, bursty, band-fill, the evidence as it is) see the same detection.
    The track is SEEN as without S1: hits, last seen (the expiry: 45 s and
    6 missed looks), `updated` (the ceiling's clock; fresh - the age INV-K's
    sent view carries), SNR (INV-K's 3 dB margin, the duplicate rule's
    order), band, view; ids follow the core's track ids (the book is
    unchanged). Only its class evidence stands still between its refresh
    looks: class, p and alternatives are those of its latest classified
    looks (the duplicate rule's "a view with a class first" reads that
    class). A detection may still land on another track than the one whose
    band it matched, or start a new one: that track gets a hit without
    evidence, and no label from it until a classified look (a new track has
    < 3 hits: its next look is classified)
  - why it is off: a refresh look moves the frozen evidence like ONE
    ordinary look (the tracker's 0.1 EWMA), so a sure label that the next
    looks would revise moves 4 x slower and stays settled while it stays
    sure (an own capture at the service's cadence: an MPT1327 control
    channel held as a sure "DMR" for 25 looks), and one of three strict
    playback runs lost a
    label. What would have to change before it is tried again (not done):
    a refresh look weighted as the looks it stands for (1 - 0.9^k for k
    looks since the last classified one - the tracker would need that k
    from the caller), then the same acceptance again
- **Trackers**: one per band (`TunerTracks`; coherent mode uses [0] only;
  tuners in turn: in the slot of the tuner standing for the band - the
  lowest-numbered one on it -, and it MOVES with the band
  (`rules::regroup`): when a lower tuner joins or the lead leaves, the band
  keeps its tracks and labels; a tuner leaving for a band nobody was on keeps
  its own tracker, the old band's tracks out of sight, unless another tuner
  continues that band; the trackers of tuners beyond a lowered channel count
  are cleared),
  `TRACK_EXPIRE_S` 45 s (a pager or a repeater between overs keeps its
  label). A track's age counts against the looks at ITS band: each tracker
  has its own clock, which moves only with a snapshot of its band - by the
  wall time since its previous one, at most `EXPIRE_STEP_S` (the expiry /
  `MIN_MISSED_LOOKS` 6, + 10 ms). So a track goes once it was missed for
  45 s AND in at least 6 snapshots of its band (2 until 2026-11-24: an
  intermittent signal's track went before the signal came back - see
  *Tuners in turn*) - and in every mode at the latest `TRACK_CEILING_S`
  180 s of wall time after it was last seen, looked at or not (see the
  table there). Before (one tracker on the wall clock), 8
  tuners in turn at a 10 s period (analysis >= 225 ms; 5 tuners: >= 360 ms
  - inside the Pi 5 estimate) revisited a tuner every 80 s and 3 of 8
  tuners had no labels at any time. In coherent mode (one tuner; every
  snapshot is a look) the clock also runs between snapshots (no data,
  retunes): there it is the wall clock. Track ids sent: the service's own
  (`rules::follow_ids`, INV-I) - each tracker carries a book (its track id
  -> the id sent) that moves with it, and a track it has not seen before
  gets the next number of one counter of the run (1, 2, 3, ...): unique at
  any time, never sent for another track within the run, and kept for as
  long as the tracker holds the track - also when the band's lead changes
  (until 2026-11-24 the tracker's id x 8 + its slot: a lead change gave the
  band's tracks new ids, and after a swap or a new tracker in a slot an id
  that had named one signal named another). Cleared on an operating-mode change, on disable, and when
  parked for the noise source; kept over a retune (absolute Hz: the ones
  still in band go on). Only what the pages show is sent: a track whose
  centre lies inside the EDGE-CLIPPED part of its tuner's band now - the
  tuner centre +- `EDGE_CLIP` x 1.2 MHz (`current_edge_clip`, the setting
  the spectrum, the wideband-scan stitch and the scanners use; 0.80 =
  +- 0.96 MHz; read at every publish, so a change of the setting is followed
  with the next one). On real captures every remaining stray label sat on
  band-edge artefacts beyond ~+-1.05 MHz (15 kHz humps at +1080 / +1096 kHz
  labelled "Unknown OFDM" 0.5-0.67, a spur at +1128 kHz). A wide or
  band-filling track whose centre is inside is sent with `lo` / `hi`
  limited to the clipped band (its bracket stays on the plot). After a
  retune - or a switch between playback entries - the old band's tracks
  leave the list at once. Tracks outside are kept in the tracker (they may
  drift in after a retune, and come back if the receiver returns before
  they expire), just not sent. Two overlapping tuners (wideband scan's
  edges, independent tuners on neighbouring frequencies) seeing one
  signal: sent once (`rules::drop_overlap_duplicates`) - ONE LABEL PER
  SIGNAL (INV-K, 2026-11-24): the service remembers the ids of the list it
  made last and marks those views (`sent`); the order is: a view with a
  class first, then the higher SNR with a marked view counted 3 dB
  (`STICKY_DB`) stronger - each tuner has its own antenna, live one control
  channel read 15 dB on CH0 and 3.6 dB on CH1 -, then fresh, the newest,
  the most hits; each view taken unless a view of the same signal - centres
  within half the wider width + 500 Hz, widths within 3x, another tuner -
  was taken. So the view sent last stays the one sent for as long as it is
  published at all (its tracker holds it, inside its tuner's band, not a
  hidden class), WHICHEVER TUNER LOOKED LAST; it hands over only when (1)
  it is gone, (2) it has no class and another view has one, (3) another is
  at least 3 dB stronger. Who looked last decides only how fresh the label
  looks: the view sent carries its signal's freshness - fresh if any view
  of the signal is, its age the smallest of them (the page fades by age:
  the label stays unfaded while some tuner sees the signal); everything
  else (id, class, name, p, the alternatives, hz, bw, lo / hi, SNR, tuner,
  hits) is its own. The consequence, accepted: a view whose own tuner has
  not seen the signal for a while keeps supplying the label until it
  expires (45 s and 6 looks of its band, at most 180 s) or another view is
  3 dB stronger. Two antennas on one signal should agree; where they do
  not (one reads DMR, the other MPT1327 at 0.2 dB less), a label that
  flips with every look is worse than one that keeps the first reading -
  the user sees one label per signal, its text and its row steady, a press
  held across a state message finds its track, and the hover shows the
  SNR of the view that supplies it. History: until 59795de the
  fresher view always won, so two antennas within a dB or two took turns
  as either band got its look - live, in the user's independent layout
  (416.760 / 416.815 MHz, overlapping bands) a signal at 416.090 MHz was
  sent as CH0's view (26.6 dB, "DMR", 11 states) and as CH1's (26.4 dB,
  "MPT1327", 61 states): its id changed (the row reset, a held press lost
  its track) and its text flipped. 59795de (INV-J) made the sent view
  sticky by 3 dB but still let a fresh view take over a stale one - so
  whichever tuner looked last still took the label (two overlapping
  tuners on one recording, 100 s: 33 changes, 6 class flips). The bonus
  keeps the comparison an order (a margin in the comparison itself would
  not be: a 1 dB chain a < b < c with c 3 dB over a); fresh no longer
  comes first because it cannot stay first together with a margin that
  ignores it (a sent stale S, a fresh O1 1 dB under it, a stale O2 3.5 dB
  over it: S < O2 < O1 < S) - so a brand-new signal (nothing sent) is
  chosen by class, then SNR, then freshness, and is shown fresh anyway
  when any view is. The memory is the latest list's ids, which are never
  reused (INV-I), so a mode change or restart needs nothing (cleared with
  the trackers anyway); a view the 200-track cap left out is not marked. Classes marked
  `"hidden": true` (`none`: a false detection) are never sent, nor offered
  as an alternative
- **Ages**: `age` is 0 while the track's band's latest snapshot had it and
  that snapshot is not overdue (a round of the bands + 5 s) - with tuners
  in turn a round can take 80 s, and the page's fade needs no knowledge of
  it; otherwise the wall time since it was seen (no data, retunes: the
  labels fade). The CPU budget is spent per snapshot (the 1 s floor applies
  per snapshot, so N tuners take N periods a round) - not changed
- **Parked** (no captures, the reason in `parked`): "calibrating (noise
  source on)" - `doa_is_calibrating()` or a noise packet seen by the tap
  within `NOISE_HOLD_MS` 1.5 s (tracks cleared: the noise source would be a
  band-filling "signal"); "settling after a retune" (500 ms, tracks kept;
  with tuners in turn only when EVERY band is settling - a retuned tuner
  settles on its own while the others are looked at);
  "no data from the receiver". Calibration state (phase states, KerberosSDR
  stale) doesn't matter otherwise: one antenna's samples need no array
  calibration
- **Sweep mode** (`operating_mode_index()` 3, *sweep-mode.md*): since
  2026-12-06 heimdall holds one round of the sweep for one snapshot per
  tuner of it, and the labels go in the state's `sweep` key (`tracks` []) -
  *Sweep mode: looks on a held round* (the contract) and its *The receiver
  (sweep mode)*. Its CPU budget is its own (15 %, no floor per snapshot, its
  own debt; one clock with the other modes, whose 4 % rule above is
  unchanged - *The pace and the confirming look*). Superseded (2026-12-06): the park "sweep mode (the tuners
  hop)" of 2026-11-24 (no capture, no look, no tracks until the mode was
  left). What still holds: entering and leaving the mode is a mode change
  like any (the tracks cleared and the empty list sent at once; leaving
  clears the parked text and makes every band's next look a first look);
  heimdall sends 0x2000 together with 0x800, but the mode index is the
  receiver's own (3, never independent's 2), so the tuners-in-turn branch
  never sees a sweep
- **Tuners in turn** (wideband scan, independent mode, generic RTL-SDRs;
  2026-11-24, the user's report "in wideband and independent mode the
  classifier ... is not classifying on some signals ... those work in
  coherent mode"). The rules are pure functions in
  `include/sigclass_rules.hpp`, tested by `tools/sigclass_rules_test.cpp`
  (randomized invariants, mutants it must catch):
  - **Bands** (`band_reps`): tuners within `SAME_BAND_HZ` 1 kHz of each
    other are one band - one look serves them all, one tracker (the
    lowest-numbered tuner's). The user's independent layout had three
    tuners on 416.815 MHz: three of five looks went to one band. The
    price: the band is seen through the representative's antenna only (CH1
    for CH1-CH3 there) - live the channels differ by several dB on one
    signal, so a weak one another of those antennas would catch can be
    missed
  - **Which band** (`update_bands`, `pick_band`, `note_look`): two passes.
    (1) A band nobody has looked at since its start (switch-on, mode change,
    its tuner's retune) is taken AHEAD of its turn - first come first served
    - while its tuner holds the token: a tuner that took a look ahead of the
    turn gets the next one only after every other ready band has had a look
    since (the token is the tuner's own, never copied with a band: a tuner
    hopping onto another's band and off again took that band's token along
    and overtook twice in the model). (2) Else the ready band whose turn is
    the oldest (`turn_seq`: its latest look; a new band's turn counts from
    its start, behind every band looked before it); with nothing retuned
    this is the old round robin exactly. Ties in either pass: the band
    whose latest look is older, then cursor order - except two bands BOTH
    waiting for their first look tied in pass (2) (their tokens spent, both
    new since the same look): the one that began waiting first goes first,
    as in pass (1). Before (until the speed merge, 2026-11-24) the older
    latest look decided there too, and a band whose lead had just taken
    over another tuner's new band overtook a band waiting since before it a
    second time (INV-C; the rules test's S1 model found it with seed 99, 1
    random scenario of 6,000 - the same scenario without S1 at a 45 ms
    analysis too). After a restart every band waits from the same moment,
    so INV-H's order is unchanged. Until
    2026-11-24 a first look always won and moved the cursor: one tuner
    retuned every 2.8 s (the saved-frequency scanner's dwell, a user
    stepping a pane, the assistant) took every other look - 120 s, 5
    tuners: looks [1, 42, 41, 8, 1] (the reviewer's harness), a band's
    longest gap 230 s at Pi periods. Invariants (tested, R = the tuners
    standing for a ready band in the stretch): INV-A a band ready and not
    retuned through 2R consecutive looks gets one; INV-B a single retune,
    nothing else changing, gets its first look before any other band's
    next; INV-C a band waiting for its first look is overtaken at most once
    by each band that began waiting later; INV-D without retunes the
    cursor's round robin; INV-H (below) restarts at any rate do not change
    the order. Several scanned tuners share the first looks: 4
    tuners retuned every 2 s at 300 ms analysis, 600 s (the reviewer's
    model on these rules): looks 6 / 5 / 5 / 4 and 60 for the steady one
    (the scanned ones are settling or retuned mid-capture most of the time;
    before: 20 / 0 / 0 / 0). A retune of tuner N (its `exact_tuner_hz`
    changed - seen at every pick, not only by a capture of that tuner)
    holds tuner N for `SETTLE_MS` 500 ms; the others go on. Before, a
    retune of a tuner that was not being captured went unnoticed and its
    next snapshot could start on samples of the old band (heimdall's
    pipeline carries them under the new header for some 10-100 ms)
  - **First looks** (`Budget`): a band's first look may start without the
    budget's rest, as long as the analysis not waited for (the debt) stays
    within 8 looks' worth; the following periods pay it back (each at most
    doubled; a period at the 10 s clamp cannot pay - as before, an
    analysis over 0.4 s exceeds the share). So the first labels of every
    band come within a round of CAPTURES (about 0.6 s + the analysis per
    band), not a round of periods
  - **Restarts** (Signal ID switched on, an operating-mode change;
    `rules::restart_bands`, INV-H): every band's next look is a first look
    again (no looks, waiting from now or from its settle's end) - and that
    is all: the bands, their turn and latest look, the tuners' tokens and
    the cursor go on (a tuner that moved while Signal ID was off or the
    mode was coherent is a retune: it settles). With every band waiting
    from the same moment the tie rule takes the band whose latest look is
    the oldest, so with nothing retuned every pick is that band - the round
    robin goes on across any number of restarts. INV-H (tested, R the ready
    bands): with restarts at any rate and pattern and nothing retuned, every
    band gets at least 1 / (2R) of the looks of any stretch of >= 4R looks
    - the rules give more: between two looks of a band every other band has
    one. Until 2026-11-24 a restart cleared the slots - every band tied, ties
    went in cursor order and a first look did not move the cursor -, so
    restarts faster than a round of first looks looked at the same
    low-numbered tuners every time: the reviewer's model, 1200 s, 100 ms
    analysis, Signal ID toggled every 3 s: looks [200, 200, 83, 4, 0], the
    mode alternating every 4 s: [226, 195, 62, 3, 2] (now [98, 98, 97, 97,
    97] and [98, 98, 98, 97, 97]). Two weaker fixes fail in the model:
    keeping only each tuner's latest look and token (a band a tuner shares
    after the restart took its lead's latest look, and one tuner was "the
    oldest" after every restart: a steady band 8 looks without one - INV-A),
    and keeping the bands with ties in cursor order (three restarts in 40 s,
    one band below 1 / (2R) - INV-H)
  - **A capture a retune aborted** (L3): the worker waits for the tuner to
    settle (`SETTLE_MS`) and chooses again - the band, still the oldest, is
    tried at once; once only (a second abort in a row goes the usual way,
    and the wait is reset by any look). No analysis is spent waiting (INV-G
    unchanged) and the picks are pick_band's as before. Before, the next
    band was taken right away and the aborted one came a period later:
    with a tuner retuned every period + capture its band's attempt fell
    just before the next retune again and again - a lock. The model (1200
    s, 100 ms analysis: a 2.5 s period), tuners 1 and 2 swapping their
    bands every 2.8 s +-20 %: the swapped tuners 29 / 38 looks against 133
    for the others, 65 % of their attempts aborted (the reviewer's model) ->
    71 / 46 against 112 (the same model with the wait); without the jitter
    2 / 2 against 142 -> 86 for every band (the rules test's model: 419 of
    849 attempts aborted -> 168 of 598). Bands
    not retuned are not affected except for the waits (<= 0.5 s each). The
    rest of the gap is the settle itself: a band whose turn comes while it
    settles is passed over for that pick (left as it is: waiting for a
    settling band would change pick_band and INV-A). Known edge - the
    wait's price for the other bands (the third review's model): a tuner
    retuned every 0.9 s +-20 % costs the other bands ~20 % of their looks
    (95 against 120 each) for 18 looks of the retuned band instead of 0;
    every 1.1 s: the others 100 looks each against 119, the retuned band 71
    against 5 (with the wait / without); the 2.8 s swap: the others 110
    against 133, the swapped bands 58 / 64 against 31 / 39. Accepted:
    without the wait a band retuned at such intervals gets (almost) no
    labels at all
  - **A band's lead changes** (INV-E): the band's tracker and its band
    fields (looks, turn) move to the tuner now standing for it
    (`rules::regroup`); before, a lower tuner joining cleared the old lead's
    tracker and a lead leaving took the band's tracks with it - 8 labels
    gone for 4-5.5 s, all back only after 29-43 s (the reviewer's harness)
  - **Expiry**: a track is kept until missed for 45 s AND in 6 looks of its
    band (`MIN_MISSED_LOOKS`), at the latest `TRACK_CEILING_S` 180 s of wall
    time after it was last seen, in every mode, looked at or not (INV-F;
    `Tracker::erase` in the core, the ceiling also applied at publish). How
    long a signal that went off the air stays labelled, about max(45 s, 6
    rounds), the ceiling above that (a round = bands x period):

    | bands \ period | 1 s | 2.5 s | 4 s | 7.5 s | 10 s |
    |---|---|---|---|---|---|
    | 1 (coherent) | 45 s | 45 s | 45 s | 45 s | 45 s |
    | 2 | 45 s | 45 s | 48 s | 90 s | 120 s |
    | 3 | 45 s | 45 s | 72 s | 135 s | 180 s |
    | 5 | 45 s | 75 s | 120 s | 180 s | 180 s |
    | 8 | 48 s | 120 s | 180 s | 180 s | 180 s |

    A band that gets no looks at all (no data, starved, a tuner moved away)
    loses them after 180 s (the calibration pause clears them at once)
  - **A mode switch** (every mode): the worker's rest and capture wait end
    when `operating_mode_index()` changes (checked every 100 ms) and the
    cleared list goes out at once (`publish(true)`) - before, the old
    mode's tracks stayed on the new mode's spectrum for up to a period.
    Known edge: a mode change DURING an analysis publishes that look under
    the old mode for a few ms, until `publish(true)` replaces it
  - **Fixed**: the overlap rule's compaction (`pub[w++] =
    std::move(pub[i])`) also ran for w == i - a self-move-assignment, which
    leaves a `std::string` empty: class, name, family, plugin, demod and the
    alternatives of every track in front of the first dropped duplicate.
    The rule ran only with more than one tuner, and the page draws only
    tracks with a class and a name - so in wideband scan (no duplicates)
    NO label showed at all, and in independent mode with tuners on one band
    only the tracks above the first duplicate. The cause of the report
- **Model**: `sigclass.model` in the working directory (cwd-relative like
  every runtime file), `$KRAKEN_SIGCLASS_MODEL` overrides it. Loaded by the
  worker on the first enable (the settings replay enables it at startup);
  missing or refused (another feature layout) - `available:false`, the
  loader's reason in `reason`, ONE line to stderr ("Signal ID unavailable:
  cannot open sigclass.model"), no retries; the next enable after a disable
  tries the file again. The model's metadata `"classes"` (the objects of
  `tools/sigclass/classes.json`: id, name, family, plugin, demod, bw_hz,
  burst, unknown, fills_band, hidden) is parsed once (`parse_table`,
  json_find per object), and its `"min_confidence"` (the trainer's "show a
  label only at p >= this", 0 < x <= 1) passed to the pages; the C++ has no
  class names or protocol knowledge - it passes them through. The loader
  (`model.cpp`) refuses a softmax temperature outside 1e-3 .. 1e3 (1e-39
  passed the old "> 0" test and every probability came out NaN), clamps the
  scaled logits to +-1e4, and sizes a layer's weights (in x out, up to 2^40)
  in 64 bits against the bytes left (a 32-bit build - armv7l - wrapped);
  `tools/sigclass/model_io.py` writes / computes the same (its forward agrees
  with the C++ within 2e-4 on the real model, extreme inputs included)
- **Docker**: the image's `sigclass.model` is linked into `/data/kraken_doa`
  only when there is no file or link of the user's there
  (`link_if_absent` in `docker/entrypoint.sh`; no dangling link when the
  image has none) - a user's own model there wins. Another place:
  `KRAKEN_SIGCLASS_MODEL` (e.g. `-e KRAKEN_SIGCLASS_MODEL=/data/my.model`)
- **The KrakenSDR Wideband downconverter variant** (`--wideband`): nothing
  to do. heimdall negates Q while the mixer is on the high side
  (`sdr_pipeline.cpp`, `spectral_inversion`) BEFORE it re-quantises the
  phase-compensated samples into the 8091 stream (`tcp_data_server.cpp`), and
  the header / `coherent_tuner_hz()` carry the true RF. The bytes the tap
  copies are therefore already the true spectrum at RF - no conjugation and
  no offset mirroring here (the same conclusion as MUSIC's and the bearing
  spectrum's, *wideband-variant.md*). Only coherent mode exists there
- **Read-only**: nothing is ever sent to heimdall (tested: no control
  command in 35 s with it on); no files written; the on / off setting goes
  through the settings store, sandboxed during a playback like any other

## Protocol

- `SIGCLASS:0|1` (`control_handler.cpp`; `CommandRejected` otherwise):
  persisted (schema `sigclass`, default off, replayed after `BIN_DOA:`),
  echoed as sync_cmd and in `is_replayed_command` (the page ignores the
  echo - it draws from the state). Allowed during a playback (sandboxed)
- `{"sigclass":{enabled, available, reason, parked, analyze_ms, period_ms,
  duty, snapshots, looks, min_confidence, tracks:[{id, hz, bw, lo, hi, tuner, snr,
  duty, burst, wide, cls, name, family, p, alt:[[cls, p, name], ...], plugin,
  demod, vbw, min_p, age, hits, unknown}]}}` on the control topic (`WebSocketServer::broadcast_json_message`):
  on enable / disable at once; after each analysis and on a park change when
  the track list's signature (ids, classes, p in 2 % steps, hz in 200 Hz
  steps, bw on a log scale, the state) changed, at most every 500 ms
  (`SEND_MIN_MS`; a held change goes out from the worker's next wake-up),
  else every 5 s (`SEND_REFRESH_MS`: ages, analysis numbers). A page that
  connects gets the current state in the connect sync
  (`get_connect_sync_messages`, ages computed then). Tracks: sorted by
  frequency, at most 200 (the most recently seen); none while off. `id` =
  the track's (INV-I, *Trackers*): a positive integer (1, 2, 3, ... per
  receiver run - far below 2^53), unique at any time, never sent for
  another track within the run, kept while the track lives (also across a
  band's lead change); opaque to the page (row keys, the label rows, a
  press held across a state message) - so the change of 2026-11-24 from
  the tracker's id x 8 + its slot needed no page change. `cls`,
  `name`, `family`, `plugin`, `demod` are null without one; `vbw` = the
  class's `bw_hz` (the VFO width a click sets; null = none); `min_p`
  (phase 4) = the class's own "sure" threshold from the model's metadata
  (`meta.classes[i].min_p`, 0..1.01; null = use `min_confidence`; 1.01 =
  never sure) - the page's `sigSure(t)` uses it (phase 5), else the
  model's `min_confidence`. Phase 5: a track seen ONCE only (hits 1) is
  published only when its label is already sure by that rule - a one-hit
  stray piece (a FLARM packet's fragment as "ISM device (FSK) 52 %") no
  longer flashes a "?" label; a device that sends one burst a minute still
  shows at its first burst when the label is sure, and from its second
  burst on otherwise (the tracker keeps it 45 s, so a once-a-minute device
  with an unsure label may never show: by design - one look is not enough
  evidence for a guess); `hz` = the
  track's smoothed centre (the tune target), `lo` / `hi` = the band its
  detections cover (the core's band edges when its `Track` has `lo_hz` /
  `hi_hz`, else hz +- bw / 2; limited to the edge-clipped band), `tuner` =
  its tuner; `wide` = the TRACK's
  latest detection filled the band (`Track::fills_band`), or it is >= 90 %
  of 2.4 MHz; `alt` = the next two (not hidden) classes with their names (a
  third element - a two-element reader still works); `age` - see Ages;
  `min_confidence` = the model's (null without). Numbers are finite
  (`num()` writes null otherwise), text through `json_escape`
- Compatibility: an older page ignores the key and the sync_cmd (tested:
  HEAD's page against this receiver, no errors); this page against an older
  receiver gets no state within 8 s of an open socket and then shows "Not on
  this receiver", the switch disabled (tested). Not before the 8 s, not
  while the socket is down, not while a token is asked for (the timer
  starts again after AUTH)

## Page (kraken_doa.html "SIGNAL ID")

- State in the globals block (drawing reads it): `sigSt` (the last state),
  `sigStAt`, `sigHelloOk`, `sigRects` (the main spectrum's label targets),
  `sigConsumed`, `sigDy` (each track's label row), `sigNoRx`,
  `SIG_FADE_S` [5, 40], `SIG_FADE_MIN` 0.45, `sigUi` (localStorage
  `kraken_sigclass` {min: 0..1 or 'auto', bands: the Bands bar}: per
  browser), the Bands bar's `BAND_TABLE`, `BAND_CATS`, `BAND_GAP_TIP`,
  `bandTextW` (*Bands*, below)
- **Always on the spectrum** (the user's decision, 2026-11-24: "Remove the
  "on spectrum" button. We will always display on the spectrum"): with
  Signal ID on, the labels are drawn on every spectrum - the main display
  (zoomed views and the wideband-scan stitch included) and each
  independent pane - and, since 2026-12-06, the sweep's plot (*Sweep mode
  (2026-12-06)*, below). The box's "On spectrum" switch (`sig-spec`,
  `sigSetSpec`, `sigUi.spec`) is gone; a `spec` key an older page stored in
  `kraken_sigclass` is ignored (the rest of the object - Confidence - still
  read) and dropped at the next save
- **Labels** (`sigDrawSpectrum` from `drawBoxTags`, after the saved-frequency
  tags and before the AI badges, so on every path through drawBox; panes:
  `sigPaneTags` from `paneDrawOverlay`, after `sfPaneTags`): a track with a
  class (never a hidden one) and p >= the browser's minimum (`sigMin()`:
  the Confidence choice, default 50 %; Auto = the model's
  `min_confidence`), in view. The box's
  bottom 6 px above the trace's peak inside the track's band (`sigPeak`:
  binary search in the trace's frequencies; the pane's own trace in a pane),
  a bracket 3 px above the peak over the track's band (`sigBand`: lo..hi;
  ends ticked; a
  thin line to the box when it moved), never above y 20 (the VFO labels' and
  AI badges' row) or the saved-frequency tags' rows, and never over a trunk
  voice VFO's call label (its second row, y 17-31: `sigLayout`'s `avoid`,
  *trunk-following.md*; with one above the signal the rows under it are
  tried too). Declutter
  (`sigLayout`): the more certain first (p in 10 % steps, then the older
  track - the layout doesn't shuffle with every update), a box that would
  overlap one placed moves up a row (at most 3; down only when it already
  sits at the top), the row it had last time tried first (`sigDy`), else it
  is left out. Colours (palette, *theme.md*): box `--s1` at 84 %, border
  `--l3` (`--l1` subdued), text `--t0` (`--t5` subdued), bracket `--t2`
  (`--t6`). Subdued: p < the track's sure level (`sigSure(t)`: its `min_p` when the
  track carries one - above 1 = never sure -, else the model's `min_confidence`; 0.7
  from a model without one) with a trailing "?", and the unknown families. A track not seen for 5 s (`age`) fades to 45 % by 40 s. Names over 18
  characters cut. Not drawn on the main spectrum in independent mode (each
  pane shows the tracks inside its own span) or in sweep mode (hidden there;
  `sigDrawSpectrum` returns - the sweep's plot has that mode's labels,
  below); the waterfall gets nothing
- **Hover** (`sigMarkerHover`, after the AI badges' and the tags' in
  `handleMove`; panes in `paneMove`): the canvas `title` = `sigTip`: name, p,
  family, "Or:" the next two with their p, MHz, bandwidth, SNR, bursts, last
  seen, "Click the label to tune the selected VFO (decoder, demod, width)";
  the hand cursor over a box only (`drawBoxTags` keeps it, as for the
  tags). Hit test (`sigAt`): the boxes; for the tooltip only, also the
  narrowest bracket under the pointer (a band-filling track's bracket spans
  the plot)
- **Click** - on a label's BOX only (`sigAt(..., press)`; the bracket of a DAB
  block or a band-filling track spans the whole plot: as a press target it
  took every press meant for a VFO, a drag or a click-to-tune). A box wins
  over a VFO bar under it, as a saved-frequency tag does
  (`sigMarkerHit` in `handleDown` after the AI badges and the tags;
  `sigConsumed` eats the click so the spectrum's own click-to-tune doesn't
  follow; panes: `paneDown`, with `{tuner: p.ch}`): `sfTune(sigEntry(t))`
  - the saved frequencies' path, so fixed-frequency and lock_vfo decoders
  and independent mode behave the same. Entry: `hz` (rounded), `name`,
  `dec` = `PLUGIN:<id>` when the class has a plugin this receiver lists as
  built - a fixed-frequency plugin (ADS-B, AIS, ...; it retunes the
  RECEIVER to its own frequency) only when the signal is within max(300 kHz,
  half the class's / the track's width) of that frequency or the band the
  signal is in holds it: a wrong label elsewhere must not send the receiver
  away -, else '' (the VFO's decoder stays) - or `OFF` when the VFO's own
  decoder holds it (fixed-frequency / lock_vfo: sfTune would refuse
  otherwise); `mode` = the class's demod; `bw` = the class's `vbw`, else the
  detected width x 1.25 (1 kHz .. 2.4 MHz). Touch: the spectrum's touch
  handler calls `handleDown`, so a tap tunes the same way
- **Sidebar box** "Signal ID" (`data-sb="signal-id"`, after Saved
  Frequencies, every mode, icon `tag`): the switch (`sigSet` sends
  `SIGCLASS:` and puts the switch back until the state moves it - no
  optimistic update; disabled with no state), the state ("Running" with
  analysis time / period / duty / snapshots in its title, "Off", "Paused",
  "Starting", "Unavailable", "Not on this receiver") and the reason as an
  `.sb-note`, "Confidence" (Auto (the model's level, shown), All, 25 .. 90
  %, default 50 %) and "Bands" (the bar of worldwide bands, default off;
  both per browser), the list
  (`#sig-list`: name, MHz to the kHz, p - sorted by frequency, the same
  filter as the labels, subdued / old rows greyed; a click tunes like a
  label - in sweep mode it zooms like one, below; rows are patched in place keyed by track id - rebuilding them with
  `innerHTML` on every state lost a click whose press and release
  straddled a message), the count in the header, a `?` tip
- New icon `tag` (*icons.md*)

### Sweep mode (2026-12-06)

The page's part of *Sweep mode: looks on a held round* (C4, P1 - P5). It
replaces the page sentences of 2026-11-24 that said nothing is drawn in
sweep mode.

- **Which tracks** (`sigTracks()`): in sweep mode `sweep.tracks`, elsewhere
  `tracks` - chosen by the PAGE's mode. The labels, the list and the count
  read only that list, so one mode's tracks never show in the other, also
  while the page's mode lags the receiver's by a message (the receiver sends
  `tracks` [] in sweep mode, and no `sweep` key elsewhere). A message from a
  receiver without sweep looks has no `sweep` key: sweep mode then shows no
  label, an empty list and the receiver's park ("Paused" / "Sweep mode (the
  tuners hop)") exactly as before. `sigDy` (each label's row) keeps the ids
  of both lists: pruned by `tracks` alone, it would have dropped every sweep
  label's row at each message (`tracks` is empty there) and the labels would
  have shuffled. The list shows up to 400 rows (the receiver's cap in this
  mode; elsewhere it sends at most 200).
- **Where** (`sigDrawSweep`, from `swpDraw` after the trace): on the plot's
  own canvas `#swp-spec`, not on the overlay `#swp-spec-ov` - the overlay is
  cleared and redrawn at every pointer move (the hover line and readout), so
  labels there would have to be laid out again 60 times a second; on the
  plot they stay put and are laid out once per sweep draw (a frame, a zoom,
  a pan, a resize, a state message). Inside the plot only: x from `SWP_L` to
  the right margin, y from under the progress bar (`top` + 2) to the axis
  (`bot`), the canvas clipped to that rectangle, so a wide track's bracket
  ends at the plot's edges; nothing on the waterfall or the lane. The
  "Paused" mark (top right of the plot) is passed to `sigLayout` as a box to
  avoid. The rules are the main spectrum's (the same order, rows, look,
  fade, `?` guesses, the Confidence setting) with one addition, the sweep's
  only (`sigShown`'s `overlap`, `sigLayout`'s `edge`; the main spectrum and
  the panes pass neither): a track whose band reaches into the window while
  its centre lies outside is labelled over the middle of the visible part of
  its bracket - zoomed into a 7.6 MHz OFDM away from its centre, the plot
  would otherwise show the signal's raised floor with no name (the
  main spectrum's 2.4 MHz rarely sits inside one signal; the sweep's zoom
  goes to one bin a point). And a second: the height a label stands on is
  the band's peak HELD per track (`sigSwpPk`): it rises at once and falls at
  most `SIG_SWP_PK_FALL` 2 dB a second, afresh for every window (a zoom or a
  pan) and on leaving the mode. Zoomed onto the rig's 9600 Bd FSK, a sweep
  frame's highest point in its band changed by ~5 dB from frame to frame
  and the label jumped over 22 px (13 px a box) - a press aimed at it
  missed and panned; held: 8 - 11 px over 3 s, at most one or two steps of
  5 px or more (3 dB/s: 3; 1 dB/s: 1, but 20 s to come down 20 dB). The
  main spectrum's labels are unchanged (not measured there).
  `sigLayout` works in MHz, the sweep's trace (`swp.tr`) in Hz, so
  `sigDrawSweep`'s `xOf` takes MHz and maps with the trace's own `L + (f -
  w0) / span * W`, and the peak is looked up in Hz (`sigPeak(tr.freqs,
  tr.mags, lo x 1e6, hi x 1e6)`; its other callers pass MHz, unchanged).
- **The hover readout** (the box with frequency and level, drawn on the
  overlay over everything) never hides behind a label. It steps aside from
  the label boxes where there is room (`swpReadoutAt`): right of the
  pointer's line at the top as before, else left of it, else a row lower, and
  so on; with no free place it sits where it always did.
- **Hover and press**: the tooltip (`sigTip`, its last line "Click to zoom in
  on it" in this mode - the VFO line and `sigEntry` are left out) is the
  overlay canvas's `title` (the top element under the pointer), with the
  hand cursor over a box only (`sigSwpHover`, mouse only; cleared on leaving
  the plot and when a pan starts). A press on a BOX (`sigSwpHit` in the plot's
  `pointerdown`, before the pan: so also at 1x, touch included - pointer
  events) shows the signal and starts no pan; a press beside a label pans as
  before; a bracket is tooltip only, as on the main spectrum. The waterfall
  and the lane have their own elements and never see that press.
- **The zoom** (`sigSwpShow`, from a box and from a row): the window centred
  on `hz`, its span 8 x the track's band (the bracket's lo..hi) and at least
  200 kHz (`SIG_SWP_SPAN_MIN`), never wider than the window shown (a click
  never zooms out; at 1x with a band whose 8 x covers the range nothing
  changes), up to the zoom's own limit (`swpZoomMax`) - through `swp.zoom`
  and `swpZoomed()`, so the Zoom slider, the waterfall's rows and
  `SWEEP_VIEW` follow as after a wheel notch. Nothing is tuned and nothing
  is sent but the view (`SWEEP_VIEW` / `SWEEP_OVERVIEW`). Outside sweep mode
  a row and a label tune as before.
- **The box**: the note the user asked for, `#sig-swp-note` (an `.sb-note`
  of its own under the state's note, `.sweep-only`, empty - and so hidden -
  unless the page is in sweep mode and the message has `sweep` with
  `hold_ms` > 0, whatever the switch says): "Slows the sweep: 0.5 s hold per
  look" (`hold_ms` / 1000 to one decimal; under 100 ms in ms). `#sig-note`
  keeps showing the park's reason. "Running" has in its tooltip "· n of H
  steps looked at" and the busy steps still to come (`looked`, `steps`,
  `busy`). The `?` tip: "Paused while heimdall calibrates", then a
  paragraph on sweep mode - one round of the sweep held about half a second
  per look, the sweep "up to 15 % slower" (`share` from the message, in the
  span `#sig-share`; "a little" before one came), labels step by step, busy
  parts first, a click zooms in and tunes nothing. A mode change renders the
  box again (`applyOpModeUI` calls `sigRender` / `sigRedraw`).
- **The picture** (PNG, `snapWhat`): the labels are on `#swp-spec`, one of
  the sweep picture's layers - in the picture as the main spectrum's are
  (theirs are on `#fo`, a layer of the main picture).
- **Tests** (2026-12-06, job scratch 18dfafea `wP/`; headless Chromium over
  DevTools, real mouse / wheel / touch events; a TEST receiver of this tree
  on 283xx, `ksidC1`; the real heimdall on the fake librtlsdr of the job's
  rig, `scene_basic`, sweeping 430 - 440 MHz with 5 tuners at 146 Hz bins).
  Until the receiver's looks were merged the state was injected on the
  real page in real sweep mode: the page's `sigOnState` wrapped, the
  receiver's own `sigclass` messages (every few seconds) kept aside while
  an injected state is set, the injected state applied again at each of
  them. 15 tracks on the scene's 12 signals plus stress tracks (a 9 MHz
  track across the window, tracks 500 Hz inside each end, guesses, an
  unknown kind, ages 20 and 60 s). Every suite was shown to fail by in-page
  mutants (each one listed failed it):
  - `t_sweep` (G1 / G3) 57 / 57 desktop 1600 x 900 at device pixel ratio 1
    and 2 (58 / 58 with the picture check added), 51 / 51 phone 412 x 860
    (touch) at ratio 1, 52 / 52 at 2: every label's x within 1 px of
    the trace's pixel for `hz` (measured 0.000; a track whose centre is
    outside the window: the middle of its visible bracket), every box above its peak by
    the main spectrum's rule (a peak at the top: the top row, downward), every
    box and bracket inside the plot, the 9 MHz track's bracket exactly
    `SWP_L` .. the right margin, the pixels outside the plot, the lane and
    the waterfall identical with the labels on and off - at 1x, after 5
    wheel notches, after a pan, after a resize, at 1x again. Hover: the
    tooltip ending "Click to zoom in on it" and the hand over a box, a
    bracket tooltip only, nothing beside; the readout never on a label's
    box. A press on a box: no pan, the window 200 kHz centred on the signal
    (13 kHz x 8 < 200 kHz), the Zoom slider following, only `SWEEP_VIEW`
    sent; zoomed in further by the wheel, a press again: no zoom out, no
    pan; a drag beside a label pans; a row click zooms (the drawer opened on
    the phone); the wheel, the Bands strip and the lane as before; the PNG
    picture (`snapRender`) differs with the labels on and off (3424 pixels
    of the plot on the desktop). Mutants
    (all caught): x 3 px off, the peak looked up in MHz, no clip, the press
    ignored, the press also starting a pan, the press also tuning
    (`SET_DECIMATOR_*` sent), zooming out, the readout ignoring the labels.
  - `t_box` (G2 / G4) 55 / 55: all 12 mode changes (coherent, wideband scan,
    independent, sweep, each way), the state message before and after the
    mode message: in sweep mode only `sweep.tracks` on the plot, the list
    and the count, elsewhere only `tracks`; an older receiver's message in
    sweep mode (no `sweep`): Paused / "Sweep mode (the tuners hop)", no
    note, no label, an empty list; `tracks` sent in sweep mode never drawn
    there. The note: "0.5 s" for 519 ms, "40 ms", "1.3 s", none for 0 and in
    the other three modes, shown with the switch off when the key comes;
    Running's tooltip with the steps; the `?` tip; the three parks; the
    note's own line only (the next row down by the note and its 5 px
    margin, the box's and the sidebar's width unchanged); the Running tip in
    the page's tooltip by hover and in help mode. Mutants caught: the
    accessor by `sweep` instead of the mode (33 / 55 and 37 / 55 in two
    runs), the note without the mode check (47 / 55, 52 / 55), the old `sigDy` prune (by `tracks` alone: 0 of 60
    rows kept after a message).
  - `t_coh` (G3, outside sweep mode): coherent mode at 433 MHz, three labels
    and two rows clicked on this page and on the integration branch's start:
    the commands sent identical (`SET_DECIMATOR_DEMOD` / `_BW_HZ` /
    `_FREQ`, `FREQ:433.920` for the ISM label), the VFO reset before each.
  - `t_old` (G5): the receiver of this tree's C++ (= main's, no sweep looks)
    with its own messages: sweep mode "Paused" / "Sweep mode (the tuners
    hop)", no note, no label, no row, on this page and the old one; coherent
    labels before and after (3 / 3 on both pages). A mutant showing the note
    without the message's key fails it.
  - `t_cost` (G6), ms per `swpDraw` (median of 7 x 40 draws; load 6 - 8 on
    the shared 16-core machine; two runs each): 0 tracks 0.11 / 0.10 ms at
    1x, 0.13 / 0.11 zoomed 20x (the old page: 0.09 / 0.10 and 0.10 / 0.12);
    50 tracks (45 labels) 0.36 / 0.35 ms at 1x, 0.11 / 0.12 zoomed; 400
    tracks (104 - 109 labels placed) 3.1 / 3.2 ms at 1x, 0.20 / 0.20 zoomed
    (20 labels) - the 1x cost is `sigLayout`'s overlap search over 400
    candidates; a draw happens at most once a screen refresh.
  - `t_soak` (G6) 6 / 6: 10 minutes of real sweeping, a state message every
    second (150 tracks, a third of them new ids each time), the pointer
    moving over the plot, a wheel notch now and then: `sigDy` 150 - 379
    entries (the prune at 2 x 150 + 50), 150 rows, 49 - 62 labels, the
    listeners on the plot constant, the heap's median 5.2 MB in the first
    half and 5.3 MB in the second, no console error. Without the prune
    (mutant) `sigDy` reached 6567 in 3 minutes and the suite failed.
  - On the receiver's REAL messages (G8, after the merge of heimdall's
    `set_sweep_look` and the receiver's looks; nothing injected unless
    said): `t_real` 78 / 78 - the note from the real `hold_ms` (519 ms:
    "0.5 s"), none while paused (`hold_ms` 0) and back on Run; 12 mode
    changes sampled every 0.25 s for 3 s each: only the mode's own tracks
    drawn and listed, the list by frequency, the count right (the last
    message before the receiver's first sweep one still carries the
    coherent `tracks`: ignored); a range change: no label outside the
    window. The rig's 7.61 MHz OFDM swept at 452 - 464 MHz: ONE track
    ("LTE", lo / hi 454.21 - 461.80 MHz), its label on 458.0 MHz and its
    bracket exactly over 454.21 - 461.80 at 1x; zoomed to a 1 MHz window on
    its centre (both edges outside), inside it away from the centre (454.41
    - 455.41, the centre outside too) and on its low edge (453.71 - 454.71):
    the label over the middle of the visible bracket, the bracket clipped to
    the plot, nothing outside it; a press on that label centres the window on
    458 MHz without zooming out. Zoomed 40x onto the FSK at 433.92 MHz (the
    message held, only the trace moving), its label over the last 3 s of 9:
    0 steps of 5 px or more, the largest 4 px. Mutants: without the edge
    rule the two off-centre zooms fail (75 / 77); without the hold the
    label makes 26 steps of 5 px or more, the largest 18 px (77 / 78).
    `t_sweep` with the receiver's tracks (`REALSIG=1`, its latest message
    held during the geometry and press checks - ids and brackets change
    between looks): 57 / 57 desktop ratio 1 and 2, 52 / 52 phone ratio 1
    and 2 (before the hold, a press zoomed in at ratio 2 landed beside the
    jumping box and panned). `t_session` 13 / 13,
    one continuous first-user session by real clicks: coherent, Signal ID
    on, sweep mode chosen in the top bar, the note at 0.1 - 0.2 s, the first
    label 0.5 s after entering, every step looked at by 3.7 s (5 - 7
    labels), a label click zooms (200 kHz, or 750 kHz when the zoom's limit
    at the resolution then set comes first; only `SWEEP_VIEW` sent), a pan, a range change by the wheel on Stop's digit
    (labels back at once), pause (labels stay, the note goes), back to
    coherent (labels on the main spectrum, no note), no console error - a
    screenshot per step.
  - What the real messages showed that the injected ones did not (sent to
    the receiver's workers): one-hit "Carrier" tracks 110 - 120 kHz wide
    over narrow signals (430.25, 433.0) and 2 - 4 "V.23 telemetry" tracks
    3 - 8 kHz apart at 439.4, all published (a second label with a wide
    bracket); ids changing between looks (~1000 in half an hour; the `sigDy`
    prune keeps up); the first labels of a fresh session calling FM
    signals "Carrier" for under a minute; `wide` false on the OFDM. The same
    scene's carrier at 430.25 MHz is a 103 kHz track in sweep mode and a
    0.1 kHz one in independent mode on hop 0's centre (`raw_sigclass_*.jsonl`
    in the scratch: every state message with its time).
  - `g7`: no emoji, no `.title` read, no native dialog, no `?.` / `??` in
    the added lines (each rule shown to fail on a bad line);
    `theme_palette.py --check` OK. The page itself no longer parses in node
    12 (`??` elsewhere, before this change): parsed by Chromium, no console
    error in any run.
- Not run: a real phone (touch in Chromium's emulation only), Safari,
  Firefox, the KrakenSDR.

### Bands: a bar naming the worldwide bands in view (2026-11-24)

The user asked: "In signal ID settings, also add an option to display known
bands. This would display a bar on top of the spectrum that says what band
we are tuned to (using globally agreed upon bands only) (e.g. ISM band,
BCFM band, satellite etc)".

- **The option**: "Bands" in the Signal ID box (`#sig-bands`, `bandSet`),
  per browser (`sigUi.bands` in localStorage `kraken_sigclass`, beside
  Confidence), default off. Independent of the classifier: it works with
  Signal ID off, without a model and against a receiver that has no Signal
  ID (the page draws it from its own frequency axis - no command, no
  protocol change). `body.bands-on` shows the strips.
- **The bar** (the script's "BANDS" section): a 16 px strip directly above
  the plot of every spectrum - `#band-strip-main` between the main
  display's header and its plot (hidden in independent mode; in sweep
  mode over the sweep's own plot, `bandStripSweep` from `swpDraw` with the
  sweep's window - the lane of gains by region stays under that plot), and
  `#tpane-b-N` between each independent pane's header and its body. Being
  outside the plot it covers nothing that is there (VFO bars and their
  labels, Signal ID labels and brackets, saved-frequency tags, AI badges,
  the hover readout, scanner marks, the bearing colours, the noise floor)
  and takes no spectrum input: click-to-tune, VFO drags, wheel zoom and
  touch work as before. The plot keeps its height; the main display's
  waterfall (and a pane's body) gives up the 16 px. One segment per band
  over the part of it in view (DOM elements, `.bs-seg`, palette tokens:
  `--s2` strip, `--s4` / `--l2` segment, 11 px `--t2` text, `--s5` / `--t0`
  hovered - one step up from the first version's 10 px `--t3`, which was
  the faintest text on the page; the label answers "what band am I on"),
  aligned with the plot's frequency axis (main: the uPlot plot
  area's left edge + `valToPos`; panes: `paneX`), the short label centred
  when it fits (else none), gaps where no worldwide band applies. Every
  segment's `title` (the page tooltip: hover, help mode, press and hold)
  holds the full name with the service(s), the range, the category and the
  RR provision ("Worldwide: ITU Radio Regulations ..."; a regional row
  "Region 1 only: ..."); the empty strip's says "No worldwide band here".
  Segments are DOM elements re-used for whatever band a retune puts there:
  each gets its band's `title` when its band changes (a title set by code
  wins over the `data-tip` the page's tooltip moved it to). A press on
  the strip does nothing else (decided: nothing to act on; the tooltip is
  the content). It follows retunes, zoom and pan at once: the main
  display's `drawBox` and each pane's `paneDrawSpec` call it every frame;
  it is rebuilt only when the axis (min, max), the plot width or its left
  edge changed (`el._mk` / `el._bk`), otherwise a frame costs a comparison.
  Hz are plain JS numbers (the Wideband variant's RF to 6668 MHz: no 32-bit
  operations). Drive mode hides the spectrum and with it the strip
- **The table** (`BAND_TABLE`, one data block in the page's globals,
  between `// BAND TABLE BEGIN` / `END`, one JSON array per row: lo Hz, hi
  Hz, short label (<= 16 characters), full name with the service(s),
  category - `broadcast`, `aero`, `marine`, `amateur`, `satellite`, `nav`
  (navigation and radar), `ism`, `science` (meteorology, radio astronomy,
  time), `mobile` (RLAN) -, the RR provision, and for a regional row only
  a 7th field, its Region). 60 rows. Coverage: 24 MHz (the receiver's
  floor) to 6.7 GHz (the Wideband variant reaches 6668 MHz).
  **The rule for a row** - and for adding one: the same service is
  allocated in all three Regions' columns of the ITU Radio Regulations'
  Table of Frequency Allocations (Article 5) over the range, primary or
  secondary (the row says which where it differs), or a footnote /
  appendix designates the band for the whole world (ISM No. 5.150, maritime
  VHF No. 5.226 with Appendix 18, RLAN No. 5.446A with Resolution 229);
  only the common part of a band (FM broadcasting from 88 MHz, because
  Region 2 starts there). **The one exception** (the orchestrator's review,
  2026-11-24: "ISM band" was the user's own first example, and 433 / 915
  MHz are where ISM devices are): the ISM bands the Radio Regulations
  themselves designate for a single Region - 433.05-434.79 MHz in Region 1
  (No. 5.138; No. 5.280 for the countries that treat it as under No.
  5.150) and 902-928 MHz in Region 2 (No. 5.150) - are in, marked with
  their Region: the 7th field, "(R1)" / "(R2)" in the label, "Region N
  only" in the full name and the tooltip's last line. The 70 cm row is
  split around 433.05-434.79 (430-433.05 and 434.79-440 MHz stay "70 cm
  amateur"; the ISM row's full name says that worldwide this is the 70 cm
  band). Nothing else regional: CEPT's 868 MHz SRD band, PMR446 and the
  cellular bands are not RR designations. **Co-primary services**: where
  another service is co-primary in a Region (or by footnote in parts of
  one) and often defines what is on air there, the full name says so - the
  short label stays: Band I / III and FM (fixed, mobile in Region 3), UHF
  TV 470-608 / 614-698 (Region 3 fixed and mobile - land-mobile networks
  there, e.g. a trunked network at 499 MHz in New Zealand; Region 2 by
  footnote, Nos. 5.292, 5.293, 5.296A, 5.308A), 698-862 (fixed too), marine
  VHF (land mobile outside the maritime channels), the radio astronomy
  rows at 322 / 406 MHz (fixed, mobile), L-band broadcasting (fixed,
  mobile, IMT: Nos. 5.346, 5.346A), 1518-1525 (fixed, mobile), the S-band
  space rows (fixed, mobile), 13 cm (fixed, mobile primary, amateur
  secondary), ISM 2.4 GHz (fixed, mobile), C-band (mobile / IMT: Nos.
  5.430A, 5.431B, 5.433A), the C-band uplink (fixed links, IMT 6425-7125 in
  Region 1: No. 5.457E). Not in the table: plain FIXED / MOBILE
  allocations (they are most of the spectrum and name no use; the IMT
  identifications of Nos. 5.384A / 5.388 are for administrations "wishing
  to implement IMT" and the cellular bands differ by region), national or
  regional plans that are not RR designations (868 MHz devices, PMR446,
  CB, land-mobile and public-safety bands, cellular band numbers, TV
  channel rasters, military plans), and small worldwide allocations nobody would call a
  band (149.9-150.05 MHz mobile-satellite, 400.05-400.15 MHz time-signal
  satellite, 4500-4800 MHz FSS of the Appendix 30B plan, ...). Add a row
  only when both sources below agree; cross-check it, run the checker, add
  it to the table here. **Nesting: none** - rows never overlap; a worldwide
  sub-band inside a band (121.5 MHz in the airband, 1610.6-1613.8 MHz radio
  astronomy in the satellite-phone band, AIS in marine VHF, 2483.5-2500 MHz
  mobile-satellite in ISM 2.4 GHz) is named in its band's full name. Two
  adjacent bands are two segments
- **The checker** `tools/band_table_check.py [page] [-v]` (python3, no
  dependencies): extracts the block and checks every row (integer Hz,
  lo < hi, inside 24 MHz - 6.7 GHz, the label length, a full name, a known
  category, a provision, no emoji), the order, no overlap, coverage (a band
  below 30 MHz, one ending at >= 6 GHz), the regional rows (exactly the two
  of `REGIONAL`, each `ism` with "(R<n>)" in its label and "Region <n>
  only" in its full name - a 7th field anywhere else fails), and the
  classifier's `tools/sigclass/classes.json`: every exclusive band there
  must be covered by rows of the expected category that do not cross its
  edges; `-v` lists each class's `rf_hz` against the rows it meets. 60
  rows: OK; five faulty copies (a regional 868 MHz row, the 915 row without
  its Region, the 433 label without "(R1)", an overlap, a 20-character
  label) each fail
- **Consistency with classes.json** (the two serve different purposes and
  stay separate data: `rf_hz` is where a class can exist anywhere in the
  world, conservatively; this table is what the whole world shares). No
  contradiction; the differences, all of them `rf_hz` wider than the
  worldwide band: `wfm` 64-108.5 MHz vs FM broadcast 88-108 (OIRT and
  Japan's bands are regional); `dab` 174-240 vs Band III 174-216 (Regions 1
  and 3 to 223 MHz, DAB to 240 nationally); the DTV classes 44-88 / 170-230
  / 470-890 vs Band I 54-68, Band III 174-216, UHF 470-608 / 614-698 /
  698-862 (608-614 MHz is radio astronomy in Region 2; 862-890 MHz
  broadcasting in Region 1 is limited to the African Broadcasting Area,
  No. 5.322); `ais` 156-162.6 vs marine VHF 156-162.05 (No. 5.226's
  maritime bands end at 162.05 MHz); `radiosonde` 1668-1700 vs
  meteorological aids from 1668.4 MHz; `dme` 960-1215 = DME / SSR 960-1164
  + GNSS L5 1164-1215 (aeronautical radionavigation in both). The
  exclusive bands (88-108, 108-117.975, 117.975-137, 406-406.1,
  960-1215 MHz) coincide with rows of the matching category

**Sources.** (1) *ITU Radio Regulations, edition of 2024*, Volume 1,
Article 5 (Table of Frequency Allocations and its footnotes), and Volume 2,
Appendix 18 - the free PDF from itu.int (R-REG-RR-2024). (2) The FCC Online
Table of Frequency Allocations (47 CFR 2.106, revised 2022-07-01): its
International Table, columns 1-3, reproduces Article 5 of the 2016
edition, and its paragraph of international footnotes (5.150, 5.226, ...)
the footnote text. A row is in the table only when both agree, except
where a later World Radiocommunication Conference changed it (marked).
Every row was read against both (the "Art. 5" ranges below are the RR
entries whose allocation spans all three Region columns):

| MHz | Label | Category | What makes it worldwide (RR 2024) | FCC table (RR 2016) |
|---|---|---|---|---|
| 24.89-24.99 | 12 m amateur | amateur | Art. 5: AMATEUR, AMATEUR-SATELLITE, all Regions | same |
| 24.99-25.01 | Time 25 MHz | science | Art. 5: STANDARD FREQUENCY AND TIME SIGNAL (25 000 kHz) 24.99-25.005, 25.005-25.01 | same |
| 25.55-25.67 | Radio astr. | science | Art. 5: RADIO ASTRONOMY; No. 5.149 | same |
| 25.67-26.1 | 11 m broadcast | broadcast | Art. 5: BROADCASTING | same |
| 26.957-27.283 | ISM 27 MHz | ism | No. 5.150 (centre 27.12 MHz), in all three columns | same footnote |
| 27.5-28 | Met aids | science | Art. 5: METEOROLOGICAL AIDS, FIXED, MOBILE | same |
| 28-29.7 | 10 m amateur | amateur | Art. 5: AMATEUR, AMATEUR-SATELLITE | same |
| 40.66-40.70 | ISM 40 MHz | ism | No. 5.150 (centre 40.68 MHz) | same footnote |
| 50-52 | 6 m amateur | amateur | Region 1 50-52 Amateur (secondary, WRC-19; No. 5.169B), Regions 2 / 3 50-54 AMATEUR | Regions 2 / 3 only (Region 1's allocation came with WRC-19, after the 2016 edition) - single-source for Region 1 |
| 54-68 | Band I TV | broadcast | Region 1 47-68, Region 2 54-68 (to 72), Region 3 54-68 (with FIXED, MOBILE): BROADCASTING | same |
| 74.8-75.2 | Marker beacons | aero | Art. 5: AERONAUTICAL RADIONAVIGATION; No. 5.180 (75 MHz marker beacons) | same |
| 88-108 | FM broadcast | broadcast | Region 1 87.5-100, Region 2 88-100, Region 3 87-100, all 100-108: BROADCASTING | same |
| 108-117.975 | VOR / ILS | aero | Art. 5: AERONAUTICAL RADIONAVIGATION | same |
| 117.975-137 | Airband | aero | Art. 5: AERONAUTICAL MOBILE (R); No. 5.200 (121.5 MHz emergency) | same |
| 137-138 | Weather sats 137 | satellite | Art. 5: SPACE OPERATION, METEOROLOGICAL-SATELLITE, MOBILE-SATELLITE (to 137.825), SPACE RESEARCH (space-to-Earth) | same |
| 144-146 | 2 m amateur | amateur | Art. 5: AMATEUR, AMATEUR-SATELLITE (146-148 Regions 2 / 3 only) | same |
| 156-162.05 | Marine VHF | marine | No. 5.226 (maritime priority 156-162.05 MHz, 156.525 / 156.8 MHz distress and calling) and Appendix 18 (channels 156.025 - 162.025 MHz, AIS 1 / 2); Art. 5 MARITIME MOBILE 156.4875-156.5625, 156.7625-156.8375 | 5.226 same text |
| 174-216 | Band III bcast | broadcast | Region 1 174-223, Region 2 174-216, Region 3 174-223 (with FIXED, MOBILE): BROADCASTING | same |
| 322-328.6 | Radio astr. | science | Art. 5: FIXED, MOBILE, RADIO ASTRONOMY; No. 5.149 | same |
| 328.6-335.4 | ILS glide path | aero | Art. 5: AERONAUTICAL RADIONAVIGATION; No. 5.258 | same |
| 400.15-406 | Radiosondes | science | Art. 5: METEOROLOGICAL AIDS 400.15-401, 401-402, 402-403, 403-406 (METEOROLOGICAL-SATELLITE to 403) | same |
| 406-406.1 | 406 beacons | satellite | Art. 5: MOBILE-SATELLITE (Earth-to-space); Nos. 5.266, 5.267 | same |
| 406.1-410 | Radio astr. | science | Art. 5: FIXED, MOBILE, RADIO ASTRONOMY; No. 5.149 | same |
| 430-433.05 | 70 cm amateur | amateur | Region 1 AMATEUR, Regions 2 / 3 Amateur (secondary), RADIOLOCATION in all (430-432, 432-438) | same |
| 433.05-434.79 | ISM 433 (R1) | ism, **Region 1 only** | No. 5.138: ISM, centre 433.92 MHz, "in Region 1 except in the countries mentioned in No. 5.280" (special authorization); No. 5.280 (Germany, Austria, ... Switzerland) designates it as under 5.150. Worldwide: the 70 cm amateur band | same two footnotes |
| 434.79-440 | 70 cm amateur | amateur | as 430-433.05; No. 5.282 (amateur-satellite 435-438) | same |
| 470-608 | UHF TV | broadcast | Region 1 470-694, Region 2 470-512 / 512-608, Region 3 470-585 / 585-610: BROADCASTING | same |
| 614-698 | UHF TV | broadcast | Region 1 470-694 / 694-790, Region 2 614-698, Region 3 610-890: BROADCASTING (608-614 Region 2 is radio astronomy) | same |
| 698-862 | UHF TV / mobile | broadcast | Region 1 694-790 / 790-862, Region 2 698-806 / 806-890, Region 3 610-890: BROADCASTING and MOBILE, both primary | same |
| 902-928 | ISM 915 (R2) | ism, **Region 2 only** | No. 5.150: "902-928 MHz in Region 2 (centre frequency 915 MHz)"; Region 2 column 902-928: FIXED, Amateur, Mobile except aeronautical, Radiolocation, 5.150. Regions 1 / 3: 890-942 fixed / mobile | same (5.150 text, Region 2 column) |
| 960-1164 | DME / SSR | aero | Art. 5: AERONAUTICAL MOBILE (R), AERONAUTICAL RADIONAVIGATION; No. 5.328 | same |
| 1164-1215 | GNSS L5 | nav | Art. 5: AERONAUTICAL RADIONAVIGATION, RADIONAVIGATION-SATELLITE (space-to-Earth); No. 5.328A | same |
| 1215-1240 | GNSS L2 | nav | Art. 5: EESS (active), RADIOLOCATION, RNSS (space-to-Earth), SPACE RESEARCH (active) | same |
| 1240-1300 | GNSS E6 / 23 cm | nav | Art. 5: as 1215-1240 plus Amateur (secondary); No. 5.282 | same |
| 1300-1400 | L-band radar | nav | Art. 5: RADIOLOCATION (1300-1350 with AERONAUTICAL RADIONAVIGATION, No. 5.337); 1350-1400 RADIOLOCATION in every column | same |
| 1400-1427 | Radio astr. 1420 | science | Art. 5: EESS (passive), RADIO ASTRONOMY, SPACE RESEARCH (passive); No. 5.340 | same |
| 1452-1492 | L-band bcast | broadcast | Regions 1 and 2 / 3 columns: BROADCASTING, BROADCASTING-SATELLITE (with FIXED, MOBILE) | same |
| 1518-1559 | L-band satcom | satellite | MOBILE-SATELLITE (space-to-Earth) in every column 1518-1525, 1525-1530, 1530-1535; Art. 5 1535-1559 | same |
| 1559-1610 | GNSS L1 | nav | Art. 5: AERONAUTICAL RADIONAVIGATION, RNSS (space-to-Earth) | same |
| 1610-1626.5 | Sat phones | satellite | Every column: MOBILE-SATELLITE (Earth-to-space), AERONAUTICAL RADIONAVIGATION; RADIO ASTRONOMY 1610.6-1613.8; Mobile-satellite (space-to-Earth) 1613.8-1626.5 | same (MMSS 1621.35-1626.5 is WRC-19, named only in the full name) |
| 1626.5-1660 | L-band sat up | satellite | Art. 5: MOBILE-SATELLITE (Earth-to-space) | same |
| 1660-1668.4 | Radio astr. 1665 | science | Art. 5: RADIO ASTRONOMY 1660-1660.5, 1660.5-1668, 1668-1668.4 (SPACE RESEARCH (passive) from 1660.5) | same |
| 1668.4-1710 | Met sats/sondes | science | Art. 5: METEOROLOGICAL AIDS 1668.4-1690; every column 1690-1700 MET AIDS + MET-SAT, 1700-1710 MET-SAT (space-to-Earth) | same |
| 2025-2110 | S-band sat up | satellite | Art. 5: SPACE OPERATION, EESS, SPACE RESEARCH (Earth-to-space) | same |
| 2200-2290 | S-band sat down | satellite | Art. 5: SPACE OPERATION, EESS, SPACE RESEARCH (space-to-Earth) | same |
| 2300-2400 | 13 cm amateur | amateur | Region 1 and Regions 2 / 3 columns 2300-2450: Amateur (secondary) | same |
| 2400-2500 | ISM 2.4 GHz | ism | No. 5.150 (centre 2450 MHz) | same footnote |
| 2690-2700 | Radio astr. 2.7G | science | Art. 5: EESS (passive), RADIO ASTRONOMY, SPACE RESEARCH (passive); No. 5.340 | same |
| 2700-2900 | ATC radar | nav | Art. 5: AERONAUTICAL RADIONAVIGATION (No. 5.337), Radiolocation | same |
| 2900-3100 | Radar 3 GHz | nav | Art. 5: RADIOLOCATION, RADIONAVIGATION (No. 5.426) | same |
| 3100-3400 | Radar 3.1-3.4 | nav | Art. 5 3100-3300 RADIOLOCATION; 3300-3400 RADIOLOCATION in every column | same |
| 3400-4200 | C-band sat | satellite | FIXED-SATELLITE (space-to-Earth) in every column (3400-3600 / 3400-3500, 3500-3600, 3600-3800 / 3600-3700, 3700-4200 / 3800-4200) | same |
| 4200-4400 | Radio altimeters | aero | Art. 5: AERONAUTICAL MOBILE (R), AERONAUTICAL RADIONAVIGATION; No. 5.438 | same |
| 4990-5000 | Radio astr. 5G | science | Art. 5: FIXED, MOBILE, RADIO ASTRONOMY, Space research (passive) | same |
| 5000-5150 | Aero 5 GHz | aero | Art. 5: AERONAUTICAL RADIONAVIGATION in 5000-5010, 5010-5030, 5030-5091, 5091-5150; No. 5.444 (MLS) | same |
| 5150-5350 | Wi-Fi 5 GHz | mobile | Art. 5: MOBILE except aeronautical mobile with No. 5.446A (RLAN, Resolution 229) | same |
| 5350-5470 | Radar 5.4 GHz | nav | Art. 5: EESS (active), RADIOLOCATION, AERONAUTICAL RADIONAVIGATION (No. 5.449) / RADIONAVIGATION | same |
| 5470-5725 | Wi-Fi 5.6 GHz | mobile | Art. 5: MOBILE except aeronautical mobile, No. 5.446A; RADIOLOCATION; MARITIME RADIONAVIGATION 5470-5650 | same |
| 5725-5875 | ISM 5.8 GHz | ism | No. 5.150 (centre 5800 MHz) | same footnote |
| 5925-6700 | C-band sat up | satellite | Art. 5: FIXED, FIXED-SATELLITE (Earth-to-space), MOBILE | same |

**Tests** (2026-11-24, job scratch 9321609f sigid3/w1/: a TEST build of
this tree on ports 47380 / 47381 / 47379 with a fake heimdall on 47391 /
47392, exe `kdsigA_t473`, the shipped model; headless Chromium over the
DevTools pipe, real mouse / wheel / touch events):

- `ui_bands.py` 40 / 40: the On spectrum switch gone; Bands off in a fresh
  browser; labels with Signal ID on and no switch; a stored `{spec:false,
  min:0}` shows labels and keeps Confidence (All), the `spec` key dropped
  at the next save; a real click on Bands shows the strip with Signal ID
  off, stored beside Confidence, kept over a reload. Geometry (each
  segment's edges against the axis): 98 MHz one segment "FM broadcast"
  edge to edge (0.00 px); 108 MHz FM broadcast | VOR / ILS (0.39 px);
  137.5 MHz Airband | Weather sats 137 and a gap from 138 MHz (0.16 px);
  450 MHz empty with its gap tooltip; zoomed by 5 wheel notches (0.00 px);
  after a pan drag (0.00 px); the axis driven to 4380-4420, 5790-5830,
  5860-5940, 6650-6690 and 2399-2401 MHz (the Wideband variant's range;
  <= 0.50 px); the wideband-scan stitch 103-113 MHz (0.02 px); five
  independent panes at 98, 145.5, 162, 450, 406 MHz (<= 0.35 px; 406 MHz:
  Radiosondes | 406 beacons | Radio astr.) and a zoomed pane (0.35 px).
  The tooltip on hover (full name, range, service, provision) and in help
  mode with a touch tap; a click on the strip changes nothing;
  click-to-tune, a VFO drag and wheel zoom on the plot with the strip on;
  drive mode in and out (the strip hidden with the spectrum, right again
  after); no page errors
- `ui_bands_pb.py` 7 / 7: a debug playback (`pocsag-three-rates`, the
  recording at 157.65 MHz): one segment "Marine VHF", 0.00 px; the phone
  layout (412 px, touch): 0.35 px, no horizontal scroll; no page errors
- `ui_bands_old.py` 4 / 4: this page against a receiver built from main
  before Signal ID: "Not on this receiver", the strip at 98 and 137.5 MHz
  as against the new receiver, no page errors
- The Signal ID UI suites of 2026-11-20, rerun with the Bands bar on (the
  On spectrum check replaced by "no switch, labels drawn"): ui_sig 18 / 18,
  ui_fixes 12 / 12, ui_touch 3 / 3 taps, ui_pane 7 / 7
- Drawing cost (`drawBox`, 400 calls, the median of 20-call batch means at
  108 MHz, four runs): off 0.030-0.085 ms, on with the strip cached
  0.030-0.080 ms - no difference above the run-to-run noise (on - off:
  -0.010, -0.005, +0.005, 0.000 ms); rebuilt on every call (a pan / zoom
  frame) 0.035-0.080 ms; the strip alone rebuilt 0.005-0.010 ms
- `band_table_check.py`: 57 rows OK; `theme_palette.py --check` OK

After the orchestrator's review (the same day: the two Region-only ISM
rows, co-primary services in the full names, the label one step brighter
and larger, a test for segment re-use), rerun on the same setup:

- `ui_bands.py` 60 / 60 - the 40 checks above plus segment re-use: after
  retunes 100 -> 406.05 -> 162 -> 433.9 -> 98 -> 902.5 MHz (the same DOM
  element re-used throughout, its title already moved to `data-tip` from
  the second retune on), a real mouse hover on each segment wider than 8
  px shows THAT band's tooltip, its last line "Worldwide ..." or "Region 1
  / 2 only ..." as the row says (10 / 10), and a touch tap in help mode
  shows it too (10 / 10). Drawing cost on - off: 0.000 ms
- `ui_bands_pb.py` 7 / 7, `ui_bands_old.py` 4 / 4 (now waiting until the
  fake heimdall's frames carry the new frequency - it rebuilds its scene
  for seconds; once it swapped the two frequencies' results), ui_sig 18 /
  18, ui_fixes 12 / 12, ui_touch 3 / 3 taps, ui_pane 7 / 7
- `band_table_check.py` 60 rows OK, the five faulty copies fail
  (neg_check.py 6 / 6); `theme_palette.py --check` OK
- Legibility: 11 px `--t2` instead of 10 px `--t3` (screenshots at 1500 x
  1000 in the scratch's shots_legib/: before_* / after_*)

## Tests (2026-11-20, job scratch 9321609f integ/)

Setup: a TEST build of the worktree (ports 4718x / 4719x, MCP 47179, exe
`kraken_doa_sigtest`, own working directories, all 32 plugins built), a
sigclass.model with RANDOM weights written by `tools/sigclass/model_io.py`
from `classes.json` and the built tool's layout (class names arbitrary - the
tests check frequencies, bandwidths, states and the page, not the classes),
the debug playback (no heimdall) and a fake heimdall (Python, its own ports:
coherent UCA scene, plus independent / wideband-scan modes with per-tuner
frequencies and the mode bits, the noise flag). Headless Chromium over the
DevTools pipe with real mouse / wheel events. The machine was loaded (load
6-23 from other jobs) - timings are upper bounds.

- Off by default (fresh settings): the state says off, the worker thread
  used 0 CPU ticks over 15 s (no capture armed)
- On: the first tracks 0.6 s after `SIGCLASS:1` (fake heimdall), 2.5 s
  (playback, which starts meanwhile). Fake scene at 100 MHz: NBFM 99.750 MHz
  (4.1 kHz), CW 100.100 000 (60 Hz), 50 kHz noise band 100.399 8 MHz (49.0
  kHz) - every one where it is
- No control command reached the fake heimdall in 35 s with it on
- Noise source on: parked "calibrating (noise source on)", tracks cleared, no
  snapshot while parked; off: running again, tracks back
- Retune (coherent, 100 -> 145 MHz): the scene's signals at their new
  frequencies within a few snapshots; the 100 MHz tracks aged out
- Independent (tuners at 100 / 145 / 100 / 102 / 100 MHz): tracks of every
  tuner (145.2 and 144.7 MHz only on tuner 1, 101.9 on tuner 3); the mode
  change cleared the coherent tracks. One channel (scene with 1 tuner,
  independent): 36 snapshots of tuner 0, its tracks. Wideband scan (tuners
  96 .. 104 MHz): tracks at 98.3, 99.75, 100.1, 100.4, 101.9 MHz on the
  stitched spectrum
- Debug playback (30 s each, Signal ID on; the sidecar's tuner + band
  offset + truth shift): `pocsag-three-rates` 157.950 MHz (the pager + FM
  interferer); `dmr-repeater-and-direct` 439.0127 MHz (truth 439.0122 -
  .0128, 6.8 kHz wide); `rds-two-stations` 98.500 MHz (+0.0 kHz);
  `dab-single-offset` 227.385 MHz, 1.506 MHz wide (the ensemble);
  `adsb-six-aircraft` a 2.29 MHz-wide bursty track at 1090.0 MHz plus
  narrower pieces; `lora-mesh-five` bursty tracks at 921.30 / 921.74 /
  922.30 MHz (121 - 397 kHz); `ism-six-devices` many short narrow tracks
  across 433.8 - 434.9 MHz (the sidecar has no per-device offsets to check
  against). With the random model the classes mean nothing; the core
  often splits one signal into several overlapping tracks (7 within +-5 kHz
  of the pager) - a core matter. Switching entries / Stop: each entry lists
  only its own band (the previous entry's tracks leave the list at once);
  after Stop "no data from the receiver" and the tracks age out (45 s)
- Persistence: a restart (heimdall connected - the settings replay waits
  for it) comes back enabled; a second page gets the state on connect
- Playback sandbox: `SIGCLASS:1` saved, a playback with it toggled off / on /
  off inside: doa_settings.json byte-identical during and after (md5), on
  again after Stop (the replay)
- Model missing: `available:false`, reason "cannot open sigclass.model",
  one stderr line in 30 s; a model of another feature layout: the loader's
  reason; an off / on loads a replaced file; `KRAKEN_SIGCLASS_MODEL` works
- CPU (pocsag playback, 120 s each, CPU time): the whole process 26.1 %
  of a core on, 23.9 % off; the `sigclass` thread 3.1 % (analysis 55-100 ms
  a snapshot here, period 1.4-2.6 s). `perf stat` is not allowed on this
  machine (perf_event_paranoid 4), so no cycle counts. Pi 5: assume ~3x the
  analysis time - the period then grows to keep the 4 %
- UI (ui_sig.py, 17 checks, on the playback and on the wideband scan):
  state on connect, labels at their signal's x (0 px), above their peak, no
  overlaps, nothing in the top rows, the box's pixels (backing + text), the
  hover tooltip and hand, a click off the label's centre tunes the VFO
  exactly to the signal (frequency, bandwidth, demod; not where the press
  was), the list (a row per signal, the count, a row click tunes), On
  spectrum off / on and remembered, zoom x 6 wheel notches (labels follow),
  the switch off / on through the receiver, no page errors. ui_pane.py (7):
  independent panes - each labels only its own span, x exact, hover, a click
  tunes the VFO onto that pane's tuner. ui_touch.py: three taps (CDP touch
  events) on a label tune the VFO to it. Compatibility (ui_compat.py): this
  page against HEAD's receiver, HEAD's page against this receiver - no
  errors either way
- Not run: Windows / Linux-glibc syntax checks (no MinGW / zig on this
  machine); a Raspberry Pi; Docker itself (the `sigclass.mode[l]` COPY
  pattern relies on BuildKit allowing an empty wildcard); a real KrakenSDR /
  heimdall (only the fake and the playback); the Wideband downconverter
  variant (reasoned from heimdall's code, not run)

### Review round (2026-11-20, after an independent review)

Fixed: tracks frozen by a stream of retunes (no expiry / publish without a
snapshot), a tuner's tracks expiring between its looks with tuners in turn,
the model's `min_confidence` and `hidden` classes ignored, a wide track's
bracket taking every press on the spectrum, Docker replacing a user's
model, `std::isfinite` (now `is_finite_value`), the loader accepting a
temperature that makes every probability NaN and a 32-bit size overflow,
"Not on this receiver" shown from page load, list clicks lost to a state
message, fixed-frequency decoders started for a label far from their
frequency. Tests (scratch integ/ and the reviewer's harness in review/: the
service compiled against stubs with simulated receiver / uWS threads):

- Retune storm (harness, a retune every 0.7 s between 100 and 150 MHz for
  60 s): before, "settling" with the ten 100 MHz tracks listed at ages
  60-64 s and no broadcast after the first; now 69 broadcasts, each band's
  tracks listed only while tuned there, the 100 MHz ones at ages up to 43.7
  s and gone from 44 s on
- 8 tuners in turn, analysis 0.9-1.0 s (8 harness runs sharing one core),
  period 10 s, a round 80 s: every tuner keeps 9-12 tracks at every sample
  over 300 s (before: 3 of 8 tuners empty at any time, at 0.4 s analysis)
- Clang ThreadSanitizer race run (40 s of random enable / disable / state /
  packets from three threads): 0 reports (GCC 11's TSan gives false reports
  on `wait_for` with a steady clock); the model fuzzer: temperature 1e-39
  refused, no non-finite probability in 436 k mutated models
- `sigclass_tool selftest` passes; C++ `predict` vs `model_io.forward` on
  the real model, all 4 views, random / 1e3-scaled / 1e30 inputs: worst
  difference 1.8e-4, all finite
- Docker `link_if_absent` (test_link.sh, 7 checks): image model linked,
  kept on restart, a user's file or own link kept, no dangling link when
  the image has none, `link_files` unchanged
- UI with the REAL model: ui_fixes.py 12 / 12 (state carries
  min_confidence 0.94, default cut 50 %, "?" exactly below it, Auto = 94 %
  and remembered, `none` never sent; a press on a full-width bracket - on
  a fake DAB track - shows its tooltip, no hand, takes no press, the VFO's
  width and decoder unchanged; its box still tunes; a fixed-frequency
  plugin (adsb) 50 MHz off is not started, 1 kHz off is; list rows survive
  a state message and a click across one still tunes; MHz in the list to
  the kHz; no "Not on this receiver" at load), ui_sig.py 18 / 18 (one run
  17 / 18 before), ui_pane.py 7 / 7, ui_compat.py 3 + 3, multi.py 12 / 12
- Real model through the debug playback (40 s each, the label at the
  entry's frequency): POCSAG 100 %, DMR 97 %, P25 Phase 1 100 %, YSF 99 %,
  VDL2 98 %, LoRa 98 %, ADS-B 100 %, UAT 100 %, DAB 100 %, LTE 100 %, FM
  broadcast 99 %, MPT1327 100 %, VOR 99 %, DME 99 %, Analog TV 100 %, AIS
  98 / 96 % (both channels), ISM OOK / FSK 81-99 % (9 devices' tracks),
  FLARM 85-98 % (4 tracks); below the model's 94 % ("?"): TETRA 89 %, DVB-T
  90 %, pulse radar 52 %, wildlife 71 %; wrong: NXDN (Unknown FSK 71 %),
  D-STAR (406 MHz beacon 68 %), APRS (Unknown FSK 20 %), ACARS (ISM OOK 21
  %), radiosonde (Unknown FSK 52 %), 406 MHz beacon (Unknown PSK / QAM 55
  %). Tracks per transmitter: 1 for most narrow signals; 2 (POCSAG), 3
  (DVB-T, UAT, VOR), 6-9 (DME), 41 (the analog TV test card's lines and
  carriers). Data for the trainer, not runtime bugs


### Final verification (2026-11-20, the shipped model: layout v3, model format 3)

TEST builds of the final tree (two instances: 4718x and 4728x), the shipped
`sigclass.model` (min_confidence 0.82, per-class `min_p`).

- Edge filter (edge_test.py, fake heimdall at 100 MHz with a carrier at +1.1
  MHz and a 250 kHz band at +0.88 MHz): with EDGE_CLIP 0.80 the +1.1 MHz
  carrier is not sent and nothing centred beyond +-0.96 MHz is; the band is
  sent with `hi` = +0.96 MHz; with 1.00 the carrier is sent; back to 0.80
  gone again (5 / 5)
- The one-hit rule (onehit_check.py over every snapshot of two 28-entry
  playback tables, from TEST-only instrumentation that logs the trackers'
  tracks): 459 one-hit tracks - 34 sure ones sent, 425 unsure / hidden /
  outside not; 874 tracks with >= 2 hits sent exactly when not hidden and
  inside the clipped band; 0 mismatches
- The page's sure level per track (ui_minp.py, 7 / 7): below its class's
  `min_p` subdued with "?", at or above normal, `min_p` 1.01 never sure, no
  `min_p` = the model's min_confidence; the drawn labels follow
- Suites: multi.py 9 / 13 - off by default, no CPU while off, no command to
  heimdall, noise-source park / resume, independent mode, one channel
  pass; the 4 misses are the test's expectations, not the service: the
  scene's noise-modulated "NBFM" at 99.75 MHz is classed `none` (hidden,
  correctly unsent) by the shipped model, and the retune check expects
  absolute frequencies the coherent fake doesn't use (its tracks follow the
  retune to 144.75 / 145.1 / 145.4 MHz as they should). ui_sig.py 18 / 18,
  ui_fixes.py 12 / 12, ui_touch.py 3 / 3 taps, ui_pane.py 7 / 7,
  ui_compat.py 3 + 3 (both directions)
- The reviewer's harness: retune storm - the 100 MHz tracks listed at ages
  up to 45.6 s then gone, 77 broadcasts; 8 tuners in turn with 0.5 s
  analysis (12 runs sharing one core: 10 s period, an 80 s round) - no
  tuner without tracks in the last 150 s of any run
- Strict debug playback, all 28 entries, 40 s each, twice: 28 / 28 right
  both times (25 + 24 sure; unsure: DMR 81 / 80 % and DVB-T 59 / 69 %
  below 0.82, POCSAG 76 % in the second run, wildlife 82 / 94 % - its
  `min_p` 1.01: never sure). One track per transmitter for most entries;
  ISM 9-13 tracks (its devices sit on several channels), radiosonde 3-4,
  LoRa 3, VOR 1-3, DME 2-3, AIS 2 and FLARM 2-3 (one per channel)
- APRS (the training worker saw no track in 2 of 7 earlier live runs): no
  failure in 7 runs here (2 tables + 5 independent runs from a cleared
  state). Per run 18-25 of 38 snapshots had a detection at 144.575 MHz
  (aprs in 17-19, `none` in 0-6, another class in 0-3); the APRS track was
  sent in every snapshot after its first (never flipped to hidden, never
  held back by the one-hit rule). Not reproduced, so no cause found; if it
  happens again, a track whose first looks are `none` stays hidden until the
  averaged evidence (~10 looks) turns - the tracker / model, not the service
- CPU (TEST build, playback, CPU time of the `sigclass` thread): POCSAG
  2.3 % of a core (analysis 22.5 ms, period 1.0 s - the floor), DAB 2.85 %
  (28 ms), LoRa 3.5 % (36 ms); the whole process with DAB 38.9 % on, 36.8
  % off

### Multi-tuner modes (2026-11-24: wideband scan / independent mode missed labels)

The user's report: labels shown in coherent mode missing in wideband scan
and independent mode. Job scratch 9321609f `sigid3/w2/`: a fake heimdall
(`fake_hd3.py`) that streams REAL recordings in the three modes as
heimdall_v2 does (`tcp_data_server.cpp`: per-channel float32 frequency
and gain, 0x400 / 0x800, the noise flag only for coherent recalibrations,
wideband scan's plan `setup_wideband_frequencies` - the middle tuner on
the centre, 2.4 MHz x EDGE_CLIP apart; a retune changes the header at once
and the samples a few packets later); a tuner whose frequency matches a
recording's centre streams it, the other tuners a busy filler recording
(load). The same IQ through (a) coherent at the recording's centre, (b)
wideband scan with the recording on the middle tuner, (c) independent with
five recordings on five tuners, and (d) the user's own layout (416.760 /
416.815 x3 / 859.440 MHz, the 416.5 MHz capture shifted). 180 s a run, the
TEST build, the shipped model, two runs in parallel on a loaded machine
(analysis 50-200 ms: Pi-like periods of 1.4-5 s). A signal "labelled" =
shown on the page (a class, p >= 0.5) for >= half of coherent mode's last
60 s; scored in the other modes over the same window (`ab_table.py`).

- **Cause 1 (the report)**: every multi-tuner label lost its class and name
  - the overlap rule's self-move (*Tuners in turn*). 9751af3: 0 of 7437
  tracks published in a wideband-scan run named; labelled with the
  coherent class: wideband scan 0 / 78, independent 0 / 78, the user's
  layout 8 / 10 (the tracks above the first duplicate). The page (headless,
  ui_modes.py): no label on the stitched spectrum
- **Cause 2**: too few looks for intermittent signals - with the names
  ignored (p alone), 9751af3 labelled 65 / 78 (wideband scan) and 64 / 78
  (independent); the misses and the low shares (11-59 % of the time
  against 82-100 %) were P25 / DMR voice channels and a telemetry burst:
  a band in turn is looked at every round (5 bands x the period), and the
  2-missed-looks expiry dropped the track before the signal came back,
  its new track starting at one hit (unpublished unless sure)
- **Cause 3**: a mode switch left the old mode's labels on the new mode's
  spectrum (coherent tracks on the stitched spectrum 0.6 s after the
  switch) - the worker saw the change only after its rest / capture
- **Measured, not a cause**: the centre per snapshot (the tracks of one
  signal agree across the modes: median 18 Hz, 90 % within 220 Hz, max
  847 Hz over 69 narrow signals (the smoothed centres) - float32 header plus
  the exact request); captures timing out with 5 channels (looks per tuner
  rise evenly: 13-27 per tuner in 180 s); the edge clip and the overlap
  rule with wideband scan's spacing (2.4 MHz x EDGE_CLIP: the clipped bands
  meet, no gap, no overlap); a retune's stale samples (tuner 0 hopping
  499.8 / 433.92 MHz every 15 s with 136 ms of old samples under the new
  header: 0 ghost tracks published before and after - the per-tuner settle
  is by code)
- **After** (fb5cf77 + 6df39a8), labelled with the coherent class -
  wideband scan / independent, before -> after: P25 499.8 MHz 0/24 ->
  23/25 / 23/25; DMR 456.8 MHz 0/12 -> 13/13 / 10/13; DMR + MPT1327 416.5
  MHz 0/14 -> 16/17 / 16/17; 418.0 MHz 0/10 -> 9/9 / 9/9; P25 142.3 MHz
  0/12 -> 11/13 / 12/13; VOR 114.5 MHz 0/3 -> 2/2 / 2/2; the user's layout
  8/10 -> 11/13. Totals 74 / 79 and 72 / 79 (coherent 92 / 92). Every miss
  is an intermittent signal (coherent: shown 62-85 % of the time or first
  after 19-96 s), plus two class disagreements on unsure labels (P25 / NXDN
  0.66; a 320 kHz "Unknown pulses" hump scored against the DMR channel
  inside it). With the run as a whole (shown at any time, the same class)
  75 / 79 and 73 / 79. The 433.92 / 921.8 / 98 MHz captures gave no label
  >= 0.5 in coherent mode (nothing to compare)
- **Time to the first label**: continuous signals coherent mode labels
  within 10 s: median 2 s in wideband scan and independent mode (the
  first looks at capture speed), the 90th percentile within a round or two
  of the bands (unsure labels need a second look): max 25 s (wideband
  scan), 67 s (independent, five busy bands at 3-4 s periods). The bound
  held: a band's sure labels within one round of captures (~0.6 s + the
  analysis per band), the rest within 3 rounds of periods - on a Pi 5
  (periods 3-8 s) up to ~2 min for an unsure label with 5 busy bands; a
  signal on air for D seconds is seen with probability about (D + 0.5) /
  the round (coherent: / the period)
- **CPU** (the `sigclass` thread's CPU time / the run): coherent 3.80-4.08
  % (before 3.83-4.16 %), wideband scan 3.76-4.03 % (3.89-4.03), independent
  3.99-4.02 % (3.98-4.03) - unchanged; the first-look debt is paid back
  within the run. The user's layout: looks [25, 25, 0, 0, 24] (tuners 2
  and 3 share tuner 1's band) against [14, 13, 13, 13, 13]
- Rejected: a larger share in multi-tuner modes (8 % would halve the round
  - not "a few percent"); looks only where unlabelled energy is (every
  band of a busy trunked site has some; no gain in these scenes);
  detector-only looks for settled bands (the detector is 32 of 100 ms on
  the busy 416.5 MHz snapshot, so ~2x the looks - but a core change on a
  branch measuring the core's speed; left as the next step)
- Page end to end (ui_modes.py, headless Chromium, real mouse, the
  receiver as above): coherent -> wideband scan -> independent (the user's
  layout) -> coherent: labels at their signal's x (<= 1 px) on the main /
  stitched spectrum and in every pane (pane 2, a tuner sharing tuner 1's
  band, too), each pane only its span, a label press tunes the VFO to the
  signal (on that pane's tuner), no stale label in 10 Hz samples after each
  switch, the band's coherent labels back in wideband scan (11 / 11, the
  first after 1.9 s), labels back in coherent after the recalibration
  (4.8 s), no page errors: 18 / 18 (9751af3: 15 / 18 - no label in
  wideband scan). On 1e8871d twice 17 / 18: the band's labels back in
  wideband scan 9 / 13 (the miss: intermittent / unsure ones), then with
  only the steady ones required (5+ looks, in the latest) 7 / 8 - the miss
  the 320-440 kHz hump at 416.4 MHz, whose class is unstable in coherent
  mode too (Unknown pulses / LoRa / DMR)
- Live, the dev machine's KrakenSDR (heimdall from scratch, --serials
  1000..1004, receive only, bias tees 0 at start and end), centre 416.5
  MHz gain 29.7 dB, 3 min coherent -> 3 min wideband scan (tuners 412.66 ..
  420.34, the 416.5 band on CH2) -> 3 min independent (the user's layout,
  bands CH0 416.760 / CH1 416.815 (CH2, CH3 sharing it) / CH4 859.44;
  looks [24, 22, 0, 0, 23]): coherent (CH0) 12 signals labelled; wideband
  scan 4 / 12, independent 5 / 8 (4 outside its tuners). The losses are the
  ANTENNAS: each tuner listens on its own channel, and the levels differ -
  DMR 415.638 MHz 59.9 dB SNR on CH0, 56.4 on CH2; MPT1327 416.587 MHz
  56.5 / 49.6 (CH2) / 56.2 (CH0 again in independent mode); MPT1327
  416.7495 MHz 15 dB on CH0, not detected on CH2, 3.6 dB (p 0.40) on CH1 -
  where the overlap rule then hid CH0's sure view (fixed: the stronger view
  wins, 1e8871d). The weak signals (6-17 dB on CH0) drop below the
  detector on another channel; that is the receiver, not the service.
  (Corrected the same day, *Live wideband scan on the KrakenSDR* below: the
  channels differ - CH0 is the clean one, CH1-CH3 clip at these gains - but
  most of the wideband-scan losses were the tracker: clipping splatter
  humps emptied tuner 2's band, and coherent mode through CH2 lost the same
  labels.)
  Live run 2 (1e8871d; 456.8 MHz, gain 40.2 dB; independent: CH0 and CH1
  on 456.8 - one band, looks [17, 1, 18, 18, 17] -, CH2 416.5, CH3 499.8,
  CH4 98.0 MHz with their gains): coherent 9 labelled; independent 8 / 8
  (CH0 again); wideband scan (the band on CH2) 7 / 9 - DMR 457.682 MHz
  11.9 dB on CH0, not detected on CH2, and an intermittent channel.
  Live run 3 (499.8 MHz, gain 33.8 dB; independent: CH0 and CH4 on 499.8 -
  one band, looks [16, 17, 16, 16, 1] -, CH1 456.8, CH2 416.5, CH3 415.4
  MHz): coherent 14 labelled; independent 12 / 14 (the misses intermittent:
  67 / 75 % in coherent); wideband scan 9 / 14 - P25 499.364 / 500.726 MHz
  and an AM carrier read 1-11 dB on CH0 and nothing on CH2. Bias tee mask 0
  at the start and the end of every run
- Regressions (1e8871d, TEST build, the shipped model): the strict
  debug-playback table twice 28 / 28 (24 + 25 sure; unsure POCSAG 75 / 68
  %, DVB-T 70 / 75 %, wildlife 81 / 65 % - never sure by its min_p -,
  radar 77 % once); p2_ui_sig 18 / 18, p2_ui_fixes 12 / 12 (with the
  plugins built; 11 / 12 without - the adsb plugin check), p2_ui_touch 3
  / 3 taps, p2_ui_pane 7 / 7, p2_switch, p2_sandbox (the settings file
  byte-identical), p2_sc, p2_pb (the DMR entry's three units on one 6.9
  kHz track within 0.5 kHz); p2_multi 9 / 13 - the same 4 misses as the
  shipped state (the scene's noise-modulated NBFM classed `none`, the
  retune check's absolute frequencies), no control command to heimdall in
  35 s, no CPU while off
- Rules (`tools/sigclass_rules_test.cpp`, 20000 random inputs, two seeds):
  every invariant held; the mutants caught - 9751af3's overlap code (a kept
  track changed in 19025 / 20000), the pairwise scan, no tuner test, the
  worse view kept, band representatives chained, the old round robin, no
  settling, no first looks first, a stuck cursor, first looks without a
  debt, no payback, the debt cap ignored

### Review round of the multi-tuner rules (2026-11-24)

An independent review ran the unmodified service in a harness (simulated
receiver / uWS threads) and a time-stepped model of the worker loop on the
real rules; its findings became rules with invariants (*Tuners in turn*):
no band starves whatever is retuned (INV-A..D), a band keeps its labels when
its lead tuner changes (INV-E), a 180 s wall-clock ceiling (INV-F), toggling
Signal ID buys no CPU (INV-G), the trackers of tuners beyond a lowered
channel count are cleared. Job scratch 9321609f `sigid3/w2/` (r1/: the
reviewer's harness, a ceiling scenario added).

- Rules test (`tools/sigclass_rules_test.cpp`, default 200000 rounds, ~25 s;
  seeds 1-16 plain, three more under ASan + UBSan): every invariant held.
  The worker-loop model: 2-8 tuners, 1-4 of them retuned periodically
  (periods 0.3-20 s, now and then onto another tuner's band), random one-off
  retunes, analysis 20-400 ms, captures aborted by a retune, Signal ID
  toggled; INV-A with R = the tuners standing for a ready band in the
  stretch (each has its own token - with the instantaneous ready count three
  scanned tuners taking turns ahead of a steady band broke a 4-look window
  that had 4 contenders). Mutants caught: fb5cf77's pick (INV-A, ~1200 of
  2000 runs), no token (INV-A), a new band first in the turn order (INV-A),
  the token copied with the band (INV-C, a few per 5000 runs), no settling,
  the debt reset on enable (INV-G), no first looks ahead (INV-B), fb5cf77's
  trackers staying with their tuner (INV-E), plus the earlier ones. Found by
  the model on the way: a tuner's band fields copied on regrouping laundered
  its token (fixed: the token is the tuner's own); keeping a retuned band's
  old turn let new bands queue ahead of steady ones (fixed: a new band's
  turn counts from its start)
- The reviewer's harness on the new service: `scan` (5 tuners, tuner 1
  retuned every 2.8 s, 120 s): looks [19, 18, 19, 18, 18] (fb5cf77: [1, 42,
  41, 8, 1]; control without retunes [15 x 5] at 100 s), worker CPU 3.9 %.
  `lead` both ways (tuner 1 leaves the shared 105 MHz band / tuner 0 joins
  it at 30 s): the band's 7 tracks in every 0.5 s state from 25 to 80 s, 0
  snapshots without one (fb5cf77: 0 for 4-5.5 s, all back after 29-43 s;
  a first version of the move still showed 0 for 1-1.5 s: a publish made
  the list from the old slots before the worker's next regroup - now every
  publish regroups first). `ceiling` (new: 5 tuners, no data from 30 s): 34
  tracks until 200 s, 0 from 215 s - 180 s after each was last seen
  (fb5cf77: never - a band without looks had a stopped clock). Clang TSan
  `race 40` (setarch -R): 0 reports; ASan + UBSan `lead 0` and `scan`: 0
  reports. `chan` (new: 5 tuners 25 s, 3 channels 20 s, 5 again): the
  tracks of tuners 3-4 just after the return 0 for the 3 s sampled - new
  looks needed (1e8871d, the same scenario: 17-18 back after 1 s, aged).
  The reviewer's model on these rules (600 s, 300 ms analysis):
  tuner 1 retuned every 2.8 s - looks 17 / 13 / 17 / 17 / 16, the longest
  gap 41 s (61 s for the retuned one); 4 tuners retuned every 2 s - 60 / 6 /
  5 / 5 / 4 (fb5cf77: 20 / 0 / 0 / 0 for the scanned ones), share 4.00 %
- End to end (TEST build + fake heimdall on real IQ, independent mode,
  tuners 499.8 / 456.8 / 416.5 / 418.0 / 142.3 MHz, 180 s): the
  saved-frequency scan on tuner 4 (VFOs on tuners 0-3, 7 saved frequencies
  on 7 bands, 2 s dwell - it hopped tuner 4 throughout): looks [21, 21, 21,
  21, 20], the longest run of looks without a steady tuner 4 (INV-A's bound
  2R = 10), the longest wall gap 10.6-14.7 s; tuner 4 stepped by TUNER_FREQ
  every 2.8 s (64 retunes): [20, 20, 20, 20, 19], longest run 4. The steady
  tuners kept labelling: 13-32 labels each, 3-18 of them first shown after
  the first 30 s
- The A/B matrix again (9346f16, the same IQ and scoring): coherent 92 /
  92, wideband scan 73 / 80, independent 65 / 80 - rerun twice 72 / 80 and
  68 / 80 (the static independent schedule is the round robin as before,
  INV-D; the run-to-run spread is the intermittent signals - every miss had
  coherent shares under 100 % or first labels after 20 s, except two P25
  voice channels that coherent mode happened to hold all of the last 60 s);
  the user's layout 11 / 12. Continuous signals first labelled: median 1.8 s
  (wideband) / 3.1 s (independent), max 35 / 60 s. CPU (the thread):
  coherent 3.69-4.01 %, wideband scan 3.95-4.07 %, independent 3.96-4.02 %
- ui_modes.py 17 / 18 (as on 1e8871d: the miss is the 416.4 MHz hump whose
  class flips between LoRa / Unknown pulses / DMR in coherent mode too)
- Strict debug playback: 28 / 28 once, 27 / 28 once (wildlife-five without
  a track at the end of its 40 s; the entry alone three more times: 3 / 3,
  76-80 %, unsure as always - its min_p 1.01); the p2 suites on the merged
  page: p2_pb, p2_switch, p2_sandbox (byte-identical), p2_sc, p2_ui_pane 7 /
  7, p2_multi as before (the scene's known misses); p2_ui_sig stops at its
  "On spectrum" check (the switch is gone with the Bands page), p2_ui_fixes
  11 / 12 and p2_ui_touch 2 / 3 taps - page checks written before the
  Bands page; the service path they use (a coherent playback) is unchanged

### The second review's low findings (2026-11-24, branch `sigid-lows`)

Four low-severity findings of the review's second pass, each a rule with
an invariant, randomized and directed tests and mutants (job scratch
9321609f `sigid3/w4/`: the rules test's search / shrink drivers, the
reviewer's harness and model rebuilt on these rules, the A/B and page
runs).

- **L1 - frequent restarts starved the higher-numbered bands.** A restart
  (Signal ID switched on, a mode change) cleared the slots; every band
  then tied, ties went in cursor order and a first look does not move the
  cursor. Now a restart only makes every band's next look a first look
  (`rules::restart_bands`, *Restarts* in Runtime) and ties take the older
  latest look. INV-H (with restarts at any rate and nothing retuned, every
  band >= 1 / (2R) of any stretch of >= 4R looks; the rules give a round
  robin: between two looks of a band every other band has one) is checked
  on every model run without retunes (random restart patterns: a few
  toggles, periodic toggles 0.3-10 s, periodic mode changes, a random mix
  of both from 0.2 s) and on directed ones; INV-A now includes restarts
  (the old test left stretches with a restart out). Mutants caught:
  97f8d78's restart (INV-H, toggled every 3 s / 0.7 s, the mode every 4 s /
  2 s), a restart keeping only the tuners' latest looks and tokens (INV-A),
  the bands kept but ties in cursor order (INV-H). The reviewer's model
  (`sim3`, 1200 s, 100 ms analysis): toggled every 3 s [200, 200, 83, 4,
  0] -> [98, 98, 97, 97, 97]; every 1 s [488, 0, 0, 0, 0] -> [98, 98, 98,
  97, 97]; the mode every 4 s [226, 195, 62, 3, 2] -> [98, 98, 98, 97, 97]
  (300 ms analysis: [161, 4, 3, 0, 0] -> [34, 34, 34, 33, 33]; share
  unchanged). (sim3 counted a coherent look that ended after the switch
  back as a tuner-0 look and noted it as one; fixed in the copy.) The
  real service in the reviewer's harness, 300 s (multi-tuner looks per
  tuner over the whole run): `pat toggle 3000` [50, 50, 49, 47, 40] ->
  [46, 46, 45, 46, 46], `pat mode 4000` [56, 55, 55, 27, 14] -> [40, 39,
  39, 39, 39]; CPU 4.2 % both
- **L2 - track ids changed on a regroup and could name another signal.**
  The id was the tracker's id x 8 + its slot. Now one counter of the run
  numbers the tracks, each tracker carrying a book that moves with it
  (`rules::follow_ids` / `pub_id`, *Trackers* in Runtime, the Protocol's
  `id`). INV-I: (a) ids unique at any time, (b) never sent for two tracks
  (a tracker instance's track) within a run, (c) a track keeps its id
  while its tracker holds it - across any regrouping that keeps its band.
  Tested on a model of the trackers (new trackers count from 1 again, a
  restart clears them, `update_bands` moves them; random retunes, swaps,
  lost frequencies, restarts, tracks coming and going) and a directed
  sequence (a lead leaving and coming back, a swap, a tuner on a band
  nobody was on, a restart). Mutants caught: 97f8d78's id (c), ids counted
  per tracker (a), the book left with the slot (b). The page keys rows,
  label rows and a held press by `id` as an opaque number (`String(+id)`,
  `===`): no page change, an older page works. The reviewer's harness,
  `lead` both ways: the band's ids the same before and after the lead
  change (97f8d78: 9 / 65 / 41 / 49 -> 10 / 66 / 42 / 50), its tracks in
  every 0.5 s state from 25 to 80 s
- **L3 - periodic retunes kept aborting a band's captures** (older than
  this round). A capture a retune aborted is now tried again once the
  tuner has settled (*A capture a retune aborted* in Runtime; numbers
  there). Model check (not an invariant: the share depends on the retune
  pattern): with tuners 1 and 2 swapping every 2.8 s (with and without
  +-20 % jitter, 100 / 300 ms analysis) the swapped bands get >= 40 % of
  a steady band's looks; 97f8d78's abort (no wait) fails it (2 against
  142). Every invariant holds with the wait (the random model runs it).
  Not changed: a band whose turn comes while it settles is passed over for
  that pick - the remaining gap (56 against 114 looks with jitter) -,
  since waiting for a settling band would change `pick_band` and INV-A
- **L4 - the rules test's verdict depended on the seed** (seeds 99 and
  424242 missed the "token copied with the band" mutant; 2000 rounds with
  seed 7 the "new band first" one). `tools/sigclass_rules_test.cpp` now:
  the worker-loop model is event-driven (a scenario = the tuners'
  frequencies + timed retunes, Signal ID off for a while, coherent mode
  for a while), every check runs DIRECTED inputs (fixed sequences, the
  same for every seed) and random ones; a real rule must hold on both, a
  mutant counts as caught only when its directed inputs catch it. The rare
  mutants' sequences are random runs that failed, shrunk (fewer events,
  shorter) while the mutant still fails and the real rules hold - they
  hang on the model's timing, so a change of the model or rules can need
  them found again (the mutant then shows "directed 0" and the test
  fails). 200000 rounds, ~22 s. Seeds 1-16, 99, 424242, 777, 31337 and
  seed 7 at 2000 rounds: all pass, every mutant caught; the same under
  ASan + UBSan with `-D_GLIBCXX_DEBUG` (20000 rounds: the debug containers
  make the default ~1 h) - 0 reports. Also passes at 100 rounds (the
  verdict is the directed inputs')
- The reviewer's harness on this service (svc_harness, real service
  source with stubs): `scan` (tuner 1 retuned every 2.8 s, 120 s) looks
  [15, 15, 15, 14, 14]; clang TSan `race 120` (setarch -R; 276 actions,
  12.3 M packets): 0 reports; ASan + UBSan `lead 0`, `scan`, `pat toggle
  3000`, `pat mode 4000`: 0 reports
- No regression (TEST builds; the A/B matrix's fake heimdall on the real
  499.8 / 456.8 MHz recordings, 180 s, this branch and 97f8d78 side by side
  on the same IQ at the same time): labelled with the coherent class,
  coherent / wideband scan / independent - 97f8d78 39 / 39, 34 / 39,
  34 / 39; this branch 41 / 41, 35 / 41, 36 / 41 (the misses on both:
  intermittent P25 / DMR channels, coherent shares 51-87 % or first
  labels after 40-97 s). CPU (the thread) 3.96-4.01 % against 3.95-4.03 %.
  ui_modes.py 17 / 18 (the known miss: the 416.4 MHz hump, "LoRa" here);
  worker 1's page suites on a coherent playback: p2_ui_sig 18 / 18,
  p2_ui_fixes 12 / 12 (a held press across a state message with the new
  ids), p2_ui_touch 3 / 3 taps

### The third review: the view sent for a signal two tuners see (N2), the wait's price (N1)

- **N2 - the view sent alternated** (the reviewer by reading; the
  orchestrator's live run in the user's layout: *Trackers* in Runtime).
  Now sticky (INV-J): `better()` counts the view sent last (`sent`, from
  the ids of the previous list) `STICKY_DB` 3 dB stronger, after fresh
  and classed. Proof sketch (in `sigclass_rules.hpp`): with the views kept
  fed back as `sent`, every view dropped before is still preceded by the
  one that dropped it while no SNR moves 1.5 dB from where it was when the
  views were chosen (pairwise < 3 dB), and kept views never meet - the
  same views every publish. Tests (`tools/sigclass_rules_test.cpp`,
  "sticky"): 8 publishes in a row, the output fed back, every SNR jittered
  < 1.5 dB around the start - the same ids each time (random inputs and a
  chain a ~ b ~ c); per signal of 2-4 views the sent one stays against
  others within 2.9 dB, and a view 3.05 dB over it, the other when it
  went, a fresh one when it went stale, a classed one when it lost its
  class takes over; the live case (two views 0.2 dB apart, the SNRs
  swapping every publish) stays put; the earlier invariants on every
  output (random inputs now carry `sent` marks). Mutants: be18a73's rule
  (not sticky: the live case alternates), sticky without the margin,
  sticky over a fresh view, sticky over a classed one - each caught by
  its directed inputs. End to end (TEST builds side by side, the fake
  heimdall in independent mode, tuners 0 / 1 on 499.800 / 499.850 MHz:
  the SAME recording - the fake shifts it by 50 kHz for tuner 1 (its
  `shift_max`), so both tuners see one RF scene at about the same SNR,
  the hardest case -, tuners 2-4 on 456.8 / 416.5 / 142.3 MHz, 120 s;
  every list from 20 s; `n2_table.py`): the 20 signals sent from both
  tuners at times - be18a73: 84 changes of the view sent (id and tuner),
  81 of them with the new view less than 3 dB stronger, 8 class flips;
  this branch: 33 changes, 31 within the margin, 6 class flips. The
  remaining ones are rule (a): the sent view no longer fresh while the
  other is - an intermittent signal (P25 voice channels) that one tuner's
  latest look caught and the other's did not, or a band's latest look
  overdue (a round longer than bands x period + 5 s while a first-look
  debt is paid back). Left as the rule says: the newer detection wins
- **N1 (no code)**: the L3 wait's price for the other bands, the third
  review's numbers, added to *A capture a retune aborted* in Runtime
- Reruns: the rules test seeds 21-25 (200000 rounds) and the same under
  ASan + UBSan + `_GLIBCXX_DEBUG` (20000 rounds): all pass, 0 reports. The
  A/B pair against be18a73 (499.8 / 456.8 MHz, 180 s, side by side):
  coherent / wideband scan / independent - be18a73 37 / 37, 31 / 37,
  34 / 37; this branch 36 / 36, 31 / 36, 34 / 36; CPU 4.00-4.06 % both.
  ui_modes.py 18 / 18; p2_ui_sig 18 / 18, p2_ui_fixes 12 / 12,
  p2_ui_touch 3 / 3

### One label per signal (INV-K, 2026-11-24, replaces INV-J's rule (a))

INV-J still let a fresh view take over a stale sent one, so in the user's
layout (two bands overlapping almost completely, nearly every signal seen
by both tuners) the label changed hands and text because ANOTHER TUNER
LOOKED LATER. Now (*Trackers* in Runtime): the sent view stays while it is
published at all; it hands over only when (1) it is gone, (2) it has no
class and another has one, (3) another is >= 3 dB stronger; the view sent
carries its signal's freshness (fresh if any view is, the smallest age).
`better()` = class, then the SNR (+ 3 dB sent), the challenger on an exact
tie, then fresh, seen, hits, tuner, hz - a lexicographic key of each view's
own values, so still a strict weak order; the freshness is applied to the
kept views after the choice, from the input values.

- Tests (`tools/sigclass_rules_test.cpp`, "one label per signal"): 8
  publishes in a row, the output fed back as `sent`, every SNR jittered
  < 1.5 dB around the start and every view's freshness at random (whoever
  looked last): the same ids every time, each kept view with its
  signal's freshness, the earlier invariants each time (random inputs and
  a chain a ~ b ~ c); per signal of 2-4 views: the sent view stale, every
  other fresh and within 2.9 dB -> the sent one stays, published fresh and
  with the latest seen time; (3) 3.05 dB over it, (1) it gone, (2) it
  without a class -> the other; the live case (0.2 dB apart, the SNRs and
  the freshness swapping every publish) -> one id, always fresh; a
  brand-new signal -> the classed, then the stronger, then the fresh view.
  The overlap rule's invariants: every kept track unchanged but for its
  signal's freshness, which the check recomputes. Mutants, each caught by
  its directed inputs: be18a73's rule, 8837d87's rule (fresh before the
  sent view: "who looked last changed the id"), the kept view's own
  freshness, sticky without the margin, sticky over a classed view. Seeds
  31-35 at 200000 rounds and under ASan + UBSan + `_GLIBCXX_DEBUG` at
  20000: all pass, 0 reports
- End to end (the overlap rule's own lists, logged by a TEST-copy-only
  patch - `w4/trace_patch.py`, never on the branch -; three TEST builds
  side by side: be18a73, 8837d87, this one; independent mode, tuners 0 / 1
  on 499.800 / 499.850 MHz fed the same recording (the fake shifts it 50
  kHz for tuner 1), 120 s, every list from 20 s; `n2_trace.py`): signals
  seen by both tuners 20 / 20 / 19 - changes of the view sent: be18a73 55
  (54 with neither (1), (2) nor (3): freshness), 8837d87 10 (9), this
  build 1 - a view 3 dB stronger (3); label text flips with a change 6 /
  1 / 0. (The sent view's own tracker changing its class - not a hand-over
  - 2 / 3 / 3.) 14 lists in which the sent view was stale on its own while
  the other tuner's was fresh: all 14 published fresh. The page (headless,
  the same run, 80 samples): the fade is `sigAlpha(sigAge(t))` only - 2198
  label samples, none with age 0 drawn faded (the page and the trace run
  on different clocks, so the 10 views published fresh while their own
  tuner had not seen them are checked through that chain: published fresh
  -> age 0 -> alpha 1; they were among the labels a pane drew in 381 of
  their 662 samples)
- Reruns: the A/B pair against be18a73 (499.8 / 456.8 MHz, 180 s, side by
  side), labelled with the coherent class, coherent / wideband scan /
  independent - be18a73 39 / 39, 33 / 39, 30 / 39; this build 40 / 40,
  35 / 40, 32 / 40; CPU 4.00-4.07 % both. ui_modes.py 18 / 18; p2_ui_sig
  18 / 18, p2_ui_fixes 12 / 12, p2_ui_touch 2 / 3 once (a tap whose label
  moved before the press - the coherent playback, which this rule does not
  touch: one tuner) and 3 / 3 on the rerun

### Live wideband scan on the KrakenSDR (2026-11-24): an overloaded channel and the burst-hump trap

After the fixes above the orchestrator's live run (416.5 MHz, gain 29.7 dB)
still had wideband scan label 4 of the 55 signals coherent mode labelled,
tuner 2 holding 6.3 tracks a state against 43.5, the few it held reading
10-30 dB more SNR than in coherent mode. Job scratch 9321609f `sigid3/w5/`:
an 8091 capture client (`scripts/cap8091.py`, every byte heimdall sends with
the arrival times; `parse_cap.py` reads headers, levels, clipping, floor,
continuity) next to the receiver, heimdall from scratch (`--serials
1000..1004`, receive only), at 416.5 / 456.8 / 499.8 MHz (gains 29.7 /
40.2 / 33.8 dB): 4 s coherent (all five channels), wideband scan twice
(tuner 2 on the same frequency), coherent again.

- **The stream is the same in both modes** - nothing to change in heimdall.
  Tuner 2 in wideband scan IS coherent CH2: same level, clipping and floor
  within the band's own change over a minute (416.5 MHz: CH2 rms 0.82 / 0.63
  coherent, 0.71 / 0.83 wideband; bytes at 0 / 255 5.8 / 2.0 % against 3.6
  / 9.6 %), the same gain (header 29.7 dB per channel; heimdall changes no
  gain or IF VGA step when it leaves coherent mode). Continuous: 16384
  samples a packet, 2.4004 MS/s by the arrival clock over 40 s, packets
  6.8 ms apart (max 8.7), no repeated block, no step at a packet join
  (mean |z[k]-z[k-1]| at joins = inside), headers as expected (0x401: parked
  + wideband, noise 0, retuning 0, counter 0, the plan's frequencies), and
  heimdall reported no slow-client drop. The offline classifier on
  wideband tuner 2's IQ labels as much as on coherent CH2's (16-20 against
  12-19 bins in 4 s)
- **The channels differ**: at 416.5 MHz CH1-CH3 clip (2-10 % of the bytes at
  0 / 255, floor 3-7 dB), CH0 hardly (0.06-0.2 %, floor -2..-3 dB); at 456.8
  MHz (40.2 dB) CH1-CH4 clip 8-20 %, CH0 none; at 499.8 MHz nothing clips.
  Coherent mode classifies the CH selector's channel (CH0 by default), wideband
  scan each tuner's own - the orchestrator compared CH0 with CH2. The page's
  spectrum shows each tuner's own channel too, so in wideband scan the 416.5
  MHz band carries CH2's raised floor: a lower gain is the receiver's remedy
  (not changed: the user's setting)
- **The cause - the tracker** (`tracker.cpp`): the captured wideband stream
  replayed through a TEST receiver (`fake/replay_hd.py`: the packets
  verbatim, looped) gave tuner 2 26.6 tracks a state, the live service 4.5.
  The live service's snapshots dumped (a debug patch, not committed): every
  look at tuner 2 returned the full 32 detections, yet 3-6 tracks were
  published; `classify --track` on those four snapshots: 13 -> 11 -> 4 -> 5
  tracks as a bursty 2.2 MHz "Carrier" detection came in. While a strong
  burst clips (every 4096-sample block of those snapshots had clipped bytes,
  CH2's floor 1-6 dB against CH0's -6..-11 dB) the band's floor rises: the
  detector reports a bursty hump 0.5-2.3 MHz wide at 25-40 dB. Seen twice,
  it took every channel weaker than it + 6 dB whose track had at most twice
  its hits (the transient rule protects only channels with more than twice
  the hump's hits), and lived on with the channels' detections as its
  pieces. Coherent mode suffers the same through CH2 - two live runs
  coherent through CH2 (`CHANNEL:2`): 8.6 and 6.2 tracks a state while a
  2.2 MHz hump with 7-24 hits stood, 16.3 and 10.1 in two more - but there
  tracks gain hits every 2-3 s and soon outlast a hump; with tuners in turn
  a band gets one look a round (12-24 s live), its tracks keep 1-3 hits for
  a minute, and one hump empties it. The strong survivors (the "strong
  continuous" exemption, > hump + 6 dB) are why the tracks left read high
  SNRs. Fix: the burst-hump rule (Core, Tracker)
- **The fake heimdall**: the A/B bank's own recordings had 0.00 % of their
  bytes clipped, so no hump ever formed - wideband scan 16 / 17 there. Two
  reproductions now: `fake/replay_hd.py` (any `cap8091.py` capture,
  verbatim) and the 416.5 MHz own recording of 17:30 (1.5 % clipped:
  `mixed/own__heimdall_ch0_416.500MHz_g29.7_20261119T173034Z.cu8`) on
  `fake_hd3.py`. Before -> after: the live 40 s wideband capture replayed,
  tuner 2 7.0 -> 31.5 tracks a state, labelled 6 -> 31; the 17:30 recording
  coherent through CH2 9.9 -> 44.4 tracks, 9 -> 56 labelled (its wideband
  run 51 -> 45: no hump in that one's looks - humps come and go). Offline
  (`classify --track`, the library's own recordings, 16 consecutive
  snapshots / 8 snapshots 15 s apart): only the two clipped 416.5 MHz ones
  move - 17:30 26 -> 32 and 10 -> 26 labelled, 12:02 19 -> 19 and 13 -> 16;
  418.0 / 456.8 / 499.8 / 142.3 / 98 / 114.5 / 433.92 / 921.8 MHz unchanged
- **Live, before -> after** (the receiver with the real 8091 / 8092 only
  while our heimdall ran; coherent through CH2 140 s, then wideband scan 155
  s; three runs per frequency after the fix, the last one bracketed by
  coherent mode again, CH2 once more; at 416.5 MHz runs 1-2 ended in the
  user's independent layout). Tuner 2's tracks per state (the trap's mark):
  416.5 MHz before 4.5 / 5.4 / 7.9 / 11.9 / 4.6 / 13.2 (six runs), after
  32.9 / 27.3 / 36.2 - coherent through CH2 in the same runs 33.8 / 31.4 /
  23.7; 456.8 MHz before 24.9 / 24.2 (no hump in those wideband phases; the
  coherent phases were trapped: 10.1, 20.0 / 12.3), after 31.1 / 25.7 /
  31.8; 499.8 MHz (nothing clips) before 26.5, after 22.0 / 27.0 / 26.6.
  Signals labelled in wideband scan (tuner 2's band): 416.5 MHz before 9 /
  17 / 3 / 18, after 43 / 31 / 44 (coherent through CH2: 36 / 41 / 28).
  Coherent-through-CH2 labels with the same class in wideband scan (>= 30 %
  of each phase's states, the orchestrator's reading): 416.5 MHz before 3 /
  16, 4 / 6, 2 / 4, 3 / 10 (coherent itself trapped in three of them),
  after 24 / 36, 16 / 41, 15 / 28; 456.8 MHz before 9 / 10, 13 / 21, after
  24 / 31, 13 / 30, 20 / 38; 499.8 MHz before 16 / 22, after 17 / 21, 24 /
  31, 20 / 30. Steady signals (coherent share >= 80 %), after:
  10 / 10, 5 / 8, 5 / 6; 6 / 6, 5 / 9, 9 / 14; 15 / 17, 23 / 26, 15 / 17.
  The bracketed runs (labelled with one class in BOTH coherent phases, how
  many of them wideband scan labels so): after 13 / 17 (416.5), 10 / 21
  (456.8), 17 / 18 (499.8); before (the build without the rule, one run
  each) 2 / 3 and 8 / 9 - there coherent mode through CH2 was trapped itself
  (416.5 MHz: 7.5 and 5.9 tracks a state in its two coherent phases, 10 and 5
  labels; 456.8 MHz: 20.0 / 12.3, 21 / 16), so few signals qualified
- **The misses after the fix**, read per signal (`scripts/acc_an.py`):
  (1) traffic - these are trunked DMR / MPT1327 / P25 sites whose channels
  are assigned for minutes: of the first coherent phase's labels only 17 /
  28, 21 / 38, 18 / 30 were labelled again in the coherent phase after the
  wideband one; 500.005 MHz was absent in one run's coherent phase and
  present in 41 of its 49 wideband states, 499.025 / 499.5 MHz on in every
  coherent state of the next run and in none of its wideband ones; (2) the class on unsure channels with 5x fewer looks - DMR
  against MPT1327 / Noise-like / Unknown OFDM / NFM voice at 416.5 and 456.8
  MHz, NXDN against P25 Phase 1 at 499.8 MHz (those flip in coherent mode
  too); (3) the per-look cut: the analyzer keeps the 32 strongest
  detections by peak (`Config::max_candidates`), and at 416.5 MHz 29 of the
  51 dumped looks of a run hit it (every look at tuner 2) - a weak channel near the cut is in some looks only,
  which coherent mode makes up with 4-5x more looks; with a round of 11-13
  looks per band in 155 s a channel on for half the time reaches the 2 hits
  a label needs late or not at all. A 456.8 MHz run ran with 192 ms analysis
  (the machine loaded): 23 states, 13 / 30. (1) and (2) are the band, (3) is
  the price of tuners in turn and the CPU share (see *Tuners in turn*: not
  changed)
- **Independent mode** (the user's layout after runs 1-2 at 416.5 MHz:
  tuners 0 / 1 on 416.760 / 416.815, CH0 / CH1): before 15.0 tracks a
  state, 20 labelled; after 46.2 / 56.0, 52 / 74
- **Regressions** (TEST build): the strict debug-playback table twice 28 /
  28 (26 and 24 sure; unsure POCSAG, DVB-T, wildlife as before, radiosonde
  50 % once - the entry alone three times 95-100 % sure, as on the build
  before); the rules test all passed; `sigclass_tool selftest` passed;
  coherent mode on the fake (150 s through CH2): the clean 499.8 MHz
  recording 30 -> 32 labelled, the sigclass thread 4.19 -> 3.93 % CPU; the
  clipped 416.5 MHz recording 8 -> 66 labelled, 4.21 -> 3.99 %

### The orchestrator's own checks of the round (2026-11-24)

Each through a path of its own (scripts in job scratch `sigid3/orch/`; the
harness scripts are kept in `~/.cache/kraken_sigclass/sigid3_2026-11-24/`):

- **The name-loss bug** (the real page in headless Chromium on a TEST
  receiver, the fake heimdall on a bank with two recordings the worker's
  matrix did not use - DME 1182 MHz, DVB-T 522 MHz): the shipped service in
  wideband scan 84 tracks, 0 with a name, 0 labels drawn - the fix 89 / 89 /
  58; independent 54 / 0 / 0 pane labels -> 49 / 49 / 40; coherent unchanged
  (33 tracks, 23 labels)
- **No band starves**: one tuner hopping between two bands every 2.5 s for
  150 s (60 retunes) - looks per tuner 20 / 19 / 19 / 17 / 19, the longest
  run of looks without a steady tuner 4 (bound 2 x R = 10); Signal ID
  toggled every 3 s for 140 s - 20 / 20 / 20 / 20 / 20 (the state before the
  low-findings work: 3 / 48 / 25 / 25 / 13)
- **Ids and labels across a lead change**: 29 of 32 ids kept, the band never
  without its labels (before: 0 of 32 ids)
- **One label per signal**: two tuners 40 kHz apart on the same DMR
  recording, 110 s - a signal's published id changed 86 times before, 9
  times with INV-K (the tuner with it 79 -> 7)
- **The rules test**: all passed with 5 + 3 + 2 seeds of the orchestrator's
  on the three stages of the branch
- **The hump guard offline** (the fair real-recording evaluation, the
  library index pinned at the 2026-11-22 tables, the tool with and without
  the guard): public decoder-confirmed 196 -> 199 of 336 (the rows that are
  not ISM 69 -> 72 of 96), own captures 113 -> 115 of 123 rows, own sure 104
  -> 106 right and 0 wrong; 9 of 663 rows differ - 7 from a wide "radar" /
  "LoRa" hump to the P25 / DMR channel under it, 2 hump rows no longer
  detected (they were wrong), 1 airband row from "unknown PSK" to no label
- **Live on the KrakenSDR, the final code** (416.5 MHz, gain 29.7 dB, a
  build of the integration tree; 170 s a phase):

  | | before the hump guard (the fixes above merged) | final |
  |---|---|---|
  | coherent through CH0: signals labelled >= 30 % of the time | 55 | 44 |
  | wideband scan: tracks a state on tuner 2 (the coherent band) | 6.3 | 33.8 |
  | wideband scan: signals labelled over the 9.6 MHz | 31 | 110 |
  | ... of the coherent ones with the same class | 4 of 55 | 26 of 44 |
  | independent (416.760 / 416.815 x 3 / 859.440 MHz): coherent signals inside the panes with the same class | 31 of 47 | 29 of 38 |

  and bracketed through the wideband tuner's own antenna (coherent CH2 ->
  wideband scan -> coherent CH2): coherent 39 and 41 signals labelled,
  wideband scan 38 in the same band (tuner 2: 29.9 tracks a state against
  31.3 / 34.0); of the 23 signals labelled the same in BOTH coherent phases
  (the site's traffic changes: only 23 of 39 are) wideband scan labels 20
  the same; the 3 misses are DMR channels without a label
- **What the bench adds to this** (worker 5's captures): at these gains
  channels 1-3 of the dev bench's KrakenSDR clip (416.5 MHz, 29.7 dB: 2-10 %
  of the bytes at 0 / 255, the floor 6-10 dB up; 456.8 MHz, 40.2 dB: 8-20 %)
  while CH0 does not - wideband scan and independent mode put bands on those
  channels, coherent mode by default listens on CH0. A lower gain removes
  the humps at their source; the guard keeps the labels when it is not
  lowered
- **Not verified**: a Raspberry Pi (periods 3-4 x longer: a round of five
  busy bands takes most of a minute there), the Wideband downconverter
  variant, generic RTL-SDR mode on hardware, Windows / macOS builds of the
  new code (no MinGW / zig here; portable C++20 by reading), the 200-track
  cap together with the sent-ids memory (by code only), the service half of
  the speed prototype S1 on top of these rules (since done: *The speed
  merge* below)

### The speed merge (2026-11-24, branch `sigid-speedmerge`)

`sigid-speed` (P1-P5, S1; base 9751af3) merged into this branch; the
measurements are in *Investigation: can a look be made faster?*, Adopted.
What else was tested, and how (scripts in job scratch `sigid3/w6/`):

- **The rules test** (`tools/sigclass_rules_test.cpp`): S1 added to its
  model (`SimOpt::s1`: a band's look costs 0.35 x the analysis except in one
  look of four - the analysis then varies per look and band; the schedule
  reads only its duration). Its L3 check is a ratio to the steady bands,
  which S1 speeds up while a swapped band stays bound by its retunes - with
  S1 a swapped band must keep >= 80 % of its looks without S1 instead (0.3 s
  analysis, the swap +-20 %: 28 / 24 with S1 against 28 / 26; the steady
  bands 85 against 35). The S1 runs found an INV-C violation (seed 99, one
  random scenario of 6,000; the same scenario WITHOUT S1 at a 45 ms analysis
  too): fixed in `pick_band` (*Runtime*, Which band: a tie of two first
  looks in the turn pass goes first come first served). Then: seeds 99,
  12345, 1, 777, 20261124, 4242 all passed (every mutant caught); the random
  schedule alone, with and without S1, 50 more seeds (90-114, 200-224): 0
  violations; the test under ASan + UBSan + `_GLIBCXX_DEBUG` (20,000 rounds,
  seed 99) passed. A strictly periodic swap without jitter can lock in at
  one analysis time or another with or without S1 (0.3 s without: 1 look;
  0.051 s with: 6) - not in the directed set, as before
- **Sanitizers on the service** (the review harness `r1/svc_harness.cpp`
  against this tree, the unmodified service; its model's `min_confidence`
  set to 0.2 so that S1's known bands are used): clang TSan, the race
  scenario 60 s with S1 on (`setarch -R`): 0 reports; ASan + UBSan: the
  swap (S1 off and on), hop, mode, toggle, lead-change, race and default
  scenarios - 0 errors, 0 leaks
- **`sigclass_tool selftest`** passed; the tool's `--settled 0` output is
  byte-identical to the merged core's tool
- **By code only**: S1 under a Signal ID toggle, a mode change, the
  calibration pause and a lead change in a receiver (the harness ran the
  patterns, but under ASan its looks were 10 s apart and few tracks were
  settled; the reasoning is in `known_bands`' comment); the
  `KNOWN_MARGIN_S` guard (no test reaches a track that is settled right
  before its expiry or the ceiling); Windows / macOS (no MinGW / zig here:
  portable C++20 by reading, no platform code added); a Raspberry Pi
  (the investigation's package `run_pi.sh` takes this branch's
  `kraken_doa_v2` as a checkout; not run); the live runs are one per plan
  and S1 setting, at a quiet hour - a statement that every mode runs and
  labels on the hardware, not a measurement of the merge's effect on labels

### The merges of 2026-11-24 (the speed work, main): the orchestrator's checks

Carl: "merge sigid-speed, and then merge this all into main". Two workers in
parallel (the speed merge above; `main` - 161 commits - into the feature:
one textual conflict, the Makefile's `APP_SRCS` where main added
`cert_status.cpp` and the branch `sigclass_service.cpp`; every other file
both sides changed merged cleanly), then combined.

- **The main merge is exact**: the merged tree differs from main in exactly
  the feature's 48 files and from the feature in exactly main's 143; no
  conflict markers. The worker's tests on it: the strict playback 28 / 28,
  the band suite 60 / 60, the Signal ID page suites 18 / 18, 12 / 12, 3 / 3,
  7 / 7, both sides' behaviour together 11 / 11, the settings replay of
  main's, the branch's and the merged build's files (0 commands rejected),
  the merged page on main's receiver and main's page on the merged receiver
  (7 / 7 each)
- **The combined state** (feature + main + speed): the full build in the
  integration worktree (heimdall, kraken_doa, 35 of 35 plugins, the tool)
  without errors, `selftest` passes, the model file unchanged; the rules test
  passes (the orchestrator's seed 4711, the worker's 7 and 12345: 38 / 38);
  the real page on a TEST build in the three modes - wideband scan 55 labels
  drawn, independent 46 pane labels, coherent 24, the Bands strip right in
  each, no console error; the worker's rerun on it: strict playback 28 / 28
  (25 sure), band suite 60 / 60, page suite 18 / 18, both-sides check 11 / 11
- **The classifier core before / after the speed merge**, both built with
  the same line (a Makefile build against a one-line build moves the last
  bits by itself - the first comparison did that and showed 3.8 % of the
  detections with another offset): on 154 synthetic and 21 own captures
  (164,047 detections) 0 + 1 detections with another geometry, 3 + 61 with
  another top-1 label (0.04 %, the P3 kind), 1 + 64 of 269,893 track rows,
  3 + 131 crossing 0.82, max |dp| 0.24; the same work 11.43 -> 9.47 s
  (-17 %, the minimum of five alternating rounds)
- **Live** (the combined receiver with main's heimdall, the user's plan at
  416.5 MHz, an evening with little traffic): every mode runs and labels -
  coherent 19 signals labelled, wideband scan 44 (tuner 2: 23.2 tracks a
  state), independent 25 plus 7 in the 859.44 MHz pane; the steady signals
  inside the panes carry the coherent label; the counts are not comparable
  with the midday runs above
- **S1 stays off** (`SETTLED_SKIP = false`; `KRAKEN_SIGCLASS_SETTLED=1` turns
  it on for a test): its acceptance failed on the playback (27 / 28 once) and
  on a sure wrong label held for 25 looks; the fix to try first is in the
  speed merge's section
- **Found in main, not fixed**: a receiver run from a folder under
  `~/.claude` cannot generate debug-playback signals - main's sandbox
  (`ai_sandbox.cpp`, `HOME_SECRETS`) hides that folder from the generator;
  job harnesses start their test receivers with a scratch `HOME`

## Sweep mode: looks on a held round (2026-12-06)

The user, 2026-12-06: "Would it be possible to make the Signal ID
classifier work in sweep mode too?" and, on the answer (the classifier needs
0.5 s of one band, a hop delivers 7 ms - so the sweep has to stand still on
a round for each look): "ok add this, making a note in the classifier menu
box that it will slow down sweep mode to a minimum hold time (only shown in
sweep mode)". This replaces *Runtime*, **Sweep mode** (the park) and
*sweep-mode.md*'s "Decided: Signal ID is parked in sweep mode".

The idea: the sweep's own spectrum says where something is, heimdall holds
ONE round of the sweep (every sweeping tuner on its hop of that round) for
one snapshot, the service takes a snapshot from every tuner of the round at
once and classifies them one after another while the sweep runs on. The
model, the core and the labels are those of the other modes.

### The contract (fixed before the parts were written)

**C1. heimdall, 8092: `set_sweep_look`** (heimdall's side:
`heimdall_v2/docs/dev/operating-modes.md`)

`{"command":"set_sweep_look","round":r,"packets":P}`

- Only in sweep mode (an error otherwise). `r`: whole, 0 ... rounds - 1 of
  the plan in force. `P`: whole, 1 ... `SWEEP_LOOK_PACKETS_MAX` (the packets
  of `SWEEP_DWELL_MAX_MS`). `"packets":0` (the round then ignored, may be
  left out) cancels. Anything else: an error, nothing changed.
- One request stands at a time; a new one replaces it. If the replaced or
  cancelled one's hold was running, that dwell ends at once as an ordinary
  one (the plan's `hop_packets` are long out).
- What it does: ONE dwell on round r - the one running now if the sweep is
  on r and that dwell has not ended, else the next time the sweep comes to
  r - goes on until P valid sets have gone out since that hop's flag was
  cleared (never fewer than the plan's `hop_packets`), with no retune, no
  flush and no flag in between: every tuner's samples run on without a gap
  from the hop's first valid packet. Then the sweep goes on as before and
  the request is gone (`done` + 1). If the flag goes on inside the held
  dwell (a gain change), the P sets are counted again from where it clears.
- Accepted while the sweep is paused (`run` false): it stands until the
  sweep runs. With one round only (K' = H: no tuner ever moves) it is
  accepted and done after P sets, the stream being continuous anyway.
- Ends short (`short` + 1, the request gone): the dwell's own stall rules
  (a silent dongle, the grace). Dropped without a count: a plan or tuner
  change (the sweep restarts), leaving sweep mode, an element-count change.
- Reply `{"status":"success","look":{"round":r,"packets":P}}` (packets 0
  for a cancel) or `{"status":"error","message":"..."}`.
- Status, in the `sweep` object, always (its presence is how a client knows
  heimdall has the command; an older heimdall answers "Unknown command"):
  `"look":{"round":r,"packets":P,"holding":true|false,"done":n,"short":m}` -
  round -1 and packets 0 while none stands; `done` / `short` count since
  heimdall started. Two more keys since the review (R2b: the receiver ends
  most holds by a cancel, which is neither `done` nor `short`): `"held":n`
  (the dwells that took a request, counted when they took it) and
  `"held_ms":t` (the time those dwells lasted, however they ended) - the
  hold share measured at the side that pays for it.
- Not saved. A held round is left out of the `timing` averages and of
  `round_ms`. Counter, round index, flag and frequencies on 8091 exactly as
  without it: a held round is one round, its packets are valid packets of
  its hops.

**C2. The receiver's rules** (the numbers are the first choice; a number
changed by a measurement is changed here, with the measurement)

- R1 **When**: sweep mode (`operating_mode_index()` 3), Signal ID on, the
  sweep's plan known, not a playback (sweep mode is refused there anyway).
  Nothing is sent to heimdall in any other mode: "read-only" (*Runtime*)
  holds everywhere else, and in sweep mode the ONE command the service sends
  is `set_sweep_look`. It sends it itself (`DataReceiver::
  send_control_command_on`, thread-safe; nothing during a playback).
- R2 **The snapshot**: `LOOK_PACKETS` = the packets that hold
  `NOMINAL_SNAPSHOT_SAMPLES` + 2 spare (76 of 16384 samples = 519 ms). The
  tap copies EVERY tuner of the round that has a hop in it (round r, the
  k-th tuner: hop `blo[k] + r` if below `bhi[k]`), each into its own buffer,
  while that channel's header frequency is its hop's centre (the sweep
  engine's own tolerance) and the packet is valid; a flagged packet, another
  frequency or a stream gap restarts that channel's buffer; the look is
  complete when every such tuner has its 1.2 M samples in one run. No trail
  packets (no noise source in this mode; a noise packet still ends the look
  and parks as elsewhere). Idle cost unchanged: one relaxed atomic load a
  packet while nothing is armed, and the tap stays in front of the sweep
  branch.
- R3 **No hold where none is needed**: with one round (every tuner stays on
  its hop) or while the sweep is paused (`SWEEP_RUN:0`: the tuners stand),
  the service captures what the tuners stand on, without the command, at the
  budget's pace. `hold_ms` is then 0.
- R4 **Which round** (a pure function in `sigclass_rules.hpp`, with its
  randomized test and mutants in `tools/sigclass_rules_test.cpp`). Per hop:
  *busy* (R5) or holding a track; looked at before or not, when; *in view*
  (its band meets a window some page shows zoomed in; with every page at 1x
  or no page, no hop is preferred). Three holds of four go to the busy
  queue while it is not empty, one to the *round robin* over ALL rounds
  that have a hop. Busy queue, a round's rank: (1) it has a busy hop never
  looked at, in view; (2) one never looked at - in both, more such hops first, then
  the lower round; (3) its busy hop looked at longest ago, "in view" only
  breaking a tie of that age (as a class of its own it would let two rounds
  in view take turns for ever and break the bound below).
  Round robin: the round whose hops were looked at longest ago (never =
  first). Properties to prove: every round with a hop is looked at within
  4 x R holds whatever the busy map does; a busy hop never looked at waits
  for no hop that was looked at before, the round-robin slot apart; no busy
  hop waits more than (4 / 3) x (rounds with a busy hop) + 2 holds for its
  next look; the choice depends only on the state given (no clock read, no
  hidden state), so a restart of the service changes nothing.
- R5 **Busy** is a hint, never a gate (the round robin reaches everything):
  a hop is busy when the sweep's stored spectrum of its band holds a level
  that noise alone gives in fewer than 1 hop of 20, the threshold derived
  from the engine's own statistics for the frames a hop averages (not a
  constant fitted to a test scene) - a new read-only accessor of the sweep
  engine. Yields to measure and state: noise-only hops flagged (< 10 %), a
  carrier 15 dB over the per-bin noise and a 12.5 kHz FM channel at 12 dB
  SNR flagged (> 90 % of the sweeps).
- R6 **Pace**: the CPU budget (`rules::Budget`; INV-G's form: toggling and
  mode changes buy no analysis beyond the share + the debt cap, and what
  was spent in this mode is not owed by, nor credited to, the other modes'
  4 %) with `SWEEP_CPU_SHARE` 15 % of one core in this mode - nothing is
  demodulated or decoded here, and at 4 % a slower machine (a Pi 5: 3 - 4 x
  the analysis time) would take a hold every 12 s and half an hour for a
  full range - AND holds take at most `HOLD_SHARE` 15 % of the time: the
  next hold starts no earlier than hold time / 0.15 after the last one
  started (3.5 s). The sweep therefore keeps at least 85 % of its speed.
  In this mode the budget has NO floor per snapshot (the other modes' 1 s:
  a hold's five snapshots are captured already, and five floors would make
  a hold cost 5 s whatever the share - the per-hold floor is the 3.5 s
  above); its 10 s ceiling stays. Across a mode change: ONE clock (a look
  always waits out the period the look before it planned, whichever mode
  planned it; no first-look skip across a change between sweep mode and
  the others) and TWO debts (sweep mode's and the others'), each run up and
  paid only by its own mode's looks - so the other modes' periods are
  exactly their old 4 % rule, and the analysis over any window W is at
  most 15 % x W + both debt caps.
- R4b **The confirming look** (2026-12-06, from the first wide run: 6 of 18
  signals labelled in 300 s, most tracks waiting a whole pass for the
  second look that publishes a label that is not yet sure): a hop whose
  latest look left a track seen once and not published is looked at again
  before the busy queue's other rounds - once per ordinary look of that hop
  (a hop that makes a new one-hit track in every look gets no second
  confirming look in a row), and it does not take the round-robin slot.
  Its price, accepted: where every ordinary look makes a one-hit track the
  busy slots go confirm, confirm, ordinary, so R4's bound for a busy hop's
  wait becomes about three times as long (~4 x the rounds with a busy
  hop) - a confirming look is a look that publishes a label.
- R7 **The sweep's picture does not show which rounds were held**: a held
  hop is measured from the same number of samples as any other hop of the
  plan (its first ones), so its noise looks like its neighbours'. The sweep
  time the page shows includes the holds (it is the truth).
- R8 **Trackers**: one per hop (made on its first look, dropped when empty),
  its band = the hop's own bins: centre +- `SWEEP_STEP_HZ` / 2, inside the
  sweep's range (this replaces the edge clip of the other modes; `lo` / `hi`
  limited to it). Absolute Hz as ever. One label per signal across
  neighbouring hops (INV-K's rule, "another tuner" read as "another hop").
  Ids as INV-I. A range change clears them (a change of tuners, dwell or
  resolution keeps them: the hops are the same); the mode change, a
  disable and the noise park clear them as elsewhere.
- R9 **Expiry** (replaces the 45 s / 6 looks / 180 s rules in this mode
  only; INV-F's ceiling does not apply - a hop's next look can be minutes
  away): a track goes when `SWEEP_MISSED_LOOKS` (3) looks at its hop in a
  row did not have it. A hop that holds a track counts as busy (R4), so it
  is looked at again until its tracks are gone. `age`: 0 while the hop's
  latest look had the track, else the time since it was seen (the page's
  fade).
- R10 **One label for a wide signal**: band-filling tracks of the same
  class in neighbouring hops whose bands touch are sent as one track (the
  lowest id of them, `lo` / `hi` the union, `hz` its middle, `p` the
  smallest, `snr` the largest, `age` the smallest) - a DVB-T multiplex is
  one label, not four. Its id stays while its lowest-id member lives.
  **Its edge pieces** (2026-12-06, the rig's 7.61 MHz OFDM: hops 1 - 4 one
  "lte" track, the top 242 kHz in hop 5 a second track "unk_psk" 0.26): a
  track that reaches its hop's edge, covers less than a quarter of the
  hop's band, and whose neighbour across that edge is a band-filling track
  reaching the same edge is part of that track whatever its class (a
  sliver of a wide signal has no class of its own): the union takes its
  `lo` / `hi`, nothing else of it. A band-filling track's `lo` / `hi` are
  limited to its hop's band (so neighbours touch); any other track's only
  to what its snapshot saw and the sweep's range (a 1.5 MHz signal whose
  top lies past its hop's edge keeps its whole bracket).
  **Whatever the grid** (2026-12-06, the orchestrator's run of the merged
  tree: the same 7.61 MHz OFDM in a sweep of 430 - 464 MHz, whose grid cuts
  it elsewhere, came out as "LTE" 0.28 over 454.86 - 461.79 - hidden at the
  default 50 % - plus a second track "Unknown OFDM" 0.44 over its lowest
  822 kHz: its top piece, 70 % of a hop, was a member and gave the group
  its own weak `p`, its bottom piece, 43 % of a hop and of another class,
  was neither a member nor a sliver). A wide signal's label must not depend
  on where the hops cut it, so the three rules above become:
  (1) **Members**: band-filling tracks of neighbouring hops whose bands
  touch are one group whatever their classes (one unbroken occupied band
  is one signal; a slab of it read as another class is a misreading, not
  a second signal). The group's class is the one with the largest sum of
  `p` over the members, its `p` that sum divided by the number of members
  (all agreeing: their mean; a disagreement lowers it); id the lowest of
  the members, the rest as before.
  (2) **Pieces**: a track that is not band-filling and reaches an edge of
  its hop's band where the neighbour across that edge is a band-filling
  track reaching it is part of that track's group whatever its class and
  width (replaces the quarter limit): the union takes its `lo` / `hi`,
  nothing else of it - not its `p`.
  (3) **Straddlers** (a 0.5 - 1.9 MHz signal over a hop edge - DAB at most
  grids: neither hop's snapshot sees it whole, and each sent its own
  overlapping track): two tracks of neighbouring hops, neither
  band-filling, whose brackets both cross the shared edge by at least
  `SWEEP_STRADDLE_HZ` (50 kHz; a cut-off piece reaches ~170 kHz past it,
  two different narrow signals beside an edge never cross it by that) are
  one track: `lo` / `hi` the union, the lowest id, everything else from
  the one whose bracket is wider (it saw more of the signal).
- R11 **The cap**: at most `SWEEP_MAX_TRACKS_SENT` (400) tracks AND a state message under 100 KB, whichever is reached first
  (400 tracks of ~330 bytes would be 130 KB); those in view first, then as
  elsewhere (the most recently seen).
- R12 **Parked** in this mode (`parked`, lower case as the others):
  "waiting for the sweep" (no plan / no valid packet yet), "needs a newer
  heimdall (sweep mode)" (no `look` in its status, or "Unknown command"),
  "no data from the receiver", the noise park. A look that does not come
  (timeout: two sweeps + 2 s) is asked again; after 3 in a row the service
  parks "no data from the receiver" and goes on trying. A standing request
  is cancelled (`"packets":0`) when Signal ID is switched off, on
  `SWEEP_RUN:0`, and on the way out of the mode - there from the
  `OPERATING_MODE:` path just BEFORE `set_operating_mode` goes out (after
  it, R1 forbids it; heimdall drops the look itself when its mode changes,
  C1).
- **From the independent review (2026-12-06; its tests in the job's
  `rev1/out/`)** - four sentences the rules above lacked:
  - R2b **A hold that lands on a running dwell** (B1: at a 100 ms dwell 5
    of 25 looks timed out - heimdall counts its P packets from the dwell's
    start, the tap from its arming): the request asks for `LOOK_PACKETS` +
    one dwell's packets (so the hold always holds a whole snapshot after
    the arming), and the receiver cancels (`"packets":0`) as soon as every
    snapshot it waits for is full - a hold is never longer than the
    snapshot needs. R6's hold time is the time really held.
  - R12b **A look ends with what came** (A1: one tuner that could not tune
    its hop - header frequency 0, e.g. the E4000's gap - stopped Signal ID
    for good, asked for the same round every 2.6 s, 21 % of the sweep's
    time, and parked "no data from the receiver" with data flowing): when
    the hold is over (every waited snapshot full, heimdall's `look` done,
    or the timeout) the tuners with a full snapshot are analysed, the
    others' hops count as looked at with nothing learned, and the NEXT
    request is R4's choice at R6's pace like any other - no path asks
    heimdall for a hold outside R4 + R6. A look counts as missed (R12's 3
    in a row) only when no tuner's snapshot came.
  - R1b **Nothing is left standing**: whenever the receiver stops waiting
    for a look it asked for (noise, a layout change, a timeout, a refusal
    it cannot read), it cancels it.
  - R5b **The busy test's price** (A2: computed at every hop's commit it
    doubled the sweep engine's CPU - 15 -> 30 % of a core at the default
    resolution, 26 -> 48 % at 65536 / 30 ms with packets dropped - with
    Signal ID off too): nothing of R5 runs while Signal ID is off, parked,
    or takes no holds (one round, paused); while it runs it costs the
    sweep engine's thread at most `SWEEP_BUSY_SHARE` 2 % of one core (the
    map is a hint: hops are tested in turn, as many per second as the
    share buys, and a hop's bit may be seconds old), and the thresholds
    are never built on that thread.

**C3. The state message** (additive; *Protocol*)

In sweep mode `tracks` is ALWAYS `[]` (an older page, whose row click would
tune a VFO, sees none - as before) and the object has one more key:

`"sweep":{"hold_ms":519,"share":0.15,"steps":H,"looked":n,"busy":b,
"tracks":[...]}` - `hold_ms` the hold one look asks for (0: R3), `share` =
`HOLD_SHARE`, `steps` the plan's hops, `looked` the hops looked at at least
once, `busy` the busy hops not looked at yet, `tracks` as `tracks`
elsewhere (the same keys; `tuner` = the tuner that looked). The key is
there only in sweep mode and only from a receiver that looks; outside sweep
mode the message is unchanged. `snapshots`, `analyze_ms`, `period_ms`,
`duty`, `looks` as before (a hold with n snapshots counts n).

Compatibility, to be tested both ways: an older page with this receiver
(sweep mode: no labels, no rows, its box says Running - nothing it can send
disturbs the sweep); this page with an older receiver (sweep mode: "Paused"
/ "Sweep mode (the tuners hop)", no note); this receiver with an older
heimdall (R12's park, the sweep untouched).

**C4. The page** (its part is under *Page*, **Sweep mode**)

- P1 Labels on the sweep's plot from `sweep.tracks`, by the rules of the
  main spectrum (`sigLayout`: the same order, rows, look, fade, `?`
  guesses, the Confidence setting; the peak from the sweep's trace as
  drawn), inside the plot's area, redrawn with every sweep draw, zoom and
  pan; nothing on the waterfall or the lane. Outside sweep mode nothing of
  `sweep.tracks` is drawn, in sweep mode nothing of `tracks`.
- P2 Only a label's box takes a press (a bracket is tooltip only); a press
  on a box does not start a pan. Hover: the tooltip of the other modes, its
  last line for this mode.
- P3 A click on a box or on a row of the box's list sends NOTHING (nothing
  is tuned in this mode): it shows the signal - the sweep's window centred
  on it, zoomed in to its width x 8 (at least 200 kHz), never zoomed out.
- P4 The box in sweep mode: the list and the count from `sweep.tracks`; the
  note the user asked for, shown only in sweep mode and only when the
  message has `sweep` with `hold_ms` > 0, its figure from the message:
  "Slows the sweep: 0.5 s hold per look". The `?` tip's sentence on sweep
  mode says the rest (one round held per look, at most `share` of the
  time, a click zooms). No other new control.
- P5 The page rules as everywhere (*sidebar.md*, `kraken_doa_v2/CLAUDE.md`):
  palette tokens, `tipText`, no optimistic state, drawing state in the
  globals block.
- P6, P7 (added from the page's run on the receiver's real messages): a
  track whose band reaches into the window while its centre lies outside
  it is labelled over the middle of the visible part of its bracket (zoomed
  into a DVB-T multiplex away from its centre the label used to vanish);
  and the height a label stands on is its band's peak HELD per track - up
  at once, down at most 2 dB a second - because the sweep's trace changes
  with every sweep and a label that jumps cannot be pressed. Sweep mode
  only; the other plots draw as before.

### The receiver (sweep mode)

Worker R, 2026-12-06 (`sigclass_service.cpp`, `sigclass_rules.hpp`,
`sweep.cpp`; the hooks in `control_handler.cpp`, `data_receiver.cpp`,
`websocket_server.cpp`). Its own branch of the worker (`sweep_step`): the
other modes' paths are unchanged, and their rules test runs unchanged.

**What goes to heimdall.** Only `set_sweep_look`, under one mutex
(`g_cmd_mu`) and only while `operating_mode_index()` is 3 and no
`OPERATING_MODE:` away from sweep has been issued (`before_mode_command`,
called by the `OPERATING_MODE:` handler before `apply_operating_mode_state`
and so before `set_operating_mode` goes out: a standing request is
cancelled there while heimdall still sweeps; `apply_operating_mode_state`
calls it too, without the cancel, for a mode heimdall took on its own - it
dropped the request itself). `SWEEP_RUN:0` cancels (`on_sweep_run`, before
the `set_sweep run:false`), `SIGCLASS:0` cancels (`set_enabled`). A cancel is
sent only when a request of ours may stand (`g_look_standing`), so an older
heimdall never gets one. `KRAKEN_SIGCLASS_SWEEP_LOG=1` writes one stdout line
(`SWLOG <ms> ...`) per command, hold, look and abandon - the tests read it.

**heimdall's command known?** `ingest_control_reply` (the control socket's
drain, as the other ingesters) reads heimdall's status lines: a `"sweep":{`
with `"look":{` = it has the command, without = an older heimdall (R12's park
"needs a newer heimdall (sweep mode)", `hold_ms` 0, nothing sent - not even a
probe). Not known yet (no status line read): the branch waits 3 s after
entering the mode / switching on, then asks once; an "Unknown command"
within 2 s of asking also parks. A heimdall restarted with another build
changes the answer (one line to stdout each time it changes).

**One pass of the branch** (`sweep_step`, the worker's loop body in mode 3):
1. The plan (`sweep::look_plan`: range, H, R, K', each tuner's hop block,
   whether a hop has been measured, the last sweep's duration) and the busy
   map (`sweep::busy_map`). A new range (`range_key`): the trackers, the
   hops' look history and a held round's snapshots not analysed yet go
   (R8), and the emptied list is published - checked BEFORE "no plan", so
   it holds while the new range's store is not there yet (the review's C5:
   the old range's tracks stayed on the page through that window). The
   window is short on a working machine - `apply_plan` allocates the new
   store in the same call, paused or not - and long only when the
   allocation fails (out of memory); a test build stretches it with
   `KRAKEN_DOA_TEST_STORE_DELAY_MS` (no plan for that long after a grid
   change) for `c5.py` on the rig. Tuners, dwell and resolution keep the
   tracks. No plan: "waiting for the sweep". The noise source: tracks
   cleared, the noise park, as elsewhere.
2. A held round's snapshots are analysed one look at a time, the budget's
   rest before each (INV-G: a hold with n snapshots is n looks, each paying
   its own analysis at sweep mode's 15 % - no floor per snapshot since worker
   R2, *The pace and the confirming look* below; a hop's first look since the
   restart may take the first-look debt as elsewhere). Each updates its hop's tracker (made on its first look,
   dropped when empty); the tracker's clock is the hop's look count, R9's
   expiry runs right after the update (`rules::sweep_track_gone`: three
   looks in a row without it), the core's own expiry set beyond it (3.5
   looks). Then the list is made and published.
3. Otherwise the next hold: R3 (one round, or the sweep paused) takes every
   tuner where it stands, without the command (paused: any hop of the
   tuner's block - a tuner that moves to another hop restarts its buffer);
   else R4 (`rules::choose_round` on the busy map, the hops holding a track,
   the pages' zoomed windows, each hop's last hold number and R4b's one-hit /
   confirmed marks; three holds of four to the busy queue - a confirming look
   first -, the fourth to the round robin), the budget's pace and
   R6 (`rules::next_hold_ms`: the last hold's start + the time it really
   held / 0.15 - 3.46 s after a 519 ms hold) decide when. The tap is armed
   for every tuner of the round (`arm_multi`), then `set_sweep_look` goes out
   with R2b's packets (`rules::look_request_packets`: LOOK_PACKETS 76 + one
   dwell's packets, at most heimdall's 733 - 77 at dwell 5, 91 at dwell 100).
   A paused (R3) capture is a first look (the first-look debt) only when the
   hop its tuner stands on (`tuner_frequencies`) had no look since the
   restart (C3 of the review).
4. The wait (R12b, worker R4 after the independent review): it ends at the
   first of `rules::look_end`'s reasons, checked every 100 ms and at the
   tap's end - never with a second ask:
   - ABANDON: Signal ID off, a stop, the mode changes, the plan changes
     (gen, range, tuners, rounds: heimdall drops the request too), the sweep
     pauses during a held look (R3 from then on; a snapshot that completed
     while the pause came is dropped too, so nothing that straddles the
     pause is analysed), or it resumes during a paused capture (C2);
   - NOISE (a noise packet: parked as elsewhere), LAYOUT (the stream's
     channel count changed); a tuner of the plan the stream does not carry
     delivers nothing instead (C1: it used to end the look on every packet);
   - OLD: heimdall has no `set_sweep_look`;
   - FULL: every tuner of the round has its 1.2 M samples in one run;
   - GONE: heimdall's status shows our request stands no more (done, short,
     dropped) - counted `rules::LOOK_GONE_GRACE_MS` (300 ms) after the status
     said it: heimdall's 2 Hz status leaves at the hold's last packet, which
     still has the conversion, 8091 and the receiver's queue ahead of it (the
     rules test's model found a snapshot lost that way). 300 ms is 44
     packets. On the rig the stream's worst delay was under 60 ms: the tap
     had a held round's first packet at most 8 ms after the 20 Hz poll saw
     heimdall attach the request, and the poll is at most 50 ms late (222
     holds, the box at load 20 - 640 from other jobs). Of 207 full looks, none came after
     heimdall's "over" (*Tests*). Only a status after heimdall's reply
     to our ask counts. That reply is `{"status":"success","look":{"round":r,
     "packets":P}}` for our round and packets (`rules::look_reply_taken`).
     A set_sweep's reply carries the sweep status, `"look":{"round":-1,...}`
     included. When it counted as taken, the next status's "none" ended the
     look while heimdall still held it;
   - REFUSED: heimdall refused it (every refusal starts `set_sweep_look: `,
     C4; the reply's line is counted and logged, stderr throttled to 10 s);
   - TIMEOUT: two sweeps + 2 s + the request's longest hold (R12).

   After it (`rules::look_after`): the tap is disarmed and a request of ours
   that may still stand is cancelled - every end but GONE and OLD, also NOISE
   and LAYOUT (R1b, C1: nothing left standing). FULL, GONE, REFUSED and
   TIMEOUT count: the full snapshots are analysed (R12b: a look ends with
   what came - a tuner that cannot tune its hop no longer stops the rest),
   the round's hops count as looked at (R4's ages: the next hold is R4's
   choice again, never the same round asked again at once - A1 of the review:
   that asked one round every timeout, heimdall held 21 % of the time and
   the service parked "no data" with data flowing), and a miss only when no
   tuner's snapshot came (`rules::look_missed`); 3 misses in a row park "no
   data from the receiver", trying on at R6's pace.
5. R6's hold (`rules::hold_span`), after every ask, an abandoned one too: when
   the tap saw the hold, from the latest full tuner's run start to the end
   of the wait; when it did not, from max(the ask, the end - the request's
   longest hold) - every hold heimdall could have made in the wait is paced
   at least as long. The time held is kept within [519 ms, the longest hold].
   The cancel when FULL ends heimdall's hold at once, so a long dwell's hold
   costs what the snapshot needs (B1: at long dwells a hold that landed on a
   running dwell came up short - `"packets":76` counted from the flag's
   clear, the dwell's own packets inside them).

**The tap** (R2; `on_packet`, the data receiver thread, before the sweep
branch): in sweep mode the armed capture is the multi-channel one - per
tuner its hop (or block), its buffer (`NOMINAL_SNAPSHOT_SAMPLES` x 2 bytes,
allocated on first use and kept: 2.4 MB a tuner), its run. A packet: a
retuning flag, a header frequency off the hop's centre by more than 1500 Hz
(the engine's `HOP_TOL_HZ`) or a stream gap restarts that tuner's run. So
does a move of the 8091 `frequency_change_counter` in a plan of more than
one round: heimdall's hop drops samples of every channel, also of a tuner
that stays on its hop, unflagged when the hop takes less than a packet
(*Tests (sweep mode)*, the snapshot trace). A noise packet ends the look
(`CAP_NOISE`, parked); a change of the channel count ends it
(`CAP_LAYOUT`); a tuner the stream does not carry delivers nothing. Idle
cost unchanged (one relaxed load).

**The engine's part** (`sweep.cpp`): R5 at a hop's commit from the
spectrum it already made (no extra FFT) - only while R5b's gate is open and
the hop is due (below, *R5b*): the hop's RAW bins (scaled by the
engine's noise estimate `p10 + spread_db - median_db`; NOT the shape-corrected
ones - the shape, 256 points learned from data, carries fine structure of
its own that the tests took for signals) through `rules::hop_busy`; test (3)
(the hop's noise over the line) in `store()` against the sweep's reference. The
thresholds per (frames, overlap, bins) are built by a thread of their own
(`sweep-busy`) and cached in the worker. R7: while a look
stands (`set_look_standing`), a hop is committed once it has
`hop_samples(dwell)` samples and the rest of the held dwell is skipped
(`Acc::full`), so a held hop averages as many frames as its neighbours.
Read-only accessors: `look_plan`, `busy_map`, `busy_stats`, `page_views`
(the windows of every page with a sweep view, published by
`websocket_server.cpp` on each `SWEEP_VIEW:` and close), `plan_hops`,
`plan_rounds`.

**R5's thresholds** (`busy_thresholds`, `hop_busy`): a bin averaged over m
Hann frames is Gamma(m, 1/m) in units of the noise mean, m = m_eff for 50 %
overlapped frames (K / (1 + 2 (K - 1) / (36 K))). Three tests at 1/60 each
(union 1/20): (1) the hop's highest bin over `t_bin` (Bonferroni over its U
bins); (2) the highest mean of w = round(12.5 kHz / bin) neighbouring bins,
windows at a stride of w / 2, over `t_win` - the window sum's distribution
is the weighted sum of exponentials over the eigenvalues of the Hann bins'
covariance (toeplitz(1, -2/3, 1/6)), its tail by the Lugannani-Rice
saddlepoint (a moment-matched Gamma's tail was too light: 2 - 3x the false
alarms); no window test where w < 2 (N 128: a bin is 18.75 kHz, test (1)
covers a channel) or 2w > U; (3) the hop's noise median over the sweep's
line by more than `t_floor_db` (= `t_bin` over the noise median, dB: a band
that fills the hop). The noise mean of tests (1) and (2) is LOCAL
(`local_mean`): the 10th percentile of windows of `wb` = U / 8 bins (~240
kHz; at least 8) at a stride of wb / 2, taken to the mean by Gamma(m_eff)'s
10th percentile, linear between the windows' centres - a hop's response is
not flat (one mean per hop flagged 90 - 100 % of the rig's noise-only hops),
and a signal narrower than ~0.9 wb leaves a window's 10th percentile on the
noise. The estimate's own error (the 10th percentile of wb correlated bins:
relative sd `sigma_mean`) is averaged into each test's rate (7-point
Gauss-Hermite; without it, and with Gamma(K) for Gamma(m_eff), the simulated
noise-only hops fired up to 9 % at overlapped frames, the window test 3x its
share). The simulation gives every hop a tilt of +-1.5 dB and a 0.5 dB
ripple; the mutant "one noise mean per hop" fails there.

R5 measured on the rig (heimdall on the fake librtlsdr, scene_basic; 2026-12-06,
`r5_rig3`): the share of noise-only hops flagged (452 - 480 MHz, 15 hops,
~5000 - 10000 hop measurements a row) and of the hops holding a scene signal
(430 - 452 MHz):

| FFT size | dwell | frames a hop | noise-only flagged | hops with a narrow signal flagged |
|---|---|---|---|---|
| 128 | 5 ms | 128 (no window test) | 0.1 % | 100 % |
| 128 | 20 ms | 384 | 0.2 % | 100 % |
| 4096 | 5 ms | 7 (one packet) | 2.8 % | 100 % |
| 4096 | 20 ms | 23 | 8.0 % | 100 % |
| 16384 | 5 ms | 1 | 0.3 % | 100 % |
| 16384 | 20 ms | 5 | 6.8 % | 100 % |
| 65536 | 25 ms | 1 | 3.8 % | 100 % |

The hops filled by the 8 MHz band (444 - 448 MHz) are mostly NOT flagged:
tests (1) / (2) see a flat band as the local noise, and test (3)'s margin
is `t_floor_db` (1 - 13 dB, from the bin threshold); the band's hops are
reached by the round robin and then hold a track (R4's "holding a track").
Why the multi-packet dwells sit above the single-packet ones: the
simulation shows the same step (1 packet 0 - 2.5 %, 3 packets 5 - 7.5 %),
so it is in the model - at one frame the thresholds sit far out on a heavy
tail where the Bonferroni split and the averaged estimate error are
conservative; with more frames the bins are near Gaussian and the three
tests' union comes close to its 1/20. Why the rig at 20 ms is 1 - 3 points
over the simulation is NOT known (candidates: ripple shorter than the
local mean's windows, m_eff for the fake's frame overlap). Measured on the
rig's noise only: real noise floors carry spurs and tilts, so the number on
hardware is open. R5 is a hint (R4 reaches every round anyway), so a
false alarm costs only an earlier look.

Limit of test (3): the sweep's line carries a per-tuner offset learned from
that tuner's own hops, so a tuner whose whole block lies inside a band
learns the band as its offset and test (3) does not flag those hops (the
rig: tuner 3's hops 7 - 8, inside the 8 MHz band, unflagged; hop 9 of
tuner 4, which also has a quiet hop, flagged). The round robin reaches
those hops; once looked at, a hop holding a track counts as busy (R4).

**R5b, the busy test's price** (worker R3, 2026-12-06; the review's A2:
computed at every hop's commit, R5 doubled the engine's CPU - 15 -> 30 % of
a core at 16384 / 5 ms, 26 -> 48 % at 65536 / 30 ms with packets dropped -
with Signal ID off too). The gate (`sweep::set_busy_gate`): the service
opens it where R4 chooses (sweep mode, more than one round, running, at a
held look's choice) and leaves it open through a look's end and the "no
data" park; Signal ID off, the other parks, one round or paused (R3), and
any other mode close it. Closed, a hop's commit reads one relaxed atomic.
Open, `rules::busy_pace_due` decides per commit (pure; tested in
`run_busy_pace`): a CPU credit of `SWEEP_BUSY_SHARE` (2 %) x the time,
capped at 50 ms (no burst after a stall), a test only while it is
positive, and hops in turn - a hop is due again `gap` = 1.25 x H x (a
test's cost, averaged) / 2 % after its last test (25 % spare: at exactly
the share the demand equals the supply and a hop can starve). An untested
hop keeps its last bit; the gate's opening or a new grid clears them (R4
sees "not busy" until the hop's first test). The thresholds (28 - 90 ms
at N >= 16384) are built on a thread of their own (`sweep-busy`); the
engine asks with `try_lock` and skips the test until they are there. The
worst bit age is about gap + T (T: one sweep), at most 2 x gap + 2 T after
a stall or the gate's opening (every hop due at once).
Measured on the rig (merged build 99e3499f, scene_basic 430 - 450 MHz, 5
tuners, 3 alternating runs of 45 s; `wR3/out/ab4_*`): with Signal ID off
the engine thread is the compiled-out build's within the spread (16384 /
5 ms 13.5 - 15.8 % against 13.0 - 15.7 %; 65536 / 30 ms 22.8 - 25.2 %
against 20.9 - 25.7 %); on, the tests take 1.29 - 1.34 % of a core at
16384 (23 - 42 tests a second, ~0.4 ms each) and 1.45 - 1.47 % at 65536
(7 - 10 a second, ~1.7 ms each), the engine thread stays inside the off
spread, 0 packets dropped in every run; the busy map flagged every signal
hop (hops 0 - 4) 1.3 - 3.5 s after Signal ID's first step.
The bit's age on a 911-hop plan (24 - 1766 MHz, 5 tuners, 120 s each;
`wR3/out/r5b_911_*`, 0 drops): at the DEFAULT resolution (auto: N 512,
5 ms) a test costs ~16 us - 220 tests a second, 0.36 % of a core - so the
gap (0.93 s) is shorter than a sweep and every hop is tested at every
commit: its bit is one sweep old, ~4.2 s. At 65536 / 30 ms (N 16384) a
test costs ~0.33 ms - 29.7 a second, 0.99 % of a core - and a hop is
tested every ~31 s on average (911 / 29.7); the worst, gap + T with T ~9 s
here, is about 35 s, up to ~70 s (2 gap + 2 T) after a stall or the gate's
opening. (The share used, 0.99 %, is half the 2 %, more than the 1.25
turn explains - not examined further; the age above is from the measured
rate.)

**The list** (`sweep_publish`): per hop the tracks whose centre lies in the
hop's band (centre +- `SWEEP_STEP_HZ` / 2, inside the range -
`rules::sweep_hop_bounds`, `sweep_hop_owns`, `sweep_hop_band`, shared with
the rules test). A track whose centre lies PAST the range belongs to the end
hop it reaches into when it is band-filling (the last hop's centre can lie
past `stop`, H = ceil(span / step), and a band-filling track's centre is its
capture's) or when more than `SWEEP_STRADDLE_HZ` (50 kHz) of it lies in the
range (R3, 2026-12-06: the random test lost a signal 800.36 - 806.81 MHz in
a sweep to 801.21 MHz - the end hop saw 800.36 - 802.23, centroid past the
range, 846 kHz of it inside - whole); a narrow signal just past the range or
a skirt (50 kHz or less inside) stays out. `lo` / `hi` (D2): a band-filling
track's (the core's `fills_band`, or its part inside the hop's band covers
90 % of it) limited to the hop's band, any other's only to what its snapshot
saw and the range (the rig's 1.536 MHz OFDM: 481.2355 - 482.746 MHz, not cut
at the hop edge 482.6). Then the other modes' filters (hidden classes, a
one-hit track only when sure); then R10 (`rules::merge_wide`, below); then
`sent` (the ids of the previous list) and `wide` (`fills_band` or the joined
band >= 90 % of the sample rate); then INV-K's overlap rule with the hop for
the tuner (`drop_overlap_duplicates`).

**R10, whatever the grid** (worker R3, 2026-12-06; `merge_wide`, replacing
"same class, one of the two band-filling" and D1's quarter limit). Hops h
and h + 1 share the edge E (h's `band_hi`); a track reaches E when its `hi`
>= E - 1 kHz (from below) or its `lo` <= E + 1 kHz (from above).
(1) Members: band-filling tracks of neighbouring hops that both reach their
shared edge are linked, whatever their classes; a group is a connected
component. Sent as one track: the lowest id of the members; the class with
the largest sum of `p`; `p` = that sum / the number of members; `snr` the
largest, `age` the smallest, fresh if any member is, `seen_real` the latest;
the class's own fields (name, family, plugin, demod, vbw, min_p, unknown,
alternatives, hits, hop - so `tuner`) from the lowest-id member OF THE
WINNING CLASS (else "lte" could carry "Unknown OFDM"); `lo` / `hi` the
union, `hz` its middle. A tie of the vote: a class before "" (an unclassed
member, p 0), then the class of the lowest-id member among the tied.
(2) Pieces: a track that is not band-filling and reaches an edge of its
hop's band where a band-filling track of the neighbour across it reaches
the same edge is part of that track's group, whatever its class and width:
the union takes its `lo` / `hi`, nothing else. Several such neighbours: the
lowest id's group; both edges: the lower one's (cannot happen in the
service: a track reaching both edges of a band of 20 kHz or more covers 90 %
of it - band-filling). A band-filling track alone with pieces is sent as
itself with the union's band.
(3) Straddlers: two tracks of neighbouring hops, neither band-filling nor a
piece, whose brackets both CROSS the shared edge by `SWEEP_STRADDLE_HZ`
(50 kHz: the lower one's `hi` >= E + 50 kHz, the upper one's `lo` <= E - 50
kHz) are linked; a component is sent as one track: the union, the lowest
id, everything else from the widest bracket (a tie: the lower id).
Pieces come before straddlers: a track that is a piece is not a straddler.
In the service it cannot be both: a piece at one edge crossing the other by
50 kHz covers its whole band (band-filling).

Why 50 kHz and what joins: a cut-off piece of a signal that goes on past
the edge reaches to its capture's end, 0.47 fs - step / 2 = 172 kHz past
it (minus the detector's 1 % trim); and a hop publishes such a piece only
when its centroid is on its side of the edge, so the piece reaches more than
172 kHz into its own hop and the neighbour (which sees down to E - 172 kHz)
crosses by as much - both cross by ~170 kHz, three times the threshold.
Straddlers overlap by >= 2 x 50 kHz; a track centred in its own hop with a
half-width under 50 kHz never straddles, so two narrow signals either side
of an edge are never joined (two signals with a gap between them never
overlap: their tracks never straddle). Joining reads only hop, band-filling,
`lo` / `hi` and the bands - never class, `p`, `snr`, `age` -, so a piece's or
a member's class or `p` changing from one publish to the next never turns
one label into two or back.

Why merge before the dedupe (it was the other way round): a straddler pair
is often `same_signal()` too (a DAB 0.3 MHz above an edge: views of 0.64
and 1.24 MHz, centres 0.6 MHz apart), and the dedupe dropped one view - the
union was never made; the rules test's mutant "INV-K's dedupe before the
merge" fails on that case (439.094 - 439.732 MHz sent for 439.0945 -
440.6305). What the dedupe still catches in this mode: a signal narrower
than 2 x 50 kHz on a hop edge that both hops own (its centre estimate on
either side of the edge).

What the user sees as the list grows (the group is made anew every
publish): a piece whose neighbour hop has not been looked at yet, or whose
neighbour track expired (R9), is sent on its own, with its own class and
`p`, until a band-filling neighbour reaching the edge is there again; a wide
signal's label then grows hop by hop under one id (the rig, 430 - 464 MHz:
the 7.61 MHz OFDM one track from its first look at 16.9 s, 454.862 -
456.775, then 458.688, 460.600, 461.791 as hops were looked at, p 0.90 ->
0.81 - never two tracks).

**Limits** (as decided 2026-12-06): the filters stay BEFORE the merge, so a
band-filling hop whose track is a hidden class ("none") or is seen once and
not sure is not a member and the group breaks there: the user sees TWO
labels (each side its own group) until that hop's confirming look (R4b)
gives the track its second hit; a hidden member cannot vote without hiding
the whole group (the rig's 8 MHz flat band: its edge tracks would go). A
signal that is noise to the classifier (the rig's flat "band") gives no
track in the hops it fills, only its edges - two tracks, not merged (no
rule infers a signal across unlabelled hops).
Measured in the grid table (*Tests (sweep mode)*), no rule change for them
now:
- A signal joined only as straddlers takes `p` from the wider of its
  partial views, not from a whole look: the 3 MHz OFDM on the grids where
  no hop is band-filling got lte 0.49 and 0.38 (5 tuners, k 1 and 2) and
  0.42 (1 tuner, k 2), against 0.73 - 0.97 on the other grids and 0.89 in
  the independent-mode reference. Under the default 50 % it is HIDDEN on
  those three runs (the list has it; the page shows no label).
- A DAB-width signal (1.536 MHz, inside one hop or across one edge) is
  under 50 % on most grids: lte / unk_ofdm 0.34 - 0.52 on k 0 - 6 with 5
  tuners (5 of 8 grids below 0.5) and 0.40 - 0.57 with 1 tuner (6 of 8
  below 0.5); 0.77 / 0.87 on k 7; the independent-mode reference gives
  unk_ofdm 0.31 - the classifier's own confidence for this signal, not
  R10's.
- Outward edge error up to 10 % of a hop: a hop >= 90 % covered is
  band-filling and limited to its hop's band, so its edge is the hop's
  edge (the 7.61 MHz signal on k 0 / 1: 158 / 122 kHz past the truth).
  Inward up to the 172 kHz margin: a signal's last < 172 kHz in a hop
  whose track is not there (filtered, not seen yet, expired) is missing
  from the union (the 5 MHz signal on k 5: 170 kHz short).
- An FM carrying a tone comes as several labels whose ids change - the
  core's, in every mode, not sweep's (worker R3, 2026-12-06, build
  99e3499f, scene_basic, 120 s each; `wR3/out/churn_*`). In independent
  mode with the five tuners on sweep 430 - 440's hop centres exactly (the
  same captures as the sweep's hops) the FM at 439.4 MHz published 12 ids
  over the run, up to 6 at once (sweep 430 - 440, 5 tuners: 15, up to 6);
  433.0 MHz 7 (sweep 13), 430.8 MHz 3 (sweep 10); the carriers and FSKs one
  id each in both. The mechanism: the detector reports 6 - 10 pieces of
  such a signal a look (the carrier and tone lines 80 Hz wide, a 1 - 3.6
  kHz body), not the same ones each look; a track's band widens to a
  detection's edges at once and narrows by 0.2 of the difference a look,
  so a body seen at two offsets widens over the lines next to it, and
  merge_overlap folds a line's track into it - when the line is seen again
  it starts a new track with a new id. The ids themselves follow the
  tracks (`follow_ids`), so the churn is the tracker's. The same
  snapshots replayed offline through the analyzer and the tracker along
  the sweep look path: the sweep's and the independent mode's captures
  give the same picture (439.4 MHz 5 / 8 published ids over 7 / 8 looks,
  433.0 MHz 5 / 5, 430.8 MHz 5 / 2), and R9 at 6 missed looks instead of 3
  changes none of them - the rest of the run-to-run difference is in the
  detections. A fix belongs in the core's detector or tracker (the band's
  update, the merge), for every mode.

What "touch" needs from the core: the core's band of a band-filling track
is the capture centre +- 0.47 fs (+-1.128 MHz: the edge guards), 172 kHz
past the hop's band on each side, so limited to the hop's band it ends
EXACTLY on the hop's edges; a partial piece of a wide signal (the
detector's 98 %-power bracket of the part in its capture) reaches into the
capture's margin past the edge too, and is kept that far (D2) - either way
it reaches the shared edge. Measured on the rig (2026-12-06): the 8 MHz
flat band's edge tracks were 442.017 - 443.3875 (hop 6's top edge
443.3875) and 449.125 (hop 10's bottom edge) - 450.076; the 7.61 MHz OFDM
gave hop 1 454.213 - 455.979 (partial), hops 2 - 4 band-filling lte
0.77 - 0.94, hop 5 the top 242 kHz (461.394 - 461.800, centroid 461.597 in
hop 5's band) as "unk_psk" 0.26 / "unk_ofdm" 0.41 - before D1 a second
track.

`tuner` = the tuner that looked last; R11's cap
(`rules::cap_tracks`: in view first, then the most recently seen, then by
frequency; at most 400 and the message within 100 KB, each track's bytes
counted as rendered + 3, 1500 bytes for the rest of the message); sorted by
frequency. `looked` = hops looked at at least once since the range was set,
`busy` = busy hops never looked at. In sweep mode the message always has the
`sweep` key (also with Signal ID off: `tracks` [] there), `tracks` is
always [], and `hold_ms` is 0 under R3 and for an older heimdall.

**Kept over a restart** (a disable, a mode change): each hop's last hold
number (R4's ages - the choice depends only on that state) and its
`confirmed` mark (R4b) - every hop's next look counts as a first look for
the budget; cleared on a range change. The one-hit marks go with the
tracks (nothing left to confirm).

**Invariants proved by the rules test** (`tools/sigclass_rules_test.cpp`,
`run_sweep`; each with mutants that must fail):
- R4 `choose_round`: P1 every round with a hop within 4 R holds, P2 a busy
  hop never looked at waits for none looked at before (the round-robin slot
  apart), P3 no busy hop waits more than 4/3 B + 2 holds, P4 deterministic
  (`run_choose`, no hop wanting a confirming look). With R4b (`run_confirm`):
  see *The pace and the confirming look*.
- R6 + the budget: the sweep loop's model (holds, n looks a hold, the
  first-look debt): holds never closer than 519 / 0.15 ms from start to
  start, analysis within 15 % + the debt cap, and (since worker R2) no hold
  later than R6 or the snapshots' analysis at 15 % allow + a sweep (the
  mutant "1 s floor per snapshot" fails it). The budgets across modes:
  `run_mode_budget` (below).
- R9: a track goes exactly at the third look in a row without it, counted
  after the update (a track re-found in that look stays).
- R10 `merge_wide` (`run_merge`, R3 2026-12-06): compared field by field
  with a brute-force reference of the three sentences (label propagation
  over all pairs), and checked without it: (b) the input order changes
  nothing; (c) who is joined does not change when every class, `p`, `snr`,
  `age` and freshness is redrawn (no flicker between one label and two);
  (f) a joined band covers no hop without a member, piece or straddler;
  (g) joined straddlers overlap by >= 2 x 50 kHz. Directed: the
  orchestrator's 430 - 464 MHz case (one track, lte, p 0.813), two classes
  voting, ties (lowest id; a class before ""), a DAB straddler pair, two
  narrow signals at an edge crossing by 38 kHz (two) and by 57 kHz (one),
  one crossing and one only touching (two), pieces not at the edge, beside
  a non-band-filling track, of 60 % at a lower edge, between two
  band-filling hops, with two neighbours, a piece that would also straddle
  (pieces first), a three-hop straddler chain, worker R's rig case, a gap
  in a group, a piece alone. 21 mutants, each caught by the directed inputs:
  members of one class only (the rule before), hops two apart, the first
  member's id, `p` the smallest (before), the lowest id's class, `p` over
  the winning class only, ties by the highest id, "" not after a class, the
  class fields of the lowest id, a piece voting as a member, the quarter
  limit (before), a piece not reaching the edge, a piece beside a
  non-band-filling track, several neighbours by the highest id, both edges
  the upper one, no straddlers, 50 kHz -> 0, one crossing enough,
  straddlers of one class only, the rest from the lowest id, straddlers
  before pieces. Random: 1 - 14 tracks on 8 hops, band-filling, pieces,
  straddlers (crossing 0 - 0.1 band) and free tracks; p from four values in
  30 % of the inputs (ties).
  `run_merge_tracker`: the publish order (ownership, bands, `merge_wide`,
  INV-K's dedupe) on a real `sigclass::Tracker` per hop fed the detector's
  reports (a band-filling detection where the signal covers the capture's
  detection band, else the part in it, 1 % trim, edges jittered by
  min(10 kHz, 5 %)), classes and `p` drawn at random (a member 70 % dvbt,
  20 % lte, 10 % unk): every signal with >= 100 kHz in the range is ONE
  track, lo / hi within 15 kHz outside / 210 kHz inside the truth (172 kHz:
  an unowned piece beside a band-filling hop clipped at the edge), on random
  grids, widths 100 kHz - 16 MHz log-uniform; two signals 60 kHz - 1 MHz
  apart are two tracks; directed: the rig's cases, a band 500 kHz into the
  range with its end piece centred past it, a DAB 0.3 MHz above an edge
  (25 kHz), two 80 kHz signals either side of an edge (two), and the grid
  table's 1.536 / 5 / 7.61 / 10 MHz signals under 8 sweep starts 239 kHz
  apart. Mutants: band-filling from the core only, the range limit, the hop
  limit of band-filling tracks, ownership by the centre alone, past the
  range only band-filling ones (before), every track limited to its hop
  (not D2), pieces not absorbed, no straddlers, the dedupe before the merge.
- R11 `cap_tracks`: a prefix of the order (in view, seen, hz), within both
  limits, and maximal - it stops only at the cap, at the end, or where the
  next track would break the byte limit (the review's C7; mutants "nothing
  sent" and "one track short").
- R5b `busy_pace_due` / `busy_pace_spent` (`run_busy_pace`): simulated
  sweeps (1 - 1000 hops, 1 - 5 tuners, dwells 2 - 52 ms with jitter, test
  costs 0.1 - 3.1 ms with jitter and 2 - 12x spikes, a stall of up to 30 s
  with the gate open, a reset) against P1 the tests started from any commit
  up to a test cost at most 2 % of the time + 50 ms + that test, P2 no hop
  twice within the gap, P3 no hop waits more than 2 x gap + 2 T (+ a
  stall) after its last test or a reset - the longest measured: 1.8 - 2.0 x
  (gap + T), right after a stall or a reset when every hop is due at once -,
  P4 the same inputs give the same decisions. Directed: a stall and a
  reset, a 911-hop plan at 1.5 ms a test, a short plan with 10x spikes, a
  slow sweep (T > gap). Mutants: no credit (the turn alone), no turn (the
  credit alone), no cap, the cost not spent.
- R5: the busy rates on simulated hops through the engine's steps (Hann,
  overlap, DC bins, the local mean, a tilt + ripple): noise below the contract's 10 % (the design rate 1/20),
  every signal kind above 90 %, per FFT size and dwell (the table under
  *Tests (sweep mode)*). The rates come from a fixed count of hops per
  dwell whatever the rounds - 2000 noise, 1000 of each signal; on threads -
  so the check cannot flake (it did at 60: seed 777, 6 of 60 noise hops,
  and 27 of 30 carriers at N 65536): measured over 6000 / 3000 hops, noise
  0.8 - 6.7 % (N 128 / 3 packets the highest), the signals 98.1 - 100 %
  but the spread one at N 16384 / 1 packet, 95.0 %; at the test's counts
  the nearest rate is ~6 sd inside its bound, and the test prints each
  dwell's rates and the nearest margin. Mutant "the thresholds one step
  lower" (every threshold 0.1 dB lower): N 128 / 3 and N 4096 / 3 go to ~14
  % of noise hops, ~5 sd over the 10 % (0.05 dB: 9 %, still under; 0.5 dB:
  99 %).

**The pace and the confirming look** (worker R2, 2026-12-06; R6 as amended
and R4b of the contract).

*Why.* R's first wide run (`scene_wide`, 471 hops, 95 rounds, 5 tuners, 300
s): 72 holds, start to start ~4.2 s = R6's 3.46 s + the wait for the round
(heimdall serves a request at the round's next visit: 0.7 - 1.3 s; the
"took" of the log, ask to snapshot, 1.2 - 1.8 s). The CPU did not rule there
only because nearly every hop was a first look (the debt's skip): with the
other modes' 1 s floor per snapshot a five-snapshot hold costs 5 s of looks
once its hops have been seen, whatever the share. And only 6 of 18 signals
were labelled: a track seen once and not sure waits for its hop's next look
- a pass of the round robin, 95 x 4 holds x 4.2 s, about 27 minutes.

*The budgets* (`rules::ModeBudgets`, `SWEEP_CPU_SHARE` 0.15): two
`rules::Budget`s - the other modes' (4 %, 1 .. 10 s, exactly as before) and
sweep mode's (15 %, `min_s` 0, the 10 s ceiling). ONE clock: `last_start_ms`
and the period the latest look planned (`last` names the budget that
planned it); the next look, whichever mode, waits that period out. A first
look may skip it only when the latest look was of its own mode: never
across a change between sweep mode and the others. TWO debts: each budget's
debt is run up only by its own mode's first looks and paid only by the
periods its own looks planned (at a change the period waited out is the
latest look's, so it pays that look's mode). So the other modes' periods
are their old rule exactly, from their own debt; what sweep mode spent is
neither owed by nor credited to them; and the analysis over any window W is
at most 0.15 W + both debt caps + one look. A sweep look's period is planned
from max(EWMA, its own analysis): the snapshots' analysis varies 20 - 110
ms with the hop (the log), and the EWMA alone let a dear look pay less than
it used (the model's directed case: 15.0 s of sweep analysis in 85.7 s at
15 % + the cap = 13.9 s). The other modes keep the EWMA (their old rule; the
model states their slack: the EWMA's under-reads). The per-hold floor is
R6's hold / 0.15 = 3.46 s; R3's looks (one round, or paused: nothing held,
so no R6) are paced by the capture itself (0.52 s) and the share (the
measurement under *Tests (sweep mode)*). `KRAKEN_SIGCLASS_ANALYSIS_X=<x>`
(a test knob, read once at the worker's start, 1 - 20): each analysis is
counted x times its time by the budget and the thread sleeps the rest - a
slower machine (a Pi: x 3 - 4).

*The confirming look* (R4b, `rules::choose_round` with `confirm`). Per hop
two marks, set after each of its looks: `one_hit` - the look left a track
of the hop's band (`sweep_hop_owns`) with one hit that the one-hit rule
held back (a class, not hidden, p under its class's sure level - the
list's filter); `confirmed` - the look was part of a confirming hold. A hop
wants a confirming look when it has `one_hit` and not `confirmed`
(`sweep_wants_confirm`). In a busy slot a round with such a hop goes first
(tier 0, ahead of R4's tiers 1 - 3: the wanting hop looked at longest ago
first, then the lower round); never in the round-robin slot. EVERY hop of a
confirming hold is marked `confirmed` - with only the wanting hop marked,
two hops of one round making one-hit tracks in turn would take every busy
slot (the mutant "round-mates not marked confirmed" in the test). Bounds
(`run_confirm`; the harness plays the service's marks, with one-hit
outcomes never / at random / after EVERY ordinary look): P1 unchanged
(every round within 4 R holds); P2 in its R4b form (a busy pick that is not
a confirming look holds a busy hop never looked at while one exists); P3 a
hot hop waits at most 4 B + 2 holds with the hot map fixed (B = rounds with
a busy hop) - a confirming hold needs an ordinary hold of its round since
its last one, so of 4 holds (1 round robin, 3 busy) at least one is an
ordinary busy pick; the adversary makes the busy slots confirm, confirm,
ordinary, three times R4's 4/3 B + 2 (the contract accepts it: a confirming
look is a look that publishes a label); P4 a function of its arguments
only; P5 a wanted confirming look takes the busy slot, holding the
earliest-looked wanting hop; P6 no hop gets two confirming looks in a row.
So a hop that makes a new one-hit track in every look cannot starve the
others. The longest wait over the random runs: 4 B - 2 holds.

### Tests (sweep mode)

(the workers and the orchestrator write this part)

**Worker R2: the pace and the confirming look (2026-12-06).** The rig:
heimdall on the fake librtlsdr (`scene_basic`: 430 - 452 MHz; `scene_wide`:
100 - 1000 MHz, 471 hops, 95 rounds, 18 signals), five tuners, dwell 5 ms,
`KRAKEN_SIGCLASS_SWEEP_LOG=1`; the test scripts and outputs are the job's
scratch (`wR2/`), not in the tree. The machine was shared with three other
workers: load 12 - 30 on 16 threads in every run (each output's first line
has it), so times are an x86 PC under load, not a Pi.

*The rules test* (`tools/sigclass_rules_test.cpp`, seeds 12345 and 777 at
200000 rounds, and the review's seed 4242 at 20000: all passed, 68 mutants
caught each). New: `run_confirm` (R4b's P1 - P6 above; mutants: no
confirming look, one in the round-robin slot too, `confirmed` ignored,
round-mates not marked, the newest one-hit first, the tier below the busy
hops never looked at - each fails); `run_mode_budget`
(the two budgets over random mode sequences, analysis times drawn per look
with a lagging EWMA: (a) without sweep mode the old rule's looks exactly,
(b) a mode's debt run up and paid only by its own looks, (c) no first look
inside the latest period across a change, (d) each budget's analysis <= its
share x its own time + its cap + the 10 s ceiling's excess + two looks;
mutants: one shared debt, a skip across a change, no floor in every mode,
sweep mode planned from the EWMA alone); `sweep_sim` at 15 % with no floor
per snapshot, and a liveness check: no hold later than R6 or the
snapshots' analysis allow + a sweep (the mutant "1 s floor per snapshot"
fails it). The first random run of `run_mode_budget` failed (seed 12345, 3
of 100 runs): the other modes' estimates over 0.4 s, whose period the 10 s
ceiling cuts - the old rule's own excess, missing from the bound (d); the
bound was corrected, not the rule.

*R3: looks without a hold* (one round, or paused; 60 s each, `scene_basic`):

| case | looks / s | sigclass thread, % of a core |
|---|---|---|
| one round (H 6, five tuners) | 1.95 | 12.6 |
| two rounds, paused | 1.98 | 12.3 |
| one tuner, one hop | 1.74 | 10.8 |

No hold, so no R6: the capture paces them (1.2 M samples at 2.4 MS/s =
0.5 s a snapshot, all tuners at once) and the share - a look per
analysis / 0.15 at the least; never the 100 looks a second a missing floor
could have allowed.

*A2: labels on the wide scene* (`scene_wide`, 100 - 1000 MHz, all five
tuners; the reference = the same receiver in independent mode, a tuner 300
kHz off each signal; a signal counts as labelled when a sweep track lies at
its frequency, whatever the number of tracks - R10's count is another
worker's; 3ed06f6d):

| run | reference labels | labelled in sweep mode | all of them after | same class at the end | holds, start to start | pace ruled by R6 / CPU |
|---|---|---|---|---|---|---|
| R's run before R2 (300 s, 4 % with the 1 s floor) | 13 | 5 | not all | 5 | ~4.2 s | - |
| 1 (600 s) | 12 | 12 | 349 s | 9 | 4.26 s | 139 / 2 |
| 2 (600 s) | 13 | 13 | 296 s | 11 | ~4.2 s | 141 / 1 |
| analysis x 4 (900 s) | 12 (run 1's) | 12 | 327 s | 9 | 4.74 s | 112 / 79 |

Any label at 16 of 18 scene signals in each run (the two flat "bands" at
935 / 947 MHz are noise to the classifier in every mode). Every hop was
looked at by the end (`looked` 471, `busy` 0). Strays: none in run 1 and
x 4; run 2 ended with one "lte" at 464.33 MHz (p 0.83, no scene signal
there - not a pace question). The classes that differ from the reference
are the classifier's (100.3 MHz wfm vs carrier, 446.006 MHz v23 vs carrier,
one pocsag as carrier): the same snapshot classified twice, not the pace.
Before R2 the run was ruled by the 1 s floor per snapshot once the first
looks were spent, and a one-hit track waited for its hop's next round-robin
visit (~27 min); now a one-hit track gets its confirming look in the next
busy slot (R4b) and a hold costs 5 x the analysis / 0.15, under R6's 3.46 s
on this PC.

The pass time (every round reached by the round robin alone: 4 R holds; a
hold every 3.46 s + the wait for the round - half a sweep on average - or
the snapshots' analysis / 0.15 if more):

| range | hops / rounds | sweep | hold, PC | round-robin pass, PC | hold, analysis x 4 | pass, x 4 |
|---|---|---|---|---|---|---|
| 100 - 1000 MHz (`scene_wide`) | 471 / 95 | 1.8 s (measured) | 4.3 s (measured) | 380 holds, 27 min | ~6.3 s + 0.9 s (first looks skip: 4.7 s measured over 900 s) | ~46 min |
| 24 - 1765 MHz | 911 / 183 | ~3.5 s (scaled) | 3.46 + 1.75 = 5.2 s | 732 holds, 63 min | 5 x 47 ms x 4 / 0.15 = 6.3 s + 1.75 = 8.0 s | ~98 min |

(analysis per snapshot here 47 ms median at x 1 - 189 ms counted at x 4 -
so 5 snapshots at x 1 need 1.6 s at 15 %: R6 rules on the PC; at x 4 the
CPU does.) The busy queue reaches the busy rounds much sooner: three holds
of four, each busy round within 4/3 B + 2 holds (4 B + 2 with confirming
looks), which is why every scene signal had a label after 5 - 6 minutes
although a round-robin pass takes 27.

*A3: the hold's price* (Signal ID off / on in turn inside one rig run, 5
pairs at x 1, 3 at x 4; 60 s a phase on `scene_basic` 430 - 440 MHz, 90 s
on `scene_wide`; held share = holds x 0.519 s / the phase, from heimdall's
`look.done` and from the log - the two agreed in every phase; 3ed06f6d,
before R4's held time):

| scene | sweeps / min off | on | held share | pace ruled by R6 / CPU | holds start to start (median) | sigclass thread, % of a core |
|---|---|---|---|---|---|---|
| basic (H 6, R 2) | 1984 (1754 - 2143) | 1675 (1550 - 1833) | 14.7 - 15.6 % | 69 / 13 | 3.48 s | 5.9 - 8.2 |
| wide (H 471, R 95) | 34.8 (32.0 - 44.0) | 28.7 (27.3 - 30.0) | 11.5 - 12.1 % | 104 / 0 | 4.33 s | 4.2 - 5.1 |
| basic, analysis x 4 | 1693 | 1733 | 3.5 - 5.2 % | 3 / 13 | 12.2 s | 2.1 - 2.7 (+ the sleep) |
| wide, analysis x 4 | 35.5 | 33.1 | 5.8 - 9.2 % | 9 / 29 | 4.9 s | 2.5 - 3.3 (+ the sleep) |

The held share's bound is 15 % of the window + one hold: 18 holds in a
60 s phase (15.6 %) is the most R6 allows there (0.15 x 60 + 0.519 = 9.5
s). Sweeps lost: the held share and the wait for the round (wide: 0.84 s
median from the ask to the hold's start, the round's next visit). The
analysis per snapshot, wall time: 69 ms median on the basic scene, 56 ms on
the wide (load 12 - 45); five snapshots at 15 % = 2.3 s, under R6's 3.46 s,
so R6 rules at x 1; at x 4 the CPU (counted 4 x: 333 ms basic, 189 ms
wide) rules, and on the wide scene the first looks' debt skips keep the
gap under the share's 6.3 s. The thread's CPU stays under 15 % in every
case; at x 4 the counted analysis is 64 looks x 368 ms / 180 s = 13 %
(basic) and 188 x 208 ms / 270 s = 14.5 % (wide). R7 (held hops measured
like their neighbours): per hop the zoomed view's noise median in sweeps
with a hold vs without - equal on the basic scene's hops 3 - 5, within
0.23 dB (median difference 0.0) over the wide scene's 53 hops. The sweep
time readout: median unchanged on the basic scene (27 - 34 ms), a sweep
with a hold up to 0.57 s; on the wide scene the median 1.84 -> 2.08 s.

*A5: the order* (`scene_basic` 430 - 452 MHz, R 12, 240 s + 120 s with a
zoomed page window): every round reached by hold 19 (P1's bound 4 R = 48);
the round-robin slot every 4th hold exactly; busy picks: 48 + 25 in R4's
order by the log's busy list, and 4 picks of round 11, whose hop is not in
that list but holds tracks (three below the classifier's labels, 451.9 -
452.9 MHz) - R4's "holding a track", which the log's list does not show;
with a page window the
never-looked busy rounds in view went first (holds 0 - 1), then the rest;
R4b: 16 confirming holds, each right after a one-hit look of the
earliest-looked wanting hop, after 1 - 2 holds, 0 violations of P5 / P6
(the check fails on a copy of the log with one confirming hold logged as
ordinary).

*R2's checks of R's A6 steps* (`a6check.py`: the range change clears the
tracks and looks again; tuners / dwell / resolution / gain keep them; a
pause cancels the request and asks nothing while paused (R3, `hold_ms` 0);
Signal ID off cancels; another client's pause; each mode change cancels on
the way out, leaves no `sweep` key and no sweep tracks, and the way back
looks again; heimdall stopped parks "no data from the receiver" and
recovers; the settings replay holds within 30 s; a dongle losing packets
still completes holds): 38 checks PASS on R's outputs (`wR/out/a6_*_d12`),
and FAIL on a copy with two states changed. Not run on an ASan build, and
the 20-minute soak (A9) not run on 3ed06f6d: the orchestrator runs both on
the merged tree (R3's busy gate and R4's look state machine change what
they would test).

Not run: the MinGW and zig syntax checks (not on this machine), hardware,
a Pi, Windows, macOS.

**The look's end and pace** (worker R4, 2026-12-06, after the independent
review; job scratch `18dfafea/tmp/wR4/out/`).

*The rules test's model* (`run_look_end`, `look_sim`;
`SIGCLASS_ONLY_SWEEP=1 SIGCLASS_ONLY_LOOK=1` runs only it). The sweep
branch's look against a model heimdall, one step per 8091 packet:
- heimdall: R rounds of K tuners, a settling packet, then the dwell's
  packets. A request attaches in a dwell's valid part, ends after
  max(P, the dwell) packets, and a cancel or a replace ends it at once.
  Its 2 Hz status carries the request's state.
- the stream: Lp packets from heimdall to the tap; the control line: Lc.
- events: Signal ID off / on, pause / resume, a mode away and back, a plan
  change, a heimdall restart (2 s down, the settings replayed), noise
  packets, a layout change, a refusal, and one tuner failing one round.
- checks:
  - I1: nothing stands at heimdall 20 ms after the receiver stopped
    waiting.
  - I2: holds at least the time held / 0.15 apart, measured at heimdall,
    less the stream's delay.
  - I3: every round held within 4 R counted holds.
  - I4: no miss while a waited tuner could deliver - held: a tuner of the
    round that does not fail; R3: data made after the ask, while heimdall
    stood, not across a restart, a mode or a plan change.
  - B1: an undisturbed hold ends with every snapshot.
  - C3: a first look only for a hop with no look since the restart.
- size: 30 directed runs (A1: the reviewer's `t2_fail`; B1: `t1_d100`; two
  slow streams of 137 / 205 ms) x 3 seeds, 100 random runs of 10 - 20
  minutes; about 10 700 heimdall holds per seed.
- mutants, each caught:
  - A1, the same round asked again on a timeout;
  - a miss when any snapshot is missing;
  - C1, no cancel on noise / layout;
  - R6 from 519 ms;
  - an unseen hold paced from the ask;
  - B1, P without the dwell's packets;
  - C2, a paused capture kept after the resume;
  - C3, every paused capture a first look;
  - heimdall's "over" ending the look at once.

The last mutant is why GONE waits 300 ms: in the model a status sent at the
hold's last packet overtook up to Lp packets of it.

*The rig* (the real heimdall on the fake librtlsdr, scene_basic, 430 - 450
MHz, 5 tuners, 120 s each; before = the base d6a0003b, after = the fix):

| Test | Before | After |
|---|---|---|
| A1 (tuner 1 fails 434.7 - 434.9 MHz, dwell 5) | 46 asks, 45 timeouts, 0 looks, parked "no data" from 11 s; heimdall held 19.6 % | 35 asks, 0 misses, never parked, 126 looks (every hop but the failing one); heimdall held 14.9 % |
| B1 (dwell 100, nothing failing) | 35 asks, 28 held, 6 timeouts | 35 asks, 34 held, 0 timeouts (91 packets asked, cancelled when full) |

The same on the merge with R3's work (8121307f): A1 35 asks, 0 misses, 129
looks, 14.85 %; B1 34 asks, 34 held, 0 timeouts.

C4 (heimdall alone, bad `set_sweep_look` commands on its control port,
`t_c4.py`): base d6a0003b - 8 refusals, none with the prefix; fix - 6
refusals, all starting `set_sweep_look: `, a good ask and a cancel
answered.

*The random rig runs* (`t_rand.py`; the real heimdall on the fake
librtlsdr, scene_basic, tuner 1 failing at 434.7 - 434.9 MHz, 630 s each).
Events every 4 - 25 s, drawn from the seed:
- Signal ID off / on;
- pause / resume;
- the dwell (5 - 1000 ms);
- the range (3 - 35 MHz, plans of 1 - 19 rounds);
- the tuners (all, three, one);
- a mode away and back;
- a heimdall restart (at most every 150 s).

A 20 Hz poll of heimdall's status runs beside it. The checks, from that
poll and the receiver's SWLOG:
- I1: no request stands at heimdall outside a wait of the receiver (+-400
  ms), and none after Signal ID goes off at the end.
- I2: heimdall's holds at least their time / 0.15 apart (- 300 ms).
- I3: every round of a plan that stood long enough held.
- I4: no miss while a waited tuner delivered.
- I5: every analysed snapshot is 74 packets of its hop's frequency, and in
  plans of more than one round the 8091 counter is the same at both ends.
- The poll's held / held_ms against its own holding intervals.

Final runs, bdd489bc:

| Seed | Asks | Holds (counter / poll) | held_ms (counter / poll) | Hold share | Snapshots (R = 1) | Misses | heimdall restarts | I1 - I5 |
|---|---|---|---|---|---|---|---|---|
| 202 | 113 | 111 / 111 | 56 497 / 56 553 | 8.9 % | 518 (260) | 7 | 3 | 0 |
| 101 | 128 | 127 / 127 | 63 475 / 63 388 | 10.0 % | 408 (126) | 6 | 2 | 0 |

The misses are the failing tuner's looks (GONE, nothing came) and the
holds a restart dropped.

The runs found:
- A receiver defect, fixed in bdd489bc. Any success reply with a "look"
  object counted as heimdall taking our ask - a set_sweep's reply too
  (`"look":{"round":-1,"packets":0,...}`). The next status's "none" then
  ended the look GONE, and GONE cancels nothing. Heimdall held the request
  414 ms later for 553 ms, and the receiver had paced from the ask. Seed
  202 before the fix: I2 3266 ms apart (R6 3687), I1 round 8 standing 400
  ms after the wait ended. `rules::look_reply_taken` now takes only
  set_sweep_look's own reply for our round and packets, with the old match
  as a mutant.
- Two defects of the tool:
  - I1 matched asks to ends by the exact ms (the end line's "ask" is the
    pass's start, a few ms earlier), so one open ask blinded it for the
    whole run.
  - The poll thread died on a reset when heimdall restarted under it.
  t_rand now fails a run whose poll does not cover it.

The pipeline's delay, from the final runs' poll (222 holds, the box at
load 20 - 640 from other jobs' builds):
- The tap had the held round's first packet at most 8 ms after the poll
  saw heimdall attach the request. The median was 12 - 20 ms before it,
  because the poll is up to 50 ms late. So the delay is under 60 ms.
- Of 207 full looks none ended after heimdall's "over" (SWLOG
  `after_over`).
- The grace of 300 ms is five times that.

The rules test, final (bdd489bc; 20 000 rounds): seeds 12345 and 4242,
plain -O2 and ASan + UBSan, each 124 PASS, 101 mutants caught, no
sanitizer report. Seed 777 fails R3's "R5 busy" case: 6 of 60 noise hops,
against a bound of < 10 % - a binomial flake of 60 trials. R3 owns it.

**The snapshot trace** (2026-12-06). The question: why does sweep mode
publish one-look wide "Carrier" duplicates around strong narrow signals (a
103 kHz wide 430.25 MHz CW in the page worker's capture, 0.1 kHz in
independent mode)? Method: `KRAKEN_SIGCLASS_SNAP_DUMP` dumped every
analysed snapshot with its hop, its packet numbers and the 8091 frequency
change counter at both ends. `snap_check.py` mixed each CW of the scene to
0 Hz and measured its phase per 8091 packet.

Results:
- Every snapshot is 74 contiguous packets of its hop's frequency (I5 holds).
- 12 of 60 had the round counter change inside. All of them belong to tuners
  0 - 3, whose one-hop blocks keep them on their hop in both rounds.
  Tuner 4 has two hops: 0 of 15.
- Those snapshots' first packet stands one packet of time away from the
  rest. The 430.25 MHz CW (706.25 kHz below hop 0's centre) steps by
  exactly 2.094 rad at that border: its rotation over 16384 samples. The
  CWs of hops 1 and 2 turn by whole cycles per packet, so they can't show
  it.
- The analysis of those snapshots, and only of those, found an 82 kHz
  carrier around the 430.25 MHz CW, a 342 kHz one at hop 0's centre and a
  501 kHz one at 434.62 MHz: the 189 kHz and 441 kHz "Carrier" tracks of
  the trace.

The cause is heimdall's hop: it flushes its queue and gates every dongle's
packets from before the settle's end - every channel's samples, also those
of a tuner that does not move. When the hop takes less than a packet, no
flagged packet is sent. The tap then glued the two sides together. The tap
(R2) now starts a tuner's run over when the counter moves, in plans of
more than one round; with one round the counter moves every dwell but
nothing is flushed.

The same 120 s, before the fix (8121307f) and after it (09a2e17c):

| | Before | After |
|---|---|---|
| Snapshots with the counter moving inside | 12 / 60 | 0 / 60 |
| CW phase steps over 0.2 rad | 3 | 0 |
| Wide "Carrier" tracks | 2 (189 kHz, 441 kHz) | 0 |
| Other one-look wide labels ("radar" 312 kHz, "lte" 2.26 MHz) | 2 | 0 |
| Ids published | 43 | 35 |

The rig test that fails before and passes after is t_rand.py's I5: the
counter is the same at both ends of every analysed snapshot (in plans of
more than one round).

The other modes' single capture, checked the same way:
- Independent mode: tuner 0 at 430.956 MHz, tuner 1 retuned 600 <-> 601
  MHz every 100 - 300 ms (393 times in 90 s), then tuner 1's gain
  switched 20 <-> 30 dB as often. Results: 0 phase steps in 20 analysed
  snapshots of tuner 0 (5 more with nothing retuned: 0). No wide
  detection, the same labels. There is no gap there: `set_independent_tuner`
  touches only its own dongle - no flush, no flag, no counter - and that
  tuner's own capture ends at its header frequency's change.
- Coherent mode: a retune changes every channel's frequency, which ends
  the capture (RETUNE). A gain change or a calibration flush brings the
  noise source, which ends it too (NOISE).
- The discrete scanner (coherent / wideband scan): its hop flushes every
  channel and bumps the counter. The flag spans the settle (150 ms by
  default - many packets), so flagged packets go out and end the capture.
  Not covered, from code reading only: a list whose consecutive groups
  share one frequency, scanned with a settle shorter than a packet - the
  same unflagged gap, which the counter would mark.
- Sweep mode with one round: the counter moves every dwell but nothing
  moves, so nothing is flushed - the run goes on.

The other modes unchanged: since the base (d6a0003b) their path differs
only by `sweep::set_busy_gate(false)` (R3) and the snapshot dump, which is
off unless `KRAKEN_SIGCLASS_SNAP_DUMP` is set. `on_packet` also gained two
arguments, which only the sweep capture reads. Coherent mode on the rig
(430.956 MHz, 90 s, two pairs; base receiver + heimdall against bdd489bc
+ its heimdall) gave:
- Snapshots: 54 / 41 against 42 / 44. The period follows the analysis
  time, 85 / 78 ms at a 4 % duty.
- The same signals: the 430.25 MHz carrier, the 430.80 MHz FM's tone
  lines and V.23, and the 431.3 MHz FSK. Its label varies between POCSAG
  and unk_fsk in both.

Not a snapshot defect: the V.23 id churn at 439.4 MHz (tuner 4, which never
stands). Its FM's tone lines (1.2 kHz apart) are separate narrow tracks
in the hop's tracker, which stays steady at about 8 tracks over 12 looks.
The ids churn after it, in the list.

**R10's grid table** (worker R3, 2026-12-06, commit fa1c1d30; the job's
`wR3/out/grid_table_fa1c1d30.txt`). The rig (heimdall on the fake
librtlsdr) with five OFDM signals - 1.536 MHz at 431.5, 3 at 436, 5 at
443, 7.61 at 453 and 10 MHz at 466 MHz, -32 to -24 dBFS -, swept from 428 +
k x 0.239 MHz (k 0 - 7: every signal edge at another place in its hop) to
474 MHz, 5 tuners for 90 s and 1 tuner for 200 s, Signal ID on; a fresh
heimdall and receiver per run. "One label" = ONE track over the signal,
`p` >= 0.5, covering >= 80 % of it; the time from Signal ID on.

| tuners | signal | one track at the end | worst edge error (kHz, lo / hi) | class, `p` over the 8 grids | one label after (s, k 0 - 7) | most tracks at once |
|---|---|---|---|---|---|---|
| 5 | 1.536 MHz | 8 of 8 | +15 / -15 | lte / unk_ofdm 0.34 - 0.77 | 61, 62, 53 (k 2, 5, 7); else p < 0.5 | 1 |
| 5 | 3 MHz | 8 of 8 | -46 / +62 | lte 0.38 - 0.97 | 30 - 55 (k 1, 2: p < 0.5) | 1 |
| 5 | 5 MHz | 8 of 8 | +170 / -48 | lte 0.91 - 0.96 | 47 - 78 | 1 |
| 5 | 7.61 MHz | 8 of 8 | -158 / +122 | lte 0.90 - 0.95 | 22 - 68 | 2 |
| 5 | 10 MHz | 8 of 8 | +19 / +31 | lte 0.88 - 0.93 | 17 - 43 | 3 |
| 1 | 1.536 MHz | 8 of 8 | +15 / -16 | lte / unk_ofdm 0.40 - 0.87 | 88, 85 (k 4, 7); else p < 0.5 | 1 |
| 1 | 3 MHz | 8 of 8 | -46 / +62 | lte 0.42 - 0.97 | 88 - 104 (k 2: p < 0.5) | 1 |
| 1 | 5 MHz | 8 of 8 | +170 / -48 | lte 0.91 - 0.95 | 102 - 117 | 1 |
| 1 | 7.61 MHz | 8 of 8 | -158 / +122 | lte 0.92 - 0.95 | 52 - 137 | 1 |
| 1 | 10 MHz | 8 of 8 | +19 / +31 | lte 0.86 - 0.94 | 74 - 150 | 1 |

The independent-mode reference (a tuner on each signal's centre): unk_ofdm
0.31, lte 0.89, 0.95, 0.97, 0.97. Edge errors are within +-20 kHz except
the three cases under *Limits* (R10): a hop >= 90 % covered limited to
its hop edge (outward), a last piece under 172 kHz missing (inward), and
the 3 MHz signal's straddler bracket. How a 7.61 MHz signal becomes one
label (5 tuners, k 0): 1.1 s one hop (450.950 - 452.862, lte 0.95), 4.7 s
449.038 - 452.862, 10.2 s to 454.775, 22.0 s to 456.688 (the whole
signal, one label, lte 0.92) - one track throughout; k 1: 1.1 s one hop,
11.3 s TWO tracks (451.189 - 453.102 and 455.014 - 456.926: hop 453.1 -
455.0 not looked at yet), 16.9 s still two, 29.5 s one (449.276 -
456.926). The count only ever went down: two or three labels appear only
while a hop between them has not been looked at (5 tuners, up to 29 s),
never after; with 1 tuner the list never held two. Every run's sequence
of list states is in the file. Shown to fail on the build before R3's
rule (fefbd926, k 1, 5 tuners): `wR3/out/gridfail_F0_k1.txt`.
Also on the rig: scene_basic 430 - 464 MHz, 60 s, 5 tuners - the 7.61
MHz OFDM one track (lte 0.81, 454.2028 - 461.7908 for 454.195 - 461.805)
from its first look at 16.9 s, grown hop by hop under one id, never two.

**The orchestrator's own checks of the merged tree** (2026-12-07, commit
5d287198 = heimdall's command + the receiver of four workers + the page +
main's b3c00fd2; clean copies on moved ports, the rig's heimdall on the
fake librtlsdr; no hardware - the KrakenSDR was in use). What they found
on the way is in the contract above: the wide signal that depended on the
grid (R10 "whatever the grid") came from the first of these runs.
- The rules test, 20000 rounds: seeds 12345 and 777, 125 PASS, 0 FAIL each.
- A first user's session through the real page (headless Chromium;
  scene_basic, 430 - 464 MHz, 5 tuners): the first label 1.1 - 2.4 s after
  the mode command, every narrow signal labelled, the 7.61 MHz OFDM ONE
  "LTE" 0.81 - 0.85 over 454.203 - 461.791 (true 454.195 - 461.805); the
  box's note "Slows the sweep: 0.5 s hold per look" shown; paused:
  `hold_ms` 0, heimdall asked for nothing, the note gone, looks go on
  without a hold; a one-round range (430 - 439.5): the same; coherent:
  no `sweep` key, no hold, the note gone; sweep again: the looks resume.
- The hold's price, counted at heimdall (`sweeps`, `look.held_ms`), four
  off / on pairs of 100 s, load 4 - 9:

  | range | sweeps a minute off -> on | slower | held |
  |---|---|---|---|
  | 100 - 1000 MHz (471 steps, 95 rounds) | 46.2 -> 40.5 | 12.4 % | 12.2 % |
  | 430 - 440 MHz (6 steps, 2 rounds) | 2186 -> 1873 | 14.3 % | 14.5 % |

  The sweep loses the time held and nothing beside it (40.5 and 1870 a
  minute expected from the holds alone). Worker R2's 16 - 18 % above was
  measured at load 12 - 45.
- A soak: 20.5 min of sweep mode on scene_wide (100 - 1000 MHz) with a
  zoomed view now and then: held 12.15 % (295 holds), the `sigclass` thread
  3.37 % of a core, RSS 126.8 -> 128.0 (half) -> 128.3 MB, never parked,
  every one of the 471 steps looked at after 553 s, 20 tracks, the largest
  message 7.3 KB. Then 3 min in each other mode: the thread 3.96 %
  (coherent), 3.96 % (independent), 3.84 % (wideband scan), no hold and no
  `sweep` key there; Signal ID off: nothing standing at heimdall; a clean
  exit of both.
- The page worker's suites again on this tree (main's page commit came
  after its runs): `t_sweep` 58 / 58 (desktop), 52 / 52 (phone, DPR 2),
  57 / 57 on real messages; `t_box` 55 / 55 and its `note` mutant caught;
  `t_coh` 6 / 6; `t_session` 13 / 13; `t_real` 77 / 78, 78 / 78, 78 / 78 -
  the one miss "its label stands still" (5 steps of 5 - 8 px in the 3 s
  after the zoom, where the held peak is still finding its level; 0 and 1
  in the other two runs): timing, not a rule. Not repeated: the new page
  on the OLD receiver (`t_old` needs the base build; it passed before
  main's commit, which does not touch the Signal ID code).
- Again after the merge of main (66ea018f: the decoder secrets, licence
  1.1, the compacted CLAUDE files; the tree d5d2ad60, clean rebuilds): the
  rules test 125 PASS; the first-user session as above (the OFDM one "LTE"
  0.89 over 454.205 - 461.792); `t_sweep` 58 / 58 and 52 / 52 (phone),
  `t_box` 55 / 55, `t_coh` 6 / 6, `t_session` 13 / 13, `t_real` 77 / 78 -
  the miss this time "zoomed on its edge": the bracket's left end 0.507 px
  from where the test expected it against a limit of 0.5, the track's `lo`
  having moved by some hundred Hz between the test's reading it and the
  draw (a 1 MHz window): the test's timing again; a 6 min soak (held
  11.96 %, the thread 2.80 %, RSS 126.7 -> 126.9 MB, never parked) and a
  minute in each other mode (4.00 / 4.02 / 3.77 % of a core, no hold).
- **On the KrakenSDR** (dev bench, x86, 5 tuners, 2026-12-07 02:45 NZDT,
  the tree d5d2ad60; a test heimdall on the real librtlsdr, moved ports;
  9 min of dongle time, heimdall's log without a fault):

  | range, gain | first label | held | sweeps a minute off -> on | short / stalled |
  |---|---|---|---|---|
  | 410 - 422 MHz (7 steps, 2 rounds), 29.7 dB | 1.1 s | 14.5 % (30 holds in 101 s) | 1464 -> 1262 (13.8 % slower) | 0 / none |
  | 450 - 503 MHz (28 steps, 6 rounds), 33.8 dB | 2.2 s | 14.5 % (43 holds in 150 s) | 487 -> 415 (14.9 % slower) | 0 / none |

  The known local systems carry their labels: the Tait DMR control channel
  415.6381 MHz "DMR" 1.00 (also 413.729, 414.888, 418.275, 418.513), MPT1327
  416.587 / 417.762 / 417.812 MHz "MPT1327" 0.98 - 0.99, the DMR Tier III
  control channels 455.757 / 456.507 / 457.682 / 457.882 MHz "DMR" 1.00,
  the P25 control channels 498.764 / 498.926 / 499.188 / 499.764 / 500.589
  MHz "P25 Phase 1" 1.00, FLEX on 489.592; every step looked at
  (`looked` = `steps`), back in coherent mode with Signal ID off nothing
  standing at heimdall. Seen there and NOT sweep mode's own: around the
  very strong 415.64 MHz carrier (it saturates the band above it) wide
  low-confidence tracks ("Unknown PSK / QAM" 265 - 340 kHz at 0.29 - 0.35,
  "DMR" 150 kHz) and second tracks beside strong channels come and go from
  look to look - the classifier core on an overdriven band, hidden by the
  50 % limit where the confidence is low; not compared with independent
  mode on the same band.
- Again before the merge into main (2026-12-15; main had moved 215
  commits - the gnss plugin, `kp::Host::calibrating`, page changes
  elsewhere - and merged without a conflict; the tree 484d8cc0, clean
  rebuilds, the rig): the rules test 125 PASS; the first-user session
  (the OFDM one "LTE" 0.81 - 0.82 over 454.203 - 461.82); `t_sweep`
  58 / 58 and 52 / 52 (phone), `t_box` 55 / 55, `t_coh` 6 / 6, `t_session`
  13 / 13, `t_real` 78 / 78; a 6 min soak (held 12.08 %, the thread
  2.35 %, never parked) and a minute in each other mode. No hardware: the
  KrakenSDR was in use.

## 2026-12-22: 2.5× bank expansion, 54 classes, GPU multi-teacher distillation and Wilson thresholds

**Goal:** Improve on the 2026-11-20 shipped `sigclass.model` (3.7 MB, 49
classes, single `192,96` MLP trained on `X1-X3`) while respecting the
2026-11-24 architectural decision to keep the fast pure-ReLU MLP runtime in
`src/sigclass/model.cpp` with **zero C++ runtime changes**.

### Diagnosis of the old MLP's generalization gap

Diagnostics on `Z1n-Z4n` (386k detections) explained why LightGBM beat the
Nov 22 MLP and why every Nov 22 MLP missed `dtv-dvbt-paths`:

1. **Clip memorization**: `192,96` with `wd=1e-4` and no input noise/dropout
   hit `98.9%` train vs `78.3%` val macro recall on View 3 (`+20.6%` gap)
   and `95.5%` vs `84.0%` on View 0 (`+11.5%` gap) because each class only
   had 10–48 bank clips sliced into hundreds of 0.5 s windows.
2. **Feature-group energy imbalance & OOD z-score explosion**: 128-bin
   spectral arrays (`psd`, `env_spec`, `if_spec`) drowned out 8–16-dim
   scalar groups (`meta`, `env_mom`, `if_mom`, `lagprod`, `tf`, `sym`), and
   7–11% of real detections hit `|z| > 10` (up to `55.6` on View 0), causing
   unbounded ReLU extrapolation. Folding `std_floor = 0.05` and subgroup
   scaling `((group_len / 24)^0.30)` directly into `vm["std"]` fixed both
   with zero runtime cost.
3. **Class-weighting distortion & per-batch normalization**: In `Z1n-Z4n`,
   View 3 `none` crossed 100 samples (`n=101`) and got `w=12.31` vs `dvbt`
   (`n=2630`, inflated by merging `dvbt2` + `isdbt`) at `w=0.43` (`29×`
   ratio), while `atsc3` got `2.35×` more weight than `dvbt`. Furthermore,
   `ws = w / w.sum()` normalized loss weights per mini-batch instead of
   globally.
4. **Wideband public false-track bug in `thresholds.py`**: Wideband
   `2.4–2.5 MS/s` public trunked recordings with `< 5` expected rows (e.g.
   `p25p1/gophertrunk__mmr-s9-1`, `mixed/er-imagery__gt764_2500ksps`) were
   tagged `site="single"` by `eval_real.py`, causing `thresholds.py` to
   treat unlabelled real P25 channels (`p=1.00`) as false tracks and lock
   `p25p1`/`p25p2` to `min_p = 1.01`. Also, the 1-outlier veto
   (`max(wrong_p) + 0.01`) allowed a single noisy Half-A recording to lock
   out high-precision classes like `ism_ook`.

### Changes made (tools & data only; zero C++ changes)

- **Class table (`tools/sigclass/classes.json`)**: Appended 8 new entries
  after `none` (preserving indices `0..50` so `Z1n-Z4n` remain 100%
  compatible): `m17`, `inmarsat_c`, `inmarsat_aero`, `beacon121`, and `gnss`
  (with `gnss_gps_l1`, `gnss_beidou_b1i`, `gnss_glonass_l1of` merged into
  `gnss`), updated ITU `rf_hz` / exclusive `bands` (`beacon121` in
  117.975–137 MHz; `gnss` in 960–1215 MHz and 1559–1610 MHz), and wired
  `cw` (`plugin: "morse"`, `demod: "CW"`) and `ssb` (`demod: "USB"`).
  Updated `DEV_TOL` in `scenes.py`, `NO_CARRIER`/`DEV` in `eval_real.py`,
  and `--exclude-view-classes` in `train.py`.
- **2.5× synthetic clip bank expansion (`tools/sigclass/bank.py`,
  `synth.py`)**: Preserved all original clips `000..N-1` and generated
  2,943 new clips (0 failures) into
  `/home/carl/krakensdr_iq_library/_synthetic_training/bank/` (**4,821 clips**
  across 58 classes, 107 GB). Added plugin recipes for `m17_gen.py`,
  `inmc_gen.py`, `aero_gen.py`, `beacon121_gen.py`, `gnss_gen.cpp`, and
  `morse_gen.py` (`cw`), plus `synth.py` variants `sonde_dfm` (DFM09/17),
  `sonde_m10` (M10 / RS41 drift), and sparse short-burst `ism_ook3` /
  `ism_fsk3`.
- **Generation-W datasets (`ds/W1.npz .. W3.npz`, test `WT.npz`)**: Composed
  66,000 fresh 0.5 s scenes from the 4,821-clip bank (`W1` 24k, `W2` 24k,
  `W3` 12k focused on new + wideband + high-confusion classes, `WT` 6k test)
  yielding 378,084 new detections + 37,849 `WT` test detections. Combined
  with `Z1n,Z2n,Z3,Z4n` (clip-disjoint via `split_of()`), training used
  **764,145 detections**.
- **Improved pure-numpy trainer (`tools/sigclass/train.py`)**: Added
  `--group-balance`, `--std-floor`, global mean weight normalization,
  `--max-weight`, `--cap-small-none`, `--warmup`, `--grad-clip`,
  `--in-noise`, `--in-drop`, `--group-drop`, `--mixup` (auto-disabled on
  View 3 to preserve 1-bin OFDM cyclic-prefix peaks), `--swa-frac`,
  composite val checkpointing, post-hoc `--fit-bias` folded into `b[-1]`,
  `float32` dtype preservation in forward/backward/Adam (`gradcheck` passes:
  `conv 2.22e-08`, `MLP 3.60e-08`), and optional `--kd-views` sklearn OOF
  HGB distillation.
- **GPU multi-teacher OOF distillation (`tools/sigclass/distill.py`)**:
  Trained three clip-grouped 3-fold OOF teachers per view strictly on the
  synthetic training split (`sp == 0`):
  - **Teacher A**: LightGBM (`LGBMClassifier`) on the 1,086 DSP features
  - **Teacher B**: GPU Deep Residual MLP (`LayerNorm + SiLU + 3 ResBlocks`)
    on the 1,086 DSP features
  - **Teacher C**: GPU Hybrid `Conv1D(Q) + ResNet(X)` fusing the 2,048-dim
    quantized sequence `Q` with `X` (beat Teacher B on 3 of 4 views)
  Blended their temperature-calibrated OOF distributions on synthetic val
  NLL (`WT` teacher blend: `v0 0.933`, `v1 0.946`, `v2 0.938`, `v3 0.906`)
  and distilled the blend (`alpha = 0.65`, `0.70` on View 3, `T = 2.0`)
  into exact C++-compatible pure-ReLU Format 3/4 students.
- **Threshold fitting (`tools/sigclass/thresholds.py`)**: Fixed wideband
  public multi-channel `false_tracks` (`mixed/` or `rate >= 2e6` skipped
  under `--real-group confirmed`) and added `--real-mode wilson` (one-sided
  90% Wilson LCB `>= 0.84`, empirical precision `>= 0.93`, `n >= 10` on
  Half A, keeping 0-wrong behaviour for small counts).

### Results (2026-12-22)

All candidate models were evaluated strictly with zero real recordings in
training; Half B of public confirmed (`n=173`) and all own native captures
(`n=160` known) remained untouched test data. Staged in
`/home/carl/krakensdr_iq_library/_synthetic_training/models/candidates_2026-12-22_distilled/`.

| Metric | Old shipped (2026-11-20, 49c, 3.7 MB, Fmt 3) | Non-distilled `WZ_ens3_384` (54c, 24.2 MB, Fmt 4) | **New shipped `WZ_distill_single_384_wilson`** (54c, **8.07 MB**, Fmt 3) | `WZ_distill_ens3_192_wilson` (54c, 11.4 MB, Fmt 4) | `WZ_distill_ens3_384_wilson` (54c, 24.2 MB, Fmt 4) |
|---|---:|---:|---:|---:|---:|
| Disjoint synth test `WT` (54 cls) | *(0.866 on `ZTn`)* | `0.9063` | **`0.9100`** | `0.9063` | `0.9087` |
| 500-cap synth regression (`1536` sigs) | `0.6693` / `153` FL | `0.6797` / `144` FL | `0.6699` / **`134` FL** | `0.6686` / `138` FL | `0.6725` / `139` FL |
| Debug playback (28 entries, strict) | `28 / 28` | `28 / 28` (`dvbt` 0.89) | **`28 / 28`** (`dvbt` **0.93**) | `28 / 28` (`dvbt` 0.84) | `28 / 28` (`dvbt` 0.75) |
| Own native old-144 top-1 | `126 (87.5%)` | `123 (85.4%)` | **`126 (87.5%)`** | `123 (85.4%)` | `126 (87.5%)` |
| Own native all (`160`) sure (`GNSS 4/4`, `inmc 5/5`) | `118 / 1 (0.99)` *(old 49c)* | `127 / 3 (0.98)` | `133 / 5 (0.96)` | `129 / 4 (0.97)` | `133 / 5 (0.96)` |
| Public confirmed (`340`) top-1 | `199/336 (59.2%)` | `267 (78.5%)` | **`279 (82.1%)`** | `279 (82.1%)` | `281 (82.6%)` |
| — Confirmed sure right / wrong | `72 / 0 (1.00)` | `108 / 1 (0.99)` | **`158 / 4 (0.98)`** | `171 / 6 (0.97)` | `171 / 3 (0.98)` |
| — Non-ISM (`100`) / `ism_fsk` (`94`) / `ism_ook` (`146`) | `72 / 33 / 94` | `78 / 78 / 111` | **`80 / 79 / 120`** | `80 / 80 / 119` | `80 / 80 / 121` |
| Held-out Half B (`173`) top-1 | `97/171 (56.7%)` | `136 (78.6%)` | **`145 (83.8%)`** | `144 (83.2%)` | `147 (85.0%)` |
| — Half B sure (prec, share) | `35 / 0 (1.00, 20%)` | `54 / 1 (0.98, 32%)` | **`80 / 2 (0.98, 47%)`** | `87 / 4 (0.96, 53%)` | `86 / 2 (0.98, 51%)` |
| `--selfcheck` & C++ `forward` parity | `10 / 10` | `10 / 10`, `2.25e-7` | **`10 / 10`, `2.24e-7`** | `10 / 10`, `1.82e-7` | `10 / 10`, `1.41e-7` |
| Unloaded `bench` (32-sig capture) | `71.1 ms` (`0.034 ms/sig`) | `76.2 ms (+7.1%)` | **`72.1 ms (+1.4%)`** | `72.9 ms (+2.6%)` | `76.2 ms (+7.1%)` |

**Shipped decision (2026-12-22):** `WZ_distill_single_384_wilson.model`
(8.07 MB, Format 3, single `384,192` pure-ReLU MLP per view) replaced
`kraken_doa_v2/sigclass.model` — achieving the highest disjoint synthetic
accuracy (`0.9100`), highest `dtv-dvbt-paths` playback confidence (`0.93`,
`28/28`), lowest 500-cap synthetic false labels (`134`), matching the old
model's 49-class own-native top-1 (`126/144`) while adding 5 new classes
(`GNSS 4/4`, `inmarsat_c 5/5` resolved / `3/3` confirmed) and lifting
public confirmed accuracy from `59.2%` to `82.1%` (`Half B` sure `35/0 ->
80/2`, `0.98` precision, `47%` share) at only `+1.4%` total look latency.

## 2026-12-23: Format 5 C++ runtime (`z_clip`, `fp16`/`int8`, Pre-LN SiLU Residual MLP)

Upgraded `src/sigclass/model.cpp` and `tools/sigclass/model_io.py` to
**Format 5** (100% backward-compatible with Formats 1–4, pure C++20 stdlib),
adding input z-score clamping (`z_clip`), `fp16` and per-row symmetric
`int8` weight quantization, LayerNorm, SiLU, and residual skip connections.
Reusing the cached 4-view multi-teacher OOF blends (`distill.py --student
resnet256 --quant int8 --z-clip 10`), distilled Pre-LN SiLU `ResNet-MLP`
students (`depth=2`, `z_clip=10`) and benchmarked them against the Format 3
baseline and quantized Format 5 MLPs (all Wilson-calibrated on Half A of
public confirmed):

| Model | Fmt / Quant | Size | 32-sig NN (`mod_ms`) | Disjoint `WT` | 500-cap Syn Reg (`top1` / `drawn`) | 28-entry Playback | Own Native (169) | Public Confirmed (340) | Held-out Half B (173) | Probe / Open |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Format 3 `single_384` (2026-12-22) | 3 / `fp32` | 7.69 MB | 2.33 ms | 0.9167 | 0.6699 / 0.6530 (134 FL) | 28/28 (`dvbt=0.93`) | 139/169 (82.2%) | 279/340 (82.1%), `158/4 (0.98)` | 145/173 (83.8%), `80/2 (0.98, 47%)` | 17/38 / 37/50 |
| `s384_int8_zc10` | 5 / `int8` + `zc10` | 2.02 MB | 1.65 ms | 0.9159 | 0.6699 / 0.6530 (137 FL) | 28/28 (`dvbt=0.92`) | 139/169 (82.2%) | 279/340 (82.1%), `157/5 (0.97)` | 145/173 (83.8%), `80/2 (0.98, 47%)` | 17/38 / 37/50 |
| `e384_int8_zc10` (3× plain MLP) | 5 / `int8` + `zc10` | 6.04 MB | 4.54 ms | 0.9156 | 0.6725 / 0.6536 (139 FL) | 28/28 (`dvbt=0.75`) | 139/169 (82.2%) | 281/340 (82.6%), `171/3 (0.98)` | **147/173 (85.0%)**, `86/2 (0.98, 51%)` | **20/38** / **37/50** |
| **`fmt5_res256_d2_int8_wilson` (shipped)** | **5 / `int8` ResNet** | **2.27 MB** | **1.88 ms** | 0.9178 | 0.6777 / **0.6706** (139 FL) | **28/28 (`dvbt=0.97`)** | **139/169 (82.2%)** | **283/340 (83.2%)**, **`184/3 (0.98)`** | 145/173 (83.8%), **`92/2 (0.98, 54%)`** | 19/38 (`nr 2/2`) / 35/50 |
| `fmt5_res256_d2_ens3_int8_wilson` (3× ResNet) | 5 / `int8` 3× ResNet | 6.79 MB | 5.84 ms | **0.9194** | **0.6823** / 0.6686 (141 FL) | 28/28 (`dvbt=0.84`) | 139/169 (82.2%) | 275/340 (80.9%), `183/7 (0.96)` | 144/173 (83.2%), `91/5 (0.95, 55%)` | 19/38 / 35/50 |

**Shipped decision (2026-12-23):** Deployed `fmt5_res256_d2_int8_wilson.model`
(**2.27 MB**, Format 5, single `width=256, depth=2` Pre-LN SiLU ResNet-MLP
with per-row `int8` weights and `z_clip=10`) as `kraken_doa_v2/sigclass.model`.
Compared with the 2026-12-22 Format 3 model (`7.69 MB`), it is **3.4× smaller**
and **1.24× faster** (`1.88 ms` vs `2.33 ms` NN time on the 32-signal capture)
while improving public confirmed (`279 -> 283 / 340`, `sure 158/4 -> 184/3`),
held-out Half B sure yield (`80/2, 47% -> 92/2, 54%` at `0.98` precision),
500-cap synthetic `drawn_ok` (`0.6530 -> 0.6706`), and `28/28` playback
(`dvbt 0.93 -> 0.97`). Per-row `int8` quantization showed `0.0000` disjoint
`WT` loss on both `ResNet-256` and `ResNet-384` while cutting model size 3.8×
and speeding up C++ inference ~1.5×.

### Targeted synthetic gap fixes & `Conv1D(Q)` A/B (`W4`, 2026-12-23)

Auditing the remaining real-recording misses of `fmt5_res256_d2_int8_wilson`
uncovered specific synthetic generator bugs and coverage gaps:

- **`radiosonde` (`7/14 -> 11/14`)**: `gen_sonde_dfm` in `synth.py` ran at
  `5000` half-bits/s instead of the real Graw DFM-06/09/17 rate of `2500`
  half-bits/s (`1250` bit/s Manchester), causing all 4 real DFM captures to
  misclassify as `pocsag`/`unk_fsk`. Fixed `gen_sonde_dfm` and added
  `gen_sonde_imet4` (1200 Bd Bell 202 AFSK FM) and `gen_sonde_imet54`
  (wide-deviation View-1 iMet-54 / Meisei MTS-01).
- **`unk_pulse` / `ism_ook` / `ism_fsk`**: Replaced the 16 `unk_pulse`
  `coded` clips (which generated bare OOK keyfob pulse trains overlapping
  `rtl_433` remotes) with phase-coded Barker/PN radar pulses, filtered all
  2,399 buggy old rows from `W1..Z4n`, and added `ism_ook4` (sparse
  single/double-frame OOK) and `ism_fsk4` (wideband 120–480 kHz ISM FSK,
  fixing `elster` 422 kHz and `m-bus` 270 kHz).
- **`lte` (`3/7 -> 6/7` probe)**: Added `rc_lte_offcenter` with `--lte_off`
  up to `±7.5 MHz` for 10/20 MHz carriers (so LTE is learned from CRS +
  15 kHz cyclic prefix even when PSS/SSS falls outside the 2.4 MHz window)
  plus extra 1.4 MHz (6-RB) clips.
- **`lora`, `inmarsat_aero`, `aprs`, `vdl2`, `am_voice`, `ssb`**: Expanded
  bank to **5,483 clips** (0 failures) with wideband sparse 250/500 kHz
  LoRa, focused Classic Aero modes (`c8400`, `p10500`, `p600`, `p1200`),
  wide-dev/Doppler APRS (enabled in View 1), sparse VDL2, and paused
  `am_air` / `ssb_real`; generated `W4.npz` (20,000 targeted scenes, 91,068
  detections).
- **Physical bandwidth-to-view gate (`distill.py`)**: Automatically excludes
  non-generic classes whose `classes.json` `bw_hz` is `<= 43.2 kHz` from
  View 2 and `<= 216 kHz` from View 3, preventing narrowband fragments from
  leaking into wideband views (lifted View 3 student val `0.8814 -> 0.9012`).
- **`Conv1D(Q) + ResNet-256` A/B**: Verified Format 5 `Conv1D(Q, K=24, L=16,
  pools=2) + ResNet-256 (int8)` C++/Python parity (`max_diff = 2.60e-7`,
  `2.33 MB`). It reached `83/100` non-ISM confirmed (`lora 3/4`), but
  dropped `ism_ook` to `109/146` (`272/340` overall) because `Q` is noisy on
  non-synchronous OOK; pure-DSP `ResNet-256` stays the winner.

**Updated shipped model (`w4_final_res256_d2_int8_wilson`, `2.27 MB`,
Format 5, `1.79 ms` NN / `78.1 ms` total on 32-sig capture):**
- **Public confirmed (`340`)**: **`283/340 (83.2%)`**, `sure 177/3 (0.98)`;
  **non-ISM confirmed `77 -> 82 / 100` (`+5`)** (`radiosonde 11/14`, all 4
  DFM `0.96–0.99`; `flex 1/1`; `ism_fsk 81/94`; `ism_ook 120/146`).
- **Held-out Half B (`173`)**: `144/173 (83.2%)`, `sure 85/2 (0.98 prec,
  50% share)`.
- **Probe (`38`) / Unconfirmed (`39`) / Own Native (`169`)**: Probe **`20/38`
  (`53%`, `lte 6/7`)**, Unconfirmed **`12/39`** (`inmarsat_aero 2/8`), Own
  Native **`139/169`** (`134` shown correct vs `131`).
- **Checks**: `--selfcheck 10/10`, `sigclass_tool selftest` PASS, 28-entry
  playback **`28/28`** (`dvbt=0.83`), 500-cap synthetic regression `0.6712 /
  0.6608` with **`136` FL** (down from `139`).

### Tracker SNR-weighting & Open-Set OOD Gate (2026-12-23)

Added inference-only tracker calibration in `include/sigclass/sigclass.hpp`,
`src/sigclass/model.cpp`, `src/sigclass/analyzer.cpp`, and
`src/sigclass/tracker.cpp` (zero retraining, zero model format change,
`Model::predict()` probabilities bit-exact at `3.41e-7` vs `model_io.py`):

- **SNR-weighted log-opinion pooling (`TrackerConfig::snr_weight = true`)**:
  Each look's weight ramps linearly from `snr_min_w = 0.25` (`<= 0 dB`) to
  `1.0` (`>= 20 dB`), staying `1.0` for `fills_band` detections (which have
  no visible noise floor and report `~0 dB`). Accumulates weighted log-probs,
  linear probs, per-snapshot entropy, and excess energy with effective window
  cap `1 / alpha = 10` full-SNR looks (reduces identically to the legacy
  unweighted mean + EWMA when `w = 1`). Ablation showed SNR-weighted
  log-opinion pooling (`linear_pool = false`) strictly outperforms linear
  pooling on playback (`28/28` vs `27/28`), 500-cap synthetic (`0.6738` vs
  `0.6693`), and real `shown_ok`.
- **Open-set OOD confidence gate**: `Model::predict(..., float* excess_energy)`
  optionally returns pre-mask class-count-invariant excess free energy
  `E_excess = T * log((1/C) * sum_c exp(z_c / T))` (averaged over ensemble
  members). In `Tracker::update()`, tracks with high cross-snapshot
  disagreement (`JS = H(p_arith) - mean(H(p_t)) > 0.35 nats`, slope `0.85`,
  for `>= 2` classified looks) or low excess free energy (`E_excess < 2.05`,
  slope `0.45`) are damped via monotonic uniform mixing
  `p_out = (1 - damp) * p + damp / C` (`damp <= 0.34`), preserving `argmax`
  while demoting overconfident OOD tracks below `min_confidence`.
- **CLI ablation flags & tests (`tools/sigclass_tool.cpp`)**: Added
  `--snr-weight`, `--linear-pool`, `--ood-gate`, `--ood-energy`, `--ood-js`,
  and `--ood-damp`, plus unit tests in `selftest`.

**A/B benchmark on deployed `kraken_doa_v2/sigclass.model`:**

| Metric | Baseline Tracker | SNR-Weighted + OOD Gate | Delta |
|---|---:|---:|---:|
| Open-set pass (`48` detected / `50` scored) | `32/48` (67%), `15` sure wrong | **`37/48` (77%)**, **`11` sure wrong** | **+5 (+10 pp), -4 sure wrong** |
| Own Native (`169` scored) | `139/169` (82.2%), `134` shown, `131/8` sure | **`140/169` (82.8%)**, `134` shown, `131/8` sure | **+1 top-1, 0 sure loss** |
| Public Confirmed (`340` scored) | `283/340` (83.2%), `177/3 (0.98)` sure | **`284/340` (83.5%)**, `174/3 (0.98)` sure | **+1 top-1, 0.98 prec** |
| Held-out Half B (`173` scored) | `144/173` (83.2%), `85/2 (0.98)` | `144/173` (83.2%), `83/2 (0.98)` | Matched top-1 & prec |
| 500-cap Synthetic Regression | `0.6712` top-1, `136` FL | **`0.6738` top-1**, **`134` FL** | **+4 signals, -2 FL** |
| 28-entry Playback / `--selfcheck` / `selftest` | `28/28` / `10/10` / PASS | **`28/28`** (`dvbt=0.83`) / **`10/10`** / **PASS** | All green |

### Detector Hump Filter, Bit-Exact `features.cpp` Speedup & Format 5 `OOD1` Mahalanobis Gate (2026-12-24)

Implemented the top 3 highest-ROI follow-up improvements with zero model retraining:

1. **Spurious ultra-wide weak burst hump filter (`detector.cpp`, `Config::drop_weak_wide_burst = true`)**:
   - Drops non-band-filling burst candidates with `bw_hz >= 500 kHz` and `snr_db < 0 dB` (wideband noise-floor ripples that previously swallowed or matched weak narrowband channels, e.g. L-band Inmarsat-C/Aero).
   - Recovers **`+6` native `inmarsat_c` (`5/12 -> 11/12`, `15/16` across tiers)** and **`+2` unconfirmed `inmarsat_aero` (`2/8 -> 4/8`)** while improving 500-cap synthetic top-1 (`0.6738 -> 0.6745`).
2. **Bit-exact `features.cpp` speedup (`sc_util.hpp`, `features.cpp`)**:
   - **Linearity of IFFT (`feat.acf_frame`, `-26%`)**: Accumulates `|FFT|^2` across all 6 segments and executes **3** inverse 4096-pt FFTs instead of **18**.
   - **Unordered PFFFT overlap-save (`feat.sym_filter`, `-32%`)**: Replaces time-domain FIR convolution with 1024-pt `pffft_transform` + `pffft_zconvolve_accumulate`.
   - **Fused segment-only `sq_quad` (`-44%`) & `lagprod` (`-45%`)** + **hoisted Welch loops (`feat.psd`, `-39%`)**: Eliminates full-`N` intermediate `pw` passes and per-segment window/zeroing overhead.
   - Cuts `features.cpp` wall time by **`-23%`** (`39.7 -> 30.5 ms`) and total snapshot latency by **`-17%`** (`62.1 -> 51.8 ms`) on a 23-signal capture with `<= 8.6e-6` spectral/ACF numerical parity.
3. **Penultimate-layer Diagonal Mahalanobis OOD gate (Format 5 optional `"OOD1"` trailer)**:
   - Extended Format 5 (`model.cpp`, `model_io.py`, `distill.py`) with a 100% backward-compatible optional `"OOD1"` trailer storing per-view penultimate `f32 inv_var[H]` and `f16 mu[K * H]` prototypes (`+43.1 KB` total in `kraken_doa_v2/sigclass.model`, `2.423 MB`; C++/Python parity `probs 3.51e-7`, `ood_dist 4.77e-7`).
   - Prototypes fit strictly on synthetic data (`W1..W4 + WT`, covering 31/32 `v0`, 17/17 `v1`, 10/10 `v2`, 20/20 `v3` non-generic classes; `ID_OK p95 = 1.515`).
   - Wired into `Model::predict(..., float* ood_dist)`, `Analyzer`, and `Tracker` (`ood_maha_thresh = 1.55`, `ood_maha_slope = 0.65`, monotonic damping `<= 0.34`), demoting distant OOD signals (`cdma2000 0.86 -> 0.65`, `tetrapol 0.86 -> 0.57`) without altering `argmax`.

**End-to-end A/B benchmark (`5d0164cb` -> 2026-12-24):**

| Benchmark | Previous (`5d0164cb`) | New (Items 1 + 2 + 3) | Delta |
|---|---:|---:|---:|
| **Own Native (`169` scored)** | `140/169` (82.8%), `134` shown, `131/8` sure | **`147/169` (87.0%)**, **`135` shown**, **`132/5` sure (0.96)** | **+7 top-1 (+4.2 pp), -3 sure wrong** |
| **Open-set (`48` det / `50` scored)** | `37/48` (77%), `11` sure wrong | **`39/48` (81%)**, **`9` sure wrong** | **+2 (+4 pp), -2 sure wrong** |
| **Unconfirmed (`39` scored)** | `12/39`, `8/3` sure (0.73) | **`14/39`**, **`9/2` sure (0.82)** | **+2 top-1, +9 pp sure prec** |
| **Probe (`38` scored)** | `19/38` (`lte 5/7`) | **`20/38`** (**`lte 6/7`**) | **+1 top-1** |
| **Public Confirmed (`340` scored)** | `284/340` (83.5%), `174/3` (0.98) | `283/340` (83.2%), `173/3` (**0.98**) | Matched prec (`Half B 49%` share) |
| **500-cap Synthetic Regression** | `0.6738` top-1, `134` FL | **`0.6745` top-1**, **`124` FL** | **+1 signal, -10 FL** |
| **28-entry Playback / `--selfcheck` / `selftest`** | `28/28` / `10/10` / PASS | **`28/28`** (`dvbt=0.83`) / **`10/10`** / **PASS** | All green |
