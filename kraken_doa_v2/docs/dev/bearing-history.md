# Bearing history

*Italic* topic names refer to the other files in this folder.

**Bearing history (coherent mode, every VFO with DoA; `src/bearing_history.cpp`,
`include/bearing_history.hpp`, kraken_doa.html "BEARING HISTORY"):**

## What it is for

The user's request (2026-11-18): "a bearing over time azimuth versus time
waterfall and long term bearing histogram for catching intermittent
interferers. The user should be able to click on the histogram to see the
lobe at that time, and highlight specific parts of the histogram to
contribute to the heat map." The case: an interferer that keys up for
seconds or minutes at unpredictable times, watched from a fixed station
over hours or days (or from a vehicle). The live MUSIC display only shows
whatever is on the frequency now, and the *Mobile DF* heat map mixes every
signal on it.

## The store (receiver side, always on)

- An intermittent interferer is caught by what ran BEFORE anyone noticed,
  so the history is kept by the receiver whether or not a page is open
  (`BRG_HIST:1`, the default), not by the page or the user's DoA
  Recording. Not built on `doa_logger`: that is a user-started, user-named
  export (the DOA_value.html line / the Android app's SQLite layout, 360
  dB values, the station's CURRENT heading, one row per interval) - it has
  neither a size bound, nor the heading at the frame's time, nor the
  "watched but silent" seconds, and its formats are fixed by the Android
  app. The two share SQLite and `doa_is_calibrating()`.
- Feed: rdf_mapper's sampler (10 Hz) hands every NEW frame of a VFO with DoA
  to `bhist::frame()` (the same frames the heat map takes: not
  `isResultStale` after a retune, the station's position + heading
  interpolated to the frame's time - stamp - FRAME_LAG - with the same
  track, `fix_at`); with or without a fix (no position: the history and
  the waterfall still work, the map doesn't). Frames while the noise source
  calibrates are dropped. `frame()` makes the lobe - the pseudospectrum
  linear, min..max -> 0..255, 360 x 1 deg, turned to the north frame by the
  heading (no heading: the array frame in compass sense, k = 360 - the DoA
  angle; flagged) - and queues it; the worker thread aggregates.
- Flags per frame / second: F_POS, F_NORTH (heading known), F_STATIC,
  F_COMPASS, F_HDG_OK (the heading is good enough for the heat map:
  rdf_mapper's gates - a static location, a compass turning <= 30 deg/s, a
  GPS course at >= 2 m/s turning <= 8 deg/s), F_SANDBOX (a playback's).
  The bearing sigma as the heat map's: hypot(2, compass 4 | GPS course 1.5
  + 8 / speed | static 1).
- `bearing_history.sqlite` (cwd, gitignored - `*.sqlite` already was; WAL):
  - `secs(t, track, nf, snr, sq, conf, pk, flags, lat, lon, hdg, spd, sig,
    lobe)`, PRIMARY KEY (t, track) WITHOUT ROWID: one row per VFO and
    second WHILE THE VFO IS WATCHED (coherent, DoA on, its MUSIC on, not
    calibrating, not within 6 s of a retune while its DoA is stale). nf =
    frames that second (0 = MUSIC didn't run: the FFT squelch was closed -
    the signal was off); snr = the spectrum's peak over the floor in the
    VFO's band, dB (`vlvl::snr_db`, the max over the second); sq = squelch
    on (1) / open (2); with frames: conf (u8), pk (centideg), lat / lon
    (1e-7 deg), hdg (centideg), spd (dm/s), sig (decideg) and the lobe =
    the frames' mean lobe, min..max u8, deflated (~20-60 bytes for a clean
    signal). No row = nobody watched (the page hatches it).
  - `mins(t, track, nsec, non, nfr, snr, hist)`: per VFO and minute the
    watched / on seconds, frames, max SNR and the confidence-weighted
    bearing histogram of its FRAMES (sum of conf x the frame's lobe
    normalised to 1, i.e. "frames per degree"), u8 = 20 log2(1 + 16 v),
    deflated. A restart within a minute adds to the stored row.
  - `tracks(id, freq_hz, tid, first_s, last_s)`: a frequency's history. A
    VFO keeps its track while within RETUNE_HZ (10 kHz, as the heat map);
    further, it takes the nearest free track within CLAIM_HZ (5 kHz) of its
    new frequency or starts one - so the history is per frequency, whichever
    VFO watches it, and a VFO back on yesterday's frequency continues it.
    `tid` is the talker ID ("" = the VFO's whole signal): per-talker
    histories (doa-per-talker) can be added with the same key as the heat
    maps' (VFO + talker) - not built.
  - `sel(track, regs)`: each track's selection (below), kept with it.
- Written by the worker thread in one transaction every 5 s (a second is
  closed 1.5 s after its end). The size limit (`BRG_HIST_MB`, default 500,
  20-100000, persisted) is checked every 60 s against the USED pages
  ((page_count - freelist_count) x page_size): past it the oldest hour of
  seconds goes while the seconds reach back more than 2 h, then the oldest
  day of minutes (+ seconds); SQLite reuses the freed pages, so the file
  stays at about the limit (+ the WAL, checkpointed at 1000 pages).
- While a debug playback / recording plays (`playback::active()`) nothing
  is stored (frames flagged F_SANDBOX are only shown in the waterfall,
  the open seconds are dropped, the rings cleared when it ends), deletes
  are refused, a selection change isn't saved.
- `BRG_HIST:0`: `frame()` returns at once and the worker only answers
  queries - the waterfall stops too.

## Protocol

- Commands (control_handler.cpp, uWS loop): `BRG_HIST:0|1`,
  `BRG_HIST_MB:<MB>` (both in the settings schema, after RDF_RANGE_KM:),
  `BRG_HIST_SEL:<vfo>:<t0,t1,b0,b1;...>` / `BRG_HIST_DELETE:<vfo|-1>`
  (is_query_command: not echoed, not in doa_settings.json - answered by
  the status push), `GET_BRG_HIST`. They reach the dispatcher through
  `ControlHandler::handle_page_message` like every page command since
  main's power commands (the transport commands below are taken before it).
- Per page, transport level in websocket_server.cpp like FFT_VIEW and
  main's BIN_DOA_VIEW (read-only bulk data, answered to the asking page
  only - never broadcast; type 10 is the next free binary type after the
  bearing spectrum's 9):
  `BRG_HIST_Q:<req>:<vfo>:<t0>:<t1>:<rows>` -> binary type 10 sub 1,
  `BRG_HIST_AT:<req>:<vfo>:<t0>:<t1>:<bearing|-1>` -> `{"brg_hist_at":..}`,
  `BRG_HIST_LIVE:<vfo|-1>` -> binary type 10 sub 2 per frame (first the
  last <= 600 of the ring of 1200). Queries run on the history's thread;
  the answer is deferred onto the loop and sent if the page (a serial per
  socket, `g_bh_pages`) is still there. Layouts: NATIVE_APP_API.md 5.5.
- `{"brg_hist":{on, mb, bytes, file, oldest, sandbox, err, now, vfos:[{vfo,
  track, mhz, first, last, live, sel, sel_ver, sel_state, sel_frames,
  sel_used, sel_places}]}}` to every page when it changed, at least every
  5 s (the bh timer, 200 ms: also the live frames). `now` = the receiver's
  clock: the page works in it (`bhClockOff`), so a browser whose clock is
  off still asks for the right span.
- Histogram query: rows bins of (t1 - t0) / rows; bins < 60 s from `secs`
  (each second nf x conf x its lobe normalised), else from `mins`. Cells
  are sent log-scaled (255 ln(1 + 4 v) / ln(1 + 4 vmax)), plus per row the
  watched fraction, the fraction with frames and the max SNR, plus the
  marginal (frames per degree over the span). A lobe-at query picks, among
  the stored seconds of the clicked row, the one whose lobe is strongest
  at the clicked bearing (x its confidence): clicking a B ridge in a row
  that also holds A shows B.

## The selection and the heat map (no double counting)

- Regions are a time range x a bearing range; a second belongs to a region
  when its time is inside and its PEAK bearing is in the range (the lobe is
  not cut to the range - that would invent certainty). Overlapping regions
  count a second once. Seconds without a position, without a heading or
  with a heading the heat map wouldn't take (F_HDG_OK, static) are left out
  (`sel_frames` vs `sel_used`).
- Records: the used seconds are grouped by PLACE (PLACE_M 30 m squares in a
  local frame around the first) - one record per place, its seconds'
  lobes (`rdf::north_lobe` of the stored lobe with the stored sigma)
  combined exactly like `rdf::Gate` combines a window's frames (the
  normalised geometric mean of the 5 %-floored probabilities; at most 600
  seconds per place, evenly picked), at their mean position / time. So a
  fixed station's selection - however many hours - is ONE record: a
  bearing line, no distance (the page says so); a drive gives a record per
  30 m of road, close to the live gate's 15-60 m windows. Revisiting a
  place merges into its record. Not fed through `rdf::Gate` itself: its
  window would never close at a fixed station (the live map deliberately
  records nothing there), and it drops windows on time gaps, which a
  selection of bursts is made of.
- The records (time-ordered, at most 4000 - evenly thinned, as the live
  solver) go into a fresh `rdf::Solver` (the user's range, 256 cells) on the
  history's own solver thread (a day's selection takes seconds on a Pi);
  the engine is unchanged (rdf_engine.cpp and its JavaScript port are not
  touched - no replay_validate run needed).
- rdf_mapper's `grid_messages()` asks `bhist::selection_grid(vfo)`: while
  the VFO's CURRENT frequency has a selection, the VFO's `rdf_grid` is the
  selection's (`build_grid` of that solver + `"brg_sel":{track, ver,
  frames, used, places, regions}`), else the live one (sent again at once
  when a selection is cleared - an empty grid if the live one has none).
  Every page, an old one too, shows the selection's heat map, estimate,
  bearing lines and DF status; the live engine keeps collecting meanwhile.
  A retuned VFO shows its new frequency's live map; back on the old one,
  the selection is in force again.

## The page ("Bearings" in the panel under the waterfall, coherent mode)

- Where it lives (since the merge with main's redesign, 2026-11-22): the
  panel under the waterfall shows one feature at a time - the decoders, the
  transcripts or the bearings - and the rail opens each: Decoders,
  Transcription, **Bearings** (`#rail-brg`, `coh-only`, icon `bhist`: a
  framed plot with a wandering line - a bearing over time). The rail button
  toggles the panel like its neighbours (`railPanel('brg')`, `infoKind()`;
  `railSync` lights it). With the bearings shown the panel's top line is
  the name "Bearings" (`.info-title`, as Transcription's) with a `?`
  (`bhHelp()`: how the two plots are read, pointing, clicking, the wheel
  and the drag in time, the strips) - the
  long explanations that were the captions' titles are there now; All
  decoders is hidden. On a phone the rail buttons are in the drawer's
  Panels box (`rail-panels` -> `mobile-display-slot`), Bearings with them.
  Before the merge it was a tab (Bearings, with a stopwatch emoji) beside
  the decoders' and the Voice tab, plus a button on the waterfall's control
  bar - main removed both the bar and the shared tab strip.
- Left column (`.bh-side`): VFO select and the Record switch; the span
  (10 min .. 90 days; the mouse wheel over the histogram zooms around the
  pointer, a right / middle button drag moves it in time), Earlier / Later
  (`chev-l` / `chev-r` icon buttons), Now (follow the present: asked again
  every 5 s; lit while following); Scale (Span / Per row) and the Peak line
  switch; then two notes (`.bh-box`): the moment shown (its time - with the
  pin icon when it is the pinned one -, a Live button with the close icon,
  VFO, MHz, bearing, conf, SNR; "Nothing recorded" for a row without a
  stored second; "Not on the map: no position / no heading" with the
  reason in the title), the store ("Stored X of [limit] MB" - editable -, since when, this
  frequency's first second, "Playback: not stored", a red Delete with the
  trash icon). Delete asks with the page's dialog (`uiConfirm`, "Delete
  bearing history", danger, the verb Delete) and sends `BRG_HIST_DELETE`
  only if the VFO still watches the track it asked about.
- Colours (*theme.md*): the controls, notes, canvas wells, frames, axis
  text and the not-recorded hatching are palette tokens (the canvas uses
  the tokens' hex: --s0 well, --s1 strip well, --l1 frames, --t4 axis text,
  --t5 / --t6 notes, --s4 / --s2 hatching); the moment (its line on the
  plots, the DoA display's tag, the lobe on the map) is the log replay's
  amber (--warn-t2 `#fdd89e`, `BH_MOMENT_COL` in the globals block: a moment
  that is not live, as a replay; the pointer's row a thin amber line, a
  pinned moment that is not the one shown dotted amber). Data colours, kept
  as they were: the waterfall /
  histogram colour scale (`BH_LUT`), the peak line's magenta
  (`BH_PEAK_COL`, chosen to be in no colour of the scale), the activity
  strip's green ramp (how much of a row had frames) and the bottom strip's
  bars (`#64b5f6`, the span's bearing distribution).
- Waterfall (`bh-wf`): one row per frame, newest on top, 1 px each
  (`BRG_HIST_LIVE` while the panel shows the bearings - nothing otherwise;
  its image is made again only when a frame comes, not for a pointer move).
  Histogram (`bh-hist`): time down (newest on top),
  bearing across (N E S W; "array angles" without a heading), the strip on
  the left = green when the signal was there (frames), dark when watched
  without, hatched when not recorded; the bottom strip = the span's
  bearings. Both images are max-pooled to the canvas width (`bhImage`):
  nearest-neighbour scaling dropped whole columns - a 1 deg lobe vanished.
  Bin k is the bearing k (the lobe's sample AT k deg): images and the bottom
  strip are drawn half a bin to the left, bin 0's left half coming back at
  the right edge (360) - until 2026-11-19 every ridge sat 0.5 deg east of
  the axis.
- The histogram's rows (`bhBins`, 2026-11-22; the user: "I don't like
  seeing the black lines in between time frames on the history graph, when
  zoomed in all the way"): the page asked for one row per pixel row of the
  span, so zoomed in (the wheel goes down to 2 min) or on a tall panel a
  row was shorter than a second - 0.39 s at 2 min on a 313 px plot - and
  most rows held no stored second: not recorded, left transparent, a black
  line between every two rows that had data (measured on the old page: 187
  of 313 rows empty; 2-4 rows at 0.98 s). A row of 1.4 s held one second or
  two, so rows also alternated bright / dim. Now each row is a whole number
  of the store's rows - seconds, from 60 s on whole minutes (the per-minute
  table's) - at most one per pixel row, its edges on multiples of it (they
  stay put while the span follows the present and the image doesn't
  shimmer at each 5 s question); zoomed in a row is several pixels tall
  (nearest-neighbour scaling of the image: no seams at any device pixel
  ratio). Rows nothing was recorded for stay transparent (and hatched in
  the strip): that is a real gap, not a stripe. If the store keeps rows
  shorter than a second one day, `bhBins`' floor of 1 s is the one to lower.
  The image is made once per histogram, colour scale and width (`H.img`);
  each row's argmax once per histogram (`H.pk`).
- Peak line (the user's request 2026-11-19: "Draw a line in the histogram
  showing the max peak"; the "Peak line" switch, on by default, `bhUi.peak` in
  localStorage `kraken_bh` - a view preference, not receiver state):
  `bhDrawPeak` puts a point on each row's strongest bearing = the argmax of
  the very cells the row is drawn from (either colour scale: per row only
  rescales a row), x = the image column that bin is max-pooled into
  (`bhPeakCol`), so it sits on the row's brightest pixel. No point for a row
  not recorded or without frames (the signal off): the line breaks there.
  Neighbouring rows are joined when their peaks are <= BH_PEAK_JUMP (12
  deg) apart - across north drawn to the edge and on from the other one
  (the crossing's height interpolated), never a streak over the plot; a
  jump to another ridge (the steady A -> the stronger intermittent B)
  breaks it - a row joined to neither gets a 5 px tick, so a one-row burst
  still shows. Magenta (not in the colour scale, not the moment's amber),
  1.2 px on a thin dark edge (readable on a yellow
  / red ridge), dashed 3 / 3 so the ridge shows between the dashes; one
  polyline per unbroken run (a moveTo per segment restarts the dash pattern
  on every ~1 px row - the line came out solid). A source moving more than
  12 deg per row (a fast sweep at a long span) is drawn as ticks, not
  joined: zoom in to join it. The bottom strip gets a magenta tick + the
  bearing at the span's strongest bearing. Drawing only: under the moment.
  Page-only: no protocol change (the cells were already sent). Same day:
  the time axis shows a midnight as the date alone ("18 Nov 00:00" was cut
  off by the 44 px gutter). The drawing (`bhPeakLine`) is shared with the
  live waterfall.
- The peak line on the live waterfall (the user, 2026-11-22: "I want to see
  the peak line in the live display too"; the same switch): a point per
  frame on the argmax of the lobe drawn (`r.pk`, the first maximum; x in
  its max-pooled column), the same jump limit and north crossing. A row
  there is one frame (~100 ms, 1 px), so two rules differ: frames more
  than `BH_WF_GAP` (1 s) apart are not joined (no frames came between: the
  squelch was closed), and only runs of `BH_WF_RUN` (3) frames or more are
  drawn, without ticks for lone frames - MUSIC on noise puts a frame's
  maximum anywhere, two in a row land within 12 deg by chance about one
  time in 15, three hardly ever (measured: 3 of 335 noise frames on the
  line). A steady signal is one dashed line (its frame-to-frame jitter of a
  degree or two shows as a slight zig-zag between neighbouring columns: it
  is drawn where each frame's maximum is, not smoothed).
- Scrubbing (D6 of the bearing-timeline job, 2026-11-22; the user: "Running
  the mouse through the history graph should just scrub through the
  timeline"): both plots are a timeline. The moment under the pointer is
  shown - its lobe in the VFO's DoA display and on the map from where the
  station was then - without a click; a click pins it (it stays when the
  pointer leaves); Esc, the DoA tag, the note's Live button: nothing
  pinned, live; leaving a plot: the pinned moment again, or live. With a
  moment pinned the pointer still shows the moment under it (the pinned one
  is drawn dotted meanwhile). A left drag scrubs and its release pins (as
  letting go of a playhead); on touch a finger drags and lifting it pins, a
  tap pins.
  - The live waterfall's frames are in the page: the frame under the
    pointer is shown in the same event (`bhWfScrub`).
  - The history asks the receiver (`BRG_HIST_AT`) for the row under the
    pointer - all its stored seconds (a row may be seconds or hours) and
    the bearing pointed at (the receiver picks the second whose lobe is
    strongest there x its confidence; in the left strip and the time labels
    -1, the second nearest the middle). A question names the VFO, the row's
    seconds and the bearing in whole degrees (`bhAtOf`, the key); the same
    key is never asked twice: a question out, the moment shown, or an
    answer kept (`bhAtCache`, 400, not for the last 5 s - still being
    written; emptied on a retune / another VFO / Delete). At most one
    question is out (`bhAtFly`), at most one every `BH_AT_GAP` (50 ms):
    while one is out only the newest wanted one waits (`bhAtWant`) and goes
    when the answer is in - nothing queues up, so a slow receiver (a Pi, a
    row of days) is asked as fast as it answers and no faster. An answer
    that is not to the question out (lost: none in 1.5 s) is dropped, one
    that comes after the pointer left is kept but not shown. A click's
    question goes before the pointer's (`bhAtPinQ`) and pins when answered
    (`bhPinKey`). What the receiver sees while the pointer sweeps the plot:
    about 20 questions a second, one at a time (x86: answered in 1-2 ms
    median, 10 ms at most, over 6 h - 30 days of generated history). No
    question at all without a `brg_hist` status (a receiver without the
    history).
  - A row with no stored second: a "gap" moment - the DoA display flat with
    "nothing recorded" in its tag, nothing on the map; a click there says
    "Nothing recorded at that moment" and pins nothing.
  - The pointer's row gets a thin amber line at once, before the answer.
  - Where a replay hooks in (stage 2 of the job): `bhHistScrub()` knows the
    pointer's time (`p.t`) before the receiver answers, `bhWfScrub()` the
    frame's, `bhPinTo()` is the pin, `bhHoverEnd()` / `bhCloseMoment()` the
    return to the pin / to live.
- Dragging in time (the user: "let me scroll the history window up and down
  using the right or middle mouse button"): a right or middle button drag on
  the history moves the span as if the plot were grabbed (up = earlier,
  down = later, by the distance dragged: 200 px of a 313 px plot of 10 min
  = 383 s); the histogram already in the page is drawn at its own times
  while dragging, a new one is asked at most every 300 ms and at the
  release (the newest answer is drawn even when a later question is out).
  Following the present (Now) goes off when the span leaves the present
  and on again when it is dragged back to it (or with Now). No context
  menu on either plot, no middle-click autoscroll or paste (`contextmenu`,
  `mousedown` and `auxclick` of those buttons are prevented). Touch: two
  fingers drag in time (the first finger's scrub is dropped). A trackpad:
  two-finger scroll zooms like a wheel - in proportion to its small steps
  (a mouse notch of 100 px = x1.25 or x0.8, as before) -, Shift + scroll
  moves in time, a two-finger click-drag (the right button) drags. The
  wheel and the Earlier / Later / Now buttons are unchanged.
- A moment (`bhView`, globals block - the DoA handler and `mapDrawNow`
  read it; `bhPin` the pinned one, `bhHover` the plot under the pointer):
  the VFO's DoA display shows its lobe (turned back to the array frame by
  the heading stored with it; `bhHolds` keeps the type 3 frames off it)
  with a tag (clock icon - the pin icon when pinned -, the time, close icon,
  "Live"; amber), and the map draws it from where the station was then
  (amber, dashed, `bhMapDraw`; redrawn once per animation frame however
  fast the pointer moves).
- The selection (a drag selected time x bearing regions whose seconds fed
  the VFO's heat map, `BRG_HIST_SEL`, the `brg_sel` grid) is gone from the
  page (D6): no region drawing, no Shift-drag, no selection note, no
  `BRG_HIST_SEL`; the status' `sel*` keys of a receiver that still has it
  are not read. A selection an older page left on such a receiver is
  neither shown nor cleared by this page (the receiver drops the feature).

## Cost

- Storage per VFO and day (measured row sizes, x86 build): a clean signal
  every second ~7.5 MB (lobe ~35 bytes deflated, ~135 bytes a row with the
  key and the minute rows); MUSIC on noise (squelch off, nothing there)
  ~150 bytes a row, ~13 MB (such seconds - conf < 0.5 - are kept in 16
  levels: 121 instead of 365 bytes a lobe); squelch closed (rows without a
  lobe) ~2 MB; the minutes ~0.2 MB. The default 500 MB = 2-9 weeks of
  seconds for one VFO, the minutes much longer.
- CPU (x86, 1 VFO at 10 frames/s): the store's thread 0.017 % of a core
  (one 10 ms tick in 60 s), 0.05-0.08 % while a page shows the tab (a
  histogram every 5 s + the live frames); `frame()` 2.7 us a frame
  (benchmark: 0.003 % of a core per VFO); the solver thread only while a
  selection is built (~1 s for 113 places). Off (`BRG_HIST:0`): 0.000 %.
  The whole process' CPU on this shared 16-core box swings by +-5 points
  between 60 s windows, so on / off is not measurable there.
- Memory: the live ring 1200 x ~430 bytes per VFO, a selection's solver
  ~3 MB (as one heat map) while its frequency has one; the page keeps
  1200 frames and one histogram (<= 360 kB).
- Queries (x86): a histogram of 1000 rows over 16 h from the seconds (57,600
  rows read + inflated) 89-97 ms, 3 / 30 days from the minutes 27-38 ms;
  176 rows any span ~25 ms.

## Test history

2026-11-18, TEST build (ports 2838x / 2839x, scratch tests not committed): a
fake heimdall in Python streaming a 5-element UCA (r 200 mm, 433 MHz):
signal A steady and signal B (+8 dB) intermittent (15 s of every 60 s) on
the same frequency, each its own narrowband noise from its own direction; a
fake gpsd (KRAKEN_GPSD_PORT) driving the station around a circle (R 800 m,
15 m/s) for the drive test; headless Chromium over the DevTools protocol
with real mouse events (clicks, drags, Shift, Esc).

- Static station (A at 60 deg, B at 200 deg, heading 0): 10 frames/s
  stored as 1 row/s; per second peak vs the scene: A seconds median error
  0.0 deg, B 0.07 deg (7 of 105 B seconds > 10 deg off - the switch-over
  seconds). Waterfall and histogram show A's ridge at 60 and B's bursts at
  200 at their times (screenshots). A click on a B burst row in the
  histogram: lobe 200.07 deg at that second, the DoA display frozen on it
  (200.1 deg, not overwritten by the live frames for 1 s+), the map lobe
  from the station; Esc: live again. Drag over B (175-225 deg, 15 min):
  152 s selected, 1 place -> the VFO's heat map = ONE bearing line at
  200.1 deg (`brg_sel` in its rdf_grid), "one place" note; Clear: the live
  map back (0 records at a static station).
- Drive (2 laps, A 3 km at 250 deg and B 2.5 km at 40 deg from the circle's
  centre): live heat map (every bearing, 171 records) estimate 29 m from A,
  5343 m from B; the B periods selected with a drag over the bottom strip
  (10-75 deg): 196 s, 194 used (2 without a heading), 113 places ->
  estimate 19 m from B (r95 286 m), 5332 m from A; built in ~1 s. A click
  on a B moment while driving: lobe 26.4 deg vs the true bearing to B from
  where the vehicle was then 26.7 deg (-0.3 deg), drawn from that position.
- Squelch (A off, FFT squelch 10 dB): of 123 s, B on & frames 31, B off &
  no frames 86, 6 disagreeing at the switch-overs; the strip shows the
  bursts green, the gaps dark; SNR median 51 dB on, 7 dB off.
- Noise source on for 10 s: no rows for those seconds (not watched).
- Retune 433 -> 434 MHz: a new track (434.05 MHz), the waterfall cleared,
  the selection of 433.05 not applied (the live map); back to 433: track 1
  continues (its history before), its selection in force again.
- Restart (SIGTERM, start again): the 546 s before it in the histogram, the
  selection restored and its heat map rebuilt.
- Size limit: a 5-day history (generated from real rows, 37 MB) with
  BRG_HIST_MB 20: used 19.9-20.0 MB after the start, seconds trimmed to the
  last 62 h, the minutes all kept (120 h); with auto_vacuum INCREMENTAL the
  file went to 21 MB (an older file without it stays at its size; the WAL
  is now capped at 4 MB after a checkpoint).
- Debug playback (ctcss-four-tones): 0 rows stored during it (2 rows = the
  seconds before it, flushed), live rows flagged 32, status sandbox; rows
  again after Stop.
- Compatibility: the page of 944546f (before this) with the new receiver -
  no console error, and while a selection is set it shows the selection's
  heat map (113 records); the new page with the 944546f receiver - no
  console error, the tab says there is no bearing history.
- Peak line (2026-11-19, the same TEST setup, 176-row histogram): every
  drawn point is its row's argmax (all, every test); with the line off the
  pixel under each point has the LUT colour of that cell (within the
  white-grid tint) and is the row's top colour-scale value - 173 / 173 (A
  + B, span scale), 173 / 173 (per-row scale), 80 / 80 (squelch gaps), 127
  / 127 (7 days, generated, per minute); misses: 1-3 points a run 1 px off
  in TIME where rows are ~1 px tall (the image's vertical nearest-
  neighbour sampling; x always exact) and the points under the matrix'
  frame line. A + B, 10 min: 158 / 158 rows that were wholly B-on or B-off
  have their point within 3 deg of the scene (on B during bursts, on A
  otherwise; 17 rows mixing both not scored), 0 segments joining A and B.
  Squelch gaps: 94 rows without frames / records, 0 with a point. A source
  sweeping 2 deg/s through north (5 min): 150 points, 2 segments ending at
  the edges (the crossing), 0 longer than the jump limit. The tick by a
  real click: off -> 0 points, `peak:false` in localStorage, still off
  after a reload, on again -> the line back. Click, drag, Shift-drag in
  the matrix / left strip / bottom strip with the line on: unchanged
  (moment 200.0 deg, 3 regions, the selection's heat map). 7 and 30 days
  over the generated history: drawn, no errors. The new page with the
  944546f receiver: no console error.
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here),
  a Pi (storage and CPU are x86 numbers), days of real operation (the long
  spans were tested on a generated history).

2026-11-22, after merging main (a35f848: the page's redesign - rail, palette,
icon set, the page's own dialogs, drive mode -, the bearing spectrum's type
9, `handle_page_message`), the same TEST setup (ports 2958x / 2959x, the
first round's scripts with the selectors updated) on a build of the merged
tree (kraken_doa and all 33 plugins built):

- The panel (new suite, 27 checks, real clicks): the rail's Bearings opens
  the panel on the bearings (Decoders / Transcription bodies hidden), lit,
  the title "Bearings" with a `?` whose tip shows on hover, All decoders
  hidden, `BRG_HIST_LIVE:0` sent; a second click closes it, unlit,
  `BRG_HIST_LIVE:-1`; Decoders -> Bearings -> Transcription switch with the
  right button lit and the live subscription dropped; no pictograph in the
  panel's text, titles and labels; every `<use>` resolves; computed colours
  on their tokens (notes --s2 / --l1, plot wells --s0, selects --s1, text
  --t3), Record and Peak line are switches; a click in the histogram puts
  the tag (clock, time, close, Live) on the DoA display in the amber tokens,
  Esc removes it; Delete opens the page's dialog ("Delete bearing history",
  red Delete, the focus on Cancel), Esc sends nothing, Delete sends
  `BRG_HIST_DELETE:0` once (the history gone: 0 rows); no native dialog, no
  JS error; on a phone (420 px, touch) Bearings is in the drawer's Panels
  box. All pass.
- Static A / B: a click on a B burst -> lobe 200.09 deg, the DoA display
  held at 200.1 deg for 1 s+; the drag over B (175-225 deg) -> 30 s, 1
  place, the heat map = one bearing line at 200.1 deg (`brg_sel`); Esc:
  live (60.0 deg); Clear: the live map (0 records).
- Drive (2 laps): live heat map 177 records, estimate 35 m from A; the B
  periods by a drag over the bottom strip: 194 s, 194 used, 109 places,
  built in 2 s, estimate 30 m from B (r95 286 m); a click on a B moment:
  23.2 deg vs the true 23.0 deg from where the vehicle was; Clear: the live
  estimate again (35 m from A).
- Squelch on, A off: B on & frames 31, B on & none 2, B off & frames 4, B
  off & none 86; SNR median 51 dB on, 6 dB off. Noise source 10 s: 0 of 9
  inside seconds stored, 10 / 10 before, 7 / 7 after.
- Retune 433 -> 434 MHz: track 2, no selection there, the live map; back:
  track 1 and its selection (107 s) in force. Restart (SIGTERM, start): the
  history before it and the selection (115 s) back, its heat map rebuilt.
- Size limit 20 MB over a generated 5-day history (35 MB): used 19.8 MB 80 s
  after the start, seconds trimmed to the last 66 h, the minutes all kept
  (120 h); file 20.8 MB + WAL 4.2 MB.
- Debug playback (ctcss-four-tones): 4 rows stored after it started (the
  seconds before it, flushed), the live rows flagged 32, status sandbox; 11
  rows again in the 15 s after Stop.
- Peak line: A / B 10 min 36 / 36 points on their row's argmax, 35 / 35 on
  the LUT colour of the row's top cell, 32 / 32 scored rows within 3 deg of
  the scene, no segment joining A and B; the switch by a real click: off ->
  0 points, kept over a reload, on again. Squelch gaps (30 min, span and
  per-row scale): 77 / 76 points all on the argmax, 96 / 97 rows without
  frames and none with a point. Sweep 2 deg/s through north (5 min): 170 /
  170 on the argmax, 4 edge segments (two crossings), none longer than the
  jump limit; 6 points of 169 one pixel off in time on the image (rows
  ~1.7 s, the source moving ~3.5 deg a row - the vertical sampling noted in
  the first round). 7 days / 30 days / 6 h over the generated history (per
  minute): 124 / 29 / 170 points, all on the argmax, no errors.
- Click / drag / Shift-drag in the matrix, the left strip and the bottom
  strip: 3 regions (180-220 deg; a time range, every bearing; 50-70 deg),
  cleared again.
- Compatibility: main's page (a35f848) with the merged receiver - no console
  error, the selection's heat map shown (`brg_sel`, 1 record); the merged
  page with main's receiver - no console error, the panel says there is no
  bearing history.
- Seen in the screenshots: a 1 deg wide ridge (the steady A, full scale)
  over 7 days lies wholly under the dashed peak line (they mark the same
  bins); with the line off it shows red. Not run: the Windows / macOS /
  glibc syntax checks, a Pi.

2026-11-22, the page of the bearing timeline (stage 1: the live peak line,
the drag in time, the rows, scrubbing, the selection removed from the page;
page-only - the receiver of the merged tree, TEST ports 2968x / 2969x, the
same fake heimdall: A 60 deg steady, B 200 deg 15 s of every 60 s; headless
Chromium with real mouse / touch / key events):

- Black lines: a pixel test over every device-pixel row of the matrix within
  the time recorded without a break (blank = most of the row not drawn;
  dark = no ridge in it). The old page, span 2 min: 172 / 216 / 261 / 340
  blank rows at device pixel ratio 1 / 1.25 / 1.5 / 2 on a 313 px plot (the
  receiver reported 187 of 313 histogram rows without a second; bins
  0.387 s), 2-4 on a 123 px plot (0.984 s). The new page: 0 blank and 0
  dark at ratios 1, 1.25, 1.5, 2 x plots of 123, 313 and 593 px x spans of
  2 and 10 min (a row 1.0 - 9.9 device px tall), and over a generated week
  (per minute) at 6 h, 24 h, 7 days (ratios 1, 1.5, 2). At 1 h on that
  history 3 rows blank = the real gap between the generated week and the
  receiver's start (mon 0, hatched in the strip), the dim rows = rows where
  few of the 12 seconds had frames.
- Peak line on the live waterfall: A / B (335 frames, 33 s): 335 / 335
  points on their frame's argmax, 333 / 333 on the brightest pixel of their
  row (2 under the frame line), no segment longer than the jump limit, 0
  segments joining A and B (ratio 1 and 1.25). A sweeping 10 deg/s through
  north: 335 / 335 on the argmax, 2 segments ending at the edges (one
  crossing), none long (ratio 1 and 1.5). MUSIC on noise (A and B off): 3
  of 335 frames on the line. The history's line unchanged: 149 / 149 and
  118 / 118 points on the argmax (10 / 2 min), the switch by a real click
  off / kept over a reload / on.
- Scrubbing the history (10 min, not following): pointing at a B row ->
  the moment of a second in that row, 200.07 deg = the store's second, the
  DoA display at 200.1 deg with the tag, held for 1 s+ against the live
  frames; an A row -> 60 deg; leaving -> live, no tag. A sweep of the
  pointer (200 moves in 3.3 s): 67-68 `BRG_HIST_AT` (20 a second, at least
  49 ms apart), never one sent while another was out, answers 1 ms median
  / 18 ms at most; at the end the moment shown is in the row under the
  pointer; the same sweep again asked 31 (the rest answered from the
  page's store). A click pins (pin icon in the tag); leaving keeps it;
  pointing elsewhere shows that; leaving again -> the pin; Esc, the tag,
  the note's Live -> live. A left drag scrubs (25 moments) and its release
  pins; no `BRG_HIST_SEL` sent in any test, no selection note.
- Waterfall: pointing at a row shows that frame in the same event (no
  question); leaving -> live; a click pins the frame.
- Drag in time (10 min, 313 px plot): the right button 200 px up -> the span
  383.1 s earlier (want 383.4: the drag took that long from following the
  present), Now off; the middle button the same; one context menu event
  fired by the right button, prevented; at most one moment asked; the last
  histogram asked for the new span; dragged down past the present ->
  following again (Now lit); Earlier then Now -> off, on. The wheel: x0.8
  (3600 -> 2880 s); Shift + wheel 100 px -> 920.1 s earlier (= 100 px).
- Touch (1100 x 900 and a 420 x 860 phone, ratio 2): one finger dragged ->
  15 / 9 moments along the way, lifted -> that moment pinned; two fingers
  120 px up -> the span earlier by exactly 120 px, nothing pinned; a tap on
  the waterfall pins that frame.
- Long spans (a generated week): a sweep at 6 h / 24 h / 7 days / 30 days
  -> 29-30 questions (20 a second), one at a time, answered in 1-2 ms
  median, 5-10 ms at most (x86), the last moment in its row (at 30 days
  the pointer ended beyond the week: "nothing recorded").
- Drawing cost per redraw (x86, Chromium): histogram 0.7-1.4 ms, waterfall
  0.8 ms (6-7 ms when its image was made on every draw - now only when a
  frame comes), side column 0.2 ms.
- The panel suite of the merge (23 checks: the rail, the title and its `?`,
  tokens, switches, the moment's tag now with the pin icon, Esc, Delete
  with the page's dialog, no native dialog, the phone's drawer): all pass.
- Compatibility: main's page (a35f848) with this receiver - no console
  error, DoA live; this page with main's receiver - no console error, no
  `BRG_HIST_AT` / `BRG_HIST_SEL` sent while pointing, clicking, dragging,
  the panel says there is no bearing history.
- Not run: a receiver without the selection (the store's branch was not
  ready - the page reads none of its keys and sends none of its commands),
  a real trackpad, a middle-click paste on a real Linux desktop, a Pi.
