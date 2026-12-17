# Mobile direction finding

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

**Mobile direction finding (🗺 Map, coherent mode; `src/rdf_engine.cpp`, `src/rdf_mapper.cpp`):**
- Live lobes: the sampler thread (rdf_mapper, 10 Hz) takes every NEW MUSIC
  frame of every VFO with DoA (`getResultStampMs` changes; not
  `isResultStale`), turns it to the north frame with the station heading
  (bearing from north tau of array angle b: tau = heading - b; b unit circle
  CCW from ANT0 = vehicle front) and publishes it as 720 x 0.5 deg u8 - the
  pseudospectrum LINEAR, min..max, the MUSIC DoA plot's (PolarPlot) scale; a
  dB scale drew a far fatter lobe than the plot - + the sub-bin peak in `{"rdf":{on, range_km, gate:{mode,
  m, s}, state, station {lat, lon, hdg, spd, src}, vfos:[{id, mhz, lobe, peak, conf, held, frames,
  gate_m, moved_m, records, gate_s, wait_s[, late]}]}}` (websocket_server rdf_timer, 2 Hz; *Record
  gate* below).
  `held` = GPS course while slower than MIN_SPEED (drawn dashed)
- Time alignment (the Android app pairs a frame with the latest fix): the
  GPS track is kept 20 s (fix valid time = local receive time -
  FIX_LATENCY_S 0.15 s); a frame is placed at its stamp - FRAME_LAG_S 0.3 s
  and gets the interpolated position + heading (circular) + the turn rate
  over +-0.5 s (`fix_at`)
- Gating per frame (`state`): coherent mode + DoA on + a fix (< 3 s old) +
  no noise-source calibration (`doa_is_calibrating`) + collecting on (RDF:)
  + not a static location (in distance mode) + GPS course: speed >= 2 m/s and turn rate <= 8
  deg/s (compass: <= 30 deg/s). Frame bearing sigma = hypot(2 deg MUSIC /
  site, heading: compass or static location 4, GPS course 1.5 + 8 / speed)
- `rdf::north_lobe` (rotate + interpolate + Gaussian blur + normalise) ->
  `rdf::Gate` per VFO: frames are combined as the normalised GEOMETRIC mean
  of their (5 % floored) probabilities - repeated views of one bearing
  multiply (an arithmetic mean only widened the lobe and lost to the
  Android app in the simulator) - and the window closes after R *
  tan(3 deg) of travel, 15-60 m (R = distance to the estimate, 1 km before
  one); a pause > 10 s drops the window, > 90 s without closing too.
  Stopped = no records (no double counting). Since 2026-12-16 the distance
  can be fixed, or the window closed by time instead (*Record gate* below)
- `rdf::Grid`: cells in METRES (azimuthal equidistant around an origin,
  n x n), cell bearing = planar angle in that frame + the meridian
  convergence at the record (exact to << 0.1 deg over 50 km; the Android
  app's grid is a lat/lon lattice). Each record adds alpha (0.5) * ln((1 -
  eps) * p(bearing - delta) * BINS + eps) (log-likelihood ratio vs "no
  information", eps 0.05 = multipath / outlier floor; p linear-interpolated
  on 0.5 deg bins) per offset plane delta in {-8..8 step 2} deg; cells within
  max(30 m, 1.5 cells) of the record get 0 (the bearing of a cell around the
  receiver is undefined). Marginal M = log-sum-exp over delta with a N(0, 4
  deg) prior: a systematic rotation of all bearings (array mounting,
  compass) is integrated out instead of fitted + applied (the Android app's
  CAL sweep) - the offset's posterior mean / sd is reported. Posterior read
  scale s = min(1, 40 / (alpha * records)) (systematic errors don't average
  out). `estimate()`: MAP cell + parabola per axis (the posterior mean of a
  banana-shaped early posterior is far off), the main mode (8-connected
  cells >= 1e-4 of the peak) -> covariance ellipse (+ a cell's variance),
  50 / 95 % HPD radii, mode mass, `at_edge`
- `rdf::Solver`: coarse grid 256 x 256 over +-range_km (default 10 -> 78 m
  cells), fine grid 128 x 128 around a confident coarse estimate (mode mass
  > 0.5, not at the edge, r95 < range / 3; half = clamp(4 * r95, 250 m,
  range / 3)); the estimate comes from the fine grid while its mode isn't at
  its edge. Max 4000 records (then the older half is thinned)
- SLIDING WINDOWS (the user's request 2026-10-21: "the heatmap moves
  smoothly as the vehicle moves, rather than in jumps when the vehicle nears
  the edge"; before, the coarse grid stayed on its first record until the
  vehicle was 0.7 range out and was then REBUILT around a new centre - a ~7
  km jump of the heat map, 5 of the user's 20 Android logs had one - and the
  fine grid was rebuilt each time the estimate moved 0.3 of its size). Each
  `rdf::Grid` is now a window onto a fixed metric frame (azimuthal
  equidistant around `lat0 / lon0`; the window centre `cx / cy`, cells at
  cx - half + (i + 0.5) cell) that `scroll(di, dj, recs, count)`s by WHOLE
  cells: the cells it keeps keep their sums (exact - their frame
  coordinates don't change), the column / row bands coming in get every
  record (`add_rect`); bit-identical to a window built there (scratch
  t_scroll.cpp, 22 shifts incl. >= n). The coarse window follows the VEHICLE
  (`follow_coarse`, before each record is added: centred on it, the LAST
  confident estimate - `pull_` - kept within KEEP_EST 0.7 of the half-width,
  at most FOLLOW_STEP 2 cells a record or 1.5x what the vehicle moved -
  never lags it); the fine window follows the ESTIMATE (scrolls; rebuilt
  only when its size must change > 1.6x or it jumps >= half its width).
  Past REANCHOR_M 100 km from the frame's origin a window gets a new frame
  there (the same place on the map). Away from the origin the frame's north
  isn't true north (meridian convergence: -0.32 deg 47 km east at 37 S):
  `Grid::north_deg()` -> the grid message's `rot`, the ellipse's `ang` is
  turned to true north. Cost: each scroll = the band's cells x all records
  (~records x 15 us on a desktop per cell column); a long drive is CHEAPER
  than before (no rebuilds: 30 km, 900 records 48.5 -> 17 ms per record),
  a drive that never left the old 7 km pays the bands (the JS replay:
  0.7-16 s for the user's logs, ~+10 %; a 2 h 4-rows/s log 26 -> 41 s). The
  simulator (tools/rdf_sim.cpp, 40 x 5 / 15 min) gives the same errors and
  95 % hits as before (36 / 40, 40 / 40); the user's logs the same
  estimates (0-57 m apart)
- Engine thread (rdf_mapper): owns the solvers; a VFO retuned by more than
  10 kHz starts over (its old session is parked by frequency); records are
  saved to `rdf_session.bin` (cwd, gitignored; "KRDF1" + blocks of freq,
  saved time, records with the lobe as u8 log probability over 20 nats) every
  30 s and at shutdown, and a VFO on a frequency within 5 kHz of a saved
  (< 24 h) session resumes it. Since the per-talker maps the file is
  "KRDF2" (each block also carries the talker ID, "" = the VFO; "KRDF1" is
  still read) and every map is keyed VFO + talker (`Key` in rdf_mapper.cpp) Grid messages at most every 2 s per VFO:
  `{"rdf_grid":{vfo, mhz, records, range_km, nats, coarse/fine:{n, cell_m,
  nw, se, c: [lat, lon] (the window's centre), half (m), rot (deg: the
  true bearing of its "up" - the page's `rdfGridDraw` draws the raster
  there turned by it; a page from before stretches it between nw and se),
  data (b64 u8, row 0 north, 255 * (1 + s (M - Mmax) / 12 nats))},
  one_place (every record within 15 m of the first: est null; *Record
  gate*), est:{lat, lon, r50, r95, a, b, ang, mass, edge, off, off_sd}, lines:[[lat,
  lon, bearing, t]] (last 150 records)}}`; `GET_RDF` (page opening the map)
  makes the next push carry every VFO
- Right-hand pane tabs (coherent mode, map on): MUSIC DoA | 🗺 Map | ⊞ Both
  (`mapState.tab` 'both' -> body class `rp-both`: the DoA displays on top -
  side by side - and the map below, `#rp-vsplit` divider dragging
  `mapState.dh` -> `--doa-h`, double-click = 42 %; `rpApplySplit`)
- UI (kraken_doa.html "Mobile DF" block): "📡 DF" panel bottom-left of the
  map (coherent only, hidden until the first `rdf` message): VFO select (All
  / Dn), Lobe / Lines / Heat toggles (`mapState.rdf*`, localStorage; in the
  map's Layers popover, group Direction finding, since 2026-11-18 - they
  were buttons in this panel's header: *map.md*, *Layers popover*;
  Lobe = the lobe shapes, Lines = EVERY bearing line: the lobes' peak lines,
  a talker's earlier bearings, the driving records' lines - the peak lines
  used to come with Lobe, so Lines did nothing at a fixed station),
  Collect (RDF:), Range (RDF_RANGE_KM:), ◎ (centre on the estimate), Reset,
  then its own line Heat map bearing (RDF_GATE*: *Record gate*, also in the
  sidebar's MUSIC DoA box);
  status per VFO (bearings, next in N m / next in N s, TX +-r95, edge / mode-mass
  warnings, measured offset when |off| >= 2 deg and > 2 sd after 20
  records) and the reason frames aren't used (`RDF_STATE`). `rdfDraw` (in
  `mapDrawNow` before the rings): heat canvases (`RDF_LUT` blue..red,
  transparent below 8 %) drawn by `rdfGridDraw` - a square of 2 x half
  around c, turned by rot (nw / se from an older receiver), bearing lines (1.5x the
  range, older fainter), estimate X + 2.45-sigma (95 %) ellipse (dashed at the
  edge), lobes (radius 0.3 of the map, dashed when held) + the peak line,
  the heading tick. Heat map: the selected VFO's, or in All the only VFO
  that has one
- Simulator (`tools/rdf_sim.cpp`, `g++ -std=c++20 -O2 -Iinclude
  tools/rdf_sim.cpp src/rdf_engine.cpp`): Monte-Carlo drives (2.5 deg noise,
  +-5 deg mounting offset, 25 % multipath stretches with a stronger
  reflection, lagging GPS course, 0.4 s frame latency) vs a re-implementation
  of the Android app's choices (dB-averaged 20 m windows, 3 deg blur, alpha
  0.25, cap 25, nearest bin, best-offset sweep -6..6, latest fix). Env knobs
  SIM_CLEAN, SIM_MP, SIM_ALPHA, SIM_ESS, SIM_GATE_MAX, SIM_RANGE0, SIM_NOMARG,
  SIM_MAP. Result: equal or better accuracy, a 95 % region that holds the
  transmitter (40/40 vs the Android-style 28/40 on 5-minute drives), the
  mounting offset measured to ~0.5 deg (see the report in the commit / chat)
- End-to-end test (scratchpad h/t_rdf.py + e2e5/fake_drive.py: fake gpsd on
  12947 via `KRAKEN_GPSD_PORT` + a fake heimdall streaming a 5-element UCA
  tone from a hidden transmitter along a driven loop): lobe within 0.2 deg
  of the true bearing, estimate within ~10 m after 26 bearings, VFO select,
  Reset


**Record gate: distance or time (2026-12-16; `rdf::Gate` / `GateCfg` in
`rdf_engine`, the sampler in `rdf_mapper.cpp`).** Carl: "Make the heatmap
recording distances a user setting. We should be able to switch between
distance based gating, and time based gating. Time based gating is useful
for fixed stations, and distance based, useful for moving platforms. The
heatmap should also be plotted for stationary stations."
- Settings (persisted next to `RDF_RANGE_KM:`, replayed to new pages; an
  invalid value is refused - not saved, not echoed; the page redraws from
  the status, no optimistic update): `RDF_GATE:distance|time` (default
  distance), `RDF_GATE_M:<0 = automatic | 5-1000>` (default 0),
  `RDF_GATE_S:<1-3600>` (default 10; whole metres / seconds, a fraction
  is rounded and the applied value echoed). Status: `rdf.gate {mode, m,
  s, eff, fixed}` - `mode` / `m` / `s` the stored settings, `eff` the mode
  in use (`distance` | `time`), `fixed` true while the station is a fixed
  one (below); per VFO / talker `gate_m` / `moved_m` (the mode in use is
  distance, else 0), `gate_s` (time, else 0), `wait_s` (time: s until the
  open window's period ends, null without one) and `late` (only when > 0:
  frames dropped as late). The AI view: `get_bearings` -> `heat_map
  {collect, gate}` (its note explains eff / fixed).
- **A fixed station records by time, whatever `RDF_GATE:` says** (job
  438fcc9a round 3: the user, after trying the first version live: "I
  don't see where to choose between distance based gating, or time based.
  Also the heatmap still isn't showing for a fixed non-moving station" - a
  static location with the default `distance` built nothing). A station
  whose heading is FIXED - a static location, or a GPS station's typed
  heading (`GPS_HEADING:`, below) - is gated by time with `rdf_gate_s`
  (default 10 s); `rdf_gate` is the choice only for a station whose heading
  comes from the GPS course or a compass. `RDF_GATE:distance` is still
  accepted, stored, echoed and replayed at a fixed station; no new setting,
  no migration: a saved `"rdf_gate": "distance"` gives a heat map at a
  static location. The state `static` ("lobe only") is no longer produced
  (`RDF_STATE.static` stays in the page for a receiver from before). A
  typed heading while the station moves stays paused (`manual_moving`).
  In the sampler: `fixed_station = static || manual_heading` each pass,
  the stored `GateCfg` with its mode set to TIME while it holds, and each
  map's gate reconfigured when the settings or `fixed_station` change
  (`ever` = settings version * 2 + fixed). One restart rule for the station:
  a change of its kind (static / GPS), a static location's position or
  heading, or the typed heading (set / changed / cleared) resets every open
  window and leaves the frames from before it out (`restart_ms`, also for a
  talker's late frames) - no record holds frames of both sides; the records
  taken stay. `rdf_engine.*` is unchanged.
- Distance mode = the gate as it was. `m` 0 (automatic) gives records
  bit-identical to the old code (R * tan(3 deg), 15-60 m); a fixed `m` has
  no clamp and no range dependence; the pause > 10 s, the 90 s and the
  2-frame rules stay. Used only while the station is not fixed.
- Time mode: a window opens with its first frame (frame time t0 = stamp -
  FRAME_LAG) and covers [t0, t0 + period). A frame at or after its end
  closes it - one record when it holds >= 2 frames (normalised geometric
  mean, mean position as offsets from the first frame, antimeridian-safe)
  - and opens the next one. Without further frames the sampler POLLS every
  map's gate (VFOs and talkers) each tick with t - FRAME_LAG - late: the
  window is closed once no frame of its period can still arrive. Late =
  `GATE_LATE_VFO_S` 1 s for a VFO (its frame is taken by the next 10 Hz
  tick: measured below), `GATE_LATE_TALKER_S` 7 s for a talker (frames
  wait in TalkerDoa until their radio is named, at most
  tdoa::FRAME_WAIT_S 6 s; a static_assert keeps the two in step). A
  record is therefore made at most period + FRAME_LAG + late + one tick
  after its window's first frame (wall time). A frame older than the open
  window's t0, or older than the end of a period already closed
  (`closed_until`), is dropped and counted (`late`): it never opens a
  second window inside a recorded period and no frame is in two records.
  Frames farther than the distance gate (auto or fixed) from the window's
  first frame are left out (counted as `far`). No pause / 90 s rule.
- Time mode takes a static location or a typed heading (heading sigma 4
  deg, like a compass) and a GPS with a compass standing still or moving; a GPS course alone
  still needs >= 2 m/s (`slow`: the last course is not held). Collect off
  drops the open windows; calibrating, not coherent, DoA off, no fix: as
  before.
- Changes while windows are open: a change of `RDF_GATE*` reconfigures
  every gate (`Gate::configure`: the open windows START OVER, the records
  taken stay - no record is made under mixed rules); a change of the
  station (above: kind, static position / heading, typed heading) does the
  same in both modes. Reset
  of one VFO / talker leaves the others alone (per-key gates).
- Parked with a compass, distance mode: GPS jitter moves the "position" and
  closes small fixed gates (records per hour of a parked station, scratch
  t_gate, 3 / 5 / 10 m sigma + 2 % 30 m jumps): automatic 0-6, 5 m
  1700 / 3200 / 4600, 15 m 150 / 420 / 1800, 30 m 60 / 60 / 310, 60 m 0-3.
  The distance mode's tip says so; by time is the one for standing still.
- Page, two places drawn from the same status (`rdfGateRender`, one
  `RDF_GATE_UI` entry each; no optimistic update, a field being edited is
  left alone; both send `RDF_GATE:` / `_M:` / `_S:`): the Map's DF panel,
  its own line under Collect / Range / Reset - "Heat map bearing [by
  distance | by time] every [..] m | s" - and the sidebar's MUSIC DoA box,
  a group "Heat map" (`#doa-hm`: Bearing select, Every field + unit, a `?`
  tip: what a bearing of the heat map is, distance for a moving vehicle,
  time for a station that stands, a fixed station always by time, Collect /
  Range / Reset are in the DF panel). The sidebar group is there with the
  DF panel collapsed or the Map hidden. Empty distance = automatic
  (placeholder `auto`); Enter / blur sends, an invalid value reverts to the
  status's. At a fixed station (`gate.fixed`) both selects show by time,
  disabled, with a visible note "fixed station" (its tooltip says why);
  the field sets the period; the stored mode is not touched. Hidden when
  the receiver sends no `rdf.gate`. A receiver with `gate` but no `fixed`
  (063009aa): the selects enabled on the stored mode, the `static` text
  with its tip (set Heat map bearing to by time), and the slow /
  no_heading tips of that version (`RDF_STATE_NO_FIXED`; older receivers:
  `RDF_STATE_NO_TYPED`, `RDF_STATE_NO_GATE`). The texts for a new receiver
  say that a static location or a typed heading builds its heat map by
  time with nothing else to set (slow / no_heading, Collect, the DF
  button's title, the Station Information and Heading tips); a compass
  standing still still needs by time. The line shows "next in N s" in time mode; an older page on a new
  receiver shows no "next in N m" (gate_m 0). The time tip names the
  bound frames are kept within (the distance setting: its value, or
  "15-60 m (automatic distance)"), which the field does not show then. The
  JS port (`RdfGate` in lrWorkerMain) has the same config and code paths;
  the log replay keeps the defaults - a limit: a fixed station's DoA log
  (Android app or this receiver's recording) replays with the distance
  gate, so standing still it builds no heat map.
- One place: a map whose every record lies within `ONE_PLACE_M` 15 m of
  its first one has no position - the grid's estimate is only the far end
  of the wedge, at the grid's edge. The receiver decides it over ALL the
  map's records (`OnePlace` in the engine thread's EVfo, updated as records
  are added: records later thinned count, resumed ones too; once false it
  stays false until a Reset / retune clears the map), not over the 150
  lines a grid carries. 15 m: less than one automatic driven step; a parked
  GPS + compass station's jitter stays inside it most of the time.
  `rdf_grid` has `one_place: true|false` and `est` null while it is true
  (a page from before then says "not enough geometry yet"); `est` is also
  dropped from the sampler's snapshot (the automatic distance then uses
  the default range). Parked maps (retune, talker cap) keep the flag; the
  session file has no field for it, so a resumed map works it out from its
  saved records (a map thinned before saving could lose the far records
  that made it two places - only if few of them, as thinning keeps every
  other one). The page uses `one_place` when the key is there (the lines
  test only for a grid without it): no X / ellipse, none in drive mode or
  for the centre button, and "one place: a direction only". No AI tool
  reads a map's estimate (`get_bearings` reports the collecting and the
  gate only).
- A Reset (RDF_RESET, uWS thread) goes to the sampler: the maps it clears
  (all / a VFO and its talkers / one talker) start their open windows over
  in both modes, frames older than the Reset are left out of them (a
  talker's arrive up to 6 s late), and the sampler queues the engine's
  RESET jobs itself, after any record it made before - no record of
  frames from before a Reset reaches a map it cleared.
- Measured lateness (a TEST build printing t - stamp at the gate, the
  plugins' debug playback through the real pipeline): VFO frames max 0.11
  s after their stamp (+ FRAME_LAG = 0.41 s < 1 s); P25 talkers (named ~0.5
  s into a call) max 0.33 s; DMR talkers on two timeslots max 1.61 s
  (CHANNEL_HOLD 1.5 s; with the VFO's 1 s bound 25 of a talker's frames
  were dropped as late in 100 s at a 2 s period). The bound is the code's limit (FRAME_WAIT_S), not
  these: a talker named late (up to 6 s) still makes its windows.
- Tests (scratch, job 438fcc9a; each rule has a mutant that a test
  catches):
  - `t_gate.cpp` (randomized, 200 scenes, not the development seeds): the
    defaults bit for bit against bf819041's Gate (45 085 records); time
    mode against a batch transcription of the contract for in-order
    delivery (VFO, talker held 0.5-6 s: every window, 0 late, closed at
    most period + 1.4 / 7.4 s); out-of-order 0-6 s and 0-12 s (beyond the
    bound) with frames identified by their lobes: no frame in two records,
    none outside its window or beyond the gate, one record per period,
    records at their frames' mean; across the antimeridian; fixed
    distance; a static location moved by hand; settings changed mid-window.
    17 engine mutants, all caught.
  - `replay_validate.mjs --cpp` section 5: JS vs C++ in 5 configurations
    (frames late and out of order, the antimeridian); 10 JS mutants of
    RdfGate, all caught. The log replay's results are unchanged (the
    defaults); `tools/rdf_sim.cpp` output unchanged.
  - End to end (TEST build on its own ports, a fake heimdall whose MUSIC
    azimuth follows a scripted world, a fake gpsd with TPV / ATT): static +
    time 5 s (records every 5 s exactly at the station, bearings within 1.5
    deg, the wedge within 3 deg, the countdown), static + distance (by
    time now: the fixed-station tests below), GPS drives (automatic: 18 / 18 / 18 records in three runs
    of a scripted 100 s drive, bf819041's build 17 / 18 / 18 - the frames'
    timing differs run to run; 100 m: median spacing 97 m), GPS parked without a compass (`slow`) and with one
    (records), intermittent 2 s on / 20 s off with the squelch (one record
    per transmission, on time), the settings across a restart and a second
    page, invalid values refused, the AI view, two VFOs (Reset of one,
    the period changed mid-window), a static move / turn and Collect off
    mid-window, debug playback (settings not written); one place at 1 s
    over 174 records (every grid one_place, est null), across a restart
    with Collect off (the resumed map's own flag: still one place; without
    it the grid-edge estimate came back), the station moved 500 m by hand (the first
    grid with a record from there has an estimate - the fake array keeps
    its own place, so that estimate lies at the grid edge), 150 lines from
    the second place with older records from the first (still not one
    place), then a Reset (one place again); a Reset of the VFO and of all
    in the middle of a 20 s period (the next record: one full window of
    frames after it, on the page 20.4 s after). The page by real input
    (fits at 640 px, no errors, the time tip naming the distance: automatic
    / 100 m), 174 one-place records (the panel's "one place: a direction
    only", no estimate, the centre button leaves the view), the move of
    500 m (the estimate, the centre button goes to it), the new page on a
    bf819041 receiver (hidden, nothing sent) and the bf819041 page on a new
    one in time mode (no "next in N m"). 10 mapper mutants (incl. one place
    from the last 150 records, not restored on resume, not cleared by
    Reset; Reset leaving the open windows) and one page mutant (one_place
    ignored), all caught.
  - Not tested: the heading sigma of a static location (4 deg) is set by
    code only.
  - The fixed-station rule (same rig): static + stored distance, 5 s
    (records at 2.4 / 7.4 / 12.4 / 17.4 / 22.4 s after a Reset, all on 75
    deg, state ok, `gate {mode distance, eff time, fixed true}`, gate_s 5,
    one place; `RDF_GATE:distance` echoed and saved); a typed heading on a
    parked GPS with a compass, stored distance (by time on the typed
    heading; cleared: eff distance, the open window started over, no record
    in 14 s standing; set again: records only on the new heading); static
    -> GPS driving (100 m) -> static with frames flowing (each switch
    restarts the window; 13 records, each at the static location or on the
    drive track, none between; driving spaced >= 60 m, static every 5 s);
    GPS drives (eff distance, not fixed). Page, the user's path on a fresh
    settings file and browser profile, clicks only: Static + lat / lon /
    heading, then the Map: "1 bearing · next in 10 s · one place: a
    direction only" 8.8 s after opening it; the sidebar group by time / 10
    s, disabled, the note; 5 there -> the DF panel's field 5, the receiver
    5 s, records 5 s apart; KrakenPi GPS: by distance, enabled; a typed
    heading: by time, records; cleared: distance, none; the DF panel
    collapsed: the sidebar still sets the mode. This page on a 063009aa
    receiver (selects enabled, "Static location: lobe only" with the by
    time tip, the sidebar sets time, then records) and 063009aa's page on
    the new receiver ("next in N s", no errors). Mutants: the rule dropped
    for static / for typed, eff = mode, fixed never set, no restart on a
    kind change (with and without the reconfigure); the page ignoring
    fixed, the sidebar sending nothing / not following, the new page
    disabling the select on a 063009aa receiver - all caught (the restart
    without the reconfigure kept: one record from frames of both sides).
  - Not done: the log replay's gate (the defaults, above); a compass
    standing still in distance mode (still no records: by time is the
    choice there).

**Typed heading on a GPS station (2026-12-17; `GPS_HEADING:`,
`station_info.hpp`, `rdfmap::ManualMotion` in `rdf_mapper.hpp`).** Carl,
after trying the record gate: "For a parked GPS, couldn't we make it so
that we can still enter a heading manually, and then have that update based
on a time basis? The use case for this is a user who runs a GPS at a fixed
location, and knows the heading of the array."
- The setting: `GPS_HEADING:auto|<deg>` - auto (the default: the GPS's
  heading, a compass, else the course) or 0 <= deg <= 360 (360 = 0; rounded
  to 0.1 deg, the applied value echoed; text, -1, 361, NaN, inf, "12abc"
  refused). True north, clockwise, where ANT0 / the array's front faces - as
  a static location's heading. Persisted after `STATIC_LOCATION:`, replayed
  to new pages, a debug playback's change not written (the settings
  sandbox). It applies only while the location source is GPS and is kept
  across a switch to Static and back. `StationInfo::resolve()`: the fix's
  position / speed / time, the typed heading (`heading_valid`,
  `from_compass` false, `manual_heading` true) - over a compass and the
  course; a playback's station override still wins.
  `heading_source_str()` = `Manual`. The 8081 `DOA_value.html` line, the
  DoA CSV / SQLite and the web mapper's record keep their layout: the typed
  heading falls into the GPS heading column with sensor `GPS`
  (`capture_doa_record` - a static location's goes there too). Status:
  `system_status.station.gps_heading` ("auto" or the number; the page shows
  the field only when the key is there); `system_status.gps` stays the GPS's
  own; `rdf.station.src` = `manual`; the bearing history's `hdg.used` =
  `fixed` (`hdg.fixed` the typed heading, `gps` / `compass` the GPS's own
  beside it); the AI view's station gets `heading_source`.
- "static" meant two things before - the POSITION is fixed and the HEADING
  is typed. A typed heading on GPS is position live, heading typed. Every
  reader, and which of the two it means:

  | Reader | Means | With a typed GPS heading |
  |---|---|---|
  | rdf_mapper `Fix::fixed`, `fix_at` (holds the last fix) | position | static only; `Fix::manual` new: the typed heading is not interpolated between fixes and has no turn rate |
  | rdf_mapper `gps_course`, `held`, `slow`, yaw limits | heading | not a GPS course: not held, never slow, the compass's yaw limit (its yaw is 0) |
  | rdf_mapper `hs` (frame heading sigma) | heading | 4 deg, as a static location's |
  | rdf_mapper fixed station (gated by time) | heading | static or typed: time with `rdf_gate_s` whatever `rdf_gate` says (*Record gate*) |
  | rdf_mapper `cal_state` (array calibration) | heading / standing | a known heading; `moving` (> 1 m/s) stays |
  | `array_cal::add(... heading_fixed ...)` | heading | `fixed \|\| manual`: a change of the typed heading starts the collection over (call site only; `array_cal.cpp` unchanged) |
  | rdf `station.src` | heading source | `manual` (a page from before takes it as `gps`) |
  | rdf_mapper restart on a static move / turn | position + heading | unchanged for static; a typed heading changed or auto <-> typed: every open window starts over in BOTH gate modes, frames from before it are left out (`restart_ms`) |
  | bearing history `F_STATIC`, the second's `static` | position | static only; new `F_MANUAL` (64): the row's heading was typed |
  | bearing history used heading / `hf` / `hdgs.fixed` / `hdg.used` | heading | `fixed` (frame 4) - the typed heading; `hg` / `hc` the GPS's own beside |
  | bearing history `F_HDG_OK` | heading | while the station stands (not in a moving stretch) |
  | bearing history row sigma | heading | 1 deg, as a static location's there |
  | `doa_logger.cpp` 81-83, 8081, CSV export of a second | heading | GPS column, sensor GPS (no change) |
  | `message_builders.cpp` 718 | heading | `Manual` |
  | `recorder.cpp` station / track | position: GPS | unchanged: the track (the typed heading in its heading column); a playback of it takes that heading as a GPS course (dashed when slow) - not marked as typed |
  | `web_mapper.cpp` | position gpsd, heading typed | unchanged; a heading the cloud pushes back is still ignored for a GPS station |
  | `voice2text.cpp`, `ai_mcp.cpp` compass bearings | heading | use it (no change) |
  | incidents, map builder, playback test-signal position | position | no change |
  | page `mapStaticSource()` (drag / turn the station, Set station here asks) | position | GPS: unchanged |
  | page heading tick (`src !== 'static'`) | heading | drawn (the typed heading) |
  | page `rdfStaticCompass` (a talker's bearing after its lobe is gone), `bhFixedHdg` | heading | static or manual |
  | page `rgBsd` (range from signal strength) | heading | 4 deg, as a compass |
  | page range origin (`rgFits`, `skey`), one-place fallback | position | GPS: unchanged |
  | page GPS badge, drive mode's digits | heading | "(typed)"; the digits' tip names the typed heading |
- While the station moves (the HARM bound: a typed heading is only true
  while the array stands): `ManualMotion`, fed every GPS fix (its time =
  receive - FIX_LATENCY, the reported speed). A fix at >= 2.0 m/s
  (`MANUAL_MOVING_MPS` = MIN_SPEED_MPS, where the GPS course takes over)
  starts a moving stretch from the fix BEFORE it; 5 s
  (`MANUAL_STILL_S`) of fixes below 1.0 m/s (`MANUAL_STILL_MPS`) in a row
  end it. A frame whose time lies in a stretch enters no map (state
  `manual_moving`, the live lobe dashed, drive mode no bearing from north -
  the relative one stays); the start drops every open window (no record
  mixes frames from before and after a move - the array may stand turned
  after it; a move beyond the distance bound would close the window
  anyway, a shorter one would not). The state is
  the station's while it moves, frames or not. A typed-heading frame waits
  (`SVfo::held`) until a fix at or after its time is known, and in time
  mode no window closes before that fix (`ManualMotion::bound`): without
  both a frame from the second before the GPS reported the speed could
  already be in a record (t_manual: 51 of 6500 records in 60 scenes). Each
  of the two closes that gap with the stretch-start reset (end to end,
  removing only one is not caught: MT3 / MT4 below; the replica in
  t_manual catches each). The cost: a record of a typed-heading station
  comes up to one fix interval + its latency later (~1.5 s).
  The envelope (assumed - no parked gpsd log was at hand): a receiver's
  reported speed is its Doppler speed, not the position's change (a 30 m
  position jump does not show in it); parked: Rayleigh with sigma 0.05-0.25
  m/s per axis (typically < 0.5 m/s) and 1 % of fixes a spike of 1.0-1.8
  m/s. Measured on it (t_manual, below, seed 20261217): 0 stretches in 200
  receiver-hours; a vehicle pulling away at 1-3 m/s^2 is caught 1.85 s
  (median; p95 2.8 s, max 3.4 s) after it starts, at 0.5-1 m/s^2 3.5 s
  (max 5.6 s), having driven 3.6 m (median; max 8.0 m) - and the frames of
  those seconds are left out too (the stretch reaches back to the fix
  before; 1,219 of 1.49 M frames taken at 0-3 m/s while pulling away or
  stopping did get into records, none at >= 3 m/s). Beyond the envelope
  (spikes up to 3 m/s in 1 % of fixes): ~17 pauses an hour, each >= 5 s with its
  open window dropped - fewer records, never a wrong one. A GPS that
  reports no speed never pauses (the tip says to clear the heading to
  drive).
- GPS jitter, distance mode: no longer applies to a typed heading - a
  fixed station goes by time. Measured before that rule (t_manual, records
  per hour of a parked station in distance mode, sigma 3 / 5 / 10 m + 2 %
  30 m jumps): automatic 0 / 0 / 12, 5 m 1732 / 3090 / 5342, 15 m 177 /
  382 / 1700, 30 m 43 / 66 / 348, 60 m 0 / 0 / 1 - as with a compass (the
  numbers above), which is why. With time and the jitter inside
  `ONE_PLACE_M` the map says "one place: a direction only".
- Page (Station Information): a row "Heading" (number field + °,
  placeholder `GPS` = empty = from the GPS) after the static fields, shown
  only while Location is KrakenPi GPS and the status has
  `station.gps_heading` (an older receiver: hidden, nothing sent). Enter /
  blur sends `GPS_HEADING:<v>` or `GPS_HEADING:auto`; the field redraws from
  the status (no optimistic update; not a heading: back to the receiver's).
  The GPS details show "Heading N° (typed)" while one is set. RDF texts:
  `manual_moving` "Moving: the typed heading is paused" + how to drive;
  `slow` / `no_heading` name the typed heading (Station Information) - only
  for a receiver that has it (`RDF_STATE_NO_TYPED`, `rdfStateTxt`). A page from before on a new
  receiver: `src` "manual" counts as GPS there (no text for
  `manual_moving`: the panel shows the bearings only).
- Tests (scratch, job 438fcc9a brief 2, `w1/`): `gt/t_manual.cpp` -
  randomized, ManualMotion + a transcription of the sampler's use of it
  with the real `rdf::Gate` (time / distance, VFO frames in order, talker
  frames up to 6.3 s late in any order): the parked envelope (0 stretches),
  pull-away detection, no record frame in a stretch or taken at >= 3 m/s,
  records resume after every stretch, distance-mode jitter; 200 scenes /
  seed 20261217: 1.49 M frames, 22,595 records, 0 failures.
  `gt/mut_manual.py`: 10 header mutants (thresholds, the stretch's start,
  the still count, forgotten stretches, no hold, no bound) - 10 / 10 caught
  (seed 77). End to end (`e2e/t_manual_e2e.py`, the TEST build + fake
  heimdall + fake gpsd with the speed envelope): p1 parked sigma 5 m,
  typed = the array's heading, time 5 s - 8 records in 42 s, all on the
  true bearing, one place, src manual / Manual; auto there: slow, nothing
  recorded; p2 drive off at 6 m/s for 14 s and stop - no record whose
  window overlaps the drive, records only at the start or 90 m on, `manual_moving` and
  0 frames in the open window while moving, records 7.7 s after the stop;
  p2b a 40 s window open when it drives off: dropped, no record mixes the
  places; p3 typed -> typed, typed -> auto (compass), auto -> typed (time)
  and typed -> typed (distance): the open window starts over, the record
  after it on the new heading's bearing; p4 compass + typed: typed wins,
  cleared: the compass; p5 no fix: `no_fix`, nothing recorded; p6
  persisted, replayed, after a restart, 0.1 deg, 360 = 0, eight invalid
  forms refused, kept across Static and back; p7 the 8081 line (heading 30
  in the GPS column, sensor GPS), the bearing history (`hdg.used` fixed,
  rows F_MANUAL + F_HDG_OK, not F_STATIC), the DoA Recording CSV (same
  layout), the AI view. Receiver mutants (`man_mut_apply.py`,
  `run_man_mut.sh`): caught - MT1 no manual_moving (p2), MT2 no reset at
  the stretch start (p2b), MT5 no restart on a heading change (p3), MT6 a
  typed heading taken as a GPS course (p1), MT7 the compass wins (p4), MT8
  not persisted (p6), MT9 the pause never ends (p2); not caught - MT3 no
  wait for the fix, MT4 no poll bound (each alone is covered by the other
  and the stretch-start reset; the sampler takes a frame after the last
  fix at that fix's position).
  Page (`e2e/t_manual_page.py`): the row and its sends, the panel's one
  place and moving texts, drive mode, a page from before on this receiver
  and this page on a receiver from before; its mutants
  (`run_man_page_mut.sh`: the row for every source, the typed-heading tips
  on an older receiver, no manual_moving text, an optimistic field) 4 / 4
  caught.

**Drive mode (2026-11-18, *drive-mode.md*):** the page's second face for
DF from a vehicle - the map full-window and one big bearing readout of the
selected VFO, taken from this status: its `peak` (compass), `peak -
station.hdg` (relative to the front), `conf`; the reasons there is none
from `RDF_STATE`; Reset is this panel's `rdfReset`. Nothing in the
collecting changed.

**The KrakenSDR Android app's feeds (2026-11-12, PR #4 + `power_dbfs`):**
- Two connection methods in the app (krakensdr_rdf_android): `legacy` polls
  `DOA_value.html` on 8081; `v2` (the default) is the 8080 WebSocket (DoA
  type 3 + `system_status`, `KrakenV2Client.kt`). The app takes a frame as NEW
  only when its timestamp changes (bearing averaging, logging, heat map).
- 8081 timestamp = the MUSIC frame's stamp (`source_stamp_ms`), and the page
  serves the same body until a new frame arrives. It was the POLL time: a
  frozen frame (FFT squelch closed - MUSIC isn't run -, calibration, retune
  hold) went out as a new reading every poll and was drawn along the drive
  with the current heading (forum reports, 2026-11). V1 used the IQ frame's
  stamp and rewrote the file only for VFOs above the squelch
- The type 3 stream has no stamp and re-sends the frozen frame every 200 ms;
  the app treats a bit-identical pseudospectrum as a repeat (keeps its last
  fresh time). Keep `getPseudospectrum()` returning the stored frame
  unchanged - a per-read transform would break that
- "power" (8081 field 4, `system_status.decimator_squelch[].power_dbfs`) =
  `vfo_power_dbfs()`: the passband's averaged-FFT peak in dBFS, clamped to
  [-100, 0], as V1 sent it. The app maps it to its tone (-120..0 dB ->
  125..440 Hz) and a warmer/colder slope in dB per 100 m. The MUSIC
  eigenvalue ratio (field 4 until PR #4) is >= 0 dB - the tone sat at its
  top - and flattens at high SNR, so it is no strength measure. The CSV
  layout itself is fixed: older apps break on an extra column
