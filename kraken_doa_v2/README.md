# Heimdall DoA Client (`kraken_doa`)

A real-time **FFT viewer, FM receiver, and MUSIC direction-finding (DoA) processor**
for coherent multi-channel RTL-SDR arrays (KrakenSDR-class hardware). It connects to
a running **Heimdall server**, receives phase-synchronized IQ from all antenna
channels, and serves a browser UI (`kraken_doa.html`) for spectrum visualization,
audio, beamforming, scanning, and bearing estimation.

```
  RTL-SDR array ──► Heimdall server ──TCP──► kraken_doa (this app) ──WSS──► Browser UI
                    (coherent IQ)    8091/8092                       8080
```

This client does the signal processing (decimation, FFT, FM demod, MUSIC, beamforming)
and pushes results to the browser. The Heimdall server owns the radios and the
phase/lag calibration; this client never touches the hardware directly — it asks the
server to retune/regain over a control socket.

---

## How it connects to Heimdall

The client opens **two TCP connections** to the Heimdall server (default `localhost`):

### Data socket — port `8091` (IQ stream, server → client)
`data_receiver_thread` (`src/networking/data_receiver.cpp`) connects, then reads a
continuous stream of length-framed packets. Each packet is:

```
[ 32-byte base header ] [ 8 bytes × N channels metadata ] [ 2 × N × samples uint8 IQ ]
```

Base header (big-endian), magic `0x4D434851` = `'MCHQ'`:

| field | meaning |
|-------|---------|
| `magic` | frame sync `'MCHQ'` |
| `channels` | number of antenna channels (5) |
| `samples_per_channel` | IQ samples in this packet |
| `phase_compensation_state` | server calibration state |
| `noise_source_active` | cal noise injection flag |
| `frequency_change_counter` | bumps on every retune (used to drop stale data) |
| `current_group_index` / `retuning_in_progress` | retune coordination |

Per-channel metadata carries each channel's `frequency_hz` and `gain_db`. IQ samples
are interleaved `uint8` I/Q pairs, converted to `complex<float>` by
`IQConverter::convert_uint8_to_complex_float()` (compiler-auto-vectorized, DC
correction on). The socket uses a 500 ms `SO_RCVTIMEO` so shutdown stays responsive;
if the connection drops it retries every second and flushes any partial packet.

### Control socket — port `8092` (commands, client → server)
`send_control_command()` lazily opens a second socket and sends **newline-free JSON**,
one command per write (a mutex serializes concurrent senders). Browser actions that
need the radio to change are translated here, e.g.:

```json
{"set_frequency":{"frequency":100000000,"channel":0}}
{"set_gain":{"gain":49.6,"channel":0}}
{"set_wideband_mode":{"enable":true}}
```

If a send fails the socket is dropped and reopened on the next command.

### Browser socket — port `8080` (HTTPS / WSS)
`web_server_main()` (uWebSockets) serves `kraken_doa.html` over **HTTPS**
(`server.crt`/`server.key`, signed by the receiver's own CA `krakensdr-ca.crt`:
install it once per device - [HTTPS certificate](../README.md#https-certificate)) — HTTPS is required because the Web
Audio API needs a secure context. Open `https://<host>:8080`.
A plain-HTTP companion endpoint runs on `8081` (`DOA_value.html`, for the Android app).

The browser receives **binary** frames tagged by a leading `uint32` type:

| type | payload | rate |
|------|---------|------|
| `0` | FFT spectrum (compressed min/max envelope + metadata) | ~50 ms |
| `1` | Opus-encoded FM audio (48 kHz, 40 ms packets) | ~40 ms |
| `3` | per-decimator MUSIC DoA spectrum (+ elevation for 3D arrays) | ~200 ms |
| `9` | bearing spectrum: a bearing + confidence per point of the main spectrum view (`BIN_DOA:1`, pages that sent `BIN_DOA_VIEW:1`) | ~50 ms |

plus periodic JSON system status, and `{"sync_cmd":...}` echoes so multiple open
browsers stay in sync. The browser sends back short text commands (`FREQ:100.5`,
`GAIN:40`, `DOA:1`, `UI:KEY:value`, …) handled in `src/control_handler.cpp`.

---

## Sidebar features

The left sidebar groups all controls in boxes. The **menu** button (three lines) at the left of the
top bar hides the whole sidebar and brings it back (remembered in the browser),
giving its room to the spectrum. Click a box's header to collapse or
open it. To move a box, drag it by its header to a new place (with a mouse just
drag; on a touch screen hold the header for a moment until the box lifts, then
drag - a quick swipe still scrolls the sidebar; Esc cancels). While you drag,
every box shows only its header, so the whole list fits; the sidebar scrolls when
you reach its top or bottom edge. The order and the collapsed boxes are
remembered in the browser (also over a
restart). **Collapse all / Open all / Order** at the bottom of the sidebar act on
every box. Explanations are behind the **?** icons and tooltips. Tooltips show when the
mouse rests on a control or the keyboard moves to it; on a touch screen tap the **?** button
at the right of the top bar (help mode), then tap any control to see what it does instead of
working it (tap the **?** again, an empty spot or Esc to leave) - or press and hold a button
for a moment.
Dialogs and the phone's sidebar drawer have the same **?** in their headers. Top bar (always visible), left
to right: the **center-frequency dial**; **Gain** (the amplifier-triangle icon, then the gain bar);
**Audio** (the speaker button: blue while the audio is on, a crossed speaker while it is off; then
the volume bar) - the two bars show their value inside and fill up to it: drag in the box, or turn
the mouse wheel over it (one gain step, or 5 % volume, per notch); **Step** (the icon of two marks with
a double arrow, the tuning step); **Mode** (the ring-of-dots icon, the operating mode); the **Bias
tee** button (with the KrakenSDR Wideband the **mixer**, a circle with a cross, follows the dial). The bar has no captions - each control's name shows when the mouse rests on it or
on its icon, or in help mode. On a phone Gain, Audio and Step are rows with their names in the
sidebar drawer's Tuner & Audio box. At the right the status chips (calibration - with the cooldown
countdown -, connection, and the scanner while one runs) above the live hardware
stats. The antenna whose signal the spectrum shows is chosen on the spectrum's
header. The rail at the right edge opens and closes the panels: **DoA & Map**
(the right-hand pane with its MUSIC DoA / Map / Both tabs - hidden, MUSIC DoA
is hidden too and the spectrum takes the room; drag the pane's left edge to
make it wider or narrower, double-click it for the default width - the DoA
plots grow with it), **Decoders**,
**Transcription**, **Bearings** and the **Assistant**. Decoders,
Transcription and Bearings share the panel under the waterfall, which shows one of them at
a time: the decoders - a tab for each decoder in use (a VFO runs it, or it
has data to show) and **All decoders**, a filterable list of every installed
one -, the transcripts by themselves, or the bearing history (see the table). **Drive** at the foot of the rail (on a phone: in
the drawer's Panels box; or the address `#drive`) switches the page to drive mode for
direction finding from a vehicle: the map full-window, following the vehicle, the
selected VFO's bearing in large digits with an arrow from the vehicle's front, the
level and the confidence, and big buttons - previous / next VFO, audio, Follow, reset
bearings, zoom, layers, a Day / Night look for these controls, Exit (or Esc). It keeps
the screen awake and gives the page back as it was (`docs/dev/drive-mode.md`).

| Section | What it does |
|---------|--------------|
| **Decimators** | Add/remove **virtual decimators**. Each is an independent tuned "receiver" with its own frequency offset, bandwidth, and demod mode — run a narrowband DoA search on one while FM audio plays from another. |
| **MUSIC DoA** | Toggle DoA; pick array **topology** (UCA / ULA / Custom with per-element X/Y/Z positions → 3D arrays unlock an elevation spectrum); set **radius/spacing**; **FB averaging** (ULA only) to decorrelate coherent multipath; an **Averaging** slider (exponential covariance smoothing across updates) for steadier bearings on weak signals; **Signal Sources** 1–4 or **Auto** (per-frame eigenvalue estimate); and tune **snapshots** and **snapshot length**. Bearings are read out with sub-degree precision via parabolic peak interpolation on the fixed 1° grid. |
| **Bearing colours** (in MUSIC DoA) | Colours the whole spectrum and waterfall by the **direction each signal comes from** - no VFO needed: signals from one direction share a colour, a short burst or a hopper shows where it came from, an interferer stands out. Every point is drawn in its bearing's colour - the trace line itself, the area under it and the waterfall (the noise between signals too, as a random mix); the colour ring (on the spectrum, in the sidebar and around the DoA plots) is the legend; hover for the number. The colour is the bearing a VFO's MUSIC would show there. Uses the MUSIC DoA's array settings; coherent mode only, paused while heimdall calibrates. Costs receiver CPU while on (see `docs/dev/bearing-spectrum.md`). |
| **Beamforming / Diversity** | Coherently combine all channels for ~7 dB SNR gain. Modes: **Delay-and-Sum**, **Freq-Domain DAS**, **MVDR** (adaptive null-steering, with regularization + condition number), and **Selection Diversity** (pick best-SNR channel, anti-multipath). Auto-steers to the DoA bearing or use **manual steering**. Shows live steering angle, confidence, and SNR boost. |
| **Wideband Mode** | Spread all tuners across the full 2.4 MHz for wide spectrum viewing (DoA disabled). Drag the spectrum to retune. Required for the discrete Scanner. |
| **Display** | FFT **size** (1024–65536): bigger = finer detail when zoomed in, more CPU. Spectrum **averaging** (smoothing) and **edge clip** (trim filter roll-off at band edges). The spectrum is sent at about one point per pixel of the plot (zoomed in: more detail, same data); **Slow link** halves that for a slow connection (per browser). Shows the points sent. |
| **Squelch** | Per-decimator signal-present detection (in each decimator's panel): **FFT Peak** (the strongest FFT bin in the VFO's band vs a dB level, draggable on the spectrum) or, with the VFO's digital decoder on, **Digital** (opens only on frames the decoder confirms - FEC / CRC passed - and stays open 1.5 s after the last; the VFO's DoA is then computed from exactly the confirmed samples, so noise, other signals and interference between the frames never get into the bearing). Gates audio, scanner dwell, the web mapper and the DoA output (a closed squelch freezes the bearing display/logs at the last open frame, beamforming included; DoA is also frozen automatically whenever heimdall runs a calibration). The eigenvalue methods were removed (too hard to set up); saved settings fall back to FFT Peak. |
| **DoA Recording** | The receiver records the DoA results of every VFO with DoA (bearing, confidence, lobe, power, frequency, the station's position and heading) **all the time** in coherent mode (no switch), on its own disk, up to a size limit (500 MB by default; the oldest go first) - the history the Bearings panel shows. The Bearings window's top line (Live): **Rec: Audio** records the audio too; its storage button shows how much is stored of the limit; its gear sets the size limit and **A data point every**: by distance (empty = automatic, 15-60 m driven) or by time (0.1-3600 s; a static location, a typed heading or no position always go by time) - each data point is one row, and the map's heat map is built from the same points, so a replay gives the same heat map. **Export** writes a span (the Bearings graph's, or the last 10 min / hour / day; every VFO or one) to a CSV / SQLite file in the same formats as before (DOA_value.html lines / the Android app's layout); the files (the window's **File** mode) can be downloaded, deleted or played back in the Bearings window and on the map (**Open**). Older pages and scripts can still use LOG_START / LOG_STOP. |
| **Bearings** (the rail) | Every VFO's bearings are kept on the receiver (up to a size limit, 500 MB by default) - also while no page is open. One **timeline**: a **long-term bearing histogram** (minutes to months, zoomable) shows when an intermittent transmitter was on and from where (a **peak line** follows the strongest bearing; coherent mode), the **lobe** beside it is the moment at the playhead. **LIVE** follows the present; a click or drag on the graph moves the playhead into the past (the map draws that moment), the transport plays it (previous / next heard, play, speed, go to a time, **LIVE**); the wheel zooms, Shift + wheel or the time ruler moves earlier / later. **Lanes** per decimator with their frequencies, decoded **IDs** to pick and follow on every frequency, the recorded **audio** heard in step at 1x and **Mark** to select a transmission by ear. **Ranges** (Shift + drag, or the range button on touch) show their **heat map** on the map by itself - at a fixed station the combined bearing of those moments - and offer **Export**. The heat map holds the last **Heatmap Window** minutes (180 by default), live and in the past. **… → Open a recording file…**: this receiver's exports and **archived days** (open, download the .bha, make a CSV, delete) or a file from this computer (the Android app's log or a DoA Recording file, also dropped on the window or the map) open in the same timeline; **Back to live** closes it. The graph shows the **relative bearing** or the **bearing from north** (by the heading recorded, the GPS course, the compass, a fixed heading). |
| **Decoder Logging** | Saves what the decoders report to JSON Lines files on the receiver: a folder per decoder, one file per day (`decoder_logs/adsb/adsb-YYYY-MM-DD.jsonl`; transcripts in `transcripts/`). A finished day stays plain for **Keep** days (7), then gzipped for **Then compressed** days (30; read with `zcat` / `zgrep`), then deleted. Allow it once in ⚙ Setup Settings → Decoder Logging ("Allow logging to disk"), then pick per decoder in its tab: **Logging** **Log** (events, text messages, positions, incidents) or **Log All** (also raw frames and the messages a control channel repeats); voice transcripts by the Transcription panel's **Logging**. Decoders that report positions (ADS-B, AIS ...) have **Positions every** beside it: how often one aircraft's / ship's position is written. |
| **IQ & Audio Recorder** | Records **IQ of every antenna** (coherent mode: the full 2.4 MHz or one VFO's band, as a SigMF collection - see `SIGMF.md`) or the **audio of one or more VFOs** (WAV / Opus), for 10 s .. 24 h or until the drive's reserve; refuses what can't fit. **Open** plays an IQ recording back through the receiver (spectrum, VFOs, decoders, DoA, map); download as one `.sigmf` archive, upload one from elsewhere. |
| **Scanner** | Discrete frequency-list scanner (needs wideband mode). Load/save/new scan files, per-frequency enable, squelch, dwell time; locks onto and reports active frequencies. Start / Next controls. |
| **Continuous Scanner** | Sweeps for active signals automatically — either within the current bandwidth or across a **wideband MHz range** (e.g. 88–108). Adjustable squelch, dwell, and signal-decay; lists tracked signals as they appear. |
| **Saved Frequencies: Scan** | Scans the saved frequencies you tick — one by one, or a whole category (also entries added to it later). The selected VFO goes to each active one with its demod / bandwidth / decoder / gain and is heard while it is (+ Delay). Every frequency in a tuner band is watched at once; coherent mode takes the bands in turn (recalibrating after each retune), independent mode watches a band on every free tuner, wideband mode one band as wide as the tuner spread (~10.8 MHz). Skip, Hold, Squelch, Dwell, Longest stay; "one VFO per active frequency" hears / transcribes everything active in the band at once (the extra VFOs are made and removed by the scan). Coherent, wideband or independent mode. |

**Restart / Shut down** (at the bottom of the sidebar, where the receiver offers
them): restart the software (heimdall + this program; needs `run.sh`, Docker or
`krakensdr.exe`, which start them again), reboot the computer, or power it off so a
Pi can be unplugged safely. A running IQ / audio / DoA recording is finished and the
settings and logs are written first, and every open page shows what is happening
and reconnects by itself after a restart. What the installation can't do is shown
greyed out, and using it says why (Setup Settings → System lists all three);
rebooting / shutting down when this user may not without a password:
`./install-pi-service.sh --power-only` (only the sudo rule for those two commands,
no boot service; `--power-only --uninstall` removes it), then restart the software.
`KRAKEN_NO_POWER=1` hides the buttons, `KRAKEN_POWER=restart` offers only the
software restart; details in `docs/dev/power.md`.

**Bias tee** (the top bar, right of Mode): a switch per open antenna and All, for
the antenna ports' bias tees (DC for active antennas / LNAs - only for antennas that
take it). Two presses on purpose: the button opens the switches. Amber with the count
("2/5") while any is on; heimdall owns and remembers the setting (`ANT_BIAS:<mask>`
-> its control port's `set_antenna_bias_tees`). Hidden with generic RTL-SDRs and on
the Wideband variant; disabled during a debug playback. Needs this program AND
heimdall rebuilt and restarted; details in `docs/dev/bias-tees.md`.

The main area shows the **spectrum + waterfall** (click/drag the tuning bar to set the
listen frequency - it lands on a multiple of the top bar's **Step**, 1 Hz to 100 kHz;
hold Shift while dragging to tune finely, to the Hz; the **View** button on its header
opens the display settings - scale, zoom, waterfall speed, colours, waterfall contrast
(Auto, Min / Max); in Independent mode each tuner pane has its own View button and settings) and
the **MUSIC DoA panel** (compass-style bearing display, one per active decimator).

---

## How the code works

Pipeline (see `src/networking/data_receiver.cpp` for the hot path):

```
TCP 8091 ─► IQ convert (uint8→complex<float>) ─► raw data buffer (bounded, auto-cleanup)
   │
   ├─► decimation_processor_thread ─► per-VFO decimation (mixer + planned FIR cascade, per antenna in parallel)
   │        │
   │        ├─► 8× per-channel FFT workers (pffft, per-channel plans, true parallel) ─► spectrum
   │        ├─► fm_processor_thread ─► FM demod + Opus ─► 48 kHz audio
   │        ├─► doa_processor_thread ─► MUSIC (Eigen) ─► bearings
   │        └─► beamformer (DAS / MVDR / diversity)
   │
   └─► WebSocket server (8080) ─► browser
```

**Threading** (`src/main.cpp` startup order): FFT contexts + beamformer init → data
receiver → decimation processor → 8 FFT workers → FM processor → web server (8080) →
DoA HTTP server (8081) → status monitor. ~23–28 threads total — intentional
oversubscription on 4 cores, since most are I/O-bound.

**Key design choices** (details in `OPTIMIZATION_SUMMARY.md`, `CLAUDE.md`, `docs/dev/`):
- Compiler auto-vectorization for IQ conversion (beats hand-written NEON here).
- Per-VFO decimator: integer decimation only, the cheapest split into stages of 2-8
  (a cost model of the kernels picks it; halfband stages for 2), the mixer folded into
  the first stage where that is cheaper, block FIR stages (4 outputs per NEON pass).
- Per-channel FFT plans: pffft (vendored in `external/pffft`, BSD-style licence,
  NEON) behind `plugins/sdk/kraken_fft.hpp`, the plugins' FFT too - no planning,
  no wisdom file (a `fft_wisdom.dat` from older versions can be deleted).
- Lock-free `moodycamel::ConcurrentQueue` between stages; `mallopt(M_ARENA_MAX,32)`.

### Source layout
```
src/networking/   tcp_client, data_receiver, websocket_server, binary_message
src/signal_processing/  fft_processor, fm_demodulator, music_processor,
                        beamformer, shared_decimator
src/utils/        iq_converter, raw_data_buffer, ring_buffer, system_stats
src/              channel_manager, decimator_manager, scanner_manager,
                  continuous_scanner, control_handler, message_builders,
                  main.cpp
include/config.hpp   all compile-time constants
kraken_doa.html      browser UI (loaded at runtime — edit & refresh, no rebuild)
```

---

## Build & run

```bash
make            # build (auto-installs uWebSockets); use -j3 MAX on a Pi (never -j4)
make run        # build and run
make rebuild    # clean + build
make deps       # install system deps (Ubuntu/Debian)
make status     # check deps / build state
```

**Dependencies:** `libeigen3-dev`, `libssl-dev`, `libopus-dev`, `zlib1g-dev`,
`libsqlite3-dev`, `build-essential`, `cmake`, `git`, `pkg-config`.
uWebSockets is vendored/auto-installed; liquid-dsp is fetched at a pinned
commit and built by `make` as a static library without FFTW / libfec
(`liquid.mk` - no `libliquid-dev` needed), libdatachannel (WebRTC) the same
way (`rtc.mk`); the FFT (pffft) is vendored in
`external/pffft`.

**Usage:**
1. Start the Heimdall server first and let phase calibration converge (~60 s).
2. `make run` here.
3. Open `https://<host>:8080`, accept the self-signed cert.
4. Tune via the frequency dial, enable DoA/FM/beamforming as needed.

> The UI loads `kraken_doa.html` at runtime, so UI tweaks just need a browser refresh
> (Ctrl+Shift+R) — no rebuild. Editing C++ or `include/config.hpp` requires `make`.

---

## Configuration (`include/config.hpp`)

| Constant | Default | Notes |
|----------|---------|-------|
| `WEB_PORT` | `8080` | Browser UI (HTTPS/WSS); `KRAKEN_WEB_PORT` at run time |
| `DOA_HTTP_PORT` | `8081` | Plain HTTP `DOA_value.html` (Android app); `KRAKEN_DOA_HTTP_PORT` |
| `TCP_DATA_PORT` | `8091` | Heimdall IQ stream; `KRAKEN_HEIMDALL_DATA_PORT` |
| `TCP_CONTROL_PORT` | `8092` | Heimdall control (JSON); `KRAKEN_HEIMDALL_CONTROL_PORT` |
| `SAMPLE_RATE` | `2.4e6` | Must match server |
| `FFT_SIZE` | `16384` | Default; runtime-selectable in UI |
| `MAX_CHANNELS` / `DOA_NUM_ELEMENTS` | `5` | Antenna channels |
| `AUDIO_SAMPLE_RATE` | `48000` | **Must match the browser's native rate** (see console) |
| `VFO_BW_MIN_HZ` / `VFO_BW_MAX_HZ` | 1 kHz / 2.4 MHz | A VFO takes any width in between; integer decimation only (by a divisor of 2.4 MHz), no resampling |

For deeper architecture and tuning notes, see `CLAUDE.md` (rules), `docs/dev/` (one file per feature), `OPTIMIZATION_SUMMARY.md`,
and `../docs/dev/suite-reference.md` (full server + client system).

## Licence

Copyright (c) 2026 KrakenRF Inc. The KrakenSDR DoA software, including its
decoder plugins, is under the KrakenSDR Source Available Licence (`LICENSE`):
free for personal and hobbyist use - you may use, study, change and share it
for that. Organisations may evaluate it free for up to 180 days (testing it,
not yet relying on it in their work). Deploying it, and any other commercial
use, requires a licence from KrakenRF Inc. (standard terms:
`COMMERCIAL_TERMS.md`); contact thekraken@krakenrf.com for details. It is
licensed for the receivers KrakenRF supports (KrakenSDR, KerberosSDR, and
ordinary RTL-SDRs as independent tuners): only KrakenRF decides which
receivers it may be used with, and using it with other receiver hardware, or
changing it to work with that, needs KrakenRF's written approval (section 2A
of the licence).
Third-party components keep their own licences: `THIRD_PARTY_NOTICES.md`.
Contributions are made under section 5 of the licence (KrakenRF may use and
license them under any terms, including commercially); a pull request
confirms that in its description: `../CONTRIBUTING.md`.
