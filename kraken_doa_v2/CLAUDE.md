# kraken_doa_v2/CLAUDE.md

kraken_doa: the client that takes heimdall's coherent IQ (8091, control on
8092) and does everything users see - spectrum and waterfall, VFOs with
audio, MUSIC DoA and beamforming, decoder plugins, the map, scanners,
recording, Voice to Text, the AI assistant - behind one HTTPS / WebSocket
page on 8080. The suite-wide rules in `../CLAUDE.md` apply here too; this
file adds what kraken_doa work needs.

Every feature's design, protocol, edge cases and test history is in
`docs/dev/<topic>.md` (not loaded automatically; index at the end). Read the
topic before changing a feature - most hold decisions the user made and
bugs that were already fixed once. In those files an *italic* name is
another topic.

## Build

```bash
make                           # kraken_doa + liquid-dsp (pinned, static) + every plugin; fetches pinned uWebSockets
make run | status | debug | debug-arm | whisper | clean | rebuild | distclean | deps
make -C plugins PLUGIN=<id>    # one plugin (a plugin that fails to compile only warns in the full build)
```

- At most `-j3` on a Pi. Stale header dependencies after big header
  changes: `make distclean && make`.
- Flags `-O3 -ffast-math -fno-finite-math-only -march=native`; `obj/.flags`
  rebuilds everything when they change. On macOS `mac/fast_complex.h` is
  force-included into kraken_doa and the plugins (`std::complex` `*` / `*=`
  / `norm` without libc++'s inf / NaN recovery; `../docs/dev/macos.md`).
- `kraken_doa.html` (and `array_calculator.html`) are read per request:
  edit, then hard-reload the browser. New HTTP routes need a rebuild.

## Where things are

- `src/main.cpp` (startup, threads), `include/config.hpp` (compile-time
  constants, including the ports), `include/globals.hpp` (global state,
  `uca_angle_sign()`), `include/types.hpp`.
- `src/networking/`: `tcp_client.cpp` (8091 / 8092), `data_receiver.cpp`
  (ingest; per packet one `SharedDecimator::decimateVfos` pass, then each
  VFO's squelch / MUSIC / talker DoA), `websocket_server.cpp` (the uWS loop,
  routes, timers), `web_mapper.cpp`, `gpsd_client.cpp`.
- `src/signal_processing/`: `fft_processor`, `shared_decimator`,
  `music_processor`, `beamformer`, `audio_mixer`, `fm_demodulator`,
  `noise_floor`.
- `src/control_handler.cpp` (every WebSocket command),
  `src/message_builders.cpp` (outgoing JSON / binary),
  `src/settings_store.cpp` (what is persisted to `doa_settings.json`).
- Features: `src/digital/` (decoder engine, plugin processes),
  `saved_freqs`, `sf_scanner` / `sf_scan_plan`, `continuous_scanner`,
  `scanner_manager`, `recorder*` / `sigmf` / `playback`, `voice2text`,
  `decoder_log`, `incidents` / `geo_*`, `rdf_engine` / `rdf_mapper`,
  `talker_doa`, `vfo_level`, `array_cal`, `station_info` (also the station identity: the colour, the push to heimdall), `ai_*`,
  `bearing_history`, `submit` + `https_client` (Send IQ to KrakenRF), `sweep` (sweep mode's engine), `updater` (Setup Settings → Update: git fetch / fast-forward),
  `sigclass_service` (Signal ID's runtime; the classifier core is
  `src/sigclass/` + `include/sigclass/sigclass.hpp`).
- `plugins/<id>/` decoders, `plugins/lib/` (libkrakendig), `plugins/sdk/`
  (plugin API `kraken_plugin.hpp` + `plugin_host.cpp`); the plugin guide is
  `plugins/SDK.md`.
- `kraken_doa.html`: the whole UI (~24,500 lines). The `// Globals` block
  sits near the top; sections are marked by comment titles ("📡 STATION ON
  THE MAP", "👁 VIEWSHED", ...), which the topic files cite.
- `tools/`: offline benches and validators (`decim_bench.cpp`,
  `digi_test.cpp`, `replay_validate.mjs`, `pathloss_validate.mjs`,
  `range_validate.mjs`, `rdf_sim.cpp`, `fast_log_test.cpp`,
  `theme_palette.py`: the page's colour palette and its check,
  `band_table_check.py`: the page's worldwide band table).

## Threads and the command path

- Every control command runs on ONE thread, the uWS loop:
  `ControlHandler::handle_websocket_message()` / `apply_command()` (browser
  messages, the settings replay, web-mapper cloud settings, the AI
  assistant's MCP tools, the scanners). From any other thread post it with
  `loop->defer` - never call the dispatcher directly.
- Per packet the data receiver runs one decimation pass for every VFO (a
  task per antenna on the shared decimation pool, cores + 1 threads), then
  each VFO's pipeline (VFO 0 inline, the rest on a 3-thread pool). ~29-32
  threads is normal.
- Decoder plugins are child processes, one per VFO decoder, started through
  `kproc` (`include/utils/process.hpp`), which keeps sockets and files from
  leaking into children. Spawn every child that way.

## Adding a WebSocket command

1. Handle it in `control_handler.cpp`: plain text `PREFIX:value`. Throw
   `CommandRejected` for an invalid value (then it is neither saved nor
   echoed); call `set_applied()` when you clamp or normalise, so the applied
   value is what gets saved and synced.
2. To persist it, add the prefix to the schema in `settings_store.cpp`. The
   schema's order is the startup replay order (e.g. `MIXER_SIDE:` before
   `FREQ:`, VFO-dependent settings after `DECIMATORS:`).
3. To replay it to newly connected browsers, add it to
   `is_replayed_command()`. Commands that answer with their own broadcast go
   in `is_query_command()` - that also skips the generic save, so such a
   handler saves with `SettingsStore::record` itself if it should persist.
4. Build any reply in `message_builders.cpp` and update the page to match.
   Try it from the browser console: `ws.send("PREFIX:value")`.

## Rules

The page (`kraken_doa.html`)
- It must work without internet: no CDN, no map library (uPlot is inlined).
  Tiles, terrain, Overpass and Nominatim are fetched by the browser, never
  by kraken_doa; honour their usage policies (Nominatim: on Enter only,
  <= 1 request a second).
- Escape all third-party text (OSM tags, search results, decoder text,
  plugin output) before it goes into HTML.
- State that drawing code uses (`mapDrawNow`, `drawBox`, `rpApply`, ...)
  goes in the globals block: that code can run before a later section's
  `const`s exist.
- The sidebar is scaled with CSS `zoom`: anything inside it positioned with
  `position:fixed` from `getBoundingClientRect()` must divide by the zoom.
- No explanations on the controls, anywhere on the page: short labels and
  states, the rest in a `?` help tip (`helpTip()` in JS) or a `title`; a new
  sidebar box needs its own `data-sb` key (`docs/dev/sidebar.md`).
- A `title` is shown by the page's own tooltip (hover, focus; on touch
  through help mode - the `?` button - or press and hold), with no setup;
  it moves to `data-tip` on first use, so code reads help text with
  `tipText(el)`, never `el.title` (`docs/dev/sidebar.md`, "How help is
  shown").
- Pictograms come from the page's icon set: `icon('name')` (inline SVG
  sprite), never an emoji (`docs/dev/icons.md`).
- No browser dialogs: use `uiConfirm` / `uiAlert` / `uiPrompt` (promises;
  the verb on the button), never `confirm` / `alert` / `prompt`
  (`docs/dev/sidebar.md`, "Dialogs").
- Colours come from the palette: `var(--token)` in the CSS, the token's hex
  in JS / canvas code; data palettes (VFO colours, colour scales, category
  swatches) are never changed (`docs/dev/theme.md`,
  `tools/theme_palette.py --check`).
- Shared state (saved frequencies, scan ticks, settings) lives in the
  receiver: the page sends a command and redraws from the broadcast every
  page gets - no optimistic updates.
- Keep the protocol compatible both ways: an older page in an open tab and
  an older receiver must keep working. Add fields and message keys rather
  than changing old ones (e.g. `bandwidth_index` kept next to
  `bandwidth_hz`, FFT type 7 only for pages that send `FFT_VIEW`).

Signal processing
- The uint8 -> complex conversion is a plain loop the compiler vectorizes;
  don't replace it with NEON intrinsics (slower, measured).
- Decimation is integer only, by divisors of 2.4 MHz.
  `BANDWIDTH_OPTIONS[]` is a legacy index list - don't reorder it - and the
  page's `BW_EFFICIENT` mirrors `decimation_for_bandwidth`: keep the two
  alike.
- NaN means "unknown" (map points, JSON input): test with
  `is_finite_value()` (`include/utils/parse_num.hpp`), and use
  `json_escape()` / `json_find()` (`include/utils/json_escape.hpp`) for
  hand-built JSON.
- Use the `std::` float overloads (`std::atan2(float, float)`), not the C
  `f` names: libstdc++ before GCC 14 has no `std::log10f`, `std::atan2f`,
  `std::sqrtf`.
- `AUDIO_SAMPLE_RATE` must match the browser's native rate.

Decoders
- Region-neutral by default: a decoder must work anywhere; region or vendor
  profiles may only add (LoRa plans, wildlife profiles).
- Decrypt only with published default keys (Meshtastic's default channel)
  or keys the user entered themselves through the secret store (secret
  options, `docs/dev/decoder-secrets.md`); never guess, derive, recover or
  brute-force a key. Real people's messages (pager pages and the like)
  never go into the repo.
- Writing or rewriting source-available plugin code: work from the
  standards and measurements without consulting GPL decoders (the licensing
  rules are in `../CLAUDE.md`).
- A plugin-API change touches `plugins/sdk/kraken_plugin.hpp` (wire
  protocol), `plugin_host.cpp` and `plugins/SDK.md` together.

Sandboxes and secrets
- While a debug playback or a recording plays (`playback::active()`,
  `include/playback.hpp`), nothing may reach heimdall, the settings store
  is a sandbox, and the web mapper, decoder log, Voice to Text, incidents
  and DoA recording pause. A new feature that sends to heimdall or the
  outside world, or persists anything, must respect that.
- The web-mapper key is persisted but never echoed or replayed to
  browsers. New routes stay behind the Host / Origin checks; `/recordings`
  and voice clips need the API token when one is set.
- The AI assistant controls the receiver only through `apply_command`
  (refused while "Read only" is on) and may not edit `plugins/*/LICENSE*`;
  keep new MCP control tools on that path (`docs/dev/ai-assistant.md`).
- `POWER:` (restart / reboot / shutdown, `power.cpp`) is taken only from a
  page's own socket (`ControlHandler::handle_page_message`), never from
  the replay, the assistant, a test transmission's commands or the
  scanners, and is never persisted (`docs/dev/power.md`). `ANT_BIAS:` (the
  antenna bias tees, DC on the antenna ports) is kept the same way, and is
  refused during a playback (`docs/dev/bias-tees.md`). So is `UPDATE:`
  (Setup Settings → Update, `updater.cpp`: git fetch and a fast-forward of
  the receiver's checkout, never anything that loses local work;
  `docs/dev/update.md`). And `SUBMIT_*` (Send IQ to KrakenRF, `submit.cpp`:
  a recording leaves the receiver; refused during a playback, never from
  the assistant; `docs/dev/send-iq.md`). And `DIGITAL_SECRET:` (a decoder's
  secret entries - private-channel keys - in `secrets/decoder_secrets.json`, folder 0700, file 0600):
  never echoed or printed, values never to a page, the assistant, a log or
  a recording; private output not Kept stays live only
  (`docs/dev/decoder-secrets.md`).

## Testing a change

There is no automated suite in the repo; each change gets tests written in
the job's scratch directory (not committed). The established setup:
- A TEST build: a copy of the tree with the ports in `include/config.hpp`
  moved (e.g. 2808x / 2809x) plus `KRAKEN_AI_MCP_PORT`, run from a scratch
  directory (its own `doa_settings.json`). Never test against the live
  stack's ports or settings. Give the test exe another name (e.g.
  `kraken_doa_test`): the stale-process sweep of `run.sh` (`pgrep -x`) and
  of the Windows launcher stops any `kraken_doa` / `kraken_doa.exe`, so a
  live stack started meanwhile ends a test server of that name mid-test.
- A fake heimdall in Python that streams synthetic 8091 packets (a UCA
  scene with tones / signals at known bearings, the noise flag, retunes) and
  obeys 8092 commands.
- UI checks in headless Chromium over the DevTools protocol, with real mouse
  and key events (`.click()` doesn't focus). Chromium needs
  `--no-proxy-server --password-store=basic`, or page loads stall on the
  keyring.
- Decoders: `plugins/<id>/build/decoder --file x.cf32 [--channels 5 --uca R]`
  offline, and the debug playback end to end.
- CPU on the Pi: compare user-space cycles (`perf stat -e cycles:u`), not
  CPU %, which the ondemand governor makes swing by several points.

## Topic index (`docs/dev/`)

| Topic | File |
|---|---|
| Build, data flow, threads, components | `overview.md` |
| Config constants, MUSIC DoA, UCA element ordering; the station identity's settings (`station_id`, `station_color`) and their push to heimdall | `configuration.md` |
| Station identity: which receiver a tab is (tab title + favicon, the top bar's badge, the colour band, `STATION_COLOR:`, `set_station_identity` to heimdall) - the contract shared with heimdall's page | `../docs/dev/station-identity.md` (repo root); the page's side in `sidebar.md` |
| Arbitrary VFO bandwidth, the decimator (plans, block FIRs, shared pass, measurements) | `vfo-bandwidth.md` |
| Operating modes, VFO cards, VFO tuning step, spectrum zoom, independent panes | `operating-modes.md` |
| Sweep mode (the fourth operating mode: the tuners step through a range, one wide spectrum + waterfall; the wire contract with heimdall and the page, the engine, FFT message types 10 and 11 - the full-resolution sets, deflated for a page that asks; the gain by region and its lane under the spectrum; its levels over the noise or on one scale, `SWEEP_LEVELS`) | `sweep-mode.md` |
| The sidebar's boxes (collapse, move, remembered layout); how controls and text are written on the whole page | `sidebar.md` |
| The colour palette (tokens, the reasoning, rules, data colours that stay) | `theme.md` |
| The icon set (one monochrome SVG sprite, `icon()`, the names; no emoji) | `icons.md` |
| KrakenSDR Wideband (downconverter) variant | `wideband-variant.md` |
| Patch / 3D topology; antenna array calculator | `patch-3d-topology.md`, `array-calculator.md` |
| Spectrum views (FFT message type 7); the Display box's Data rate (the receiver's byte counters, `NET_STATS:`; the page's own count; over whole sweeps in sweep mode); the live waterfall's recolour (and why Auto doesn't); the picture (PNG) of the spectrum and the waterfall | `spectrum-views.md` |
| Noise floor (the spectrum's 0 dB) | `noise-floor.md` |
| Bearing spectrum: the spectrum coloured by the DoA of each point (FFT message type 9, `BIN_DOA:`) | `bearing-spectrum.md` |
| Signal ID: every signal labelled with its type (the classifier core, training, the runtime service, `SIGCLASS:`, the labels and the box); the Bands bar (worldwide ITU bands over the spectrum, the table and its sources) | `signal-classifier.md` |
| VFO audio (mixer, latency control; the USB / LSB / CW demodulators, CW pitch / filter) | `vfo-audio.md` |
| FFT (pffft); liquid-dsp | `fft-pffft.md`, `liquid-dsp.md` |
| Digital decoders: engine, AFC, protocol receivers, decoder tabs and tables | `digital-decoders.md` |
| Decoder plugins (process model, registry); digital voice (codecs, incl. DAB+'s AAC library) | `decoder-plugins.md`, `digital-voice.md` |
| Decoder secret options (private-channel keys: the store `secrets/decoder_secrets.json`, page-only `DIGITAL_SECRET:`, SECRETS / PRIVATE wire, live-only output unless Keep, what is withheld from the log and the assistant) | `decoder-secrets.md` |
| Digital squelch; fixed-frequency decoders | `digital-squelch.md`, `fixed-frequency-decoders.md` |
| DoA per talker (ID separation, packets, covariances) | `doa-per-talker.md` |
| Plugins: ACARS, VDL Mode 2, ADS-B, AIS, ISM, LoRa, Pagers, RDS, DAB / DAB+, Radiosonde, FLARM / OGN, Digital TV, LTE / 5G NR, Pulse radar, 1030 MHz, UAT, DME, ILS / VOR, Analog FM IDs, 406 MHz, 121.5 MHz beacons, Wildlife, Inmarsat-C, Inmarsat Classic Aero, Morse / ARDF foxes, M17 | `plugin-acars.md`, `plugin-vdl2.md`, `plugin-adsb.md`, `plugin-ais.md`, `plugin-ism.md`, `plugin-lora.md`, `plugin-pagers.md`, `plugin-rds.md`, `plugin-dab.md`, `plugin-radiosonde.md`, `plugin-flarm.md`, `plugin-dtv.md`, `plugin-cells.md`, `plugin-radar.md`, `plugin-ssr1030.md`, `plugin-uat.md`, `plugin-dme.md`, `plugin-ils.md`, `plugin-analog-id.md`, `plugin-beacon406.md`, `plugin-beacon121.md`, `plugin-wildlife.md`, `plugin-inmarsat-c.md`, `plugin-inmarsat-aero.md`, `plugin-morse.md`, `plugin-m17.md` |
| Analog TV (PAL/NTSC luma + display); TEMPEST screen reconstruction (auto/manual video-mode detection, display, source DoA); deep-reconstruction plan | `plugin-analogtv.md`, `plugin-tempest.md`, `tempest-deep-plan.md` |
| Plugin video display channel (`host.video_frame`, the per-VFO canvas) | `plugins/SDK.md` *Video frames* |
| Map pane and decoder map points | `map.md` |
| Station on the map; map search | `station-on-map.md`, `map-search.md` |
| Saved frequencies and map markers | `saved-frequencies.md` |
| Saved-frequency scan (plan, wideband mode, calibration hold, one VFO per frequency) | `saved-frequency-scan.md` |
| Trunk following (control VFOs, grants -> voice VFOs, sites, the channel table, excursions outside the span, voice tuners, the control-channel search and memory, click to follow, TRUNK_ commands, the trunk status, trunk_systems.json) | `trunk-following.md` |
| OpenStreetMap masts layer | `osm-masts.md` |
| Viewshed; path loss (P.1812, ITM, P.2108, coverage) | `viewshed.md`, `path-loss.md` |
| Incident map (pager addresses) | `incident-map.md` |
| Mobile direction finding; log replay (its engine, formats, drawings on the map; its controls are in the Bearings window) | `mobile-df.md`, `log-replay.md` |
| Drive mode (the map full-window, one big bearing, big buttons, Day / Night, wake lock) | `drive-mode.md` |
| Bearing history = the DoA recording (the rail's Bearings; its controls in the window since round 3 - Live / File, selections, the bearing frame): the bearing waterfall, the long-term histogram as the timeline (scrub, the replay's playhead), its store, the DoA rows at the row interval, exports (files, the replay's download), the LOG_* commands; the rotation into compressed archives (`bearing_archive/`, their limits, the format, `tools/bh_archive.py`) and the bearing frames (relative / from north by each heading source); the Bearings window as every replay's home (its controls under the graph, the graph showing and seeking the replay) | `bearing-history.md` |
| Range from signal strength (level -> dBm, calibration, the sweep, the posterior); a VFO's level on mouseover | `range.md` |
| Array calibration from ADS-B (experimental) | `array-calibration.md` |
| Debug playback | `debug-playback.md` |
| IQ & audio recorder (also: which antennas an IQ recording holds - all, or e.g. 0 and 4, `RECORDER_ANTENNAS`), SigMF, playback of recordings | `recorder.md` |
| Send IQ to KrakenRF (the IQ of the antennas chosen - a new 30-60 s recording or a saved one - to KrakenRF's write-only submission service submit.krakenrf.com; the page-only `SUBMIT_*` commands, `{"submit":...}`, the location-free metadata and collection, the HTTPS client) | `send-iq.md` |
| Decoder data log | `decoder-log.md` |
| Voice to Text | `voice-to-text.md` |
| AI assistant (MCP server, bridge, lockdown, sandbox, map layers, IQ capture) | `ai-assistant.md` |
| Web mapper output | `web-mapper.md` |
| HTTPS certificate of the web UI (a CA per receiver, narrow / wide scope, `scripts/make-cert.sh`, the in-process generator, the page's certificate section) | `https-certificate.md` |
| Restart / Shut down from the page (power commands, platforms, privileges, safety) | `power.md` |
| Update from the page (Setup Settings → Update: check GitHub, fast-forward to the commit shown, local changes kept; the build at the next start - run.sh's Restart software builds a changed tree, `rebuild_restart`; the page following the build page) | `update.md` |
| Antenna bias tees from the top bar (ANT_BIAS -> heimdall's set_antenna_bias_tees, refusals, compatibility, why two presses) | `bias-tees.md` |
| Hot paths, DC correction, FFT dB, AM loops, MUSIC gates (the noise-source hold; the Debug switch, `DOA_DEBUG:`), dev tasks, key files, common issues | `reference.md` |
