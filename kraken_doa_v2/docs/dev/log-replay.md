# Log replay

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

**⏯ Log replay (its controls in the Bearings window, its drawings on the 🗺 Map; UI only, every mode; kraken_doa.html "⏯ LOG REPLAY"):**
- **Since the timeline (2026-12-15; *bearing-history.md*, "The window as a
  timeline")** - read this first, the history below is kept as it was: there
  is no Live / File switch and no Replay button. A FILE opens in the window's
  one timeline (**…** -> **Open a recording file…** lists this receiver's
  files and archived days, or a file from this computer; or a drop on the
  window / the map): the window's transport drives it (`bhTrFile`; its own
  speeds 0.5x - 500x, Left / Right a row, **Back to live** closes it), the
  strip's own transport is hidden. A span of the RECORDING is no longer
  replayed: the playhead is the window's clock over the recording itself,
  and a RANGE's **Heat map on the map** loads that range through `bhReplay`
  (the "second source" below) at its end - it never plays. A file has no
  audio.
- Since 2026-11-24 (the bearings-window job; *bearing-history.md*, "The replay
  in the window"): the replay's controls - what was the strip at the bottom of
  the map, `#map-lr` - are `#lr-strip` in the Bearings window, across it under
  the history graph, and the graph shows the replay's bearings (every replay:
  a file or a span of the recording) in real time - pauses are cut only where
  the recorded time would otherwise be under a third of the axis, the longest
  first, equal ones alike, at most 24 (`lrGraphAxis`, *bearing-history.md*,
  with its case table) - and is its timeline (pointing, a click, a drag seek; the wheel and drags
  zoom and move inside it). The playback axis below (pauses over 60 s
  shortened) stays the strip's timeline's; the two meet through the time
  (`lrTOfG` -> `lrAxisOf`); the controls' position is that playing time and
  says so ("play time"), the graph's span select is real time. The controls
  have a fixed height per form, full or compact (Less / More; automatic in a
  short window, where More still shows everything; `lrUi.ctl` in
  `kraken_lr` remembers only a Less where the full ones fit). Loading a replay
  never opens a closed right-hand pane (it would narrow the receiver's display
  above the window); an open one switches to the map. The map keeps only the replay's drawings; **Layers -> Replay** is
  "its drawings on the map" (on: drawn, and the window opens on the controls;
  off: off the map, still loaded). Every way of opening a log opens the
  window; a log can also be dropped on the window, and the window has its own
  Open. Below, "the strip" means these controls, wherever this file describes
  what they do.
- Since round 3 (2026-11-25, *bearing-history.md* "The window's two modes"):
  the window has two modes, **Live** (the receiver's recording; a replay of a
  span of it) and **File** (a log to analyse: this receiver's files and this
  computer's, Open, the drop) - every way of opening a log lands in File, a
  replay plays on only where it is seen (the window on its mode, or its
  drawings on a shown map). The timeline shows **times** (`lrTlTimes`: each
  stretch's start, then a step's local grid where a label fits, the date
  where the day changes; after a shortened pause the time the log goes on at).
  **To the end** (the transport's >| after "next", the End key; 2026-11-29,
  `lrToEnd`): the playhead on the last row, playing stopped there - the
  heat map, the track and the dots of the whole replay (or of the whole
  selection); pressed at the end it does nothing. In Live the end of the
  span fetched; the graph's Now goes to the present.
  **Selected timeframes** (Ctrl / Cmd + drag on the graph or the timeline,
  Select on touch; a right click or a tap removes one; Clear) are the only
  rows that feed the heat map - `lrHeat` gets `sel` - and the only rows with a
  **Power** dot on the map (`lrPowSelK`, the same rule `lrSelRowsIn`: nothing
  selected = every row; something selected = exactly the rows inside, none
  when no row is; the dots keep the log's colour range, so a dot keeps its
  colour when the selection changes; the track, the bearing lines, the lobe
  and the playhead's marker stay as they are - the route stays whole) - and, with a selection,
  the rows that stand still are combined per 30 m place into one record (a
  fixed station's **combined bearing**, drawn on the map from the place,
  in the controls' heat line). The graph's **bearing frame** (relative, from
  north as recorded / by the GPS course / by the compass / by the fixed
  heading; `o.gh` / `o.ch` per row) does not change the heat map or the map,
  which keep each row's own heading.
- The user's request (2026-10-20): load and simulate KrakenSDR DoA log files
  of the Android app (krakensdr_rdf_android - its newer SQLite and its older
  CSV), plot them on the map, scrub the timeline, replay at various speeds.
  The receiver's own 📝 DoA Recording (doa_logger.cpp) writes the SAME
  formats, so it replays too (its box: 🗺 Replay = `replaySelected()`,
  fetched from `recordings/<name>` like the download). Since 2026-11-22 the
  receiver's DoA rows are the bearing history's (*bearing-history.md*: kept
  all the time at the row interval); its files - a LOG_START..LOG_STOP
  session, a `BRG_HIST_EXPORT` - and `GET /bearing_history/export` (a span of
  the history: the replay's second source) are written by the old logger's
  code (`format_doa_csv_line`, `DoaFileWriter`), so the formats below are
  unchanged: rows of every VFO interleaved in time order, SQLite
  `decimator_id` = the VFO, `meta` format_version 1 / app kraken_doa_v2, the
  WAL folded in once the file is complete (a running session's SQLite file
  is in WAL mode as before). Rows from before that store format (a migrated
  history) are rebuilt from its seconds: one a second, power -100,
  power_db 0, the spectrum's floor at ~27 dB. Opened IN THE
  BROWSER (the Bearings window's Open; the map's Layers -> Replay - a map button until 2026-11-18,
  *map.md* - -> the controls' 📂; a file / file pair dropped
  on `#map-pane` or on the Bearings window `#info-body-brg` - `lrDropInit` -; or the box's button): nothing goes to the
  receiver, no command, no route, no library (sql.js etc. would need a CDN
  or a vendored file + route: the page parses everything itself)
- The second source (2026-11-22, the bearing-timeline job; D5 / D6 in
  *bearing-history.md*; since the timeline it is reached only from a range's
  / the view's **Heat map on the map**, the Replay button is gone): the
  Bearings panel's **Replay** (`bhReplay`) fetches
  the span its history graph shows, of the panel's VFO's frequency (its
  track), from `GET bearing_history/export?...&fmt=sqlite&max=120000` (the
  request header `X-Kraken-Export: 1` - `bhExportHeaders()`, the one place -
  and the token) and hands the body to `lrLoadBuffer(name, buf, null, src)`:
  the same worker, parser, engine and strip as a file. `lr.src` = {kind
  'hist', vfo, track, mhz, t0, t1, now, rows, every}; the strip names it
  ("History D0 433.0500 MHz", "from the DoA recording · <span> · N rows"),
  and a span that reached the present gets a refresh button (`#lr-newer`:
  [t0, now] again, the playhead kept, playing on). Above 120,000 rows the
  receiver sends one row of each k, the strongest (`X-Kraken-Every`;
  *bearing-history.md*); such a replay shows a row until the next kept one
  (`lr.hold`, 2.5 x the median spacing, at least `LR_HOLD`; a file keeps
  `LR_HOLD`). The fetch is tied to the load sequence and aborted when the
  strip closes or another log opens: a stale answer never loads. Only the panel's VFO (one track): every
  VFO's rows are an Export + the box's Replay. While it is open the
  replay's playhead is the moment of its VFO: the DoA display shows its row
  (`bhOnReplay`, called from `lrSeekAxis` / `lrTick` / `lrSeekRow` /
  `lrSetSig` / `lrClose` / `lrLoadBuffer` / `lrToggle` / `lrPlay`); Esc lets go of the
  DoA display (the replay stays; Play, a seek or the graph take it again),
  Close closes it. The graph shows and seeks every replay (since
  2026-11-24); a file's replay never takes a DoA display (`lr.src` null).
- Formats (the Android code: `data/log/FastLogParser.kt`, `LogEntry.kt`,
  `data/log/SqliteLogFormat.kt`, `HeatMap.kt`): CSV without a header, ", "
  separated (the app's reserved fields "R,R,R,R" without spaces; the
  server's with), the layout by FIELD COUNT - 6 (ts, lat, lon, gps heading,
  compass heading, bearing), 8 (+ confidence, power), exactly 373 (2021: ts,
  lat, lon, gps, compass, bearing, conf, power, freq Hz, antenna, latency,
  heading mode, 360 spectrum), >= 377 (the DOA_value.html line: ts, bearing,
  conf, power, freq Hz, antenna, latency, station id, lat, lon, gps heading,
  compass heading, heading mode, 4 reserved, 360 spectrum - the app's
  distance-gated rows carry N<count>,X<m>,E<range> there); a line of >= 753
  fields = several records (a DOA_value.html body whose newlines were lost:
  split before each "<12-14 digit timestamp>," not after a comma). SQLite:
  `entries` (ts_ms, decimator_id - the server's VFO, the app's NULL -,
  bearing_deg, confidence, power_db, freq_hz, antenna, station_id, lat, lon,
  gps_heading, compass_heading, heading_sensor, spectrum BLOB u8 x
  spectrum_len scaled spec_min_db .. spec_max_db; the app adds latency +
  reserved1-4 - ALTER TABLE on a server file, so old rows are short) + `meta`
  (format_version 1, app krakensdr_rdf_android | kraken_doa_v2). Conventions:
  epoch ms; the spectrum 360 x 1 deg COUNTER-CLOCKWISE from the array's
  front, dB above its minimum (clamped -100); the bearing CLOCKWISE from the
  heading (360 - argmax); bearing from north = heading + bearing, i.e. the
  bearing from north B is at spectrum index heading - B; the heading = the compass field in
  COMPASS mode, else the GPS one (KRAKEN / MANUAL write it into both).
  Confidence / power scales differ per server generation (only displayed)
- A log RE-SAVED BY A SPREADSHEET (the user's OneDrive "KrakenSDR Android
  Logs": 040723-106700-hunt1.csv + its copy, 030823-gsm.csv) is read too
  (the user's request 2026-10-20, `lrDecodeText` / `lrParseCsv` /
  `lrRetime`): Excel's General format writes the 13-digit timestamps as
  1.68843E+12 - 6 significant digits = rounded to 10^7 ms (2.8 h), every row
  of a drive at one or two "moments" (speed / turn rate came out NaN: no
  heat map); numbers lose the space after the separator, text keeps it
  (" UCA"); rows padded to the longest with empty fields (a 2021-layout row
  then had the newest layout's count - trailing empty fields are dropped
  before counting: 372 / 373 = 2021, >= 377 newest); European locales ';'
  + decimal commas; "Unicode text" = UTF-16 (BOM) + tabs; quoted fields.
  The rounding step comes from the digits kept (`tsStep`; also found when
  every timestamp is a multiple of >= 10^5 ms and repeats within a signal -
  re-saved as plain numbers). Times are REBUILT in file order from the track:
  the clock advances one GPS fix per change of position (the row rate varies
  20/s .. 1/2.4 s between logs, the fix rate much less: 1.2-2.4 s per fix in
  the 20 intact logs, median 1.6 = `LR_FIX_MS`); a group of rows at one
  position longer than the run's median (a stop; several VFOs per fix) takes
  its share; the pace is fitted where the rounded value steps twice (> 2.8 h
  logs: a 10 h synthetic drive to 0 s), else assumed; placed next to an
  intact row (the app appended after the save - only when the run still
  fits its rounded values: rows appended days later aren't glued on), else
  on a step of the rounded value (it passes the step's middle there), else
  centred in its rounding step (time of day +-1.4 h). The strip says so
  (`.lr-warn`, "≈" on the clock). No length to type in ("The drive took [N]
  min", removed 2026-12-23): speed and turn rate come from these times and
  gate the rows (< 2 m/s, > 8 deg/s), so a wrong length emptied the heat map
  (a 14 min drive: 80 bearings, 26 at 60 min, none at 120; another's estimate
  2.3 km off), while the assumed pace gives 2-11 m on the three logs tried. Checked
  (scratch t_excel.mjs on 20 intact logs x 4 damaged forms - Excel CSV,
  ';' + decimal comma, UTF-16 tabs, half damaged): the same rows, positions,
  bearings; estimates 0-391 m from the originals' (median ~5 m), bearings
  as many, rebuilt duration 0.66-1.41x the real (median 1.04); 77 / 80 - the
  misses are kiwi-433-110823 (51 rows, one per 4.6 s: time 3x too short,
  more rows over the 8 deg/s turn limit, 7 vs 16 bearings, its estimate
  still 103 m from the original's).
  tools/replay_validate.mjs has two spreadsheet layouts
- The worker (`lrWorkerMain`, started from a Blob of its source like the
  viewshed's; `self.lrTest` exposes it to node):
  - its own READ-ONLY SQLITE READER (`sqlOpen`: header, table b-trees +
    overflow chains, index b-trees for WITHOUT ROWID, records incl. int48 /
    int64, UTF-16 databases, the INTEGER PRIMARY KEY = rowid,
    `sqlParseCreate` for the column names). A `-wal` file's COMMITTED frames
    (salts + chained checksums, up to the last commit frame) are laid over
    the pages: the server's recordings are WAL mode (checkpointed every 30 s
    + at stop), the app copies its file in DELETE mode. A -wal that breaks
    the read is dropped (read again without it, `walBad` shown); the page
    only pairs `x.db-wal` with `x.db` (a WAL names no database - SQLite
    itself can't tell either)
  - `lrParse`: rows sorted by time (stable); per row the heading by mode,
    bearing from north (logged bearing, else 360 - the spectrum's argmax),
    speed from the TRACK of every row (+-3 s; sparse distance-gated rows:
    neighbours within 30 s), turn rate from the signal's neighbouring rows
    (<= 3 s), "dup" = the same spectrum as the signal's previous row (the
    same DoA frame logged again - the app's poll / the server's held body);
    signals = frequency (+ VFO); the spectrum kept ONLY as the display lobe
    (linear 10^(dB/10) min..max -> u8, the live map's scale) + its linear
    floor `lmin` (the heat map rebuilds the linear spectrum from the two;
    a Float32 spectrum per row cost 1.4 KB). Arrays go to the page by
    structured clone (the worker keeps its copy for the heat jobs)
  - THE MOBILE DF ENGINE PORTED (`RdfGate` / `RdfGrid` / `RdfSolver`,
    `rdfNorthLobe`; src/rdf_engine.cpp line by line - KEEP THE TWO ALIKE,
    `tools/replay_validate.mjs --cpp` compares them) and fed like
    rdf_mapper.cpp feeds it: GPS heading rows only at >= 2 m/s and <= 8
    deg/s turning (compass / KrakenSDR / manual heading: <= 30 deg/s), sigma
    hypot(2, GPS 1.5 + 8 / speed | 4), the gate's range from the current
    estimate (mode mass > 0.5); bearing-only rows (6 / 8 fields) get a
    Gaussian lobe of hypot(5, heading sigma). `estimate()` leaves out the
    offset posterior (`offset(e)`: only for snapshots - it was ~40 % of a
    record's time); estimates / marginals cached per grid version.
    Measured: ~10-16 ms per record in Chrome / node (0.7-2.6 s for the
    sample drives, 20-26 s for a 2 h 2-VFO log of 1404 records)
  - THE FAST PATH (2026-12-20, W12; JS only - the C++ engine and the port
    are unchanged): a heat job's solver is `new RdfSolver(km, 256, {fast,
    partial: m.last})`. While every record is from ONE position (a fixed
    station: an ID's or a lane's range heat map from the receiver; within
    1e-9 deg) every cell of every grid holds every record (a scroll's
    incoming cells get them all too), so a cell's L is the records'
    log-likelihood ratios summed per bin (the solver's `S`, Float64) read at
    the cell's bin and fraction: nothing is added per cell per record.
    `RdfGrid.fpGeo` keeps per cell its bin / fraction per offset plane (what
    `addRect` computes for a record from there), the near cells, and the
    cells by block (half a degree of bearing); `fpL` makes L (Float32) only
    where L itself is needed (snapshots: raster, offset); `fpEstimate` bounds
    each block's marginal from the largest S its cells read and reads only
    the blocks that can hold the top, the mode (w >= 1e-4) or a weight above
    e^-45 of the top's. With `partial` (a range's heat map: shown at its end)
    a record whose top cell has a ray from the station to the window's edge
    inside the mode is left `{part, edge}` - at the edge no fine grid and no
    pull follow, so its decisions are the same; each snapshot and the end
    make the estimate whole (`full()`), the page shows a snapshot's estimate
    between them (`lrEstAt` steps over `part` rows). A record from another
    position ends it for the job: the grids' L made, the records added one by
    one from there. Equal to the engine to float32 rounding (the same terms
    summed in another order; `replay_validate.mjs` 3b: confident estimates
    within 0.0001 m, the pictures within 1 level, the same windows and fine
    grids; estimates at the grid's edge may sit elsewhere on their ridge, as
    C++ vs JS). Measured (dev machine, Chromium): the 24 h ID of
    *bearing-history.md* "An ID's heat map" 129 s -> 3.0 s (0.6 ms a
    record), the six-aircraft scene's ID 2.0 s -> 0.12 s; a moving receiver's
    log as before
  - DATA POINTS (rows of this receiver's recording since 2026-12-17,
    *mobile-df.md* / *bearing-history.md* *Data points*): recognised from
    the row (CSV field 14 `P<flags>`, SQLite `row_flags` with bit 1), their
    spectrum kept as the receiver keeps it (`rdfRowQText` / `rdfRowQU8`),
    and in `lrHeat` each bearing of the map (bit 2) is rebuilt
    (`rdfRowToLobe` at the row's heading) and added 1:1 - no `RdfGate`, no
    speed / turn / duplicate / place rule: the replay gives the live map's
    records. Bit 2 off: counted ("data points not on the map"), left out.
    A point with no frame in its lobe (bits 8-17 = 0) has heading fields 0
    and an array-frame spectrum: `lrParse` reads it as a row without a
    heading (`o.hdg` / `o.brg` / `o.gh` / `o.ch` NaN; `o.rel` kept), so no
    north-referenced view (its lobe on the map, the bearing plot, "As
    recorded") turns it to north
    They make no places (cut C2). Rows without the flags go the way above,
    unchanged; a mixed log runs both in time order
  - a heat job (`lrHeat`, op 'heat' {job, sig, rangeKm}) runs in 80 ms
    slices (a newer job / cancel / load gets in between): per record its
    estimate (`ests`, keyed by the time the window CLOSED - when it was
    known), and SNAPSHOTS of the coarse + fine rasters (12 nats, row 0
    north, `RDF_LUT` colours) every max(1 s, duration / 400) - <= ~400 x 80
    KB; rasters transferred. Progress `pct` + `why` (used / slow / turning /
    dup / nopos / nohdg / nolobe; since round 3 also unsel - outside the
    selected timeframes - and placed - rows combined per place). With a
    selection (`sel`, flat [t0, t1, ...]): only its rows (a selection with no
    row of the signal: none - never all); the rows standing at one place
    (the stay-point rule `lrPlaceStays`: standing still is a fact about the
    track over time - *bearing-history.md* "FINDINGS6 and the place rule as
    safety and yield") combined into one record each (the rows' MEAN lobe,
    <= `LR_PLACE_MAX` 600 rows), never fed to the gate as well, sent with the
    snapshots as `places` ({t, t0, lat, lon, rows, used, desc: lrDirections'
    one / several / spread, fan: the mean lobe 0..255 a degree, brg / sd when
    one}) - the engine itself unchanged; a selected row in no place that does
    not move is left out (`why.still`, "standing, in no place"), a row without
    a signal (a flat spectrum, `why.nosig`) too
- Page (globals block: `lrUi` - localStorage `kraken_lr` {speed, follow,
  track, lines (s: 0 off, 30, 120, 600, -1 all), lobe, heat, power, range, ctl (the controls: auto / compact; an older full reads as auto)
  km}, rebuilt field by field -, `lr` the log, `lrOpen`, `lrReady`;
  mapDrawNow -> `lrDraw` (after v2tLobeDraw: heat snapshot <= t, track -
  driven solid amber, to come dashed on a dark underlay, broken at pauses -,
  power dots - the rows up to the playhead, with a selection only those
  inside it -, bearing lines of the window, the estimate's 95 % ellipse +
  "Replay TX ±r95", the moment's lobe around the vehicle + its bearing to
  the map's edge) and `lrDrawTop` (the vehicle arrow, over the markers)).
  Timeline: pauses > `LR_GAP` 60 s take `LR_GAPC` 4 s (`lrAxisOf` /
  `lrTimeOf`; the Android sample redoubt16sept.csv has a stray 2026 row
  after a 2022 drive - 3.9 years -> 12 min; a history replay the receiver
  thinned: pauses longer than 2.5 x its median row spacing, `lr.gap`; each
  row's place `lr.ax`); the Bearings graph has its own real-time axis
  (`lr.gax`); playback advances the axis by
  real time x speed (0.5-500x), redraws <= ~30 fps (a pause redraws the map
  and the graph at the exact place), pauses when nothing shows it - neither
  the map with its drawings on nor the Bearings window (`lrSeen`; until
  2026-11-24: when the map was hidden); Follow keeps the vehicle in the middle of the map
  every frame while the drawings are on (`lrFollow`; it used to re-centre in one jump when the vehicle
  neared an edge - the user's 2026-10-21 request); a drag of the map (the
  view moved > 3 px from where Follow put it at the same zoom,
  `lr.followAt`) turns Follow off, a wheel zoom keeps it. The heat
  snapshots carry their window (c / half / rot) and are drawn by
  `rdfGridDraw` like the live map's. A row is shown up to `LR_HOLD` 30 s; the vehicle is
  interpolated between rows <= 10 s apart. The controls `#lr-strip` (in the
  Bearings window under the graph since 2026-11-24; until then `#map-lr` at the
  bottom of the map, like the path-loss strip, `.map-pane.lr-open` + `--lr-h`
  lifting the map's panels - gone): name / format / signal list, open /
  refresh / fit / Close, transport (⏮ ⏴ ▶ ⏵, speed,
  date-time, position / length in playing time - "play time" when pauses
  are shortened), layer buttons, ±range, the timeline
  canvas (`lrTlDraw`: per pixel column the strongest row - height + colour
  = power over the log's 5-95 % range -, white dots = the bearings that went
  into the heat map, dashed = a shortened pause, green bar = the heat job's
  progress, playhead; base layer cached; a light band = the part the
  Bearings graph shows when it is zoomed in, `lrTlView`; since round 3 the
  times in a lane under it - over it when compact - and the selected
  timeframes, `lrTlSel`, blue bands), the moment's row + "Heat map: N of
  M bearings · TX ±r · distance / bearing from the vehicle", offset when
  measured. Kept as it was in the window: the horizontal timeline is the
  overview of the whole replay - power, the bearings that went into the heat
  map, the heat job's progress -, the graph above it the zoomable bearing
  view; both draw one clock. Keys on the strip: Space / k, ← →, Home / End. A click on the
  track (`lrHit`, 8 px; after markers / decoder points / masts / AI layers)
  jumps there (the graph brings the playhead into view); ⤢ (fit all) includes the drive; the status line's "No
  positions yet" hint is left out while the drawings are on
- Tests (job scratch ae566749 lr/; node = Pinokio's v24, MSYS2 g++ for the
  C++): the SQLite reader vs Python's sqlite3 on 512 B / 4 / 64 KB pages,
  overflow BLOBs, WITHOUT ROWID, ALTER TABLE, UTF-16, an uncheckpointed WAL
  (12 / 12); every Android sample CSV (krakensdr_rdf_android root +
  travelsimulator/) parsed - three drives of the same "redoubt" transmitter
  (2021 400 MHz, 2021 "home", 2022 416.588 MHz) agree within ~150 m (r95
  98-187 m); SQLite made from them in both writers' schemas (+ the server's
  WAL tail) = the CSV's rows, bearings and estimate to 0.0 m; the engine
  port vs the C++ (cmp_engine / tools/rdf_cmp.cpp) on three real drives:
  rasters identical (<= 1 step), offsets to 4 decimals, estimates <= 1.3 m
  (float32 vs double); a synthetic drive around a known transmitter in
  every layout + COMPASS mode with a garbage GPS field: 4-37 m off
  (`tools/replay_validate.mjs`, committed); headless Chrome (t_ui.mjs, 35
  checks, real mouse / keys): the Replay button, file load, fit, the end /
  mid-drive estimate, play / pause at 50x, timeline drag, ←, Space, a click
  on the track, the layer buttons + kraken_lr, range, a path-loss strip
  standing on it, ⤢, a multi-VFO receiver log (signal list, "no heat map:
  standing still"), a dropped SQLite + -wal pair, a -wal alone, a non-log
  file, the DoA Recording box's 🗺 Replay (since round 3: File's list's Open), phone width, ✕, reload, damaged
  localStorage, no page exceptions; t_perf.mjs: a 2 h 2-VFO 149 MB CSV
  (57,600 rows) loads in 3.3 s, heat in ~26 s, a frame <= ~10 ms with all
  lines + power dots, 60 MB JS heap

