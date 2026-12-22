# Configuration, MUSIC DoA, UCA element ordering

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

## Configuration

Edit `include/config.hpp`:

**Network:**
- `WEB_PORT`: Client web UI (HTTPS/WSS, default 8080)
- `DOA_HTTP_PORT`: Plain HTTP DoA value page for Android app (default 8081)
- `TCP_DATA_PORT`: Heimdall data port (default 8091)
- `TCP_CONTROL_PORT`: Heimdall control port (default 8092)
- At run time `KRAKEN_WEB_PORT`, `KRAKEN_DOA_HTTP_PORT`,
  `KRAKEN_HEIMDALL_DATA_PORT` and `KRAKEN_HEIMDALL_CONTROL_PORT` override
  these four (`include/net_ports.hpp`; with `KRAKEN_AI_MCP_PORT` and
  `KRAKEN_GPSD_PORT`): a test receiver runs beside the live stack from the
  same build (`tools/pagetest/`). A variable that is set but not a port
  1-65535 (an empty one too) stops the start - never a fallback to 8091 /
  8092, which would send a test receiver's start-up commands to the live
  heimdall.

**Signal Processing:**
- `FFT_SIZE`: FFT size (default 16384)
- `MAX_CHANNELS`: Compile-time channel CEILING (8, matches heimdall's
  NUM_DEVICES). The live count is the runtime atomic `active_num_elements`,
  synced from the 8091 packet header
- `SAMPLE_RATE`: Expected sample rate (default 2.4e6)
- `AUDIO_SAMPLE_RATE`: Browser audio rate (default 48000) - **MUST match browser's native rate**
- `DECIMATION_FACTOR`: Default decimation (default 10)

**MUSIC DoA:**
- `DOA_NUM_ELEMENTS`: Compile-time CEILING on antenna elements (8). MUSIC and
  the beamformer follow the runtime count: each processing pass calls
  `syncElementCount()`, which re-reads `active_num_elements` and, on a change,
  resizes all per-element state (accumulator, covariance, steering vectors,
  MVDR/FD-DAS tables) and drops stale statistics. `DOA_DEFAULT_ELEMENTS` (5)
  is only the pre-connect default
- The UI adapts automatically: `onActiveElementsChanged()` regenerates the
  channel selector, UCA/ULA/custom diagrams, position table and SNR displays
  from the `active_elements` status field
- `DOA_BLOCK_SIZE`: Samples per block (default 256)
- `DOA_NUM_SNAPSHOTS`: Covariance snapshots (default 64)
- `DOA_ANGULAR_RESOLUTION`: Degrees per step (default 1)

**UCA element ordering (array chirality):**
- The UCA is expected to be wired **CLOCKWISE**: ANT0 on the +x axis, each
  subsequent channel stepping clockwise (0, -72, -144, -216, -288 deg on a
  5-element ring). This applies to both standard KrakenSDR arrays and the
  Wideband boards
- `uca_angle_sign()` (`include/globals.hpp`) returns `-1.0` and is the single
  choke point - it mirrors the element angle about +x (ANT0 stays put, the
  rest reverse order) so DoA OUTPUT stays unit-circle CCW. Flip it to `+1.0`
  for a counter-clockwise array, and flip `UCA_ANGLE_SIGN` in
  `kraken_doa.html` to match
- Fed by: MUSIC UCA steering vectors and the custom-position UCA default
  (`music_processor.cpp`), the beamformer geometry (`beamformer.cpp`), and in
  the UI the `drawUCADiagram()` element layout (the array diagrams -
  *sidebar.md*, "Array diagrams") plus the default custom
  positions. ULA and user-entered CUSTOM positions are taken literally and
  are NOT mirrored

## Station identity: `station_id`, `station_color` (2026-11-28)

The callsign (`station_id`, `STATION_ID:<text>`, default "KrakenSDR") and,
next to it in the settings schema, the station's colour (`station_color`,
`STATION_COLOR:<id>`, default `none`) say which receiver a browser tab is.
The design and the wire contract shared with heimdall are in
`docs/dev/station-identity.md` at the repo root; the page's side in
*sidebar.md* ("Station badge, band and colour").

- **The ids**: `none` and the 16 swatch ids of `scripts/station-identity.js`
  (`red` .. `magenta`, `hazard`, `candy`, `checker`, `dots`, `bars`,
  `grid`). kraken_doa has exactly one C++ list of them, between the
  `STATION_SWATCH_IDS BEGIN` / `END` comments in `src/station_info.cpp`
  (`station_color_valid()`); `node scripts/check-station-identity.js`
  compares it with the page's. Never rename or reuse an id (it is saved);
  new ones go at the end of both.
- **The command**: an id not in the list is refused (`CommandRejected`:
  not applied, saved or echoed - also an empty value, `Red`, `red `). A
  saved value not in the list (a hand-edited file, a newer receiver's id)
  loads as `none` during the startup replay (one stdout line; the applied
  and replayed value is `STATION_COLOR:none`, the file keeps its text until
  the colour is next chosen). It is replayed to every new page
  (`is_replayed_command`) and echoed to every page.
- **To heimdall** (`stnident`, `include/station_info.hpp`): the identity
  goes to heimdall's control port as `{"command":"set_station_identity",
  "callsign":"...","color":"..."}` - after the startup settings replay
  (`ControlHandler::apply_persisted_settings` -> `stnident::settings_ready`,
  so never a default before the settings are loaded), after every change
  of either value, and again on every new control connection (heimdall
  restarted): `DataReceiver` numbers the control link's connections
  (`control_connection()`; `send_control_command_on()` returns the one a
  command went out on) and `stnident::push()`, called from the status
  thread's drain (every ~1 s) and from the two handlers, sends when the
  text or the connection differs from the last attempt. A send that failed
  waits for the next connection (the drain reconnects every 5 s). Nothing
  is sent during a debug playback.
- **The callsign in the JSON**: `json_escape` (quotes, backslashes, control
  characters; non-ASCII as UTF-8, invalid UTF-8 as U+FFFD), and its first
  character, when ASCII, as a `\u00XX` escape: heimdall's control server
  finds commands by substring (`"restart"`, `"get_status"`, ...), so a
  callsign "restart" between the JSON quotes would restart heimdall - an
  older one too, which doesn't know the command. Escaped, no `"<word>"`
  can form (`"restart"` -> `"restart"`); an empty callsign is `""`.
- **An older heimdall** answers `{"status":"error","message":"Unknown
  command"}`. kraken_doa ignores it; `stnident::ingest` (on the drain)
  writes one stdout line per control connection when such a reply follows
  an identity push (a reply doesn't name its command, so the line says
  "an older heimdall without set_station_identity?").
- **Tests** (2026-11-28, `t_push.py` in the job's scratch directory, 39
  checks, a fake heimdall on test ports that logs every control line and
  can drop its control clients / act as an older heimdall): one push after
  the connect with the loaded values, after the replay began; pushes on a
  callsign and a colour change; valid JSON that decodes back for
  `Störfunk №1 "x" \ back<TAB>tab`; no `"restart"` / `"get_status"` /
  `"set_frequency"` substring for those callsigns, `""` for an empty one;
  bogus / empty / wrong-case / padded colours refused (no echo, no push,
  not saved, the replay unchanged); the listener restarted -> pushed again,
  once; an older heimdall -> one log line for three pushes, a retune and
  the next identity change still go through, at most one more line on a
  new connection; the colour survives a receiver restart and is in the
  first push; a saved `"bogus"` loads as `none` (replay and push).

## Array offset (2026-12-22: clockwise)

`ARRAY_OFFSET:<deg>` = how far the array is turned on its mount, degrees
clockwise seen from above, like the heading: compass bearing = heading +
offset - array-frame angle. The user's decision; until then a positive
offset was counter-clockwise (every known saved value was 0, so nothing is
converted: an older nonzero setting or recording now turns the other way).
The original krakensdr_doa is clockwise too (`gen_scanning_vectors`: thetas
+ offset). The flip is in `MUSICProcessor::setArrayOffset` /
`getArrayOffset` only: `array_offset_deg_`, `spectrum_offset_deg_` and the
bearing spectrum's `offset_deg` stay the counter-clockwise value that is
added to the angle.

The ADS-B array calibration's steering angle is therefore heading + array
offset - azimuth (`rdf_mapper.cpp`; array-calibration.md still has the old
minus sign).

## Linear array order (2026-12-22: ANT0 on the left)

Seen from above with forward (0 deg, broadside) up, ANT0 is leftmost and the
others are to its right: phase = -2 pi k d sin(angle). As the original
krakensdr_doa (`gen_scanning_vectors`: y = -k d); the user's decision. Until
then the sign was the other way round, although the comment said "leftmost":
every ULA bearing was mirrored left / right. In step: MUSIC
(`buildAzimuthSteeringLocked`; the bearing colours and talker DoA use it),
`Beamformer::computeElementPositions`, the recorder's
`spatial:element_geometry` (x forward, y left; it had the row along x, 90 deg
off), the page's diagram, `fake_heimdall.py`, gr-krakensdr_v2's
`doa_music`.
