# kraken_doa_v2/CLAUDE.md

kraken_doa: the client that takes heimdall's coherent IQ (8091, control on
8092) and does everything users see - spectrum, VFOs with audio, MUSIC DoA
and beamforming, decoder plugins, map, scanners, recording, Voice to Text,
the AI assistant - behind one HTTPS / WebSocket page on 8080.
`../CLAUDE.md` applies too.

Every feature's design, protocol, edge cases and test history is in
`docs/dev/<topic>.md` (index at the end). Read the topic before changing a
feature - most hold decisions the user made and bugs already fixed once.
There, an *italic* name is another topic.

## Build

```bash
make                           # kraken_doa + liquid-dsp + every plugin; fetches pinned uWebSockets
make run | status | debug | debug-arm | whisper | clean | rebuild | distclean | deps
make -C plugins PLUGIN=<id>    # one plugin (a failing plugin only warns in the full build)
```

- At most `-j3` on a Pi. Stale header dependencies: `make distclean && make`.
- `kraken_doa.html` (and `array_calculator.html`) are read per request:
  edit, hard-reload. New HTTP routes need a rebuild.

## Where things are

- `src/main.cpp`, `include/config.hpp` (constants, ports),
  `include/globals.hpp` (global state, `uca_angle_sign()`), `include/types.hpp`.
- `src/networking/`: `tcp_client.cpp` (8091 / 8092), `data_receiver.cpp`
  (ingest: one `SharedDecimator::decimateVfos` pass per packet, then each
  VFO's squelch / MUSIC / talker DoA), `websocket_server.cpp` (uWS loop,
  routes, timers), `web_mapper.cpp`, `gpsd_client.cpp`.
- `src/signal_processing/`: `fft_processor`, `shared_decimator`,
  `music_processor`, `beamformer`, `audio_mixer`, `fm_demodulator`,
  `noise_floor`.
- `src/control_handler.cpp` (every WebSocket command),
  `src/message_builders.cpp` (outgoing messages), `src/settings_store.cpp`
  (what is persisted to `doa_settings.json`).
- Features in `src/`: `digital/` (decoder engine, plugin processes),
  `saved_freqs`, `sf_scanner` / `sf_scan_plan`, `continuous_scanner`,
  `scanner_manager`, `recorder*` / `sigmf` / `playback`, `voice2text`,
  `decoder_log`, `incidents` / `geo_*`, `rdf_engine` / `rdf_mapper`,
  `talker_doa`, `vfo_level`, `array_cal`, `station_info` (also station
  identity), `ai_*`, `bearing_history`, `bearing_audio`,
  `timeline_spectrum`, `submit` + `https_client`, `sweep`,
  `updater`, `sigclass_service` (core in `src/sigclass/`).
- `plugins/<id>/`, `plugins/lib/` (libkrakendig), `plugins/sdk/`
  (`kraken_plugin.hpp`, `plugin_host.cpp`); guide: `plugins/SDK.md`.
- `kraken_doa.html`: the whole UI (~24,500 lines); `// Globals` block near
  the top; sections marked by comment titles that the topic files cite.
- `tools/`: offline benches and validators (`decim_bench.cpp`,
  `digi_test.cpp`, `replay_validate.mjs`, `pathloss_validate.mjs`,
  `range_validate.mjs`, `rdf_sim.cpp`, `theme_palette.py`,
  `band_table_check.py`); `tools/pagetest/` the page-test kit (test
  receiver on free ports, fake heimdall, headless Chromium on the GPU).

## Threads and the command path

- Every control command runs on the uWS loop thread:
  `ControlHandler::handle_websocket_message()` / `apply_command()`. From any
  other thread post with `loop->defer` - never call the dispatcher directly.
- Per packet: one decimation pass (a task per antenna on the shared pool,
  cores + 1 threads), then each VFO's pipeline (VFO 0 inline, the rest on a
  3-thread pool). ~29-32 threads is normal.
- Every child process (decoder plugins: one per VFO decoder) is started
  through `kproc` (`include/utils/process.hpp`), which keeps sockets and
  files from leaking into children.

## Adding a WebSocket command

1. Handle it in `control_handler.cpp` (plain text `PREFIX:value`). Throw
   `CommandRejected` for an invalid value (neither saved nor echoed); call
   `set_applied()` when you clamp or normalise.
2. To persist it, add the prefix to the schema in `settings_store.cpp`;
   schema order is the startup replay order (`MIXER_SIDE:` before `FREQ:`,
   VFO settings after `DECIMATORS:`).
3. To replay it to new browsers, add it to `is_replayed_command()`.
   Commands answering with their own broadcast go in `is_query_command()`
   (skips the generic save: call `SettingsStore::record` yourself).
4. Build replies in `message_builders.cpp`, update the page; try it with
   `ws.send("PREFIX:value")` in the browser console.

## Rules

The page (`kraken_doa.html`)
- Works without internet: no CDN, nothing loaded from another host. A
  library is allowed when it is vendored (inlined like uPlot, or a file
  under `web_vendor/`, served as `/vendor/`) and it and everything bundled
  in it is licence-compatible (BSD / MIT / ISC / Apache-2.0 / 0BSD / CC0 /
  Unicode, read from its LICENSE files; never GPL / AGPL / LGPL): notice kept, a row
  in `THIRD_PARTY_NOTICES.md` (`docs/dev/offline-maps.md` section 9.6).
  MapLibre GL draws only the vector base maps - the saved one, and the
  online Vector layer, whose style, fonts, sprite and tiles are data from
  the one map server (checked, locked to its origin; never code) - and the
  map's own code stays the page's (`docs/dev/map.md` *Online vector map*).
  Tiles, terrain, Overpass, Nominatim are fetched by the browser, never by
  kraken_doa; honour usage policies (Nominatim: on Enter only, <= 1/s).
  Saved map tiles (Offline maps) are stored and served by the receiver.
- Escape all third-party text (OSM tags, search results, decoder / plugin
  output) before it goes into HTML.
- State used by drawing code (`mapDrawNow`, `drawBox`, `rpApply`, ...) goes
  in the globals block (it can run before later sections' `const`s exist).
- The sidebar is scaled with CSS `zoom`: `position:fixed` from
  `getBoundingClientRect()` inside it must divide by the zoom.
- No explanations on controls: short labels, the rest in a `?` tip
  (`helpTip()`) or a `title`. A `title` becomes `data-tip` on first use, so
  read help text with `tipText(el)`, never `el.title`. A new sidebar box
  needs its own `data-sb` key (`docs/dev/sidebar.md`).
- Text is short: a tooltip one sentence (<= 90 characters), a `?` tip at
  most three (<= 280), a message <= 80, a refusal <= 100; no mechanism or
  history (`docs/dev/sidebar.md` *Text length*).
- Pictograms via `icon('name')`, never emoji (`docs/dev/icons.md`).
- No browser dialogs: `uiConfirm` / `uiAlert` / `uiPrompt` (promises; the
  verb on the button).
- Colours from the palette: `var(--token)` in CSS, the token's hex in
  JS / canvas; data palettes never change (`docs/dev/theme.md`,
  `tools/theme_palette.py --check`).
- Shared state (saved frequencies, scan ticks, settings) lives in the
  receiver: send a command, redraw from the broadcast - no optimistic
  updates.
- Keep the protocol compatible both ways (older page in an open tab, older
  receiver): add fields and keys, don't change old ones (`bandwidth_index`
  stays next to `bandwidth_hz`).

Signal processing
- Keep the uint8 -> complex conversion a plain loop (NEON intrinsics
  measured slower).
- Decimation is integer only, by divisors of 2.4 MHz. Don't reorder
  `BANDWIDTH_OPTIONS[]` (legacy index list); keep the page's `BW_EFFICIENT`
  in step with `decimation_for_bandwidth`.
- NaN means "unknown": test with `is_finite_value()`
  (`include/utils/parse_num.hpp`); hand-built JSON uses `json_escape()` /
  `json_find()` (`include/utils/json_escape.hpp`).
- Use the `std::` float overloads (`std::atan2(float, float)`), not
  `std::atan2f` etc. (missing in libstdc++ before GCC 14).
- `AUDIO_SAMPLE_RATE` must match the browser's native rate.

Decoders
- Region-neutral by default; region / vendor profiles may only add.
- Decrypt only with published default keys (Meshtastic's default channel)
  or keys the user entered through the secret store
  (`docs/dev/decoder-secrets.md`); never guess, derive, recover or
  brute-force a key. Real people's messages never go into the repo.
- Write source-available plugin code from standards and measurements,
  without consulting GPL decoders.
- A plugin-API change touches `plugins/sdk/kraken_plugin.hpp`,
  `plugin_host.cpp` and `plugins/SDK.md` together.

Sandboxes and secrets
- During a debug playback or recording playback (`playback::active()`,
  `include/playback.hpp`) nothing reaches heimdall, the settings store is a
  sandbox, and the web mapper, decoder log, Voice to Text, incidents and
  DoA recording (with its audio: the audio store is not written until the
  user's settings are back) pause. New features that send out or persist must respect
  it.
- The web-mapper key is persisted but never echoed or replayed. New routes
  stay behind the Host / Origin checks; `/recordings` and voice clips need
  the API token when set.
- The AI assistant acts only through `apply_command` (refused while "Read
  only" is on) and may not edit `plugins/*/LICENSE*`; keep new MCP control
  tools on that path (`docs/dev/ai-assistant.md`).
- Page-only commands, taken only from a page's own socket
  (`ControlHandler::handle_page_message`) - never from the replay, the
  assistant, test transmissions or scanners - and never persisted:
  - `POWER:` restart / reboot / shutdown (`docs/dev/power.md`)
  - `WIFI_COUNTRY:` a Raspberry Pi's WiFi country; the OS keeps it (`docs/dev/wifi-country.md`)
  - `ANT_BIAS:` antenna bias tees; refused during playback (`docs/dev/bias-tees.md`)
  - `UPDATE:` git fetch + fast-forward, never losing local work (`docs/dev/update.md`)
  - `SUBMIT_*` Send IQ to KrakenRF; refused during playback (`docs/dev/send-iq.md`)
  - `OFFMAP_ADD:` / `_DEL:` / `_RENAME:` saved map areas; allowed during playback (`docs/dev/offline-maps.md`)
  - `ROADS_DEL:`, `ROADS_CAT:`, `ROADS_ASK:`, `ROADS_GET:` road data for directions (`ROADS_CAT` / `ROADS_ASK` answered to the asking page alone); allowed during playback (`docs/dev/navigation.md`)
  - `NAV_GO:` / `NAV_STOP:` directions to a place or a VFO's estimate; the destination is never
    saved or printed; allowed during playback (`docs/dev/nav-router.md`)
  - `PHONE_FEED:` / `PHONE_FIX:` / `PHONE_HDG:` the location source Phone: a page's own position and compass, taken only from
    the socket that claimed it, never printed (`docs/dev/nav-phone-position.md`)
  - `DIGITAL_SECRET:` decoder keys in `secrets/decoder_secrets.json`
    (folder 0700, file 0600): values never to a page, the assistant, a log
    or a recording; private output not Kept stays live only
    (`docs/dev/decoder-secrets.md`)

## Testing a change

`tests/run.py` (`tests/README.md`): the page, bearings, HTTP routes, every
decoder signal. For a test of your own the harness is `tools/pagetest/` (read its
README), the tests themselves go in the job's scratch directory (not
committed):
- A TEST receiver: any build, started by `tools/pagetest/stack.py` on a
  free port block (`KRAKEN_*_PORT`, `include/net_ports.hpp` - no build per
  port block), from a scratch directory (own `doa_settings.json`, scratch
  `HOME`), under a job-unique name that isn't `kraken_doa*` (run.sh's and
  the Windows launcher's stale-process sweeps kill any `kraken_doa`),
  stopped by pid only. Never test against the live stack's ports or settings.
- A fake heimdall (`tools/pagetest/fake_heimdall.py`): synthetic 8091
  packets of a UCA scene (signals at known bearings, noise flag, retunes),
  obeying 8092.
- UI checks in headless Chromium over DevTools (`tools/pagetest/cdp.py`)
  with real mouse / key events (`.click()` doesn't focus), WebGL on the GPU
  (SwiftShader costs ~7 cores per browser while a map moves).
- Decoders: `plugins/<id>/build/decoder --file x.cf32 [--channels 5 --uca R]`
  offline, and the debug playback end to end.
- Pi CPU: compare `perf stat -e cycles:u`, not CPU % (the governor swings it).

## Topic index (`docs/dev/`)

| Topic | File |
|---|---|
| Build, data flow, threads, components | `overview.md` |
| Config constants, MUSIC DoA, UCA ordering, station identity settings | `configuration.md` |
| Station identity (tab title, favicon, badge, `STATION_COLOR:`, push to heimdall) | `../docs/dev/station-identity.md`; page side in `sidebar.md` |
| VFO bandwidth, the decimator | `vfo-bandwidth.md` |
| Operating modes, VFO cards, tuning step, zoom, independent panes | `operating-modes.md` |
| Sweep mode (wire contract, engine, FFT types 10 / 11, gain by region, `SWEEP_LEVELS`) | `sweep-mode.md` |
| Sidebar boxes; how controls and text are written page-wide | `sidebar.md` |
| Colour palette; icon set | `theme.md`, `icons.md` |
| Wideband (downconverter) variant | `wideband-variant.md` |
| Patch / 3D topology; array calculator | `patch-3d-topology.md`, `array-calculator.md` |
| Spectrum views (FFT type 7), Data rate (`NET_STATS:`), waterfall recolour, PNG export | `spectrum-views.md` |
| WebRTC: the live data over UDP (`RTC_OFFER:` / `RTC_ON:` / `RTC_OFF`, Setup Settings → Connection) | `webrtc.md` |
| Noise floor; bearing spectrum (type 9, `BIN_DOA:`) | `noise-floor.md`, `bearing-spectrum.md` |
| Educational mode (Bartlett / Capon / MEM beside MUSIC, `EDU_DOA:`, the type 3 trailer) | `educational-doa.md` |
| Signal ID (classifier, training, `SIGCLASS:`; in sweep mode looks on a held round: `set_sweep_look`, rules R1 - R12, the message's `sweep` key); the Bands bar | `signal-classifier.md` |
| VFO audio (mixer, latency, SSB / CW demodulators) | `vfo-audio.md` |
| FFT (pffft); liquid-dsp | `fft-pffft.md`, `liquid-dsp.md` |
| Digital decoders (engine, AFC, tabs, tables); plugins (process model, registry); digital voice | `digital-decoders.md`, `decoder-plugins.md`, `digital-voice.md` |
| Decoder secrets (private-channel keys, `DIGITAL_SECRET:`) | `decoder-secrets.md` |
| Beamformer: modes, steering, its squelch | `beamformer.md` |
| Digital squelch; fixed-frequency decoders; DoA per talker | `digital-squelch.md`, `fixed-frequency-decoders.md`, `doa-per-talker.md` |
| One file per plugin: acars, vdl2, adsb, ais, ism, lora, pagers, rds, dab, radiosonde, flarm, dtv, cells (LTE / 5G), radar, ssr1030, uat, dme, ils, analog-id, beacon406, beacon121, wildlife, inmarsat-c, inmarsat-aero, morse, m17, gnss (every constellation; jamming / spoofing monitor), analogtv, tempest (+ `tempest-deep-plan.md`) | `plugin-<id>.md` |
| Plugin video frames | `plugins/SDK.md` *Video frames* |
| Map pane, decoder map points, the online vector map (Layers → Vector); station on the map; map search | `map.md`, `station-on-map.md`, `map-search.md` |
| Offline maps (saved map areas, MBTiles files, `/maptiles`, `OFFMAP_*`; vector maps: Download a map, MapLibre GL, `web_vendor/` + `/vendor`) | `offline-maps.md` |
| Navigation (offline directions: road data from an OSM extract - `--roads-import`, `roads/`, `/roads_upload`, `ROADS_*`; the contract, then one file per part) | `navigation.md`, `nav-road-file.md`, `nav-road-store.md`, `nav-road-download.md`, `nav-router.md`, `nav-page.md`, `nav-view.md` |
| Road data downloaded by the receiver (the extract server's region list, `ROADS_CAT` / `ROADS_ASK` / `ROADS_GET`, `roads_fetch.cpp`, `https::stream`, `WebSocketServer::send_to_page`; Add file on a slow link) | `nav-road-download.md` |
| Location source Phone (a page's Geolocation and / or compass as the station's position and heading, `PHONE_*`, `mobile_pos.cpp`, the declination in `geomag.hpp`; `source_moves()` / `station_gps_fix()` for every place that follows a moving station; the Home Screen manifest and icons) | `nav-phone-position.md` |
| Saved frequencies; saved-frequency scan | `saved-frequencies.md`, `saved-frequency-scan.md` |
| Trunk following (grants -> voice VFOs, control-channel search, `TRUNK_*`) | `trunk-following.md` |
| OSM masts; viewshed; path loss | `osm-masts.md`, `viewshed.md`, `path-loss.md` |
| Incident map; mobile DF; log replay; drive mode | `incident-map.md`, `mobile-df.md`, `log-replay.md`, `drive-mode.md` |
| Bearing history = DoA recording (the Bearings window as ONE timeline: LIVE / the past, the clock, lanes, ranges, a file opened in it; `LOG_*`, archives, bearing frames; a VFO's earlier frequencies; per-ID bearings `BRG_HIST_ID*`, an ID on every frequency `BRG_HIST_IDW` / the `X` handle; jumping to activity `BRG_HIST_NEXT` / `BRG_HIST_ACT`) | `bearing-history.md` |
| Bearing audio = the audio recorded with the bearing history (off by default, `BRG_AUD*`; per VFO, paired with its bearing rows, heard with the window's clock; Mark) | `bearing-audio.md` |
| Timeline spectrum = the spectrum recorded for the Timeline (on by default, `BRG_SPEC*`: a store and / or the last 30 min in memory; shown while the clock is in the past; in saved zips) | `timeline-spectrum.md` |
| Range from signal strength; a VFO's level on mouseover | `range.md` |
| Array calibration from ADS-B (experimental) | `array-calibration.md` |
| Debug playback; recorder, SigMF, recorded antennas, the VFO band scale (`krakensdr:vfo_gain`) | `debug-playback.md`, `recorder.md` |
| Send IQ to KrakenRF (`SUBMIT_*`) | `send-iq.md` |
| Decoder data log; Voice to Text | `decoder-log.md`, `voice-to-text.md` |
| AI assistant; web mapper | `ai-assistant.md`, `web-mapper.md` |
| Load saving: a computer that can't keep up (`LOAD_SAVE:`, 8091 flag 0x8000, heimdall's catch-up priority) | `load-saving.md` |
| HTTPS certificate | `https-certificate.md` |
| Restart / Shut down; a Pi's WiFi country; Update; antenna bias tees | `power.md`, `wifi-country.md`, `update.md`, `bias-tees.md` |
| Hot paths, DC correction, MUSIC gates (`DOA_DEBUG:`), common issues | `reference.md` |
