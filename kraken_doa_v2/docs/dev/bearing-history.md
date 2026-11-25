# Bearing history = the DoA recording

*Italic* topic names refer to the other files in this folder.

**Bearing history and DoA recording (coherent mode, every VFO with DoA;
`src/bearing_history.cpp`, `include/bearing_history.hpp`, the legacy formats
and commands in `src/doa_logger.cpp`, kraken_doa.html "BEARING HISTORY"):**

## What it is for

The user's request (2026-11-18): "a bearing over time azimuth versus time
waterfall and long term bearing histogram for catching intermittent
interferers. The user should be able to click on the histogram to see the
lobe at that time [...]" The case: an interferer that keys up for
seconds or minutes at unpredictable times, watched from a fixed station
over hours or days (or from a vehicle). The live MUSIC display only shows
whatever is on the frequency now, and the *Mobile DF* heat map mixes every
signal on it.

The user's request (2026-11-22): "reconcile this feature along with the DoA
Recording feature, and the replay feature, because they are essentially doing
very similar things [...] I want a user to be able to constantly record data,
play it back whenever (whilst still recording live data), and look at the DOA
history to select only certain times. [...] Running the mouse through the
history graph should just scrub through the timeline." The design settled
then:
- ONE RECORDING: the always-on store is the DoA recording; the `DoaLogger`
  thread (a user-started second data path into a named file) is gone. The
  store keeps, besides the per-second history the graph draws, every VFO's
  rows of the legacy DoA formats (the DOA_value.html row) at the row interval
  - what `LOG_INTERVAL:` set for the logger, default 1 s.
- EXPORT: any span of one track or of every VFO, in exactly the logger's
  formats, by its code (`format_doa_csv_line`, `DoaFileWriter`): as a named
  file in `doa_recordings/` (listed, downloaded, deleted, replayed as before)
  or as a download for the page's map replay (*log-replay*: one replay, two
  sources - a file or the receiver's history). Recording goes on meanwhile.
- The legacy commands (`LOG_*`) keep working for an older page and for
  automation: a session's rows are written into its file.
- ONE REPLAY: the map's replay (strip, transport, engine, heat map) takes
  the history as a second source besides a file - the Bearings panel's
  Replay plays the span its graph shows, from the receiver's rows, while the
  recording goes on.
- THE GRAPH IS THE TIMELINE: the pointer over the history graph (and the
  live waterfall) shows that moment, a click keeps it; with a history
  replay open the graph is the replay's timeline (its playhead drawn and
  moved there). The first round's drag-to-pick regions of the graph, whose
  seconds fed the VFO's heat map (`BRG_HIST_SEL`), were removed for it.

## The store (receiver side, always on)

- An intermittent interferer is caught by what ran BEFORE anyone noticed,
  so the history is kept by the receiver whether or not a page is open
  (`BRG_HIST:1`, the default). Since 2026-11-22 it is also the DoA
  recording (above): no recording has to be started any more.
- Feed 1, the per-second history: rdf_mapper's sampler (10 Hz) hands every
  NEW frame of a VFO with DoA to `bhist::frame()` (the same frames the heat
  map takes: not `isResultStale` after a retune, the station's position +
  heading interpolated to the frame's time - stamp - FRAME_LAG - with the
  same track, `fix_at`); with or without a fix (no position: the history and
  the waterfall still work, the map doesn't). Frames while the noise source
  calibrates are dropped. `frame()` makes the lobe - the pseudospectrum
  linear, min..max -> 0..255, 360 x 1 deg, turned to the north frame by the
  heading (no heading: the array frame in compass sense, k = 360 - the DoA
  angle; flagged) - and queues it; the worker thread aggregates.
- Feed 2, the legacy rows: `bhist::music_frame()` on the VFO's pipeline
  thread, right after its MUSIC published a frame (data_receiver, around
  `processDecimatedIQ`; and from rdf_mapper's sampler after the talker
  update, where the Digital squelch publishes the VFO's DoA -
  `publishFromCovariance`). When the row interval says so - one row per
  `LOG_INTERVAL`, as the logger wrote them: a grid of due times (due +=
  interval) and the first frame at or after each (every frame when the
  interval is shorter than the frame time; the grid starts again after a
  gap and when the clock went back) - it captures the
  row with `capture_doa_record()` (the one capture of the DOA_value.html
  row: the 8081 page and the web mapper use the same code through
  `capture_doa_records()`) and queues it. Because it runs where the frame is
  made it gets every frame: the logger polled every 5 ms, and the sampler
  runs at 10 Hz - MUSIC makes ~70 frames/s with heimdall's 146 packets/s.
  A cheap check otherwise (an atomic, a lock, a compare). The station
  (position, heading) is the CURRENT one, as the logger's rows had it
  (`station_info.resolve()`); the per-second rows keep the interpolated one.
- What is never stored: frames while the noise source calibrates
  (`doa_is_calibrating()`), stale frames (a retune), other modes than
  coherent, DoA off, and anything while a debug playback / recording plays
  (`playback::active()`: the per-second frames are flagged F_SANDBOX and only
  shown live, the legacy rows are not even captured), and anything before
  the startup settings replay (`bhist::settings_restored()`, called where
  the decoder log's is): until then the receiver takes heimdall's data -
  flowing up to 3 s before the replay - for its default 100 MHz, and a
  watched second landed on a 100 MHz track (seen 2026-11-22 in 2 of ~6
  TEST starts).
- Flags per frame / second: F_POS, F_NORTH (heading known), F_STATIC,
  F_COMPASS, F_HDG_OK (the heading is good enough for the heat map:
  rdf_mapper's gates - a static location, a compass turning <= 30 deg/s, a
  GPS course at >= 2 m/s turning <= 8 deg/s), F_SANDBOX (a playback's).
  The bearing sigma as the heat map's: hypot(2, compass 4 | GPS course 1.5
  + 8 / speed | static 1).
- `bearing_history.sqlite` (cwd, gitignored - `*.sqlite` already was; WAL;
  `meta` format 2):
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
  - `recs(t, track, vfo, dt, brg, conf, pw, lp, freq, ant, sid, lat, lon,
    hdg, hs, smax, spec)`, PRIMARY KEY (t, track) WITHOUT ROWID: the legacy
    rows, every field of the DOA_value.html / SQLite row as those formats
    hold it - t = the MUSIC frame's stamp (the CSV's timestamp), dt = the
    capture time - t (the SQLite `ts_ms` is t + dt), the VFO, the sub-degree
    bearing (360 - the DoA angle, the array frame) and the confidence, both
    power figures (pw = the eigenvalue metric the SQLite `power_db` has, lp =
    the passband's peak in dBFS the CSV's field 4 has), the frequency as the
    row computes it, the antenna type (0 UCA, 1 ULA, 2 Custom), the station
    ID (`strs(id, s)`), position, heading + hs (1 = compass: the row's
    compass field, else its GPS field; the other one is 0 and the sensor
    follows, exactly as the capture makes them), and the spectrum as the
    SQLite format's own u8 blob (`doa_spectrum_u8`: the dB-above-minimum
    values over [0, smax]) + smax; the blob's first byte is its codec (1 =
    the differences of neighbouring bins deflated - the MUSIC spectrum is
    smooth: 104 bytes against 162 for the plain deflate -, 0 = as it is).
    Every value is the capture's to the bit except the spectrum, which is
    the SQLite file's to the bit and the CSV's within smax / 510 dB.
  - `tracks(id, freq_hz, tid, first_s, last_s)`: a frequency's history. A
    VFO keeps its track while within RETUNE_HZ (10 kHz, as the heat map);
    further, it takes the nearest free track within CLAIM_HZ (5 kHz) of its
    new frequency or starts one - so the history is per frequency, whichever
    VFO watches it, and a VFO back on yesterday's frequency continues it.
    `tid` is the talker ID ("" = the VFO's whole signal): per-talker
    histories (doa-per-talker) can be added with the same key as the heat
    maps' (VFO + talker) - not built. The legacy rows join the track of
    their VFO and frequency like the seconds.
  - `meta`: format (2), recs_since (the first second with legacy rows: the
    file's creation, or when a format-1 file was first opened by this
    program), trimmed_s (after the size limit deleted: nothing before it is
    stored), recent (the last 600 seconds written, in recording order:
    runs "a:b,a:b" - what the size limit never deletes).
- Written by the worker thread in one transaction every 5 s (a second is
  closed 1.5 s after its end; the legacy rows need no closing; the timers
  run on the steady clock - a wall-clock jump stops no flush). Every
  statement's result is checked: a failed write (a full disk, a read-only
  medium) rolls the transaction back, is the status' `err` ("cannot write
  bearing_history.sqlite: ...", logged once a minute) until the next good
  write, and is the running session's `recording.error`.
- The size limit (`BRG_HIST_MB`, default 500, 20-100000, persisted) is
  checked every 60 s against the USED pages ((page_count - freelist_count) x
  page_size). The rule is `bearing_trim.cpp` (third version, 2026-11-23: the
  first wiped the whole store, the second trusted the newest stored
  timestamp, and one row stamped 10 years ahead made the last 2 h of seconds
  go before days-old minutes and protected itself for good). Timestamps
  can't be trusted, so "the newest data" is the data RECORDED last:
  - Protected: every second, row and minute of the last 600 distinct
    seconds written (seconds and rows; a second written again moves to the
    end), in recording order - `recent` in the worker, stored in `meta` with
    each flush, so a restart keeps it; a store from before seeds it once
    with the 10 minutes up to its newest second the clock can place. A
    minute is protected when it holds a protected second.
  - Over the limit, until under it, each step deleting about what the excess
    needs (at least 10 s of stamps, and at least the oldest row of its
    class): (1) what is stamped later than now + 10 min - written while the
    clock was ahead; it can't be placed in time - oldest stamp first; (2)
    seconds and rows more than 2 h older than the newest second NOT in the
    future (an hour at a time or less); (3) minutes older than the oldest
    second (a day at a time or less); (4) seconds, rows and minutes
    together, oldest first (10 minutes at a time or less).
  - Invariants, for any contents and any clock (the randomized test,
    t/trim_fuzz.cpp in the job's scratch, checks each after every trim):
    (a) after a check the store is within its limit, or only protected data
    is left - the overshoot is at most the protected data: 600 s of what is
    recorded (every frame x 6 VFOs: ~48 MB; 1 s x 12 VFOs: ~2 MB); (b) a
    step always deletes something while something is deletable; (c) the
    600 seconds recorded last are never deleted; (d) among stamps the clock
    can place, older goes first, and seconds more than 2 h old go before
    minutes, minutes before younger seconds; (e) a few absurd stamps (far
    ahead: step 1; far back, before 1970 too: they are the oldest) neither
    protect themselves past 600 s of recording nor change what happens to
    the rest; (f) `trimmed` is the oldest second or row left - never later
    than the clock (readers clamp it too: the clock may go back between two
    checks), never claiming that stored data is gone; 0 = no claim (nothing
    deleted yet, or that second is at or before 1970); (g) the histogram
    queries and an export of the span recorded last read every row.
  - Why recording order and not timestamps: after a jump back the rows
    recorded since carry older stamps than the data before the jump, and
    after the clock was ahead the old rows carry later ones - by timestamp
    either would be "the newest" wrongly. The order needs no clock: it is
    the order the worker writes. A step's `DELETE` filters the protected
    seconds out (`NOT (t >= a AND t < b+1)` per run of seconds, only the
    runs within the step's span); the oldest-row queries walk the
    `(t, track)` key and stop at the first unprotected row.
  SQLite reuses the freed
  pages, so the file stays at about the limit (+ the WAL, checkpointed at
  1000 pages, capped at 4 MB). Nothing is trimmed before the persisted limit
  is known: main applies `BRG_HIST_MB:` (and `BRG_HIST:`, `LOG_INTERVAL:`)
  from doa_settings.json before `bhist::start()` - the settings replay runs
  only once heimdall answers, and with 500 meanwhile a larger store was cut
  to 500 MB at every start.
- The wall clock (no RTC on a Pi: it can be behind at boot; NTP / GPS /
  a hand correction move it either way). The store keys everything by it;
  what each use does when it jumps:
  - The size limit: by recording order (above). After a jump back the
    data from before it lies in the clock's future and goes first, oldest
    stamp first, the last 600 seconds recorded kept (those since the jump);
    after a jump forward the old data is older than 2 h and goes from its
    old end; rows written while the clock was ahead (then corrected) go
    first once 600 more seconds were recorded.
  - Seconds / minutes: a second is keyed by its time. After a jump back
    over stored seconds a repeated second is replaced (INSERT OR REPLACE:
    the newer recording wins) and a repeated minute's histogram adds both;
    seconds still open "in the future" are closed at once, not when the
    clock catches up. Flush / size-check timers, the retune grace and a
    VFO's "gone" use the steady clock.
  - The legacy rows: keyed by the frame's stamp (ms); a repeat replaces the
    row. A session takes rows by number (above): no clock involved. The
    pacing (one row per interval) takes the first frame after a jump back.
  - `tracks.first_s / last_s`, the status' `since`, `oldest`, `trimmed`, a
    session's `t0` / `t1`: times as recorded - shown, not used to decide
    anything, except: `since` - seconds before it are rebuilt for an export;
    a second that has legacy rows (recorded with the clock behind `since`)
    is not rebuilt as well (no duplicate rows).
  - An export or a histogram asks for a span of timestamps: after a jump
    back the span can hold rows of two real times, interleaved by timestamp
    (the files say what the clock said). The page asks in the receiver's
    clock (`now` in the status), so "the last N minutes" is always the
    clock's.
- A format-1 file (written before 2026-11-22: no legacy rows) is migrated
  in place the first time this program opens it: `recs` / `strs` created,
  `meta` format 2 + recs_since = now, nothing else touched (its `sel` table,
  of the first round's regions, stays and is ignored; its seconds, minutes and
  tracks read as before).
- While a debug playback / recording plays (`playback::active()`) nothing
  is stored (frames flagged F_SANDBOX are only shown in the waterfall,
  the open seconds are dropped, the rings cleared when it ends), deletes
  are refused; an export (it only reads the stored, real rows) works.
- `BRG_HIST:0`: `frame()` and `music_frame()` return at once and the worker
  only answers queries and exports - the waterfall stops too. Refused while
  a LOG_START session runs (its rows are the store's).

## The DoA recording: rows, exports, the legacy session

- The row interval (`LOG_INTERVAL:`, 0.001-60 s, default 1, persisted -
  the logger's setting and clamp; `bhist::set_interval_ms`): applies to the
  legacy rows only. Sent live, 0 or less (or below 1 ms) is the fastest
  rate - every frame, the old receiver's clamp (D4) - and is saved as
  applied, `0.001`, so it stays the fastest after a restart. Only a SAVED
  value that is missing, damaged (the settings file writes a non-number as
  0) or non-positive is the 1 s default: main's reading at startup (before
  heimdall answers) and the settings replay / RESET_SETTINGS
  (`g_replaying_settings`) - a damaged file must not turn the always-on
  store to every frame (~1 GB per VFO and day). The per-second history (graph, waterfall, the histogram
  queries) is the same at any interval. Shorter than the frame time = every
  frame (~70 rows/s per VFO with heimdall's packets) - the logger's "every
  MUSIC frame", kept although it is ~70x the storage of 1 s (see Cost): it
  is the user's choice, the size limit bounds it, and the status shows the
  interval. An old setting of 0.1 s (from a logger session) now means 10
  rows/s per VFO all the time: about 6x less history in the same limit.
- Export (`bhist::export_file` / `export_stream`, the export thread
  `bhist-export` with its own READ-ONLY connection - WAL: it reads while the
  worker writes; each chunk of 500 rows is its own short read, so the
  worker's checkpoints go on): the rows of `[t0, t1)` of one track or every
  track in time order (every VFO's interleaved, like the logger's file),
  rebuilt into `DoaRecord`s and written by `DoaFileWriter` (the logger's
  CSV / SQLite sinks, moved unchanged - `format_doa_csv_line`, the `entries`
  + `meta` schema, the u8 spectrum). Spans before recs_since (a migrated
  file) come from `secs`: one row per second with frames, t = the second +
  500 ms, bearing = the stored peak - heading (the array frame), conf, the
  position / heading / sensor of the second, the frequency of the track,
  the spectrum from the second's mean lobe (turned back to the array frame,
  10 log10 of the linear u8: the dynamic range ends at -27 dB), power -100
  (the logger's "no FFT yet") and power_db 0 (not stored then), VFO 0, the
  antenna type and station ID of the export's time.
  - A file: `doa_recordings/<name>` - a NEW name only (not a session's, not
    another export's), one at a time, written as `<name>.tmp` (hidden from
    the list; one left by an export that was cut off is removed first, with
    its -wal / -shm) and renamed when complete - only if every write, the
    final sync / checkpoint and the close succeeded, and the name is still
    free (a file of that name made meanwhile is not replaced: error "was
    created meanwhile"), so a half-written export never shows; free space
    checked first (the estimate x rows + 100 MB reserve). A read error
    (BUSY, IOERR, CORRUPT) ends it as an error, never as a shorter "done". Progress / result in the status'
    `export`; when it is done the recordings list goes to every page again
    (`take_files_changed()` -> the bh timer runs `LOG_LIST`).
  - A stream (`GET /bearing_history/export`): the same into
    `doa_recordings/bhx-<n>.<fmt>.tmp`, then streamed like a recording
    (`stream_download`) and removed (POSIX: right after it is opened; Windows
    can't remove an open file: swept when it is 10 min old, and all of them
    at the start). At most 400,000 rows (`STREAM_MAX_ROWS`; a day of 4 VFOs
    at 1 s), one prepared at a time, 4 waiting (503 beyond); a page waiting
    for a replay goes before a long file export. A client that goes away
    (uWS onAborted: a reload, a retry, a closed tab) ends its export at the
    next step of 500 rows - halfway or still waiting - and frees its place
    (499 internally, the temp file removed; one log line - also for a
    stream that ends with a read / write error - at most one a minute, the
    rest counted in the next). Only a page of this
    receiver can ask: the request must carry `X-Kraken-Export: 1` (403
    otherwise) - another site's `<img>` / form / plain fetch has no such
    header, and its fetch with one needs a CORS preflight this server never
    answers (the Origin check lets a request without Origin through, and
    there is no token by default: a ~1 GB CSV temp file per request was
    there for any site to start).
  - An export never blocks the uWS loop: the command only queues it; the
    route answers from a deferred callback when the file is complete.
  - A span the size limit deleted: `trimmed` (`meta` trimmed_s) - an export
    with no rows whose span ends before it says "no longer stored: the size
    limit deleted the history before <time>" (HTTP 410); a span reaching
    into it gives the rows still there (`first` = the first row's second).
- The legacy session (`DoaLogger`, now only the LOG_* commands' state;
  `bhist::session_*`). Every queued legacy row gets a number (`g_rec_seq`,
  given under the queue's lock, so in queue order); a session is the rows
  numbered after its LOG_START up to its LOG_STOP - no clock decides (a
  wall clock moved back mid-session lost the rest of it when the session
  walked the rows by time). The worker hands each written batch to the
  export thread (`hand_to_session`, also when the store's own write
  failed), which writes it into the file; a session is complete once the
  worker has passed its LOG_STOP's number (`g_delivered`, moved after each
  flush; LOG_STOP posts a flush). The rows reach the file ~0-5 s behind the
  air (the worker writes every 5 s); an older page's Replay of a running
  recording sees the file grow as before; fsync / checkpoint every 30 s as
  the logger. The hand-off holds at most 10,000 rows (HANDOFF_MAX, ~30 MB
  with the spectrum's doubles): a session whose file can't keep up (its
  medium stalls while the store's doesn't - `doa_recordings/` on another
  device) drops what doesn't fit, and its error says "N rows dropped: the
  file can't keep up (its medium is too slow)".
  - `LOG_START` (needs `LOG_FILE:`; makes sure `BRG_HIST` is on - switched
    on, saved and echoed if it was off) only queues the session: refused at
    once for no / a bad name, CSV onto an SQLite file (16 bytes read), a
    name a file export is writing, or a store that can't record ("the
    bearing history is not recording (...)"); the file is opened on the
    export thread (an open that fails ends it with the error in the status).
    It never waits: a LOG_STOP / LOG_FILE / LOG_START in a row (automation
    rotating files) queues the next session while the last one is being
    finished - the files are written in order, back to back. The row
    pacing restarts at LOG_START (the first row of every VFO comes with its
    next frame, as the logger cleared its pacing), so even `LOG_INTERVAL:60`
    gives a short session one row per VFO.
  - `LOG_STOP`: the rest up to it goes in, the file is closed (< 1 s on
    x86; the final checkpoint / fsync on a slow medium longer).
    `recording.running` stays true until then - an older page shows Stopped,
    and offers the file, only once it is complete (the logger's stop() was
    synchronous).
  - The uWS loop never waits for file I/O: e_mu (the sessions' state, which
    the 500 ms status reads) is never held across a write, sync, checkpoint
    or close.
  - Errors: a failed write / flush / sync / checkpoint / close of the file
    (a full disk), or the store's own write error, is `recording.error` (and
    `log.err`) while it runs and after; the finished line in the log names
    it. A full disk never ends as a cleanly "written" file.
  - `power.cpp`'s sequence waits for it like for the IQ recorder (up to 20
    s); main's shutdown `doa_logger.stopAndWait(10 s)` (2 s on Windows'
    urgent stop); `bhist::stop()` finishes every session with the rows the
    worker wrote. `LOG_DELETE` refuses a file a session or a file export
    writes. `system_status.recording` ({running, format, file, bytes,
    entries, interval_ms, error}) is the newest session's: bytes = the file's
    size as downloaded, entries = rows written into it. The settings replay
    means what it meant: `LOG_INTERVAL:` (the store's row interval) and
    `LOG_FORMAT:` are persisted, the file name is not and nothing starts by
    itself.
  - CSV on Windows: the file is opened in text mode, as the old logger did,
    so its lines end in CR LF there - the file and the route's stream are
    identical to each other, and to `DOA_value.html`'s lines but for the line
    ends (identical on Linux and macOS).

## Protocol

- Commands (control_handler.cpp, uWS loop): `BRG_HIST:0|1`,
  `BRG_HIST_MB:<MB>` (both in the settings schema, after RDF_RANGE_KM:),
  `BRG_HIST_DELETE:<vfo|-1>`, `BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite>:<name>`,
  `BRG_HIST_EXPORT_CANCEL` (is_query_command: not echoed, not in
  doa_settings.json - answered by the status push), `GET_BRG_HIST`; the
  LOG_* commands (`LOG_INTERVAL:` / `LOG_FORMAT:` persisted and replayed to
  pages as before). `BRG_HIST_SEL:` (the first round's page sends it; the
  feature is gone) is taken and ignored: no error, no log line. They
  reach the dispatcher through `ControlHandler::handle_page_message` like
  every page command since main's power commands (the transport commands
  below are taken before it).
- Per page, transport level in websocket_server.cpp like FFT_VIEW and
  main's BIN_DOA_VIEW (read-only bulk data, answered to the asking page
  only - never broadcast; type 12, `bhist::BRG_HIST_BIN_TYPE`: it was 10,
  the next free one after the bearing spectrum's 9, until main's sweep mode
  took 10 and 11 - moved when main 36d976b was merged, 2026-11-24, before
  either was released together):
  `BRG_HIST_Q:<req>:<vfo>:<t0>:<t1>:<rows>` -> binary type 12 sub 1,
  `BRG_HIST_AT:<req>:<vfo>:<t0>:<t1>:<bearing|-1>` -> `{"brg_hist_at":..}`,
  `BRG_HIST_LIVE:<vfo|-1>` -> binary type 12 sub 2 per frame (first the
  last <= 600 of the ring of 1200). Queries run on the history's thread;
  the answer is deferred onto the loop and sent if the page (a serial per
  socket, `g_bh_pages`) is still there. Layouts: NATIVE_APP_API.md 5.5.
  Unchanged by the 2026-11-22 rework.
- Route: `GET /bearing_history/export?t0=<s>&t1=<s>&track=<id|-1>&fmt=<csv|sqlite>`
  with the header `X-Kraken-Export: 1` (Host / Origin checks, the API token
  as `/recordings/`), answers below.
- `{"brg_hist":{on, mb, bytes, file, oldest, sandbox, err, now, interval_ms,
  since, trimmed, export, log, vfos:[{vfo, track, mhz, first, last, live}]}}`
  to every page when it changed, at least every 5 s (the bh timer, 200 ms:
  also the live frames). `now` = the receiver's clock: the page works in it
  (`bhClockOff`), so a browser whose clock is off still asks for the right
  span. 2026-11-22: + interval_ms, since, trimmed, export, log; - the
  first round's per-VFO keys sel, sel_ver, sel_state, sel_frames, sel_used,
  sel_places (an older page reads `vs.sel || []`) and `rdf_grid`'s
  `brg_sel` (never sent any more).
- Histogram query: rows bins of (t1 - t0) / rows; bins < 60 s from `secs`
  (each second nf x conf x its lobe normalised), else from `mins`. Cells
  are sent log-scaled (255 ln(1 + 4 v) / ln(1 + 4 vmax)), plus per row the
  watched fraction, the fraction with frames and the max SNR, plus the
  marginal (frames per degree over the span). A lobe-at query picks, among
  the stored seconds of the clicked row, the one whose lobe is strongest
  at the clicked bearing (x its confidence): clicking a B ridge in a row
  that also holds A shows B.

## For the page: status, export, a span for the replay (the contract)

Everything below works on a page's own socket / origin; a receiver from
before 2026-11-22 has none of it (no `interval_ms` in `brg_hist`: show the
old DoA Recording box, or nothing).

- (a) Recording status: `brg_hist.on` (recording; `BRG_HIST:0|1`),
  `interval_ms` (`LOG_INTERVAL:<s>`, 0.001-60; a live 0 or less: 0.001), `bytes` used of `mb` MB
  (`BRG_HIST_MB:<MB>`, 20-100000), `file` the file's size, `oldest` the
  first stored second, `since` (rows before it are rebuilt, see above),
  `trimmed` (0, or nothing before it is stored: the oldest second left after
  the size limit deleted - never later than `now`), `sandbox` (a playback: nothing
  stored), `err` (the store could not open its file, or its last write
  failed: "cannot write ..."). The legacy session, if one runs: `log` (and
  `system_status.recording`, whose `running` stays true until the file is
  complete and whose `error` carries a write error of the file or the
  store).
- (b) A span to a file: `BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite>:<name>`
  (t epoch s of the receiver's clock, decimals allowed, t1 > t0; track =
  `vfos[].track`, -1 = every VFO; name a new name in `doa_recordings/`,
  `doa_sanitize_filename`'s rules - no path, no leading dot, no `"'<>`&`).
  `brg_hist.export` follows it: `{id, state, name, fmt, t0, t1, track, rows,
  total, pct, bytes, first, err}`; state `running` -> `done` (bytes = the
  file's size; then `log_list` comes with the file) | `error` (err: the
  name exists / is invalid / is being recorded, a bad span, "an export is
  running", "no DoA rows in this span", "this span is no longer stored:
  ...", "not enough free disk space (N MB needed)", "read error: ...", a
  write / close error, "'<name>' was created meanwhile - not replaced") |
  `cancelled` (`BRG_HIST_EXPORT_CANCEL`). A refusal comes the same way (state
  `error`, a new id) unless another export is running. Then it is an
  ordinary recording: `recordings/<name>`, `LOG_DELETE:<name>`, the Replay.
  Example: `BRG_HIST_EXPORT:1795324962:1795325088:-1:csv:bearings_morning.csv`
  -> `"export":{"id":1,"state":"done","name":"bearings_morning.csv",
  "fmt":"csv","t0":1795324962.000,"t1":1795325088.000,"track":-1,"rows":125,
  "total":125,"pct":100.0,"bytes":287133,"first":1795324962,"err":""}`.
- (c) A span of a track for the replay:
  `fetch('bearing_history/export?t0=..&t1=..&track=<id>&fmt=sqlite', {cache: 'no-store', headers: Object.assign({'X-Kraken-Export': '1'}, token ? {'X-Kraken-Token': token} : {})})`
  -> `200` with the file (SQLite is ~5x smaller than CSV: ~470 vs ~2300
  bytes a row) and `X-Kraken-Rows`, `X-Kraken-First`; hand the body to the
  replay as a dropped file (`lrLoadBuffer(name, buf, null)` - name from
  `Content-Disposition`, `bearings_<t0>-<t1>_track<id>.sqlite`); errors:
  400 (bad parameter), 401 (token), 403 (no `X-Kraken-Export: 1`), 404 (no
  rows), 410 (trimmed away), 413 (> 400,000 rows: a shorter span), 500 (a
  read / write error), 503 (busy / stopping), 507 (disk) with the reason as
  text. Recording goes on meanwhile; "the last few minutes"
  = t1 = `now` (rows come ~5 s behind the air: the worker writes every 5 s).
  The answer starts when the file is complete: 0.02 s for 125 rows, 0.15 s
  for 5,000 (SQLite, x86), 1.9 s for a day of 3 VFOs at 1 s (259,200 rows,
  123 MB; see Cost).
- (c') Thinning (stage 2; reworked after the review): `&max=<rows>` (1000 -
  400,000) - more rows in the span: k = ceil(rows / max), `X-Kraken-Every: k`
  (1 when not thinned); of each k consecutive rows OF ONE VFO AND FREQUENCY
  (a track: the VFO id and the frequency in 5 kHz steps) the row with the
  highest confidence is sent - a burst wins over MUSIC frames on noise, and
  each track keeps the same share (with `track=-1` too: the same k for every
  track, ~max rows in all, at most one partial group more per track); the
  rows go out in time order (a kept row waits until no open group of
  another track can still give an earlier one). The 413 limit applies to
  the rows sent. On the export thread (`thin_rows`, `Job::thin` / `held`); a
  file export (`BRG_HIST_EXPORT`) is never thinned. Measured on a generated
  24 h of two VFOs at 1 s (noise rows at confidence 0.05, a 20 s burst at
  1.0): `track=1&max=1000` -> k 87, 994 rows, the burst kept (2 of its rows;
  the old "every k-th row" kept 1 - by chance: a burst shorter than k rows
  was lost k - 20 times in k); `track=-1&max=2000` -> 994 + 994 rows, in time
  order, the burst kept.
  A group also closes at a gap in its track's rows longer than
  max(`THIN_GAP_MIN_MS` = 30 s, k x the row interval) (second review F):
  k x the interval is what a group spans while rows come at the interval,
  30 s is the page's shortest hold of a replay row (`LR_HOLD`) - so rows on
  either side of a quiet stretch (squelch closed, DoA off, the VFO
  elsewhere) never compete, and each side keeps a row the page can show.
  Each early close adds a row past max: at most max / 10 per request
  (`gap_left`; then groups straddle gaps as before), so a stream carries at
  most ~1.1 x max (+ one partial group per track) - the page accepts up to
  1.1 x its limit + 1000. The interval is the receiver's current one: a
  span recorded at a longer interval closes more groups early, within that
  budget. Measured: 3 h of a strong signal (60 deg, confidence 0.9), 3 h
  nothing, a 5 s weak burst (200 deg, 0.3), 3 h nothing, 3 h strong again,
  `max=1000` -> k 22, 983 rows; before: the burst lost (it shared a group
  with strong rows from across the gaps); now one of its rows kept, the
  dense hours still one row every 22 s, in time order. 24 h of 30 s on /
  60 s off (a pause after nearly every group): 1,090 rows (the budget's
  100 used).
  A thinned stream still reads every row of the span, so it reads at most
  `STREAM_MAX_READ` = 2,000,000 rows (413 "N rows in this span: more than
  2000000 are not read for a replay - choose a shorter span"; the page adds
  "zoom the graph in"): measured 385,815 rows read to send 1,000 in 1.5 s
  on x86 (~4 us a row) - the cap ~8 s there, estimated ~40 s on a Pi 4 (not
  measured); 2,000,000 rows = 23 days of one VFO at 1 s, ~8 h at every
  frame. Checked with a TEST build capped at 100,000: 172,800 rows -> 413
  with that text, 86,400 -> 200. The page says so before the press (second
  review E, `bhRpBtn` / `bhRpEstimate`): it estimates the span's stored rows
  from the histogram it shows (each row's fraction with frames x its
  length = the seconds with rows) x the rows kept a second (one per
  interval, at most one per MUSIC frame: the live waterfall's rate, else
  ~70); over `BH_RP_MAX_READ` (= `STREAM_MAX_READ`: keep the two equal)
  Replay is off (`aria-disabled`, so its title still shows: "Too long for a
  replay: about N million rows stored in this span - at most 2 million are
  read. Zoom the graph in ..."; a press does nothing). The estimate uses
  today's interval: a span recorded at another one is misjudged, and the
  413 still answers a press it let through. Measured (24 h of two tracks at
  1 s): 1 h 3,612 for 3,600 stored, 12 h 43,500 for 43,200, 24 h 86,940
  for 86,400; with a TEST copy capped at 50,000: 24 h off with that title
  (shown on hover), no fetch on a press; 12 h on again.
- An aborted request (the page closed the strip, opened another log or
  pressed Replay again) stops the export: the route's abort flag is the
  job's `gone` (`export_stream(..., gone)`), checked at every step - a
  waiting job leaves the queue, a running one ends with 499. On the merged
  tree (bt-store aad0353): a CSV of 172,800 rows aborted after 1 s, its
  temporary file gone 0.1 s later; thinning (`&max=`) and the read cap
  unchanged by it.
- A script that exercises (a)-(c) against a TEST build: the job's scratch
  `store/contract.sh` (2026-11-22).

## The page ("Bearings" in the panel under the waterfall, every mode)

- Where it lives (since the merge with main's redesign, 2026-11-22): the
  panel under the waterfall shows one feature at a time - the decoders, the
  transcripts or the bearings - and the rail opens each: Decoders,
  Transcription, **Bearings** (`#rail-brg`, icon `bhist`: a
  framed plot with a wandering line - a bearing over time). Since
  2026-11-24 it is the replay's home too (below, "The replay in the
  window"), so it is in every operating mode - sweep mode too, whose CSS
  hides the panel under the waterfall except on the Bearings
  (`#info-panel:not(.brg)`; the growth rule there: sweep mode's waterfall
  down to 100 px) - and against any receiver (it
  was `coh-only` until then): outside coherent mode the live plot says "Live
  bearings need the coherent mode" and the graph "Bearing history needs the
  coherent mode" (+ "A DoA log can be replayed here: Open, or drop it on
  this window"); against a receiver without the history (main's, an older
  one) "No live bearings (older kraken_doa?)" / "No bearing history (older
  kraken_doa?)" - a file replays all the same. Generic RTL-SDRs: "No live
  bearings: generic RTL-SDRs have no coherent mode" (and the graph's
  alike); the live plot without frames also says "DoA is off (MUSIC DoA
  box)", "Calibrating: no DoA frames meanwhile", "No VFO", "Recording is
  off", else "Waiting for DoA frames…". Every such message is wrapped to its
  plot's width at word boundaries (`bhCanvasMsg`; a word wider than the
  room shrinks the font, down to 8 px) - in a narrow pane (independent
  mode at 1366 x 768: 129 px) it had been cut off on both sides; checked at
  1600 / 1366 / 1280 / 1000 / 420 / 320 px wide and with the panes at their
  120 px minimum (`t_msgs.py`). The rail button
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
- Left column (`.bh-side`; since round 3 the VFO select and Open are in the
  top line, the frame and the selection's row added - "The window's two
  modes" below): the VFO select; the span (10 min .. 90 days;
  the mouse wheel over the histogram zooms around the pointer, a right /
  middle button drag moves it in time), Earlier / Later (`chev-l` /
  `chev-r` icon buttons), Now (follow the present: asked again every 5 s;
  lit while following); Scale (Span / Per row); **Replay** (below) and
  **Open** (`#bh-open`, the folder icon: a DoA log file, `lrOpenDialog`); the
  Peak line switch; then two notes (`.bh-box`): the moment shown (its time -
  with the pin icon when it is the pinned one, the replay icon when it is a
  replay's playhead -, a Live button with the close icon, VFO, MHz,
  bearing, conf, SNR; "Nothing recorded" for a row without a stored second;
  "Not on the map: no position / no heading" with the reason in the
  title), and this frequency's history ("Recording is off" when it is,
  "D0 433.0500 MHz since ..", "Playback: not stored", an error, a red
  Delete with the trash icon). Delete asks with the page's dialog
  (`uiConfirm`, "Delete bearing history", danger, the verb Delete) and sends
  `BRG_HIST_DELETE` only if the VFO still watches the track it asked about.
- Every control has one home (2026-11-22, stage 2; since round 3 the box's
  part is in the window's top line, its popovers and File's lists): the DoA Recording box
  (below) holds the recording's settings and its files - Record on / off,
  the size limit, the row interval, Export, the list; the panel holds the
  views (VFO, span, scale, peak line), the moment, Replay, Open, a replay's
  controls (since 2026-11-24, the map's strip until then) and the one
  destructive act on one frequency's history (Delete). Until then the panel
  had its own Record switch and the editable size limit (stage 1: "Stored X
  of [limit] MB").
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
  the strip): that is a real gap, not a stripe. The graph stays at whole
  seconds at any row interval (decided 2026-11-22, stage 2): it draws the
  per-second table (`secs` / `mins`), which is the same at 0.1 s or every
  frame - the rows of the legacy table are not drawn. Sub-second detail is
  in the live waterfall (every frame) and in the replay (every row);
  checked at 0.1 s and every frame: 0 blank rows, a pointer moment, the
  replay's rows (below).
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
  pointer leaves); Esc (when nothing above the page takes it - below), the
  DoA tag, the note's Live button: nothing pinned, live; leaving a plot: the
  pinned moment again, or live. With a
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
  - With a history replay of this frequency open (below) the pointer moves
    the replay's playhead instead (`bhRpPoint` from `bhHistScrub` /
    `bhWfScrub`, `bhRpPin` from `bhHistPin` / the waterfall's release,
    `bhRpLeave` from `bhHoverEnd`): no `BRG_HIST_AT` then.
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
- Replay (D5, 2026-11-22 stage 2; `bhReplay`, the panel's button): the span
  the graph shows (whole seconds), of the panel's VFO's frequency (its
  track; one VFO only - every VFO's rows are the box's Export + Replay),
  fetched as SQLite from `GET bearing_history/export` with `max=120000`
  (`BH_RP_MAX_ROWS`) and the header `X-Kraken-Export: 1` (`BH_EXPORT_HDR` /
  `bhExportHeaders()`, the one place; + the token) and handed to the
  replay (`lrLoadBuffer(name, buf, null, src)`, *log-replay.md*): its
  controls under the graph say "History D0 433.0500 MHz", "from the DoA recording · <span> · N
  rows" (+ "every 3rd row: a long span" when thinned). With a replay of the
  recording shown, Replay fetches the part of it the graph shows (its
  timeline back to the recording's clock, `lrTimeOf`) of that replay's track,
  all its rows - zoom the graph into a thinned replay, press Replay, and the
  detail comes; with a file shown Replay is off (`aria-disabled`, its title:
  "A DoA log's replay is shown - close it ... to replay the DoA recording").
  A refusal is said in
  words (`bhExportWhy`: 401 the token, 403 refused, 404 nothing recorded,
  410 the size limit deleted it, 413 too many rows, 429 / 503 busy, 507
  the disk). The recording goes on meanwhile (measured below).
  - A span that reaches the present (Now lit, or its end within 5 s of now)
    is marked so (`src.now`, "– now (19:17:28)") and its controls get a
    refresh button (`#lr-newer`): the span from its start to now again, the
    playhead and play state kept (`src.keepT`) - the rows recorded since
    come in on request; nothing reloads by itself (a replay that changes
    under the user's playhead would be confusing; the rows reach the store
    ~5 s behind the air anyway).
  - Row count: the replay keeps every row's arrays and the display lobe in
    the page and the worker. Measured (x86 Chromium, static scene, the heat
    job trivial; every-frame rows, ~68 a second): 19,405 rows load in 0.8 s
    (+114 MB at the peak), 59,718 in 1.8 s (+210 MB), 120,086 in 3.4 s
    (+335 MB), 240,748 in 6.8 s (+753 MB), 334,743 in 9.4 s with the
    browser at ~2 GB; a seek + map + graph redraw 3 ms at 19 k rows, 14 ms
    at 335 k. So at most 120,000 rows: longer spans come from the receiver
    thinned to one row of each k (`&max=`, `X-Kraken-Every`; the strongest of
    each k, see (c')) - 1 h of every frame (~240,000) with k 3: 114,152 rows
    in 3.6 s; 1.5 h: 114,249 in 4.1 s. At 1 s per row 120,000 rows are 33 h
    of one VFO (not thinned). A thinned replay keeps a row on show until the
    next kept one: `lr.hold` = 2.5 x the median spacing of its rows, at
    least `LR_HOLD` (30 s) - at k 87 (a day at 1 s with max 1000, a TEST
    page) 217.5 s, and no playhead position of 200 without a row.
  - The graph is the replay's timeline (D6; since 2026-11-24 for every
    replay, below): while a history replay is open, its playhead is THE
    moment of its VFO - the DoA display
    shows the replay's row at the playhead (its logged spectrum, `bhRpMoment`,
    the tag with the replay icon), the map shows the replay (the amber
    moment lobe of `bhMapDraw` gives way to it), the graph draws the
    playhead (amber with a black edge and a marker in the gutter, a ring at
    the row's bearing; `bhRpHead`) and the replay's span as an amber bar
    left of the activity strip. Pointing at the graph (or at the live
    waterfall of the replay's VFO and track) moves the playhead there (playing
    pauses), a click or the end of a drag leaves it there (and plays on if
    it played), leaving puts it back. Play, the controls' timeline, ← → and a click on the track
    move it and the graph follows (`bhOnReplay`, called by the replay). Esc,
    the DoA tag, the note's Live: the DoA display is live again - the replay
    stays loaded (a fetched span is expensive to lose by
    accident: the review's finding 2); Play, a seek, a click on
    the track or pointing at the graph take the moment again; Close (under
    the graph) closes it. A file's replay never takes a DoA display (its
    signal is not a VFO's); the live plot of another VFO than the replay's
    shows its own moments, even while the replay plays.
  - Compatibility: a receiver without the history's rows (no `interval_ms`
    in `brg_hist`, or no `brg_hist` - main's) gets no question: Replay is
    disabled, the box shows the old Start / Stop logger.
- The replay in the window (the bearings-window job, 2026-11-24; the user:
  "When we load a replay file, we should also display the bearing history
  in the bearing history window. [...] I think we should move the entire
  replay controls into the Bearings window too, just under the bearing
  history. This window will be used to scrub through the timeline and
  control the replays."):
  - The controls: everything of the map's replay strip (`#map-lr` until
    then) is now `#lr-strip` in `#info-body-brg`, across the window under
    the plots' row (`.bh-top`): what is loaded + the signal select, Open /
    refresh / fit (the drive on the map; turns the drawings on) / **Close**
    (labelled: the way back to the recording), transport, speed, clock, the
    map's layer buttons (Track, Lines, Lobe, Heat, ±range, Power, Follow),
    the horizontal timeline, the moment's row and the heat map's line, and
    **More / Less** (`#lr-more`, below). In the full form the first line
    stays one line (`.lr-l1`: the texts give way), the second wraps; under
    480 px wide the lines wrap and the name gets a line's room (320 - 390 px:
    nothing cut off, the name whole, Close reachable). Nothing of it
    is on the map any more, which keeps only the replay's drawings; the CSS
    that lifted the map's panels above the strip (`.map-pane.lr-open`,
    `--lr-h`) is gone, and Follow / fit centre the map itself. Shown while
    the window shows the bearings and a replay is loaded, being read /
    fetched / failed, or asked for (Layers -> Replay with nothing loaded:
    "Open a DoA log… or drop it here or on the map"; `lrStripWanted`).
  - Height and the compact form (`lrPanelFit`, W10; revised after the
    review's finding 4 - at 1366 x 768 the full controls covered the
    waterfall and most of the spectrum, a drag down crushed the graph to
    14 px - and again after the second review's 1 - 3: the panel's height
    followed the controls' natural height, so it changed under the pointer
    while scrubbing, a message made it cover the waterfall after all, and
    More could do nothing). The user's own panel height (dragged,
    `kraken_info_panel_h`; the drag stores it without `infoLrExtra`) is the
    base. While the controls show the panel grows automatically only into
    the room the spectrum card can give without being covered - its
    waterfall down to its 100 px minimum (independent mode: its pane grid
    down to what keeps its layout - below, "The room"). The controls are **full** or **compact**
    (`.lr-strip.compact`: one line - the replay icon with the file's name in
    its tip, the name shortened, step, play / pause, step, speed, the clock
    (time of day), the signal, Open, refresh, Close, More - and a 16 px
    timeline; 47 px against 159).
    - Fixed height per form: nothing in them changes height while the user
      interacts. The moment's row and the heat map's line are two lines
      always (`.lr-i1`, `.lr-i2`: each shortened to the width, the whole in
      its tip); the clock and the position have fixed widths per log and
      form - their widest text, measured once (`lrFixW`) - so a longer
      month name or 10:00 after 9:59 never moves the transport line's wrap;
      the first line never wraps. Measured: scrubbing with the pointer
      (hover and a press-drag, 60 steps) and with a finger, and playing, at
      1280 x 1024, 1024 x 1366, 1366 x 768, 1600 x 1100 and 390 x 844 - the
      graph's top and height the same at every step (`t_height.py`; on
      15e3a06 the graph jumped 16 px at 1280 x 1024 and 1024 x 1366 when the
      heat map's line - "working it out", "at the grid's edge" - took a
      third line).
    - A message is one line (`.lr-msg`, 22 px): the first of reading /
      fetching, an error, "Times rebuilt" (with its drive length field) and
      the offer to open a log; its text shortened, the whole in its tip. In
      the compact form it takes no line: a button in the line (`#lr-mb`,
      the hourglass or the warning sign, the text in its tip) shows the
      line on a press and hides it on the next (a new message starts
      hidden) - but an ERROR shows its line at once in either form, with an
      x that puts it away (`lrMsgDismiss`; the replay that stays loaded
      plays on): a failure is told in words (the third review's 4 - a
      refused Replay of a zoomed part was one small red icon). That one
      height change, when the error comes, is the exception to the fixed
      height (which is about scrubbing and playing). An error counts as seen
      (no red mark on the rail later) only once its line was on screen
      (`railSync`: the message line shown and in the viewport, not only the
      window open). So the growth rule holds with a message showing:
      excel360.csv at 1366 x 768 and 1280 x 720 covers no more of the card
      than no replay does (`t_more.py`).
    - On touch every shortened text reads by press and hold (the third
      review's 3): the moment's row and the heat map's line are each
      replaced only when their own text changed and not while a finger is
      down on the controls (`lrTouchDown`), their tips are their whole text
      (the heat map's explanations follow in the same tip - no titles inside
      a line, which a hold would find instead), and the page's tooltip shows
      a tip that repeats a text cut off by the width (`tipOwner`: an
      ellipsis; *sidebar.md*).
    - The room (the third review's 2 and 6: loading a replay never changes
      what the user could see of the receiver above the window): the
      waterfall shown (coherent, wideband scan, sweep mode's) gives down to
      100 px; independent mode's pane grid only down to the height that
      keeps its columns and every pane in view (`panesNeedH`: rows x the
      230 px pane minimum; a grid that already scrolls gives nothing). Where
      the room is not there the controls go compact and the graph gives way,
      down to `BH_PLOT_LOW` = 40 px; only below that the panel grows over
      the card. A replay no longer opens a closed right-hand pane (it would
      narrow the receiver's display: five tuners at 1600 x 1100 went from a
      3 + 2 grid to one scrolling column); its drawings wait on the map,
      which the rail's Map, the controls' fit or Layers shows; an open pane
      switches to the map as before. The panel re-fits whenever the room
      above changes, whatever changes it (a ResizeObserver on the spectrum
      card, a MutationObserver on the pane grid's panes: the Bands bar,
      Signal ID's labels, the certificate banner, the tuner buttons, a pane
      added or hidden).
    - The forms: 'auto' (the default) is full where it fits that room with
      the graph's plot >= `BH_PLOT_MIN` = 120 px, compact otherwise. **More always
      shows the rest**: where the full controls fit, More is 'auto' again;
      where they do not, they are shown anyway for this page
      (`lrCtlSess` = 'full', not stored) - the panel grows over the card up
      to 75 % of the window, and if that is not enough the plots give way
      (down to `BH_PLOT_LOW` = 40 px; below that the panel grows on and the
      window scrolls) until Less or Close. At 1280 x 480 and 1366 x 560,
      with and without a message, every control is reachable then.
      Remembered (`lrUi.ctl`, `kraken_lr`): only Less pressed where the
      full controls fit ('compact'); More there stores 'auto' again. A
      short window's More is not carried to a big one, and a short window
      opens compact (what 'auto' gives there) - an older stored 'full'
      reads as 'auto'.
    - The drag's lowest panel height while the controls show is the one
      that leaves 120 px with the compact controls (`infoLrMinH`). Why
      120 px: ~10 graph rows at the default 1 s ... 1 h zooms - enough to
      see a ridge and point at it; the default 280 px panel with the
      compact controls gives exactly that. Measured in the test history.
  - What the graph shows (W2): with a replay loaded the history graph shows
    THAT replay - a file or a span of the recording - for its signal
    (`lr.sel`), made in the page from the replay's rows (`bhRpGx` once per
    signal, `bhRpHist` per view), in the graph's own form and look (the
    histogram's fields as `bhOnBinary` makes them, drawn by `bhDrawHist`):
    each row's lobe turned to bearings from north by its heading (array angles
    when most of the signal's rows have none - "array angles (no heading)"
    in the caption), weighted by its confidence over its lobe's area (as the
    receiver weighs a second; no confidence in the log: equal), summed per
    graph row, cells `255 log(1 + 4 v) / log(1 + 4 vmax)`; a row without a
    spectrum (6 / 8 field logs) is a narrow lobe at its bearing (sigma 3
    deg). The activity strip: green = rows of this signal there, dark = the
    log ran (rows of other signals), hatched = nothing logged (a pause). The
    peak line: each graph row's argmax of its sums before rounding (a broad
    weak lobe rounds to a plateau). The bearings strip, colour scales, Peak
    line switch: as for the recording. A span of the recording is drawn the
    same way from the replay's rows - one picture for every replay, the one
    the replay plays; a thinned replay shows its kept rows (the caption says
    "every 3rd row"); the recording's own graph (every stored second) comes
    back with Close. Speed (W11): a graph row is a half-open stretch of the
    graph's axis (a row on an edge belongs to one graph row); a replay of more
    than 2,000 rows gets a coarse table - its signal's rows summed per `Bw`
    (~1/2048 of the replay, a whole number of the step), made in ~10 ms
    slices after the signal is picked (`bhRpBaseWork`); a view of rows at
    least `Bw` long is summed from it, a shorter one from the rows; while
    the table is still being made a long view takes every k-th row's lobe
    (at most 20,000) and is drawn again from the table when it is done.
    Rebuilding from rows is throttled while the view moves (at most every
    4 x its cost, the one before drawn at its own times meanwhile).
    Measured in the test history.
  - The caption says what the graph shows (`bhCap`): "History · D0 ·
    bearings from north · 12:00 – now" (the recording) or, amber with the
    replay icon, "Replay · 433.0500 MHz · D0 · bearings from north · 24 Nov
    17:27:23 – 17:32:03" (its signal, the span shown, "· every 3rd row");
    its title explains either.
  - One clock (the review's finding 5): every time shown for a replay of
    the recording - the caption, the graph's labels, the controls' clock and
    the timeline's hover - is on the page's clock corrected as the
    recording's graph corrects the receiver's (`lrClk`: minus `bhClockOff`),
    so the side column's moment, the "from the DoA recording" line and the
    recording's graph say the same; a file is shown as written.
  - The time axis (W3, revised after the review's finding 1). It was the
    replay's playback axis - every pause over 60 s shortened to 4 s -, and
    for the graph's own cases that was wrong: an intermittent transmitter
    (bursts minutes apart: 239 pause marks over the whole plot, no time
    label) and a slow recording (rows 61 s apart: 5 h shown as 20 min) lost
    their proportions and their labels, and the marks cost 235 - 310 ms a
    draw. Now the graph is in REAL time, proportional, newest at the top -
    the same rows look the same in the recording's graph and in a replay of
    it; zoom and pan give the detail. Long gaps are cut only where that
    buys the recorded time its room (`lrGraphCuts` decides, `lrGraphAxis`
    lays out: `lr.gsegs`, `lr.gcuts`, `lr.gstr`, `lr.gax`, `lr.G1`,
    `lr.gspan`; `lrGOf` / `lrTOfG`). Third revision (the third review's 1:
    each earlier rule fixed the logs reported and failed on the next ones -
    a cap with "none" past it brought the 3-year stray row back for a log
    of 30 daily drives, and the tie rule tipping past the cap left 33 drives
    uncut): the rule is now stated as properties for ANY log, made to hold
    by construction, and checked by a randomized test on the page's own
    functions with mutants it must catch.
    - Terms: a row's neighbours within the pause threshold (max(60 s, 2.5 x
      the median spacing)) make a stretch; a stretch with length is
      recorded time (R = their sum); a GAP is what lies between two
      stretches with length, and at either end what lies beyond the first /
      last one. Lone rows - stray rows, a stretch of one moment - sit inside
      gaps; in a cut gap they are placed across it in time order.
    - (a) No gap left takes more than half of the graph's axis: a stray row
      years away is cut, whatever else the log holds (1 session or 400).
    - (b) One row added far away (before or after a log that begins / ends
      with a recorded stretch, or inside a cut gap) adds at most that one
      cut and leaves every recorded stretch laid out exactly as without it -
      when it leaves the pause threshold alone (the median of a handful of
      spacings can move).
    - (c) The cuts made for room are at most `LR_GMAX`, the longest gaps
      first; when more would be wanted the longer ones stay cut (never all
      or nothing).
    - (d) Gaps of nearly the same length (each within `LR_GTIE` = 0.9 of
      the next longer) are cut or kept together: a group that does not fit
      under the cap is kept whole, and so is every shorter one.
    - (e) No needless cut: none for room when R >= `LR_GFRAC` = 1/3 of the
      time left, and none once it gets there; an intermittent log (bursts
      minutes apart: one big group of equal gaps) stays in real time.
    - (f) Scale-free: only ratios of times decide (the threshold aside) -
      not the plot's pixels, not the signal shown (the axis is the log's).
    - (g) The mapping is monotone, every distinct time at its own place,
      exact at every row (a seek lands on the pointed row), at and next to
      every cut and at both ends.
    - How: 1) dominance, for (a) / (b): while the longest gap is more than
      half of the time left (the span minus the gaps cut), cut it; 2) room,
      for (c) - (e): the other gaps in groups of near-equal length, longest
      first, whole groups while the count stays <= `LR_GMAX`, until R >=
      1/3 of the time left; 3) dominance again - the room cuts shortened the
      axis, and a gap kept may now be more than half of it (the randomized
      test found such logs: 8 of 300). A cut gap takes `LR_GCUTF` = 1 % of the uncut
      time (>= 1 s; it depends on that alone, so (b) keeps the layout).
    - Conflicts, and how they are resolved: (a) vs (c) - the dominance cuts
      are not counted against the cap; each more than halves the axis, so a
      millisecond log of a century has at most ~42 (the test asserts <= 45);
      (a) vs (e) - a gap alone over half of a log whose R is already a
      third is cut: (a) wins; (b) vs the tie rule - none, a far row's gap is
      in a group of its own unless an equal gap exists.
    - `LR_GMAX` = 24: at the graph's 120 px minimum with R at a third of the
      axis, 25 stretches still get ~1.6 px each on average (2.3 px at the
      default 174 px); more cuts would leave stretches no pixel.
    - The test (`t_ruleprops.js`, node, on the page's `lrGraphCuts`,
      `lrGraphAxis`, `lrGOf`, `lrTOfG` cut out of `kraken_doa.html`): every
      fixed case below plus generated logs (1 - 400 sessions, session and
      gap lengths over six orders of magnitude, ties and near-ties, stray
      rows, bursts, unsorted and duplicate times, one- and two-row logs),
      the properties asserted on each; then eleven mutants of the rule (no
      dominance step, all or nothing past the cap, no tie groups, no cap,
      cuts past the target, a lone row counted as a stretch, the cut width
      by the number of cuts, an absolute hour in the target, dominance
      against the whole span, a group that does not fit skipped, the mapping
      with one cut width), each of which it must catch. It found, on the way,
      that `lrGOf` / `lrTOfG` added a 1.6e12 ms time to a place before taking
      the piece's start off (a place off by 1e-4 ms; now lengths first).
    - The cases (the page's function; the stretches' room at a 174 px plot):

      | log | stretches | gaps | R / span | cuts (dominance) | axis | stretches (px) |
      |---|---|---|---|---|---|---|
      | bursts.csv (240 bursts 5 min apart) | 240 | 239 | 1 % | 0 | 19.9 h real | - |
      | sparse.csv / sparse20k.csv (rows 61 s apart) | 1 | 0 | 100 % | 0 | 5.1 h / 14.1 d | 174 |
      | week.csv (nightly silences) | 7 | 6 | 54 % | 0 | 6.5 d | - |
      | interval60.csv | 1 | 0 | 100 % | 0 | 24 h | 174 |
      | redoubt16sept.csv | 2 | 2 | 0 % | 1 (1: the 3.8 years; the 61 s pause stays) | 13 min | 172 |
      | gap.csv (2.5 years, 2 h 30) | 3 | 2 | 0 % | 2 (2) | 31 min | 57 - 114 |
      | drives2.csv (two drives 6 h apart) | 2 | 1 | 18 % | 1 (1) | 1.3 h | 86 / 86 |
      | mid.csv (the same, one row between) | 2 | 1 (the row inside) | 18 % | 1 (1) | 1.3 h | 86 / 86 |
      | eq.csv (three drives, equal 3 h gaps) | 3 | 2 | 14 % | 2 | 1.0 h | 57 x 3 |
      | eq5.csv (five drives) | 5 | 4 | 12 % | 4 | 1.7 h | 34 x 5 |
      | month20.csv (twenty drives over a month) | 20 | 19 | 1 % | 19 | 7.9 h | 7 x 20 |
      | month20row.csv (+ 3 stray rows) | 20 | 19 | 1 % | 19 | 7.9 h | 7 x 20 |
      | month_stray.csv (30 daily drives + a row 3 years later) | 30 | 30 | 0 % | 1 (1: the 2.9 years) | 29.3 d | the month in real time |
      | month.csv (the same without the row) | 30 | 29 | 2 % | 0 | 29 d | real time |
      | two_week_stray.csv (14 daily drives + the row) | 14 | 14 | 0 % | 14 (1) | 8.0 h | 11 x 14 |
      | tie.csv (33 drives: two 10 h, thirty 6 h gaps) | 33 | 32 | 14 % | 2 (the 10 h pair; the 30 others a group past the cap) | 9.1 d | - |
      | c24.csv (25 drives, 24 equal 6 h gaps) | 25 | 24 | 5 % | 24 | 10.3 h | 5.6 x 25 |
      | two.csv (two rows 5 h apart) | 1 | 0 | 100 % | 0 | 5 h | 174 |
      | one.csv (one row) | 0 | 0 | - | 0 | 0 | - |
      | split.csv / twodrives.csv | 2 | 1 | 18 % | 1 (1) | 1.3 h | 86 / 86 |
      | bo6.csv / bo8.csv (the 2021 drive) | 2 | 2 | 0 % | 1 (1: 228 days, its rows inside) | 14 min | 52 - 72 |
      | excel360.csv (times rebuilt in the page) | 1 | 0 | 100 % | 0 | 11 min | 174 |

      Two rows 5 h apart read: "All · 5.0 h", the caption 15:13 - 20:13,
      the position "0:00 / 0:04 play time"; one row: "All · 0 s", the
      position "0:00 / 0:00", its time once, its row across the plot.
    Labels (the third review's 5: 24 cut drives over six days had two times
    and no date): first each recorded stretch's start where it fits (11 px
    from the labels placed), then the times on a tick's local grid where
    they still fit; oldest first, the date instead of the time where the
    day changed since the label before; if none falls in the view, its top
    and bottom times. Every cut gap in view has a tick at the plot's left
    edge with a tip (`bhRpCutTip`: "A pause of 6 h 00 min cut short: <both
    ends' dates and times>"), and at most 12 of them, 14 px apart, a dashed
    line with its length. Two lengths (the second review's 6): the graph and
    the span select are REAL time - All reads the replay's real span, first
    row to last ("All · 7.3 h", the tip in words with the number of pauses
    cut) -, the controls' position is playing time and says so when the
    log has pauses ("0:00 / 1:20:06 play time"; its tip: pauses over a
    minute play in 4 s, the graph is real time). The
    strip's horizontal timeline keeps the playback axis (playback still
    skips pauses over 60 s); its band shows the graph's view (its ends'
    times taken to that axis). Pointing at a place takes its time
    (`lrTOfG`) to the playback axis (`lrAxisOf`) - exact inside a cut too;
    playing, the playhead crosses a pause on the graph in the 4 s the
    playback takes for it.
  - The view (`bhRv`, globals block: `{a1, span}` on the graph's axis; null =
    all of it): All on loading; the wheel zooms around the pointer, Shift +
    wheel / the right or middle button drag / two fingers move it, kept
    inside the replay; the span select lists the shorter spans + "All · "
    the real span (`bhDurShort`), Earlier / Later move by half the span, and Now becomes All
    (lit while all of it shows). The shortest view: 10 s or 4 graph rows. A
    graph row is never shorter than the 90th percentile of the signal's row
    spacings up to max(60 s, 3 x their median) (`gx.step`: bursts of 1 s
    rows -> 1 s, rows a minute apart -> ~1 min), so zoomed in a row is
    several pixels tall and the image has no empty lines. The strip's timeline marks the part the graph
    shows (a light band, `lrTlView`). The recording's view (`bhUi`) is left
    as it was and comes back with Close.
  - Seeking on the graph (W3): pointing moves the playhead to the pointed
    place (playing pauses), leaving puts it back, a click or the end of a
    left drag leaves it there (playing on if it played) - for every replay;
    the DoA display is taken only by a history replay (above). While playing
    the view follows when the playhead leaves it (the next stretch; it stays
    near the bottom); a seek from elsewhere (the strip's timeline, a key,
    the map's track) centres the view on it (`bhRvKeep`, `bhRvFollow`); the
    graph's own seeks never move the view (`bhRvNoFollow`). A pause draws
    the map and the graph at the exact place (they draw at ~30 fps).
    The same in every operating mode (the review's finding 2: outside
    coherent mode every status reset the pointer's hold on the replay, so
    leaving left it paused where the pointer had been): the pointer on a
    replay's graph belongs to the replay, not to a VFO or a mode
    (`bhReconcile` keeps it while the window shows the replay); the window
    closing while pointing, and Esc while pointing (`bhCloseMoment`), put the
    playhead back and play on as leaving does (`bhRpLeave`).
  - Opening (W6): every way opens the window with the replay - Open (the
    window), a drop on the window (`lrDropInit` on `#info-body-brg`) or on
    the map, the DoA Recording box's Replay, Replay (the window), the
    controls' folder, and **Layers -> Replay**, which now means "the
    replay's drawings on the map": on = drawn and the window opens on the
    controls (with nothing loaded they offer to open a log) - an open
    right-hand pane switches to the map, a closed one stays closed (since
    the third review: opening it narrowed the receiver's display above the
    window; the rail's Map, the controls' fit or Layers shows it); off = nothing
    of it on the map - it stays loaded in the window, a history replay
    keeps its hold, a fetch goes on (and loads off the map). A replay
    loaded turns the drawings on, except one fetched while they were
    switched off. A history replay whose fetch ends while the window is
    closed loads without opening it (`src.quietWin`), as one whose map was
    hidden does not bring the map back (`src.quiet`). Loading clears the
    recording's pin and pointer (moments of a graph no longer shown).
  - The window closed with a replay loaded (or the panel on Decoders /
    Transcription): nothing is unloaded; the rail's Bearings carries the
    replay's mark (`#rail-brg-n`, the replay icon in the warning amber;
    `railSync`; in the phone's drawer the same button) - one press back to
    the controls; its drawings stay on the map. It plays on while the map
    shows its drawings or the window shows it, and pauses when nothing does
    (`lrSeen`; drive mode counts its map, not the hidden window). A log that
    fails meanwhile - a Replay the receiver refuses after the window was
    closed or switched to Decoders (the review's finding 7) - turns the mark
    into the problem colours with the warning icon (`.lr-n.err`); its reason
    is in the controls when the window opens. Once the window has shown the
    error it is seen (`lrLoadMsg.seen`, set by `railSync` while the window
    shows the bearings): no red mark for it afterwards (the second review's
    4: a Replay refused with the window open turned the mark red on
    switching to Decoders).
  - Keys (`lrKey`): in the controls (`#lr-strip`) and on the graph and the
    live plot - a press on either focuses it. The graph is a Tab stop only
    while it has keys to offer - a replay shown (`tabIndex` 0, else -1) -
    and its `aria-label` says what it shows: "Bearing history graph" or
    "Replay graph: <name>, bearings over time (Space plays, arrows step,
    Home / End)" (the second review's 7). A press focuses it (the review's finding 3: their
    pointerdown is prevented, so a press took no focus and Space went to a
    button focused before): Space / k, ← →, Home / End. On a focused button
    Space / Enter are the button's own press only; a select's and the
    number field's keys are theirs; nothing scrolls the page. Esc:
    Bearings' (`bhEscKey`), unchanged.
  - The DoA Recording box's Export of "the Bearings graph" (the review's
    finding 8): with a replay of the recording shown, the part the graph
    shows (its view's ends' times); with a file shown the page's dialog
    says the graph shows a file, not the recording - choose another span or
    close the replay - and nothing is exported.
  - The live waterfall stays the receiver's live frames (W4), of the VFO in
    the select; while a replay is shown the select's title says it is the
    live plot's and the graph shows the replay (its signal is picked under
    the graph).
  - Drive mode: as on main - the map full-window with the replay's
    drawings if they are on, playing on; the controls were never visible in
    drive mode (the map's children were hidden) and the window is under it.
  - Not built (suggested): the scrubbed lobe of a file's replay inside the
    window (a small polar plot in the side column's moment note) - today
    the moment's lobe is on the map around the vehicle and the controls'
    text row describes it.
- The state's lifetime (the review of 2026-11-22: the panel did not follow
  the selected VFO, a pin outlived its VFO and a retune, Esc of a dialog
  unloaded a replay, a cancelled fetch loaded later). Everything the panel
  holds belongs to a VFO on a track - the panel's VFO and its track
  (`bhCurVfo`, `bhTrack`), the live frames (`bhLiveSub`), the questions out
  (`bhAtFly` / `bhAtWant` / `bhAtPinQ`) and their answers (`bhAtCache`), the
  histogram, the pointer and its moment (`bhHover`, `bhHoverView`), the pin
  (`bhPin`; a moment records its VFO and track), a history replay's hold on
  its VFO's DoA display (`bhRpHold`) and the Replay's fetch (`bhRpFetch`).
  `bhReconcile()` re-derives them in one place whenever an input changes,
  and `bhApplyView()` picks the one moment shown: the pointer on a history
  replay's plot -> the playhead; the pointer's moment; the pin; a held
  replay's playhead; else live. Each transition, what follows it, and its
  test (scratch `t_trans.py`, real clicks / keys; all pass; redone
  2026-11-24 for the replay in the window - the states: a replay loaded or
  not, a file or a span of the recording, its drawings on the map or not,
  the window open or closed - `t_trans2.py`, 41 checks, all pass; the row
  names R1 ... are its checks'; redone 2026-11-25 for the two modes - the
  mode, which mode holds a replay, the lists, the popovers, the selections
  - `t_trans3.py`, rows M0 ... M16, 20 checks, all pass):

  | Transition | After it |
  |---|---|
  | A file opened - Open, a drop on the window or the map, File's list's Open, the controls' folder, Layers -> Replay then Open (R1f, M2, M2b, M8) | The window opens on it in File (also from closed, from Decoders, from Live), its controls under the graph, the graph the whole width shows the file (caption "Replay · <signal>"), its drawings on the map; the DoA display not taken; the recording's pin / pointer cleared |
  | Replay (the window) - a span of the recording (R1h) | As a file but in Live (the live waterfall beside it), and it holds its VFO's DoA display |
  | The window opens (M0) | In the mode it was left in (kept over a reload, M10); Live: the recording's graph and the live waterfall, the switch and the chip |
  | File with nothing loaded (M1) | The lists (this receiver's files, this computer), Open in the top line; no graph, no record switch |
  | Live with a file loaded (M3, M3b) | The recording's graph and the live waterfall; File's dot; the file stays loaded, plays on while its drawings are on a shown map, else pauses |
  | File again (M4) | The file's graph and controls at the playhead; the dot gone |
  | Replay, or a Ctrl + drag on the recording's graph, with a file in File (M5, M14) | One replay at a time: the span of the recording replaces the file; File's dot gone |
  | File while a replay of the recording is loaded (M6) | The lists; Live's dot |
  | Close of a replay of the recording (M7) | The recording's graph, live, the live waterfall |
  | Close of a file (M9) | File's lists, the panel its own height |
  | The gear / Export (M11) | Their popover, one at a time; Esc closes it first (then the moment), a press outside closes it |
  | A file's selection, the file closed (M12) | Gone with it (opened again: none) |
  | Live's selection, its replay closed (M13) | Kept, drawn on the recording's graph; a new timeframe fetches again |
  | Select pressed (M15) | The add cursor on the graph and the timeline; a drag selects, a tap removes; pressed again: off |
  | A phone (M16) | The Live top line in two lines |
  | Layers -> Replay off with a replay loaded (R2) | Its drawings leave the map (not drawn, the track not clickable); the replay stays loaded and the graph's, a history replay keeps its hold, playing goes on while the window shows it |
  | Layers -> Replay on (R3, R3b) | Drawn again; the window opens on the replay if it was closed |
  | Layers -> Replay on with nothing loaded (R4) | The window opens, its controls offer "Open a DoA log… or drop it here or on the map"; off again: the offer goes, the panel its own height |
  | The window closed, or the panel switched to Decoders / Transcription, with a replay loaded (R5, R7) | Nothing unloaded; the rail's Bearings shows the replay's mark; the panel back to its own height; a history replay keeps its hold; it plays on while its drawings are on a shown map, else pauses (R5b) |
  | The window opened again (R6) | The controls and the replay's graph back at the playhead, the panel grown by them, the mark gone |
  | Replay pressed, the window closed during the fetch (R8) | It loads without opening the window (the mark) |
  | Replay pressed, Layers -> Replay off during the fetch (R9) | The fetch goes on, it loads off the map, in the window (until 2026-11-24: the fetch stopped - the strip was the replay's only home) |
  | The panel's VFO changed while a replay is shown (R13) | The graph stays the replay's (its caption); the live plot follows the VFO; pointing at that plot shows its own moments (T16) |
  | Pointing at a file's graph, a live pin, Esc (R11) | The file's playhead moves, the DoA display stays live; a pin of the live plot can be taken; Esc lets it go, the file stays |
  | Leaving coherent mode with a replay (R14) | The replay stays the graph's, the live plot unsubscribed and says why, no hold shown; back: held again |
  | Close (R16) | The replay gone (its fetch aborted), off the map, the graph back on the recording at the recording's view of before (`bhUi` untouched by the replay's view), live |
  | Pointing at a replay's graph, in any mode, while statuses and VFO lists arrive; then leaving, or Esc (`t_scrubmode`, after the review) | The playhead held at the pointed place (playing paused) all the while; leaving or Esc: back where it was, playing on - a file or a span of the recording, coherent / wideband / independent / generic |
  | A press on the graph (or the live plot), then a key (`t_keys2`) | The graph takes the focus: Space / k / arrows / Home / End are the replay's, never a button focused before |
  | A Replay refused while the window is closed or on Decoders (`t_fail`) | The rail's mark in the problem colours; the reason in the controls when the window opens |
  | A Replay refused with the window open, then Decoders (`t_f47`) | No red mark: the error was seen (also after a red mark once the window showed it) |
  | More pressed where the full controls do not fit (`t_more`) | Full controls anyway: the panel over the card up to 75 % of the window, then the plots down to 40 px; Less or Close: compact; not remembered |
  | A message while the controls are compact (`t_more`) | Its button in the line (hourglass / warning); a press shows the one line, the next hides it; a new message starts hidden |
  | Less / More (`t_compact`) | The controls compact / full, remembered in this browser (a reload, another log); 'auto' by the window's height until chosen |
  | The window too short, or the panel dragged down (`t_layout2`) | The controls compact, the panel grows no further than the card can give, the graph's plot >= 120 px (the drag stops there) |
  | Another VFO selected (its card, the panel's select; `bhUi.vfo` empty = follow the selected VFO) | Panel, select, graph, live frames and waterfall caption on it at once (<= 0.6 s, not at the next 5 s status); the old VFO's questions, answers and the pointer's moment dropped; pins of other VFOs kept |
  | A VFO added | Nothing changes unless it becomes the panel's VFO |
  | A VFO removed | Its pin, pointer moment and hold gone (its tag with them); the panel falls back to the selected / first VFO; a new VFO with the same id starts live (no tag, `bhHolds` false) |
  | A VFO retuned to another track (> 10 kHz) | Its pin / moment gone; the panel's graph, cache and live frames on the new track; the DoA display live; its offset readout (`fo-`) updates even while a moment is held |
  | DoA switched off | The receiver keeps the VFO on its track (it stays in the status): the pin and its tag stay (a moment is history); the live frames stop and come back with DoA. (Until the second page review this row said the pin goes - the VFO was believed to leave the status; it never does, and the test passed only because its pin came from a frame of the track before) |
  | Leaving coherent mode | Pin, pointer moment, hold dropped; live frames unsubscribed; back in coherent: subscribed, no pin |
  | The panel closed / opened | Closed: the pointer's moment ends, live frames unsubscribed, the pin and a replay's hold stay (the tag); opened: subscribed again |
  | The map hidden (the pane on MUSIC DoA, or closed) (T7, T7b) | A playing replay plays on while the window shows it (until 2026-11-24 it paused: the strip was on the map), else pauses; its hold stays. During a Replay's fetch: the replay loads without bringing the map back (it shows when the map does) |
  | A file replay opened while a history replay is open (or being fetched) (T10, T17) | The history replay replaced, the fetch aborted and its answer dropped; nothing held |
  | Replay while a file replay is shown (T11) | Since round 3 the file is in File and Replay is Live's: the file replaced (M5). (2026-11-24 - round 3: off, `aria-disabled`; until 2026-11-24: the file replaced) |
  | A Replay pressed again / another log opened during a fetch | The older fetch aborted (the receiver stops its export), its answer never loads |
  | Drive mode entered / left (T12, R10) | Nothing changes; a replay playing with its drawings on plays on in drive mode (its map draws it); Esc there leaves drive mode as on main (a tooltip or not) and touches nothing of Bearings - back: the window on the replay, playing |
  | A reconnect (also to a restarted receiver, which numbers its frames from 0 and its exports from 1 again) | The live frames start over (a new waterfall image; a frame numbered below the newest also counts as a restart), the subscription renewed, the histogram asked again, a question out on the old socket asked again (a click made while the receiver was away still pins); the answers kept (the store survives a restart; a new track clears them); pins and a loaded replay kept while their VFO is still on their track (checked at the next status); a closed export result is known by its id, name and start, so the restarted receiver's export #1 shows; a Replay fetch cut off ends with its error; a status that does not list the VFO yet (a receiver that just started lists a VFO from its first frames) is not another track: pins, a click's question, the graph and the panel's track stay (bhMomentAlive, bhReconcile) |
  | A history replay playing while the panel shows another VFO (T16) | The pointer on that VFO's live plot shows its own moments (steadily) - the graph is the replay's (its pointer moves the replay); leaving: the replay's playhead again |

- Esc: one press, one effect, decided in one place (`bhEscKey` /
  `bhEscOther`; finding 2, second review A and G). Every other part of the
  page keeps its own Esc handler exactly as on main - the first version
  had made the tooltip, the map and the wideband sheet call
  `preventDefault`, which changed main's drive mode (one Esc with a tooltip
  showing only hid the tooltip) and still came too late for the map, whose
  listener is added after Bearings'. Now Bearings acts only when none of
  them would act on this press, each one's condition as its own handler
  tests it: the page's dialog (`uiDlgCur`), help mode, a tooltip
  (`tipFor`), a popover (every `popDismiss` - View, the bias tees, Layers,
  the decoders' menu, drive's Layers - registered in `popDismissAll`), a
  sidebar box pressed or dragged (`sbBoxDragState`), a custom drop-down
  (`ddOpenSel`), the map's menu or its selection (station, viewshed site,
  path-loss end; not while one is dragged), Settings, saved-frequency
  picking or its editor, the power dialog, the wideband sheet, drive mode;
  never in a text field. `bhEscKey` is the page's first keydown listener
  (window, capture, added in the globals block while the script loads), so
  it reads that state before any handler has changed it - the order in
  which the others were added doesn't matter. A new Esc user elsewhere
  on the page must be added to `bhEscOther`. With nothing of those open
  Esc lets go of the moment (`bhCloseMoment`: the pin dropped, a history
  replay let go - it stays loaded). Compared with main's page (`t_esc.py`):
  20 situations, each with one real Esc - nothing, a page dialog, help
  mode, a tooltip, the View popover, Layers, a custom drop-down, a box
  pressed, the map's menu, the station selected, Settings, the
  saved-frequency editor, picking on the map, the power dialog, the
  wideband sheet, drive mode, drive mode with a tooltip, drive's Layers,
  the map search field, a VFO's bandwidth field: this page with nothing of
  Bearings held = main; with a pin and with a held replay the other
  feature's result = main and Bearings unchanged; with nothing else open
  Esc lets go of the pin / the hold (the replay stays loaded). Since
  2026-11-24 the replay's controls are in the window: two more situations
  - a file's replay with its timeline focused (Esc: as main's page with the
  strip on the map - nothing; with a pin of the live plot: lets it go) and
  with its speed select focused (the field's Esc: Bearings untouched).
- Stored view settings (`kraken_bh`, finding 6): each field checked on load
  (vfo an integer 0-63, span 120 s - 400 days, t1 a plausible epoch, norm
  span / row, live / peak booleans), anything else dropped - a damaged span
  had gone into the span select's HTML and the questions as NaN.
- Time ticks (finding 10): put on the local grid with the zone offset of
  each tick's own instant (the offset of now had put the day ticks of a span
  across a DST change at 23:00 / 01:00, labelled as times); tested in
  Europe/Zurich (7 days across 25 Oct, 2 days at 6 h ticks) and New York (1
  Nov): every tick on a local midnight / whole 6 h.
- The live waterfall's image is made incrementally (a new frame shifts it
  and paints its row): at Chromium's 6x CPU throttling a new frame costs
  1.8 ms (313 px plot) / 3.2 ms (593 px), was 21 / 36 ms; made whole 6 /
  11 ms; byte-identical to the image made whole after 177 / 87 updates.
- The recording's controls (2026-11-22 stage 2 in the sidebar's DoA
  Recording box; since round 3, 2026-11-25, in the window - the box is
  gone: the top line's switch and chip, the gear's popover `#bh-recpop`,
  Export's popover `#bh-xpop`, File mode's lists; below, "The window's two
  modes"; the elements kept their ids) for the always-on
  recording, from the `brg_hist` status (`drRender`): Record (`BRG_HIST:`)
  with its state (Recording / Off / "Playback: paused" / Error), Since (the
  oldest row; the title says what the size limit deleted), Stored X of the
  limit (`BRG_HIST_MB:`, editable; over it, the title says why: what was
  recorded last - its last 600 seconds, whatever the clock says - is never
  deleted, so the store can exceed the limit by that; since bt-store
  58ac271, before it two 10-minute windows), Rows every N s
  (`LOG_INTERVAL:`; 0 or less typed is not sent and the box shows the
  interval in force, with a notice "Rows every: 1 ms - 60 s - still every
  N s" - the box's range is 1 ms - 60 s; since 58ac271 a live
  0 / negative from elsewhere is the fastest rate, 1 ms, as on the old
  receiver, a damaged saved value 1 s; one row per interval on a grid of due times; what it
  costs per VFO and day is in the box's `?`: 1 s ~25 MB, 0.1 s ~165 MB,
  every frame ~1.1 GB); a running LOG_START session of an older page or a
  script ("Session: <file> · N rows" + Stop, its `err` - also "N rows
  dropped: the file can't keep up (its medium is too slow)" from the capped
  hand-off, while the session runs and after it); Export: Span (the
  Bearings graph's, the last 10 min / hour / day - the receiver's clock),
  VFO (every VFO or one track), Format (SQLite / Legacy CSV - `LOG_FORMAT:`,
  so it persists and every page shows it), a name (empty: from the span,
  `bearings_20261122_190711-191711_433.050MHz.sqlite`; refused with the
  page's alert when it cannot be a file name or is in the list) ->
  `BRG_HIST_EXPORT`; the status' `export` shows its progress (rows of total,
  a bar, Cancel = `BRG_HIST_EXPORT_CANCEL`), then the result (done with rows
  and size, the error, cancelled; any `err` it carries; a close mark hides
  it on this page) - only "done" says done; then the Files list (as before:
  Download, Replay, Delete). The Start / Stop logger's controls are kept
  only for an older receiver (`#dr-legacy`, shown when six system_status
  messages came without a new-style `brg_hist`).

### The window's two modes (round 3, 2026-11-25, bt3-page)

The user's wishes 4 and 5 (the recording's controls into the window; two
flows: live, and a file to analyse), 2 (timeframes that feed the heat map),
3 (time on the scrub bar) and 1 (the raw or the heading-adjusted bearing,
and the words). The design: R1 - R5, R8, R9 of the round's brief.

- **Live | File** (`bhMode`, `localStorage` `kraken_bh_mode`; `bhSetMode`,
  `bhLayout` / `bhLayoutClasses`): a two-button switch in the panel's top
  line after "Bearings ?". Live is this receiver's recording - the live
  waterfall, the graph following the present, rewinding, a replay of a
  span (the Replay button) while recording goes on. File is a log to
  analyse - with none shown, two lists (`#bh-files`): "On this receiver"
  (the files in `doa_recordings/`: `#rec-list` with Open / Download /
  Delete; stage 2 adds the archives) and "On this computer" (Open a DoA
  log…, or a drop on the window or the map); with one shown, the graph the
  whole width (the live waterfall has no place there) and the replay's
  controls under it. One replay at a time, as before: a replay of the
  recording belongs to Live (`lrModeOf`: `src.kind === 'hist'`), a file to
  File; the graph shows the mode's replay only (`bhRpView`); the other
  mode's button shows a dot (`.held`, amber) while it holds one. Every way
  of opening a log (Open, a drop on the window or the map, the list's
  Open, Layers -> Replay) lands in File; Replay (and a Live selection,
  below) in Live. A replay plays on only where it is seen (`lrSeen`: the
  window on its mode, or its drawings on a shown map).
- **The top line** (`#bh-head`): Live - the VFO select (`#bh-vfo`, at
  least 102 px: "D0 433.1000" whole), the record switch with its state
  word (`#dr-on`, `#dr-state`: Recording / Off / Error / Playback: paused),
  the chip (`#bh-rec-t`), the gear (`#bh-recbtn`, icon only, tip
  "Recording settings") and Export (`#bh-xbtn`, its word where the line has
  room, the export's percentage on it while one runs); File - Open
  (`#bh-open`). The chip's parts in their order of priority (`bhRecLine`,
  `bhHeadFit`): stored of the limit ("34.2/500 MB"), rows every N, since
  - as many as fit whole, again on every change of the line's width (a
  ResizeObserver); where even the first does not, Export's word goes
  (`.tight`); the state word never shrinks (`flex: none`); the whole in
  the chip's tip. Measured (`t_head.py`, one VFO, recording):

  | Window | The state word | The chip | Export |
  |---|---|---|---|
  | 1280 x 720 - 1440 x 900 | whole | "34.2/500 MB" | icon only (1440: word) |
  | 1600 x 1100 | whole | "34.2/500 MB · every 1 s" | word |
  | 1920 x 1080 | whole | "34.2/500 MB · every 1 s · since 22 Nov 19:10" | word |
  | phone (390, 360) | its dot (red = recording) | in the switch's tip | icon |

  A phone: two lines at most (71 px, was 118): the name with Live | File
  (File: Open), then the switch with its dot, the VFO and the icons.
- **The popovers** (`bhPopToggle('rec' | 'x')`, one at a time, placed under
  their button, `popDismiss`: Esc closes the popover first, a press
  outside closes it): Recording - since, stored of the limit (editable,
  `BRG_HIST_MB:`), rows every (`LOG_INTERVAL:`), a script's session with
  its Stop, this frequency's history with Delete (`#bh-store`), an older
  receiver's Start / Stop logger (`#dr-legacy`); Export - span, VFO,
  format, name, Export / progress / Cancel / the result.
- **The side column** (`.bh-side`) holds the views (span, Earlier / Later,
  Now, Scale, Replay in Live, Peak line), then **Bearing** (`#bh-frame`,
  R3) and the **selection's row** (`#bh-selbtn` Select, the readout
  `#bh-sel-t`, Clear `#bh-selclr`, R4) - chosen there (the coordinator's
  refinement 3) because the column has room in both modes, they act on
  the graph next to it, and the top line has none.
- **Time on the replay's timeline** (R5, `lrTlTimes`): the timeline is the
  playback axis (a pause over a minute takes 4 s, a dashed line). Its
  labels: each stretch's start first (after a shortened pause it is the
  time the log goes on at - the label says the true time, the dashed line
  the cut), then the times on a step's local grid inside the stretches
  where a label has room (its width + 8 px); the step the smallest of 1 s
  ... 30 days whose ticks stand a label apart; oldest first, the date in
  place of the time where the day changed since the label before; a
  label that would run into the next or off the end goes. Full controls:
  a lane under the rows (the timeline 46 px, was 36); compact: over the
  thin timeline on a dark box. `t_tltimes.py`: six logs (a short one,
  bursts, a week, a drive, a month of sessions, a cut pause) at 1920 /
  1600 / 1366 / 1280 / 390 / 320 px, compact and full: >= 2 labels, none
  overlapping, inside, each at its time (within a pixel), the date where
  the day changes - 78 checks, all pass.
- **Selected timeframes** (R4). On the graph or the timeline: Ctrl + drag
  (Cmd on a Mac) selects a timeframe, the "add" cursor (`copy`) shows
  while Ctrl / Cmd is held over them (`bhSelKey`, `bhSelCursor`); several
  can be selected; a right click (press and release within 3 px) on one
  removes it - a right drag still pans the graph (the timeline: no pan);
  Clear removes all. The touch way: **Select** (`bhSelMode`, a toggle):
  while on, a one-finger drag selects and a tap on a timeframe removes it
  (a tap elsewhere selects the row there); two fingers still pan. A Ctrl
  click (no move) selects the row nearest the press. Drawn on both: a
  light band with its edges (a bar at the plot's left edge on the graph),
  at least 2 px; the one being dragged dashed. The readout: "All rows",
  or "2 timeframes · 3 min · 210 rows" (the rows of the signal shown).
  Where they live (page-only): a file's in `lr.selT` (it goes with the
  file); Live's in `bhSelLive`, the recording's times - it outlives a
  replay of it, a refresh, a signal or VFO change, and is drawn on the
  recording's graph while no replay is loaded.
  - **The rule** (`lrSelAdd`, `lrSelNorm`, `lrSelHas`, `lrSelPick`; R8),
    properties for any input: (s1) sorted, t0 <= t1, apart; (s2) adding
    [a, b] (either order) keeps what was there and adds [a, b] cut to the
    rows' first and last time - a drag past the ends ends there - and
    nothing else but (s3) a timeframe with no row in it widened to the row
    nearest its middle (the earlier on a tie; one entirely beyond the rows
    selects nothing); (s4) overlapping or touching timeframes become one;
    (s5) order-free and idempotent; (s6) a row is in when t0 <= t <= t1
    (rows exactly on an edge are in), none selected = every row; (s7) a
    pick (a right click, a tap) finds the timeframe drawn there - inside
    it, else the nearest within 3 px - and only it, under any monotone
    axis (zoomed, panned, cut); (s8) [first row, last row] holds every
    row. The rows are the signal shown's (the stored selection is
    re-widened against another signal's rows when the signal changes,
    `lrSelEff`); a drawn timeframe made of several stored ones (widened
    together) is removed as one. `t_selprops.js`: 4,000 generated logs
    (sessions with pauses up to 3 days, duplicate times, one row, none
    known) x 1-6 timeframes (exactly on rows, half a ms off, past the ends,
    zero width, reversed, touching the one before, a row just inside one
    end and the next just past the other), 0 failures, 17 mutants each
    caught (touching kept apart, either side; no cut at the ends; outside
    the log selecting an end row; no widening; widening to the later row on
    a tie / to the row nearest the start / to the next row always; a
    reversed drag dropped; merging with one only; not sorted; an edge row
    out; none = nothing; a pick of the first within tol, without tol, on an
    increasing axis only). One mutant was found EQUIVALENT and dropped (the
    first row searched from b: with a row inside, the row before the first
    one past b is inside and nearer the middle).
  - **Into the heat map** (`lrHeatStart` sends `sel`, flat [t0, t1, ...];
    the worker's `lrHeat`): with a selection only its rows feed the engine
    ("N outside the selection" in the line's tip); with none, everything as
    before (the same bearings: `t_sel.py`, a drive: 96 bearings before, 96
    after Clear, the same estimate).
  - **A fixed station** (`LR_PLACE_M` 30 m, `LR_PLACE_MAX` 600, after
    c90cac8's `PLACE_M`): with a selection the rows that stand still (a
    GPS heading under 2 m/s: a fixed station's rows - the receiver writes
    a station's fixed heading as its GPS heading - or a vehicle stopped)
    are not dropped as "slower than 7 km/h" but combined per place (30 m
    squares of a local frame): one record per place, its rows' lobes
    combined as the gate combines a window's (the normalised geometric
    mean of the 5 %-floored lobes; at most 600 rows, evenly picked) - one
    place is one view however many rows or timeframes it has. The record
    joins the engine at its place's last row; the engine itself
    (`RdfGate`, `RdfSolver`, `rdfNorthLobe` ... and `src/rdf_engine.cpp`) is
    unchanged. The line says "combined bearing 99.8° ±6.2° · 210 rows" (±:
    the circular SD of its rows' own bearings; with several places the
    one with most rows, all in the tip); the map draws each place's
    combined bearing from the place (a line, a faint ±SD wedge, its value).
    Without a selection a fixed station's line adds "- a fixed station:
    select timeframes for its combined bearing". Measured on fixed2.csv
    (`gen_fixed.py`: one place, transmitters A at 100° and B at 250°
    taking turns, each row ±6° of noise): A's stretches 100.0° (105 rows),
    99.8° (two stretches, 210 rows, still one record), 99.9° (three, 301
    rows); B's 251.0° (114 rows).
  - **Live** (`bhSelAddMs`): a selection on the recording's graph with no
    replay loaded fetches, by itself, a replay of the span the graph
    shows and every timeframe selected (`bhReplay(false, {t0, t1})`; one
    request for the span that covers them - the export route of b31c652
    has no list of spans), and the heat map is made from the selection;
    recording goes on, and a refresh of the replay (to now) keeps it. A
    file loaded in File is replaced (one replay at a time) - as Replay did.
  - Big logs (`t_bigsel.py`): big.csv (57,600 rows): five timeframes added
    in 22 ms, the heat map 11.6 s (84 s for all rows), `lrSelEff` 0.2 ms,
    the graph drawn in 0.4 / 0.6 ms (median / p95), the timeline 0.1 ms,
    playing frames 16.6 / 18.3 ms, no long task, heap 81 MB before and
    after.
- **The bearing frame** (R3; `BH_FRAMES`, `bhFrameAvail`, `bhFrameEff`,
  `bhSetFrame`, `bhUi.frame` kept with the view): the words - a
  **relative bearing** is what the antennas measured, from the array's
  front, clockwise; a **bearing from north** is the relative bearing
  turned by a heading: the **GPS course** (true north), the **compass**
  sensor (magnetic north, as the device reports it - gpsd's ATT heading is
  magnetic), the station's **fixed heading** (as it was set); **as
  recorded** = each row's own heading (the log's heading mode: the one the
  receiver or the app used then). A replay offers what its signal's rows
  can give: As recorded, Relative, By GPS course (rows with one), By
  compass (rows with one), By fixed heading N° (the station is fixed now:
  `rdfStatus.station.src === 'static'`); rows without the chosen heading
  are left out and the caption says how many ("· 150 rows without a GPS
  course left out"). The parser keeps both heading fields of a row (`o.gh`,
  `o.ch`): the GPS course is the GPS field of a GPS-mode row (or a
  non-zero one beside a compass heading); the compass heading the compass
  field of a COMPASS-mode row (or a non-zero one beside a GPS course) - the
  writers put 0 in the field not in use (doa_logger.cpp), so a 0 there is
  "none"; KRAKEN / MANUAL rows write their heading into both fields: they
  have neither (as recorded only). A receiver's fixed
  station writes its fixed heading as a GPS heading: it shows under "By
  GPS course" (it cannot be told apart). The recording's own graph and the
  live waterfall are drawn by the receiver, turned by the heading in
  force: "As recorded" only (the control off, its tip says why - b31c652
  stores one heading per row; stage 2's `hdg` fields may change that).
  The axis: from north N E S W; relative "front right back left" (F R B L
  below 220 px). The captions: "bearings from north, as recorded",
  "relative bearings", "bearings from north by the GPS course", "... by
  the compass (magnetic)", "... by the fixed heading"; the recording's
  "bearings from north" / "relative bearings (no heading)". The heat map
  and the map's drawings keep each row's own heading. `t_frames.py`: six
  logs (both headings, compass only, GPS only, none, bearings only, half
  and half) - the offered frames and the ridge in each half against the
  rows (a transmitter at 100° from true north; GPS 30°, compass 50°: by
  GPS 100°, by compass 120°, relative 70°, ...), 36 checks, all pass.
  What letting the choice drive the heat map and the map would take: the
  worker's `lrHeat` turns each row by `o.hdg` (`rdfNorthLobe(lin, 1, hdg,
  ...)` / `o.brg`) - the frame's heading in its place (`o.gh` / `o.ch` /
  the fixed one; rows without it skipped as "no heading") is a few lines
  there and in `lrDraw`'s bearing lines (`o.brg`) and the moment's lobe on
  the map; relative has no meaning on a map (it would be left out). The
  heading's sigma (`hs`: GPS 1.5 + 8 / speed, compass 4) would follow the
  chosen source. The engine is unchanged by it. Not done: the heat map
  answers "where is the transmitter", and a heading the row did not use
  was not checked against the vehicle's motion (turning, speed) the way
  the used one is.
- **Words** (R3's wording pass): "compass bearing(s)" where it meant
  "bearing from north" is gone from the page's texts and comments (one
  comment inside the engine's port, `rdfNorthLobe`, kept as its C++ twin's
  neighbour code is not touched in stage 1) and from the docs; "array
  angles" / "(array)" is "relative bearings" / "(relative)". The texts
  changed are listed in the round's report.

## Cost

- Storage per VFO and day (measured row sizes, x86 build): the per-second
  history - a clean signal every second ~7.5 MB (lobe ~35 bytes deflated,
  ~135 bytes a row with the key and the minute rows); MUSIC on noise (squelch
  off, nothing there) ~150 bytes a row, ~13 MB (such seconds - conf < 0.5 -
  are kept in 16 levels: 121 instead of 365 bytes a lobe); squelch closed
  (rows without a lobe) ~2 MB; the minutes ~0.2 MB. The legacy rows
  (2026-11-22): ~192 bytes a row in the table (the spectrum 104 bytes:
  delta + deflate; 161 with a plain deflate) = ~16.6 MB a day at the
  default 1 s - the whole store ~24-28 MB per VFO and day (a generated
  24 h x 3 VFOs: 70.8 MB). The default 500 MB = ~18-20 days of one VFO
  (it was 2-9 weeks before the rows were kept), ~6 days of three; the
  minutes are kept longer. At the fastest interval (every MUSIC frame,
  ~70 a second with heimdall's 146 packets/s) the rows are ~13 KB/s =
  ~1.1 GB per VFO and day: the 500 MB limit then holds ~10 hours (seconds
  and rows are trimmed together); 0.1 s ~165 MB a day.
- CPU (x86): the store's thread 0.017 % of a core at 1 VFO before the rows
  (one 10 ms tick in 60 s); with them 0.021 % at 1 s, 0.117 % at every frame
  (~70 rows/s); the export thread 0.004 % idle (no session), the session's
  appends ~0 at 1 s; 0.05-0.08 % while a page shows the panel (a histogram
  every 5 s + the live frames). `frame()` 2.7 us a frame (benchmark: 0.003 %
  of a core per VFO); `music_frame()` a lock + a compare per frame, a
  capture (the DOA_value.html row, as the 8081 page makes it) per row. Off
  (`BRG_HIST:0`): 0.000 %. The whole process' CPU on this shared 16-core box
  swings by +-5 points between 60 s windows, so on / off is not measurable
  there.
- Memory: the live ring 1200 x ~430 bytes per VFO; an export holds a chunk
  of 500 rows (~1.5 MB): exporting 24 h x 3 VFOs moved the process' RSS
  from 46-51 to 50-52 MB. The page keeps 1200 frames and one histogram
  (<= 360 kB).
- Queries (x86): a histogram of 1000 rows over 16 h from the seconds (57,600
  rows read + inflated) 89-97 ms, 3 / 30 days from the minutes 27-38 ms;
  176 rows any span ~25 ms.
- Exports (x86, the export thread, chunks of 500 rows): 24 h x 3 VFOs at
  1 s (259,200 rows) as CSV 15.4-15.5 s (595 MB, the thread's CPU 15 s -
  the formatting of 360 numbers a row), as SQLite 3.3 s (123 MB, 1.5 s CPU),
  the same through the route (SQLite) 2.1 s, its first byte after 1.9 s;
  the uWS loop meanwhile answered GET_BRG_HIST in 5 ms median, 6 ms 99 %,
  31 ms at most (146 probes during the CSV export). 125 rows ~0.02 s, 5,122
  rows 0.15 s (SQLite) / 1 s (CSV).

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
  from the station; Esc: live again.
- Drive (2 laps, A 3 km at 250 deg and B 2.5 km at 40 deg from the circle's
  centre): live heat map (every bearing, 171 records) estimate 29 m from A,
  5343 m from B. A click
  on a B moment while driving: lobe 26.4 deg vs the true bearing to B from
  where the vehicle was then 26.7 deg (-0.3 deg), drawn from that position.
- Squelch (A off, FFT squelch 10 dB): of 123 s, B on & frames 31, B off &
  no frames 86, 6 disagreeing at the switch-overs; the strip shows the
  bursts green, the gaps dark; SNR median 51 dB on, 7 dB off.
- Noise source on for 10 s: no rows for those seconds (not watched).
- Retune 433 -> 434 MHz: a new track (434.05 MHz), the waterfall cleared;
  back to 433: track 1 continues (its history before).
- Restart (SIGTERM, start again): the 546 s before it in the histogram.
- Size limit: a 5-day history (generated from real rows, 37 MB) with
  BRG_HIST_MB 20: used 19.9-20.0 MB after the start, seconds trimmed to the
  last 62 h, the minutes all kept (120 h); with auto_vacuum INCREMENTAL the
  file went to 21 MB (an older file without it stays at its size; the WAL
  is now capped at 4 MB after a checkpoint).
- Debug playback (ctcss-four-tones): 0 rows stored during it (2 rows = the
  seconds before it, flushed), live rows flagged 32, status sandbox; rows
  again after Stop.
- Compatibility: the page of 944546f (before this) with the new receiver -
  no console error; the new page with the 944546f receiver - no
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
  after a reload, on again -> the line back. A click with the line on:
  unchanged (moment 200.0 deg). 7 and 30 days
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
  held at 200.1 deg for 1 s+; Esc: live (60.0 deg).
- Drive (2 laps): live heat map 177 records, estimate 35 m from A; a click
  on a B moment: 23.2 deg vs the true 23.0 deg from where the vehicle was.
- Squelch on, A off: B on & frames 31, B on & none 2, B off & frames 4, B
  off & none 86; SNR median 51 dB on, 6 dB off. Noise source 10 s: 0 of 9
  inside seconds stored, 10 / 10 before, 7 / 7 after.
- Retune 433 -> 434 MHz: track 2; back: track 1. Restart (SIGTERM, start):
  the history before it back.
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
- Compatibility: main's page (a35f848) with the merged receiver - no console
  error; the merged
  page with main's receiver - no console error, the panel says there is no
  bearing history.
- Seen in the screenshots: a 1 deg wide ridge (the steady A, full scale)
  over 7 days lies wholly under the dashed peak line (they mark the same
  bins); with the line off it shows red. Not run: the Windows / macOS /
  glibc syntax checks, a Pi.

2026-11-22, the page of the bearing timeline (stage 1: the live peak line,
the drag in time, the rows, scrubbing, the drag-to-pick regions removed;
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
  pins; no `BRG_HIST_SEL` sent in any test.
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
- Not run then: the store's reworked receiver (not ready; run in stage 2,
  below),
  a real trackpad, a middle-click paste on a real Linux desktop, a Pi.

2026-11-22, the store as the DoA recording (stage 1 of the bearing-timeline
job; the receiver only - the page unchanged; TEST ports 2978x / 2979x, the
fake heimdall and gpsd of the first round; scratch tests, not committed):

- References: a TEST variant ran the OLD logger thread (its code verbatim,
  5 ms poll, its CSV / SQLite sinks) beside the store in the same process,
  so both saw the same frames. Rule for "same": every field identical,
  except the CSV spectrum (within smax / 510 + 0.01 dB: the store keeps the
  SQLite format's u8 blob + its max), the SQLite ts_ms (the capture time:
  within 10 ms) and what both read at their own capture moment (below).
  - Every frame (LOG_INTERVAL 0.001), a 1-lap drive, 352 s: 25,773 rows of
    the logger, 25,774 exported, 25,773 matched by frame stamp - 0 missed.
    CSV: fields 0-2 and 4-16 identical except lat / lon / GPS heading in 72
    rows (the GPS fix moved between the two captures); field 3 (the
    passband's dBFS, read from the FFT average at the capture) differs by
    0.2 dB median, 1.1 dB 95 %, 2.3 dB max - the logger's own value depended
    on its poll moment the same way; the spectrum 0.09 dB median, 0.14 dB
    max, none over the tolerance. SQLite: all 25,774 rows matched with
    the spectrum blob identical, every other field identical but lat / lon
    / gps_heading in 73; ts_ms -1 ms median (-10 .. 0). The same static
    scene at every frame: 5,121 of 5,122 matched, the same picture
    (spec_max_db: 546 rows off by 1 ulp - fixed: the rebuilt top bin is
    the stored max -, the rest to 5e-6 relative: the logger read the
    spectrum up to 1 ms after the frame).
  - 1 s (the default): both take one frame a second but not the same one
    (1-9 rows of ~125 / ~700 share a stamp; the nearest row 225-260 ms
    apart has the same integer bearing in the median and 95 % of rows,
    2 / 5 rows > 5 deg - the B switch-overs).
  - The file and the route's stream of a span: identical bytes (CSV), the
    same rows (SQLite).
- The page's replay (the first round's page, headless Chromium, real
  clicks on the DoA Recording box's list and Replay; a file dropped on the
  map; the route fetched by the page into `lrLoadBuffer`): the every-frame
  drive - the logger's CSV (clipped to the span) estimate 35 m from A, the
  exported CSV 0.1 m from it, the exported SQLite / dropped / streamed
  SQLite 0.4 m, the streamed CSV 0.1 m. At 1 s (2 laps): the logger's CSV
  18 m from A, its SQLite 17 m (1.3 m apart), the exports 37-38 m from A
  (55 m from the logger's: other frames, see above), every source the same
  estimate to 0.5 m. 0 page exceptions. (`tools/replay_validate.mjs` not
  run: it needs node 18+ - top-level await, the page's `??` - and only node
  12 is here; the page's own worker was used. The engine is unchanged.)
- The legacy commands, as an older page sends them (t_legacy, 22 checks):
  LOG_FORMAT / LOG_INTERVAL / LOG_FILE / LOG_START -> running with the
  file; after 20 s the file holds exactly `entries` rows and is listed;
  LOG_DELETE of it while running refused; LOG_STOP -> not running, the
  file finished within 1 s: rows = entries (34 CSV / 33 SQLite in 34 s),
  its size = the list's = the status' bytes, rows from 0.8-1.0 s after the
  start to 0.01-0.8 s before the stop; a second session on the CSV adds to
  it; CSV onto an SQLite file and LOG_START without a name refused with the
  logger's errors; LOG_START with BRG_HIST:0 turns it on (saved, echoed);
  LOG_DELETE after the stop removes it; BRG_HIST_SEL: no error, no log
  line. One "failure" explained: a closed SQLite file read by the test's
  read-only Python connection gets an empty -wal / -shm from that reader
  (no sidecar is left when nothing reads it - checked).
- Old pages on the new receiver: the first round's page (Start / Stop /
  the list / Replay by real clicks, the Bearings panel, a click = a moment,
  a drag = BRG_HIST_SEL, ignored) and
  main's page (a35f848: the DoA Recording box, Replay) - 0 page
  exceptions, every check passed.
- Shutdown: POWER:shutdown (KRAKEN_POWER_DRY_RUN) with a session running:
  "power.sqlite finished (15 entries)" before "Power: recordings
  finished", the last row 0.6 s before the command. SIGTERM with a session:
  the process gone in 2.0 s, the file finished (28 rows, the last 0.04 s
  before the signal).
- Settings replay + restart: LOG_FORMAT:csv and LOG_INTERVAL:0.5 came back
  (the status 500 ms, the page got both as sync_cmd), nothing recorded
  into a file by itself; the span across the restart exports (77 rows,
  rows 0.505 s apart). An every-frame setting in doa_settings.json gave
  interval 1 ms from the start.
- Size limit: the generated 24 h x 3 VFOs (70.8 MB) with BRG_HIST_MB:40:
  used 38.5 MB 8 s later (file 40.4 MB + WAL 4.2), seconds and rows
  trimmed to the last 13.2 h together, `trimmed` set; a span wholly before
  it: HTTP 410 / the export's error "no longer stored ... before
  2026-11-21 16:38:02 UTC"; a span reaching into it: the 62,754 rows left
  (`first` = the cut).
- Long exports: see Cost (24 h x 3 VFOs, the loop answering in 5-31 ms).
- Migration: a copy of the user's real history (the live worktree's, 208 kB,
  format 1, 2 tracks, 1,259 seconds; its sha256 unchanged after the copy):
  format 2 at the first open, `sel` left, tracks kept; BRG_HIST_Q over its
  last old span with VFO 0 back on 99.791 MHz: 77 of 200 rows watched,
  from the seconds; BRG_HIST_AT found a second; the export of the old span:
  48 + 1,210 rebuilt rows (= the seconds with frames), every bearing = the
  stored peak. The first round's TEST history with its old logger's files:
  the rebuilt rows of a logger session's span: 91 against 91, the nearest
  rows' bearings identical (median, 95 %, none > 5 deg), power -100 and the
  floor at ~27 dB as documented; the SQLite schema identical. Its files in
  `doa_recordings/`: listed, downloaded byte-identical, replayed (Replay
  button, dropped) - a static station, so no estimate, as before.
- Never stored: the noise source on for 10 s - 0 rows inside (and 0
  seconds), 9 in the 10 s before, 8 in the 8 s after, the first 0.3 s after
  it went off; a debug playback (ctcss-four-tones) - status sandbox, 0 rows
  with a time inside it (4 written at its start = the seconds before), 13
  in the 15 s after Stop; retune 433 -> 434 MHz: the rows on track 2
  (434.05 MHz), back on track 1 (433.05); an export of track 2 holds only
  434.05 MHz rows.
- Unchanged: DOA_value.html on 8081 (377 fields, the same layout) and the
  web mapper's local broadcast (its rows from `capture_doa_records()`).
- Not run: the Windows (MinGW) / glibc (zig) syntax checks (neither is
  here), a Pi (storage and CPU are x86 numbers), the Digital squelch's
  publish path (`publishFromCovariance` -> the sampler's `music_frame()`:
  built, not exercised - no decoder confirming packets in the scenes),
  days of real operation (the 24 h was generated from real rows).

2026-11-22, stage 2 (the page and the store merged; the replay of a span,
the graph as its timeline, the DoA Recording box, `&max=`): TEST build of
the merged tree (ports 2968x / 2969x), the fake heimdall's fixed A / B scene
and its drive scene (2 laps of the 800 m circle at 15 m/s), headless
Chromium with real mouse / touch / key events; scratch tests not committed.

- The STORE contract script (status, interval, exports to files, the
  refusals, the stream as CSV / SQLite, 404 / 400): as described above.
  `&max=`: a 1.5 h every-frame span of 347,000 rows -> `X-Kraken-Every: 3`,
  115,751 rows; `max=5` -> 400.
- Replay of the graph's span (A / B, 10 min, a real click on Replay): 5,548
  rows; the strip "History D0 433.0500 MHz · from the DoA recording · ...";
  the DoA tag with the replay icon. A click on a B row of the graph -> the
  replay's playhead at that time (0.00001 s off; a pixel row is 1.9 s), the
  playhead drawn there (within 1.5 px), the DoA display = the replay row
  (200.2 deg); no `BRG_HIST_AT` while the replay is open; pointing at an A
  row moves the playhead, leaving puts it back (to the ms); Play at 10x for
  2 s -> 20 s on, the graph's playhead 10 px up, the DoA display following;
  a click in the middle of the strip's timeline -> the graph's playhead
  there; Esc -> the replay closed, live. A live-waterfall frame inside a
  replay reaching the present -> the playhead at its time (to the ms), a
  click keeps it, a frame newer than the replay moves nothing.
- Recording during a replay: +19 rows in 20 s of playing (1 s interval).
- A span reaching the present: "– now (19:26:40)", the refresh button; 12 s
  later it loaded the newer rows (5,549 -> 5,560) with the playhead kept.
- Row count (above, the page section): 19 k - 335 k rows, 0.8 - 9.4 s, up
  to ~2 GB unthinned; thinned to <= 120,000: 3.1 - 4.1 s, +41 - +311 MB.
- Drive: the history replay of the drive's 719 s (711 rows, 142 bearings
  in the heat map) - estimate 14 m from A (r95 342 m); the same span
  exported by the box as SQLite and as CSV and replayed from the list: the
  same rows and bearings, the estimates 0.0 m and 0.1 m from the history
  replay's.
- The box (a dense history with a "trimmed" mark): Record off / on (the
  panel says "Recording is off"), Rows every 0.5 s / 1 s, the limit 600 /
  500 MB (typed, Enter), the cost per day in the `?`; Export of the last
  hour (CSV, every VFO): "15,000 of 141,577 rows | Cancel | 11 %" while
  running, then done (141,578 rows, 325 MB) and listed; the graph's span
  as SQLite (one VFO, the extension added); a day's CSV cancelled at 9.8 %
  (not listed); a span before the trimmed mark -> "Export failed: this span
  is no longer stored ..." and the panel's Replay of it -> the same reason in
  the strip (410); a name in the list -> the page's alert (that Enter also
  closed the alert at once - fixed); the file downloaded (36,864 bytes =
  the list's), replayed (a file: no history source), deleted with the
  page's dialog. A LOG_START session of a script: "Session: sess_test.csv ·
  10 rows" + Stop in the box; Stop ends it, the file listed.
- main's page (a35f848) on this receiver, real clicks: Start (auto-named
  SQLite), 12 s, Stop -> the file listed, downloaded, replayed (14 rows); the
  STORE worker's legacy suite: all as in its run (the "-wal left" line is
  the test's own reader). This page on main's receiver: no error, no
  `BRG_HIST_AT` / `BRG_HIST_SEL` / export request, Replay disabled, the box
  shows the Start / Stop logger - Start, Stop, the file, download, replay by
  real clicks.
- File replay unchanged: a CSV dropped (40 rows), an SQLite + -wal pair
  dropped (64 rows, 30 of them only in the WAL; 8 WAL pages), a -wal alone
  (the message); the box's Replay.
- Intervals: 0.1 s -> the graph of whole seconds (0 blank rows after the
  start), a pointer moment, a replay ~10 rows/s; every frame -> the same
  graph (0 blank, 0 dark at ratio 1 and 2), the replay ~50-100 rows/s.
- Drive mode (desktop and phone): the recording goes on (+15 rows in 15 s),
  Esc leaves it. Phone width: the box fits (no control outside it), Replay by
  a tap opens the replay on the map.
- Not run: `tools/replay_validate.mjs` (node 12 here, it needs 18; the
  engine and the replay worker are untouched), a Pi, a real trackpad, the
  Windows / macOS / glibc syntax checks.

2026-11-22, after an independent review of the stage-1 store (ten findings +
three older weaknesses; the same TEST setup; an LD_PRELOAD shim for a slow
medium - every fsync / fdatasync 500 ms -, a wall clock moved on demand and
reads of the database failing on demand; `ulimit -f` with SIGXFSZ ignored
for a full disk):

- Size limit (the store was wiped when the seconds were < 2 h old: a 1.8 h
  x 12 VFO history with BRG_HIST_MB:20 had 0 rows, 0 minutes and `trimmed` 22
  h ahead 3 s later - reproduced on the build before). Now, generated
  histories with live rows on top, the history shrinks from its old end
  only, `trimmed` 10-100 min in the past, the last 5 min exported every
  time: 1 s x 12 VFOs (21.5 MB) at 20 MB -> 19.6 MB, 1.7 h kept; 0.1 s x 4
  VFOs (72 MB) at 50 MB -> 48.0 MB (1.7 h), at 20 MB -> 19.1 MB (42 min);
  every frame (70 rows/s) x 6 VFOs (116 MB) at 100 MB -> 97.8 MB (21 min), at
  20 MB -> 37.9 MB: the last 10 minutes (the floor); unchanged 70 s later
  (no sawtooth); at 500 MB nothing trimmed. Live (every frame x 3 VFOs on
  1.5 h of generated seconds, a 20 MB limit, a LOG_START session for 11
  min): 7.6 -> 17.0 MB in 4 min untrimmed, then the old end went (oldest
  5,380 -> 1,835 -> 607 s), at the floor 607-613 s (25.7 MB: the last 10
  minutes), `trimmed` 607-5,380 s in the past, the last 5 min exported
  every minute; the session's file 147,213 rows, its last 8 min = the
  store's rows of that span (104,187 = 104,187).
- The persisted limit first: a 560 MB store with brg_hist_mb 2000: 75 s
  after a start without heimdall, 75 s more with it, 75 s after a restart -
  never trimmed (status mb 2000, 560 MB used); the build before cut it to
  474 MB within 20 s of a start without heimdall.
- The loop and the session's file I/O (every fsync 500 ms): GET_BRG_HIST
  answered in 5 ms median, 6 ms at most over 2,629 probes during two 70 s
  sessions (two 30 s syncs each) and their LOG_STOPs; the build before:
  3,030 ms at most (a sync under e_mu). "running" stays true until the file
  is complete (1.0-1.5 s after LOG_STOP on that medium) and then the file
  holds exactly `entries` rows; the build before showed Stopped after 0.05 s
  with 61 of the 67 rows in the file. LOG_STOP / LOG_FILE: / LOG_START x 6
  two seconds apart: every start accepted at once (the new file in the
  status within 0.3 s, no error), the files back to back (0.98-1.00 s
  between the last row of one and the first of the next at 1 s), the loop
  6 ms at most; the build before: the old file in the status after the
  first rotation, the loop 503 ms (99 %).
- Clock moved back 60 s 15 s into a 45 s session: 45 rows, the one step back
  at row 15, 30 rows after it (by row number; the build before walked the
  rows by time).
- LOG_INTERVAL:60 and a 5 s session: 1 row for 1 VFO (the pacing restarts).
- BRG_HIST:0 during a session: refused (logged), recording stays on, entries
  3 -> 8. A store that can't open (not a database): LOG_START refused "the
  bearing history is not recording (cannot open bearing_history.sqlite)".
- A full disk (every file limited to 3 MB): the session's CSV hit it after
  21 s - running, `recording.error` "CSV write failed (disk full?)", kept
  after LOG_STOP and in the finished log line; an export past it: error, no
  file, no .tmp; the store at it: `err` "cannot write bearing_history.sqlite:
  disk I/O error", which a session started then shows as its error.
- A leftover `a.csv.tmp` (one junk line) / `b.sqlite.tmp` (an old 91-row
  database): the exports of those names hold 15 / 15 rows, no junk (the
  build before: 16 lines with the junk, 106 rows).
- Names: LOG_START on a name being exported: refused "being exported";
  LOG_DELETE of it refused; a file of that name made during the export:
  kept, the export "was created meanwhile - not replaced", no .tmp left; an
  export onto a running session's name: refused (its file exists).
- A read error halfway (reads of the database failing): the export ends as
  an error "read error: database disk image is malformed" at 49,000 of
  259,200 rows, no file; the route: HTTP 500 with the reason.
- The route: without `X-Kraken-Export: 1` 403; with an evil Origin 403; the
  CORS preflight (OPTIONS with Access-Control-Request-Headers:
  x-kraken-export) answered 404 without any Access-Control-Allow-* - a
  browser blocks the request (a data: page's fetch with the header, a
  no-cors fetch and an <img>: all failed); the receiver's own page with the
  header: 200.
- Startup (found while rerunning the suite): before the settings replay
  the receiver took heimdall's data for its default 100 MHz - a watched
  second on a 100 MHz track in 2 of ~6 starts, and the migrated real copy's
  old 100 MHz track continued (its last_s moved to the start). After the
  fix: 6 fresh starts, one 433.05 MHz track each, 12 rows; the real copy's
  track 1 untouched (last_s 1795003168).
- The earlier suite again on the fixed build: every-frame drive 24,158 /
  24,158 logger rows matched by stamp, the same fields and tolerances
  (power 0.3 dB median, lat / lon / heading in 76 rows), SQLite blob in all
  24,159; the page's replay of the exports 0.1-0.3 m from the logger's
  estimate (35 m from A), streams likewise; the legacy sequence (22 checks;
  running until complete: 0.3-0.4 s after LOG_STOP; the -wal failure is
  the test's read-only reader again), noise 0 rows inside, retune tracks,
  playback 0 rows inside, power (finished before the sequence went on),
  restart + settings replay (interval 500 ms back, 77 rows across), the
  contract script, DOA_value.html (377 fields), the web mapper's local
  broadcast, both older pages (0 exceptions), the real database's copy
  (1,258 rebuilt rows, history queries) and the old build's files
  (byte-identical downloads, replayed).
- Not run: the Windows (MinGW) / glibc (zig) syntax checks, a Pi, a real
  SD card (the slow medium was the shim), the Digital squelch's publish
  path.

2026-11-22, the page after an independent review (ten findings on the page
and the `&max=` thinning; bt-store 704c4e8 merged; the same TEST setup):

- The reviewer's scripts before / after: the panel on a newly selected VFO
  (card click) at 0.5 s - before: the select, the graph and the live frames
  still on D0 (the waterfall stayed on D0 until the panel was reopened);
  after: all on the new VFO at 0.5 s. Esc in Settings with a history replay
  loaded - before: the replay unloaded; after: only Settings closed. The
  strip closed during a Replay's fetch - before: loaded 4 s later anyway;
  after: never loaded, the fetch aborted. A pin on a VFO then removed and a
  new VFO with the same id - before: born frozen with the old moment's tag;
  after: born live. A damaged `kraken_bh` span - before: NaN in the
  caption, the questions and the span select's HTML; after: 1 h.
- The transitions (`t_trans`, 36 checks, real clicks / keys): every row of
  the table above, the Esc order (a page dialog, Settings, the power and the
  saved-frequency dialogs, a tooltip, drive mode: each alone; Esc on its own
  lets go of the replay, Play takes it again), a replay of D0 playing while
  the pointer is on D1's waterfall (its moment shown steadily, 8 / 8
  samples), a file opened during a Replay's fetch (the file stays). All pass.
- The thinning (a generated 24 h of two VFOs at 1 s): see (c') - k 87, 994
  rows, the 20 s burst kept; both tracks 994 + 994 in time order; an aborted
  CSV export of 172,800 rows stopped within 0.1 s; a thinned page replay (a
  TEST page asking for 1,000 rows) holds a row 217.5 s, 0 of 200 playhead
  positions without a row; the read cap's 413 (a TEST build capped at
  100,000). Replays of the dense history thinned per track: 40,440 -
  119,465 rows in 1.3 - 4.2 s.
- The ticks across DST (Europe/Zurich, America/New_York): every day tick a
  local midnight; 6 h ticks on whole local hours.
- The live waterfall at 1x / 4x / 6x CPU throttling: a new frame 0.3 - 3.2
  ms (was 3 - 36 ms), the image byte-identical to one made whole.
- Found in the same classes while testing: a pin taken from the moment shown
  kept the clock icon (two objects of the same moment) - fixed; the closed
  strip kept a stale "Fetching..." message - fixed; the box's export name
  field's Enter also closed the alert it opened (stage 2) - fixed; the
  tooltip, the map's menu / selection and the wideband sheet did not say
  they took Esc - now they do.
- The STORE worker's suites on the merged tree (its scripts copied with
  this job's ports; its reference-logger build made from this tree): the
  every-frame drive - 24,123 / 24,124 rows matched by stamp, SQLite all
  24,124 by VFO + bearing + blob; the replayed CSV export 0.2 m from the
  logger CSV's estimate, the SQLite export 71.6 m (the same 71.6 m with
  bt-store's own page: this drive's data - the u8 spectrum - not the page;
  the logger's own SQLite 50.1 m); the legacy sequence (22 checks; the
  "-wal left" line is its read-only reader, as before), noise / retune /
  playback / power / restart, the contract, 8081 and the web mapper, the
  stage-1 page (all OK after 3 min of uptime - a click 2 min back hit the
  receiver's restart gap the first time) and main's page, the migration of
  the real database's copy, the size limit (1 s x 12, 0.1 s x 4, every frame
  x 6 VFOs: at 20 MB it sat at 37.9 MB - the last 10 minutes are kept; the
  box now says so in its title), a session's 104,189 rows = the store's.

2026-11-22, a second review (ThreadSanitizer clean; four new findings), the
same TEST setup and shim:

- N1 - the size limit after the clock went back: reproduced on 704c4e8 (1.8 h
  x 12 VFOs, 21.5 MB, BRG_HIST_MB 20, the receiver's clock moved back 3 h /
  2 days: 21.5 MB after 75 s, nothing trimmed; back 10 min still trimmed).
  Fixed (measured from the newest stored second, the clock's last 10 min
  kept). Each case 75 s after the jump, limit 20 MB:
  - back 10 min: 20.0 MB, the newest stored 10 min (6,750 rows) and the
    clock's (7,995) kept, `trimmed` 92 min before the clock;
  - back 3 h: 19.8 MB, the newest stored 10 min (6,676) and the 75 rows
    recorded since the jump kept, `trimmed` 79 min "ahead" of the clock (the
    old data's oldest part went);
  - back 2 days: 19.8 MB, the same;
  - forward 2 days: 19.8 MB, only the old data's oldest ~10 min went (rows
    71,587 of 77,770), the newest (the new ones) kept;
  - back 2 days, 4 min of every frame x 3 VFOs, forward again: 20.0 MB at
    the end of the 4 min (52,413 rows of the clock's last 10 min kept), 12.8
    MB 75 s after the jump forward (the dense block went in a 60 s minimum
    step - the minimum is 10 s now), the newest kept;
  - a start with the clock 1 day behind the data: 19.8 MB, the newest stored
    10 min (7,212) and the clock's (90 rows) kept.
  In every case the histogram of the clock's last 10 min answered and both
  "newest" exports (the clock's last 5 min, the newest stored 5 min) gave
  rows.
- N2 - a dropped client: on 704c4e8 a small replay after a dropped whole-day
  CSV export waited 14.7 s, and after 1 running + 4 waiting dropped ones
  every request got 503 "busy" (a temp file left). Fixed: 0.09-0.10 s in
  every case, no temp file left.
- N3 - the session's file stalled 90 s (the shim's fputs stall) at every
  frame x 3 VFOs while the store went on: RSS +38 MB at most (58 -> 96 MB,
  flat once the hand-off was full), the error "8750 rows dropped: the file
  can't keep up (its medium is too slow)" from 65 s on, kept after LOG_STOP
  and in the finished line; the file 14,323 rows = entries, + 8,750
  dropped = 23,073 = the store's rows in that span.
- N4 - a saved interval / limit of null, "abc", -5, 0: interval 1000 ms and
  500 MB after the start and the replay (0.25 s: 250 ms); LOG_INTERVAL:0 /
  -1: 1000 ms; LOG_INTERVAL:0.0001: 1 ms (the clamp); a non-number is refused.
- Row pacing (the coordinator's question: an export at 1 s held 698 rows
  where the old logger's file held 719 for "the same span"). Two causes:
  the 719 was the logger's whole file (it began 2 s before and ended 8 s
  after the exported span: 704 rows inside it), and the store's pacing ("a
  frame at least one interval after the last row") let every row slip by
  part of a frame time. The old logger (RefLogger, its code, one instance
  per interval) beside the store over the same windows, before -> after the
  grid (due += interval):
  - 1 s (237 s): logger 236 rows (1.0043 s a row); store 235 (1.0085) -> 237 (1.0000)
  - 0.5 s (177 s): logger 353 (0.5014); store 350 (0.5057) -> 354 (0.5000)
  - 0.1 s (177 s): logger 1,736 / 1,730 (0.1020-0.1023); store 1,620 (0.1093) -> 1,770 (0.1000)
  - 10 s (280 s): 28 / 28 both; 60 s (480 s): 8 / 8 both.
  The store now writes exactly one row per interval; what is left is the old
  logger's own slip (its 5 ms poll added 0.7-4 ms a row: 0.3-2.3 % fewer
  rows), not imitated.
- What remains of the 55 m between the logger's and the export's 1 s
  estimates: the choice of frames, not their count. Four 1 s subsamples of
  ONE every-frame logger file (330 rows each, shifted by 0 / 250 / 500 / 750
  ms) gave estimates 21-32 m from A, up to 11 m apart from each other and
  55-65 m from the every-frame file's estimate (82 heat records against
  64-65): at 1 s a replay keeps 1 frame in 70, and which ones moves the
  estimate by tens of metres. With the same frames (every frame) the export
  and the logger agree to 0.1-0.4 m. A 2-lap drive at 1 s with the grid:
  the logger 709 rows, the export 710 over the same span (11 share a
  stamp; nearest rows: the same bearing in the median, 4 rows > 5 deg); the
  replays 17 m (the logger's file) and 31-32 m (the export: file, dropped,
  both streams) from A, 15.3-15.6 m apart - the frame-choice spread above.
- The regression suite again (t_regress, t_bound_suite, t_bound_live,
  t_limitA, t_sess_all, t_startup) on 95c7d3a: every check as before - the
  every-frame drive 24,158 / 24,158 rows matched, replays 0.1-0.2 m from
  the logger's estimate, the legacy sequence (only the known -wal artefact
  of the test's reader), noise / retune / playback, power, restart + replay,
  contract, 8081 and the web mapper, both older pages, the real copy's
  migration (its old track untouched), the size limit at 1 s / 0.1 s /
  every frame and live with a session (104,187 = 104,187), the 560 MB store
  kept with its 2000 MB limit, the loop 6 ms at most on the slow medium,
  rotation, the clock jump, the startup gate.

2026-11-23, the merged tree (bt-replay with bt-store aad0353 - one row per
interval - and main da35b40), a full TEST build with the plugins; every
suite of both workers rerun on it:

- The page's suites (stage 1, stage 2, the review round, the transitions
  table, the reviewer's scripts): as before. t_rpsync's strip check had the
  VFO's frequency written into it (433.0500); D0 sat at 433.1000 in this run
  and the strip said so - the check now reads the panel's VFO.
- Abort on the merged tree (the route's flag is now the store's `gone`): a
  CSV of 172,800 rows aborted after 1 s - its temporary file gone 0.1 s
  later; a second Replay after an abandoned one 0.79 s (alone 0.78 s, the
  long one 5.64 s). Thinning unchanged: track 1 at max 1000 -> every 87th,
  994 rows, the burst's 2 rows kept; both tracks 994 + 994 in time order.
  The page's thinned replay: hold 217.5 s, no playhead position without a
  row; its strip now dates the span's end when it is on another day.
- The box: "N rows dropped: the file can't keep up (its medium is too
  slow)" shown while the session runs and after it; "Rows every" 0 typed is
  not sent and the box shows the interval in force; LOG_INTERVAL:0 from a
  script -> 1 s in the status and the box; the over-the-limit title names
  the two 10-minute windows.
- The store's suites (t_regress, t_bound_suite sff, t_limitA, t_sess_all,
  t_startup, t_clock_all, t_n234 - N2 on the merged build only - and
  t_pace): as on 95c7d3a / aad0353 - the every-frame drive 24,156 matched,
  estimates 0.1-0.3 m apart; only the known -wal line of the legacy
  sequence; the size limit at 1 s / 0.1 s / every frame (live + session
  104,187 = 104,187; sff 38.3 of 20 MB: the kept windows); the clock cases
  at 20.0 of 20 MB; dropped stream clients (the small export 0.10 s after
  ten dropped, no temp file left); the stalled session file (RSS +37 MB,
  8759 rows dropped, the file + dropped = the store's 23,076); damaged
  intervals -> 1 s; rows per interval against the old logger +0.4 % (1 s),
  +0.3 % (0.5 s), +2.0 % (0.1 s), 0 % (10 s, 60 s).
- Compatibility: main's page on this receiver, this page on main's receiver
  (93be402): no errors, the box in its legacy form. main 93be402 (the
  Inmarsat decoders) merged after the round; on that tree the build with
  every plugin, the transitions table, t_rpsync, the box, the dropped-rows /
  interval / limit points, DST and main's page again.
- Palette: `tools/theme_palette.py --check` OK; the CSS's stray literals as
  on main (98); the new canvas colours are tokens' hex values or data
  colours (the peak line's magenta, the bearings strip's blue).


2026-11-23, a third review (one hole in the size limit, three small
things), the same TEST setup and shim:

- The size limit by recording order (`bearing_trim.cpp`, above). The
  randomized test (t/trim_fuzz.cpp, seed 20261123): 5,000 random stores -
  old seconds / rows over up to 4 h and minutes over up to 5 days, 0-3
  absurd stamps (a day to 20 years ahead, 1970-2001, before 1970, 2096+),
  then 30-1800 s of recording with 0-3 clock jumps either way (2 s to 30
  years, a quarter with "ahead, then corrected"), 1-12 tracks, 0.1 / 1 /
  10 s rows, limits from 8 KB to twice the store, a restart (`recent` from
  its stored text) with the clock 3 days back to 1 h ahead - 22,258 trims,
  each run to its fixed point and checked for (a)-(g): no failure (72,323
  steps, 13.0 M rows deleted; 13,441 trims ended over the limit with only
  protected data, at most 2.15 MB over; the slowest trim 144 ms). Six
  mutants of the rule (the old reference with future stamps, protection
  off, future data not first, `trimmed` not clamped, minutes before the
  2 h rule, the 2 h cut uncapped) each fail it within 300 cases.
- The reviewer's two runs as fixed cases: 3 h x 12 tracks of seconds and
  rows + 3 days of minutes (70 MB here): at 40 MB the seconds stay back to
  2.00 h and the minutes to 19.4 h, with and without one row 10 years
  ahead (that row deleted first); at 30 MB 1.67 / 1.66 h, again the same
  with and without. The clock 2 days back past the data: `trimmed` = the
  first row recorded since (24 s before the clock), those 24 rows kept;
  2 more days back with nothing recorded: `trimmed` = the clock.
- Live (t_clock_all, 1.8 h x 12 VFOs, 20 MB, 75 s after the jump): back
  10 min 20.0 MB, `trimmed` 92 min before the clock; back 3 h / 2 days:
  20.0 MB, the rows since the jump and the newest stored 10 min kept,
  `trimmed` 78-79 s before the clock (was 79 min AHEAD of it); forward
  2 days: the newest (the new rows) kept, `trimmed` 49.7 h back; back 2
  days + 4 min of every frame x 3 VFOs: 19.9 MB, the 52,415 rows of the
  present kept, the data from before the jump going first; forward again:
  19.9 MB; a start 1 day behind the data: 20.0 MB, the newest stored 10 min
  (7,212 rows) kept, `trimmed` 94 s before the clock. Every histogram and
  both "newest" exports answered.
- `LOG_INTERVAL`: live 0 / -1 / 0.0001 / "abc" -> 1 ms (every frame); 2 ->
  2000 ms; a live 0 is saved as 0.001 and a restart keeps 1 ms. Saved
  null / "abc" / -5 / 0 -> 1000 ms after the replay and, with no heimdall
  (no replay: main's reading only), at startup; saved 0.001 -> 1 ms, 0.25
  -> 250 ms in both.
- A dropped stream: 11 dropped clients gave one line ("a stream export
  ended (499) after 15500 rows: the client went away"), a second round a
  minute later one more with the count of those not logged; the build
  before logged none.
- The rest of the suite on the final build: t_regress (the every-frame
  drive 24,159 / 24,159 rows matched, replays 0.1-0.3 m from the logger's
  estimate; legacy sequence - only the known -wal artefact of the test's
  reader -, scenes, power, restart + replay, contract, 8081, web mapper,
  older pages, the real copy's migration - `recent` seeded with its newest
  589 s + the live ones -, the size limit at 1 s / 0.1 s / every frame,
  live with a session: 104,187 = 104,187), sff (every frame x 6 VFOs at
  20 MB: 40.6 MB - the 600 seconds recorded last, 647 s of clock with the
  start's gap), t_limitA (the 560 MB store kept with its 2000 MB limit,
  with and without heimdall, across a restart), t_sess_all (the loop 6 ms
  at most on the slow medium; rotation; clock jump; LOG_INTERVAL:60;
  BRG_HIST:0 refused during a session), t_startup, N2 / N3 / N4, and the
  pacing against the old logger:
1 s (237 s window): logger 236 rows, store 237 (1.0000 s a row); 0.5 s
  (177 s): 353 / 354 (0.5000); 0.1 s (177 s): 1,736 / 1,771 (0.0999); 10 s
  (280 s): 28 / 28; 60 s (480 s): 8 / 8 - as after the grid.
- Not run: the MinGW / zig syntax checks (neither is installed here;
  `clang++ -fsyntax-only` on bearing_trim.cpp is clean, and it uses no
  `long`), a Pi.

2026-11-23, the page after a second review (seven items A-G; bt-store
58ac271 / f6dedc9 merged; TEST build with the plugins, a fake heimdall):

- B, a receiver restarted with the panel open (`t_restart.py`, the TEST
  receiver stopped and started for real, twice): before, the waterfall and
  its peak line stood still until the new frame numbers passed the old ones
  (about as long as the receiver had run), a click made while it was down
  never pinned, a closed export result hid the restarted receiver's export
  #1; now frames again 2.5 s after the restart without reopening the panel,
  the image's top = the newest frame, the click pinned, the export shown, a
  held replay still loaded and holding across it, Replay works after it.
  The reviewer's `t_rv5` (restarted from outside): 698 rows at seq 18,879,
  then 38 / 68 / ... from seq 75. Found on the way: the first status of a
  receiver that just started lists no VFO (a VFO is listed from its first
  frames), which the page took for another track - pins and a click's
  question dropped; a status without VFOs now keeps them (reproduced on
  the page before: pin dropped). The transitions table's "DoA off: the
  VFO leaves the status, the pin goes" was never what the receiver does
  (`vfo_track` is never emptied): DoA off keeps the pin, the frames stop.
- A / G (`t_esc.py`, against main's page, one real Esc each, 20
  situations): this page = main with nothing of Bearings held; with a pin
  and with a held replay the other feature's result = main's and Bearings
  unchanged; with nothing else open Esc lets go. One setup difference: the
  custom drop-down's button shows a focus tooltip on main and not here
  (the Bearings panel open changes the layout) - the state after the press
  is the same. The reviewer's `t_rv3` (the map menu with a pin: the menu
  closes, the pin stays) and `t_rv4` (drive mode with a tooltip: one Esc
  leaves it, as on main).
- C: Replay pressed and the strip hidden at once: nothing loads, no message
  (`t_trans` T8b, `t_rv3` HIDE); the map hidden during the fetch: the
  replay loads, the pane stays on MUSIC DoA (T7b).
- D: the side box's lead and Live titles and the DoA tag read in `t_rv3`.
- E (`t_rpgate.py`, 24 h of two tracks at 1 s, a page copy capped at
  50,000): estimates 3,612 / 43,500 / 86,940 for 3,600 / 43,200 / 86,400
  stored; 24 h off (title on hover: "Too long for a replay ... Zoom the
  graph in"), a press fetches nothing; 12 h on.
- F (`t_thin_gap.py`): see (c'); before (the build without the gap) the
  burst lost, after kept; the budget 1,090 rows for max 1000.
- The box against 58ac271: "Rows every" 0 typed -> not sent, the notice
  "Rows every: 1 ms - 60 s - still every 1 s"; a script's LOG_INTERVAL:0 ->
  the status 1 ms, the box 0.001; the over-limit title names what was
  recorded last.
- Rerun on the merged tree: every page suite (stages 1, 2, the review
  rounds, `t_trans` 38 rows) and the store's `t_all3.sh` on the merged
  build (trim_fuzz 5000 random stores 0 failures; t_regress with only the
  known -wal line; sff, limitA, sess_all, startup, clock_all, n234 with the
  throttled 499 line, interval live vs saved, interval_noh, pace).

2026-11-24, the replay in the Bearings window (branch bt-window on 7fc35bb;
a TEST build with ports 2968x / 2969x, the fake heimdall's A / B scene -
it got a `flags` command for heimdall's mode bits -, headless Chromium with
real pointer, key, touch and drag events; scratch `window/t/`, not
committed):

- File replays (`t_files.py`, 238 checks): eight files - the receiver's
  CSV and SQLite export, an SQLite + its -wal (30 rows only in the WAL), a
  bearing-only log of 8 and of 6 fields, the Android app's 4-signal log,
  redoubt16sept.csv (a 2022 drive + a stray row 3.8 years later), a made
  log with two signals, a 2 h 30 pause and a stray row 2.5 years later -,
  each opened by all six ways (the window's Open through the browser's file
  chooser, a drop on the window, a drop on the map - real drags of files -,
  Layers -> Replay then Open, the box's Replay, the controls' folder): the
  window open on it, the graph showing it, the drawings on the map. The
  file parsed again in Python: every row read, the timeline's length with
  the pauses shortened = the page's, the graph rows holding this signal =
  the file's (exactly), each row's peak = the peak of the rows' lobes
  summed again from the file (the CSVs: 1 - 165 rows a file, all equal;
  the SQLite files: inside the arc of the logged bearings). Pointing at 5
  places: the clock = the pointed place (0 ms off on the timeline, the
  time within a row); leaving puts it back; a click leaves it; a drag
  follows and stays; the playhead drawn there; the wheel x0.8^3 (span 725
  -> 371 s), the timeline's band = the view (< 1.5 px), a right drag moves
  the view inside the replay, All; Play: the playhead up the graph, the
  strip's timeline draws it at the same clock; the signal select (two
  files with several signals) switches the graph (the check again for the
  other signal); Close: the recording's graph, the panel its own height.
- A long pause and stray rows (gap.csv, redoubt16sept.csv): drawn as
  marks "+2 h 30 min" and "+2.5 years · 24 May 2029" / "+3.8 years · 22 Jul
  2026" across the plot; the drives fill the graph; the checks above pass
  for both.
- Edge cases (`t_edge.py`): a one-row log and a line of two joined records
  (the graph one row, the playhead), a spreadsheet's copy (times rebuilt)
  and its re-time to twice the length (the graph again, a zoomed view
  kept zoomed), a file that is no log (its reason in the controls, the
  recording's graph kept).
- The transitions table (`t_trans2.py`, 41 checks, every row; all pass).
- Esc (`t_esc.py` against main's page, now 22 situations): unchanged for
  the 20 of before (the drop-down's setup difference - a focus tooltip on
  main's page before the press - as in the last round); a file's replay
  with its timeline focused = main; with a pin of the live plot Esc lets
  it go; with its speed select focused the field's Esc, Bearings
  untouched. Keys (`t_keys.py`): the timeline clicked, Space plays, k
  pauses, -> / <- the next / previous row of the signal, End / Home (the
  graph's view brought onto the playhead), Space on a focused button is the
  button's, Home / End in the range field are the field's.
- Modes and receivers (`t_modes.py`): wideband scan (0x400), independent
  (0x800), generic RTL-SDRs (0x1800) from the fake heimdall, and main's
  receiver (no bearing history): the rail's Bearings shown, the window
  opens, the live plot and the graph say why they are empty ("Live
  bearings need the coherent mode" / "No live bearings (older
  kraken_doa?)"...), a file replays, the graph seeks it, plays, Close; no
  page errors. `t_compat.py` on main's receiver: no history question sent,
  Replay off, the legacy box. Main's page on this receiver (`t_oldpage2`):
  passes (the receiver is unchanged).
- Layout (W10, `t_layout.py`, the page before = 7fc35bb): 1600 x 1100 -
  without a replay the panel 280 px, the graph's plot 173 px; with one the
  panel 442 px (the controls 156 px at 704 px wide), the plot 174 px, the
  waterfall 360 -> 198 px, the spectrum unchanged; before, the strip
  (513 x 176) lay over the map and lifted its DF card from 798 to 622 px -
  now the map's panels sit where they sit without a replay. 1366 x 768:
  the same panel and plot; the spectrum card has ~145 px of the spectrum
  left and its waterfall (100 px before) is covered - the page's spectrum
  has a fixed height, as with any panel that tall (drag the panel or the
  split for more); before, the strip (415 x 228) lifted the DF card from
  466 to 238 px of a 597 px map. Phone (420 x 860): the panel had 280 px,
  the plot 55 px, and a replay's controls covered the graph (taps hit
  them); the window is now as tall as its content there (`#info-panel.brg`,
  the page scrolls): the plot 245 px, the controls under it; no horizontal
  scroll at any size. Touch (`t_phone3.py`): the drawer's Bearings by a
  tap, Open by a tap, a tap on the graph seeks to the tapped place, a
  finger drag seeks along, two fingers move the replay's view, Play by a
  tap, the mark on the drawer's Bearings with the window closed.
- Speed (W11, `t_big.py`, x86 Chromium): the 57,600-row 2 h 2-VFO CSV
  (172 MB, generated: two transmitters around a circle drive) loads in
  3.8 s (*log-replay.md*: 3.3 s before, the same work); the graph's
  per-signal preparation 16 ms, a whole-view graph 17 ms (from every 2nd
  row while the coarse table is made), then from the table 7 ms; views of
  50 / 10 / 1 % 24 / 9 / 9 ms; zooming and dragging the graph: the longest
  frame 33 ms, no long task; playing at 50x: 95 % of frames <= 33 ms. A
  115,545-row span of the recording (dense rows, not thinned): loaded in
  3.9 s; preparation 77 ms, the load's longest task 171 ms (its existing
  handling + the preparation), whole views from the table 7.5 ms; zoom /
  drag / play: the longest frame 17 ms. Before the coarse table the whole
  view of that span took 185 - 189 ms, a long task at each zoom step.
  Memory (the browser's RSS, every process): +754 MB for the CSV (with its
  heat job), +273 MB for the span.
- Earlier suites that still apply, rerun on this branch: `t_rpsync` (its
  pixel <-> time through the replay's view now), `t_wfrp`, `t_scrub`,
  `t_touch` (tablet, phone), `t_wfpeak`, `t_filereplay`, `t_phone2`,
  `t_dst`, `t_restart`, `t_thin` (with the 1000-row page copy; the
  page-replay lines of its first pass are the copy's), `t_rpgate`,
  `t_abort2`, the reviewer's `t_rv1` - `t_rv4`, `t_rv7`: pass. Changed by
  design: `t_trans`'s T8 / T8b and `t_rv3`'s HIDE (Layers -> Replay off no
  longer lets go of the hold nor stops a fetch - `t_trans2` R2 / R9) and
  T11 (Replay is off while a file is shown); `t_final_page`'s
  "LOG_INTERVAL:0 -> 1 s" predates bt-store 58ac271 (a live 0 is 1 ms, as
  documented). Selectors moved: `#map-lr` -> `#lr-strip`, its close
  button -> `#lr-close`.
- `tools/theme_palette.py --check`: OK. Not run: the Windows / glibc syntax
  checks (no MinGW / zig here), `tools/replay_validate.mjs` (node 18
  needed; the replay's engine and worker are unchanged), a Pi's browser.

2026-11-24, after the review of 958caf9 (eight findings; the reviewer's
probes `rv1` - `rv7` rerun here against the fixed page, and a test each):

- 1, the axis (`t_files.py` with the graph's axis made again in Python from
  the rule, `t_axis.py`, `t_build.py`): the rule's cuts / lengths -
  bursts.csv 0 (19 h 55 min), sparse.csv 0 (5 h 04 min), week.csv 0 (6 d
  12 h), interval60.csv 0 (24 h), redoubt16sept.csv 1 (the 3.8 years),
  gap.csv 2 (2.5 years, 2 h 30), twodrives.csv 1 (6 h), the -wal pair 1
  (its 10 min jump), the bearing-only logs 4 (pauses of the 2021 drive);
  the page's axis = the rule's in every file. Seeking exact (the clock
  within a row of the pointed time) at and 1 px next to every cut and at
  the first and last row, with all of the replay shown and fully zoomed
  in; playing at 1x across a pause: through it on the graph in 4.0 s (the
  playback's 4 s), 240 frames, steadily. Labels: always (>= 1; bursts.csv
  "18:00, 24 Nov, 06:00" over 20 h), >= 11 px apart; marks <= 12, >= 14 px
  apart. A whole-view draw built from nothing: sparse20k.csv (20,000 rows,
  61 s apart) 29 ms the first after a load (the preparation + every 2nd
  row while the table is made), 5.6 ms from the table; bursts / week /
  big.csv 4.7 - 6.5 ms; playing the 20,000 rows: frames 17 ms (was 83 ms
  median, 150 ms p95). Budget: <= 8 ms a whole-view draw once the table
  exists (x86), the first after a load <= 30 ms.
- 2, scrubbing in every mode (`t_scrubmode.py`, coherent / wideband scan /
  independent / generic): pointing 3 s at a playing replay's graph while
  statuses arrive (0 - 2 reconciles), the playhead held; leaving or Esc:
  back where it was (within 0.6 s of playing), playing on - a file and a
  span of the recording (coherent). The reviewer's `rv5` (independent:
  stayed paused at the pointed place) passes. The whole suite once per mode
  (`run_modes.sh`: t_scrubmode, t_axis, t_keys2, t_edge, t_compact,
  t_layout2; `run_files_modes.sh`: t_files with every way of opening - the
  box's Replay in coherent mode only, its box is coherent-only).
- 3, keys (`t_keys2.py`, the reviewer's `rv7`): after a press on the graph
  the graph has the focus and Space plays, k pauses, -> / <- step, End /
  Home - also after a press on Lobe first (Lobe untouched); a focused
  button: Space its own press only; the speed select: the arrows change the
  speed, Space no play; the range field: the arrows change the number;
  nothing scrolled the page in any case.
- 4, short windows (`t_layout2.py`, `t_compact.py`, the reviewer's `rv1`):
  plot / spectrum shown / waterfall shown / panel / controls -
  1600 x 1100: no replay 173 / 280 of 280 / 360 / 280 / -; auto = full
  174 / 280 / 195 / 445 / 159; compact 173 / 280 / 307 / 333 / 47.
  1366 x 768: no replay 173 / 280 / 28 / 280; auto = compact 120 / 280 /
  28 / 280 / 47 (nothing more covered); full (chosen) 174 / 149 / 0 / 445 /
  159. 1280 x 720: no replay 173 / 266 / 0 / 280; auto = compact 120 /
  266 / 0 / 280 / 47; full 174 / 101 / 0 / 445 / 159. The panel dragged
  down as far as it goes: the plot stays 120 px (the drag stops at 282 px).
  Less / More by real clicks, remembered after a reload and another log.
- 5, one clock (`t_clock.py`): the browser's clock moved 2 h behind and 2 h
  ahead of the receiver's (Date shifted before the page loads): the
  controls' clock, the side column's moment, the caption's span, every
  label of the graph and the recording's graph show the receiver's time
  corrected the same way.
- 6, narrow (`t_narrow.py`, the reviewer's `rv4`): 320, 360, 390 px, full
  and compact: nothing cut off, the name whole (182 - 280 px), a tap on
  Close closes, no horizontal scroll.
- 7 (`t_fail.py`): Replay refused (404) after the window was closed / put on
  Decoders: the mark in the problem colours; the reason in the controls
  when the window opens. 8: Export of "the Bearings graph" with a file
  shown - the page's dialog, nothing sent; with a replay of the recording
  shown - the part the graph shows; the pause marks' colours are tokens.
- Found on the way: on a phone (the window as tall as its content since
  797763d) the moment's note appeared under a finger's first touch and the
  plots under the side column moved 49 px down before the lift - a tap on
  the live plot pinned nothing (`t_touch` phone); the note keeps its room
  there now (64 px). The live plot took no focus on a press either (fixed
  with the graph's). Tests adjusted: a short log at 50x ends within a
  sample; `t_rpsync` / `t_phone3` read the graph through its axis now -
  they had mapped a time to the graph with the playback axis (`lrAxisOf`,
  a pause over 60 s shortened to 4 s) while the graph is in real time
  (`lrGOf`): with the scene's one 209 s pause before the clicked row the
  test aimed 204.7 s off (the page put the replay where the pointer was:
  bearing A, 60, not the B row the test meant). `t_rpsync`'s B row is now
  taken from the middle of a burst (one at its edge fell between pixel
  rows of a 600 s view).
- Coordinator's look at the 1366 x 768 shot: the live plot's "Live
  bearings need the coherent mode" ran off both sides of a 129 px pane;
  every state message is wrapped now (`bhCanvasMsg`, above; `t_msgs.py`:
  7 window sizes x 8 receiver states, each line within its plot).

2026-11-24, after the second review (958caf9 -> aeda8a2; seven findings, the
reviewer's probes `rv8` - `rv14`):

- 1 - 3, the panel's height (`t_height.py`, `t_more.py`): scrubbing (hover
  and press-drag, 60 steps, each waiting for the moment's row to be
  written), a finger drag and 3 s of playing at 1280 x 1024, 1024 x 1366
  (touch), 1366 x 768, 1600 x 1100 and 390 x 844 (touch), the heat map
  worked out again on a 1 km grid so its line is the longest ("working it
  out", "at the grid's edge"): the graph's top and height and the panel the
  same at every step; on 15e3a06 the same test saw the 16 px jump at
  1280 x 1024 and 1024 x 1366 (the reviewer's). The moment's row and the
  heat map's line one line each. More at 1280 x 480, 1366 x 560, 1366 x 768
  and 1280 x 720, with win_a.csv and with excel360.csv ("Times rebuilt"):
  every control shown and reachable (elementFromPoint after scrolling it
  into view); the automatic form covers no more of the card than no replay
  (1366 x 768: spectrum 280, waterfall 28 px either way; 1280 x 720: 266 /
  0); the message one line (22 px) in the full form, behind its button in
  the compact one; More on a short window not stored, a reload opens
  compact; Less where the full controls fit stored, More there stores
  'auto'.
- 4, 7 (`t_f47.py`): a Replay refused with the window open, then Decoders:
  no red mark; refused while closed: red, then seen once the window showed
  it. Without a replay Tab passes the graph (tabindex -1, "Bearing history
  graph"); with one it stops there ("Replay graph: win_a.csv, ...");
  closed: back.
- 5, 6, the cut rule and its case table above (`t_cut.py`: the page's cuts
  at the same rows and of the same length as `rule.py`'s for every CSV
  case; every cut ticked in the whole view, <= 12 lines; the span select's
  All the real span; a signal switch keeps the axis); `t_files` / `t_axis`
  make the axis with `rule.py` now - seeks exact at and next to every cut,
  zoomed into a cut, at the ends, also for gap / eq5 / month20 / mid / two
  / one.csv.

2026-11-24, main 53327c1 merged (74 commits: the per-receiver HTTPS CA and
the http -> https redirect on 8080, telemetry / decoder log retention, the
decoder tabs that hold still, Inmarsat). One textual conflict: both sides
added a call at the end of `apply_persisted_settings()` (both kept:
`wb_board_settings_restored()`, then `bhist::settings_restored()`). Nothing
of main touches the store, its routes, the settings it reads at startup or
the shutdown sequence; the plugin sandbox's new masks do not cover
`bearing_history.sqlite` or `doa_recordings/`. The TEST build of the merged
tree (every plugin, heimdall too), every suite rerun:

- The store's `t_all3.sh`: trim_fuzz 5,000 random stores, 0 failures; the
  every-frame drive 24,097 / 24,098 matched, estimates 0.1 m apart; size
  limit, sff, limitA, sess_all, startup, clock_all, n234, interval_noh and
  pace as before (rows per interval against the old logger +0.0 / +0.6 /
  +1.7 / 0 / 0 %). Its `t_pages` with this page drives `#dr-legacy`, which
  the page shows only for a receiver without the recording - it fails the
  same way on 7fc35bb (it was written for an earlier page); main's page on
  this receiver: all ok.
- A TEST receiver run from a folder under `~/.claude` (every job's scratch)
  can no longer generate debug-playback test signals: main's plugin sandbox
  masks `$HOME/.claude`, and with it the receiver's own folder. Start TEST
  receivers with `HOME` pointing elsewhere; then the playback holds the
  recording as before (0 rows while it plays).
- The page's suites (`run_all.sh`: stages 1 and 2, the review rounds, the
  transitions table, drive, thinning, the abandoned Replay, restart) as
  before; `t_esc` against main's page at 53327c1 as before, plus the Host
  chip's telemetry sheet (on main it opens in every mode): one Esc closes
  it, the pin / held replay untouched. Compatibility both ways with main
  53327c1: no errors, the box in its legacy form against main's receiver.
  `t_rpsync`'s "the replay row there is B (200 +- 4 deg)" fails now and
  then on both trees (merged 3 of 9, 7fc35bb 1 of 8): B's bearing in the
  fake scene strays to 195 / 208 / 210; the display equalled the row each
  time.
- Then main 70262fe (Signal ID: the classifier service, the Bands bar over
  every spectrum) merged too - one conflict, the file list in
  `kraken_doa_v2/CLAUDE.md` (both kept). The build with every plugin,
  the store's contract and the page's `run_all.sh` again, `t_esc` against
  main's page at 70262fe and both compatibility directions with it: as
  above; the history graph's size unchanged (293 x 214 px at 1600 x 1100,
  3.47 s a pixel row over 600 s). Then 8f8bbb4 (independent mode's tuner
  buttons over the panes; page only, no conflict): the contract and
  `run_all.sh` once more, `t_esc` against its page - as above.

2026-11-25, main 36d976b merged (sweep mode: it took binary types 10 and 11 -
the bearing history moved to type 12, `bhist::BRG_HIST_BIN_TYPE`; an older
page of this branch ignores type 12, a page served by a receiver from before
the restart hands its type 10 frames to `swpOnFrame`, which drops them
outside sweep mode; the reviewer ran both pairs), then the third review
(92b41f2; six findings, probes `rv15` - `rv20`):

- 1, the cut rule as properties (above): `t_ruleprops.js` with seed
  20261125 - 3,029 logs (29 fixed + 3,000 generated: 144 one- / two-row,
  179 bursts, 2,410 session logs of which 1,199 with ties, 267 at the cap,
  901 with stray rows, 592 with duplicate times, 915 shuffled), 0 property
  failures, 157 s; (b) applied where the row leaves the pause threshold
  alone (not 289 times) and the log begins / ends with a recorded stretch
  (not 2,112 times). Eleven mutants, each caught (the first property each
  failed: no dominance step - (b); all or nothing past the cap - (c), 78
  dominance cuts; no tie groups - (d) on bursts.csv; no cap - (c); cuts
  past the target - (e); a lone row as a stretch - (b); the cut width by the
  number of cuts - (b) layout; an absolute hour in the target - (f);
  dominance against the whole span - (b); a group that does not fit
  skipped - (c); the mapping with one cut width - (g)). On the way it found
  the third pass (a gap kept by the room step over half of the shortened
  axis: 8 of 300 logs) and the mapping's precision (1e-4 ms off from adding
  a 1.6e12 ms time to a place). `t_cut.py` (the page's cuts = the
  description's, `rule.py`), `t_axis.py` (seeks at and next to every cut,
  whole view and zoomed in) on the fixed cases.
- 5 (`t_cutlabels.py`): c24.csv - a label at every stretch start that fits
  (12 of 12 at 1600 x 1100), six dates; month20.csv 10 of 10;
  two_week_stray.csv 13 of 13; a real pointer on each of the 24 / 19 / 14
  ticks shows its tip ("A pause of 6 h 00 min cut short: 23 Nov 2026,
  15:33:15 - 23 Nov 2026, 21:33:20").
- 2, 6 (`t_indep.py`): 1, 2, 3, 5 and 8 tuners at 1600 x 1100, 1366 x 768
  and 1280 x 720, `#pane-pick` on All and on one tuner: the columns, rows
  and panes in view the same without and with a replay, automatic and
  compact (five tuners at 1600 x 1100: 3 + 2 at 329 px, with the replay
  260 px, full controls); a tuner hidden and shown: the panel re-fit by
  itself (`lrPanelFit.runs`), as a fit made then gives; wideband scan and
  sweep mode: the spectrum the same, the waterfall >= min(its height,
  100 px), the Bands bar on / off re-fit by itself. On 92b41f2 the same
  five tuners went to one scrolling column - the replay had opened the
  right-hand pane.
- 3 (`t_touch3.py`, 390 x 844, real touch): press and hold on the moment's
  row and on the heat map's line, while playing and while the heat job ran:
  the page's tip with the line's whole text, the line the same element
  before and after. On 92b41f2: no tip (4 of 4 failed).
- 4 (`t_err3.py`, 1366 x 768, compact): a refused Replay of a zoomed part -
  its text at once (22 px, one line), seen, no red mark; Decoders, then the
  window closed: still none; the x puts it away; refused while on Decoders:
  red, its text at once when the window opens, then seen. On 92b41f2 the
  first check failed (the text behind the button).

### Round 3, stage 1 (bt3-page, 2026-11-25)

The page-only part of the round (R5, R4, R3, the wording, the top line's
refinements) against the TEST receiver of b31c652 (the receiver is not
changed in stage 1) and main b705bd5's receiver. Scratch tests, all in
the saved run of the final commit: `t_head.py` (the top line at 1280 ...
1920 and on phones; the table above), `t_tltimes.py` (78 checks),
`t_selprops.js` (the rule: 4,000 cases, 17 mutants caught, one equivalent
dropped), `t_sel.py` (real pointers: Ctrl + drag on the graph at the whole
log, zoomed in and at 4 minutes, and on the timeline; the add cursor; a
right click against a right drag; Clear; a Ctrl click; a cut pause; past
the ends; a signal switch; touch with Select; Live with no other press,
kept over a refresh while recording; the drive and the fixed station's
numbers above), `t_frames.py` (36 checks), `t_bigsel.py`, `t_trans3.py`
(the mode rows), `t_s0ctl.py` (every control of the old box in its new
place), and the earlier suites updated for the layout (`wcommon.py`: Open
is File's, the window is opened by its function on a phone - the rail is in
the drawer).
