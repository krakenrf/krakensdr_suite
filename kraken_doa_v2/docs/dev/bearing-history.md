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
  - what `LOG_INTERVAL:` set for the logger, default 1 s. (Since 2026-12-17
  the rows are DATA POINTS - the recorder's gate's windows, by distance or
  by time: *Data points* below.)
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
  GPS course at >= 2 m/s turning <= 8 deg/s), F_SANDBOX (a playback's),
  F_MANUAL (64, 2026-12-17: the heading was a GPS station's typed one -
  `GPS_HEADING:`, *mobile-df.md* "Typed heading on a GPS station": a FIXED
  heading in the bearing frames' terms - the used heading kind 4, `hf` -
  on a row whose position is the GPS's; F_HDG_OK only while it stands. A
  receiver from before reads such a row's heading as a GPS course).
  The bearing sigma as the heat map's: hypot(2, compass 4 | GPS course 1.5
  + 8 / speed | static or typed 1).
- `bearing_history.sqlite` (cwd, gitignored - `*.sqlite` already was; WAL;
  `meta` format 3 since 2026-11-25 - 2 before; every table's rows carry `k`,
  the chunk they were written in: "Rotation and archives" below):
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
    signal; a noise-like lobe does not shrink - stored as it is, 360 bytes),
    every second at the full 8 bits (until 2026-11-28 a second whose mean
    confidence was under 0.5 was cut to its top 4 bits, 16 levels - rows
    written then stay so; "The 8-bit lobes" below). No row = nobody watched (the page hatches it). Format 3: + hg,
    hc, hf (the GPS course, compass, fixed heading of the second's last
    frame, centideg, NULL = none) and hb (their bits) - "The bearing frames"
    below.
  - `mins(t, track, nsec, non, nfr, snr, hist)`: per VFO and minute the
    watched / on seconds, frames, max SNR and the confidence-weighted
    bearing histogram of its FRAMES (sum of conf x the frame's lobe
    normalised to 1, i.e. "frames per degree"), u8 = 20 log2(1 + 16 v),
    deflated. A restart within a minute adds to the stored row. Format 3:
    + hraw / hgps / hcmp / hfix (the same histogram relative and from north
    by each heading source) and ngps / ncmp / nfix.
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
    `tid` is always "" (the VFO's whole signal): the per-talker histories
    were built (2026-12-05) not as tracks of their own but as the IDs of a
    frequency's track - tables `idp` / `ids`, "IDs in the history"
    below. The legacy rows join the track of their VFO and frequency like
    the seconds.
  - `chunks(k, t_lo, t_hi, nsec, bytes, day)` (format 3): one per chunk -
    its rows' span (s), the distinct seconds written, about its bytes, its
    UTC day: what the rotation decides by.
  - `meta`: format (3), recs_since (the first second with legacy rows: the
    file's creation, or when a format-1 file was first opened by this
    program), store (its id - its archives name it), k_next, k_done (every
    chunk up to it has left the store), leg (rows from before format 3 may
    remain) + leg_step, seq_next (the next archive's seq), lost (something
    recorded was deleted: trimmed is a claim). From format 2: trimmed_s and
    recent (the trim rule's; recent becomes the first chunk at the
    conversion), left as they were.
- Written by the worker thread in one transaction every 5 s (a second is
  closed 1.5 s after its end; the legacy rows need no closing; the timers
  run on the steady clock - a wall-clock jump stops no flush). Every
  statement's result is checked: a failed write (a full disk, a read-only
  medium) rolls the transaction back, is the status' `err` ("cannot write
  bearing_history.sqlite: ...", logged once a minute) until the next good
  write, and is the running session's `recording.error`.
- The size limit (`BRG_HIST_MB`, default 500, 20-100000, persisted): since
  2026-11-25 the oldest data moves into archives when it is reached ("Rotation
  and archives" below); the trim rule that DELETED it (2026-11-23, its
  randomized test `t/trim_fuzz.cpp` of the job's scratch) is superseded -
  kept here as the history of its decisions, which the rotation keeps
  (recording order, the last 600 s protected, stamps that can't be placed
  first among the rows of before):
  The size limit was checked every 60 s against the USED pages ((page_count - freelist_count) x
  page_size). The rule was `bearing_trim.cpp` (third version, 2026-11-23: the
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
  - The rotation (since round 3): by recording order - the chunks; no
    timestamp decides ("Rotation and archives"). Before it, the size limit:
    by recording order (above). After a jump back the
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

## Rotation and archives (round 3, 2026-11-25)

The user (2026-11-25): "What happens now in live mode if the log file gets
too large? Does it automatically rotate? We need an easy way to see the
previously rotated out logs in the interface, in case we want to go back to
them at a later date". Until then the size limit DELETED the oldest data
(the trim rule of 2026-11-23, below in "The size limit before round 3").
Since round 3 it moves it into compressed archives; the archives have limits
of their own, past which their oldest files are deleted.

- **Recording order: chunks.** The worker writes every row with the CHUNK
  it is written in (`k`, a number that only grows: a new one every 60 s of
  writing - the steady clock -, when the rows reach a new UTC day, and when
  the chunk holds about 1 MB (`CHUNK_BYTES`, round 4: a unit is at least one
  chunk, and units are capped by the archive limit - below);
  `chunks(k, t_lo, t_hi, nsec, bytes, day)` keeps each chunk's span, the
  distinct seconds written, about its bytes, its UTC day). A row written
  again (the clock went back over its second) gets the new chunk: it is a
  new recording, and it replaces the old one in the store; an old one that
  reached an archive first - also one whose unit was between the archive's
  commit and the store's delete - stays there, so an export taken in that
  moment has only the new one. No timestamp decides what leaves the store - the order is
  the order of writing, whatever the clock did. Rows from before format 3
  have no chunk (k NULL, "legacy") and count as older than every chunk.
- **Rotation** (`bearing_rotate.cpp`, the archive thread `bhist-arch`,
  checked every 60 s and at once after a limit change): when the store's
  used bytes ((page_count - freelist) x page_size) exceed `BRG_HIST_MB`,
  units leave it, oldest first, until it is under 95 % of the limit (so a
  rotation moves a sizeable part, about a day of one VFO at the defaults,
  not a sliver every minute):
  - a unit = legacy rows of one UTC day, from the oldest on, as far into
    the day as the excess needs (spans doubling from 10 min; the size the
    rows' stored bytes - round 4: a count x a typical row's size
    underestimated noisy lobes ~3x, a unit then took far more than it
    should: a converted 170 MB store rotated to 1 MB at a 40 MB limit) - those
    stamped later than now + 10 min first (they can't be placed in time),
    then by day -, else a run of
    consecutive chunks of one UTC day - at least one chunk, about what the
    excess needs, at most 4 % of the archive limit with archives on
    (`UNIT_FRAC`, round 4: 40 MB at the default 1000 MB, 0.8 MB at 20 MB) and
    at most 64 MB of the store;
  - never the newest chunks that hold the last 600 seconds recorded (summed
    over the chunks, newest first) - the same protection as the trim rule's;
  - archives on (`BRG_ARCH_MB` > 0): the unit's rows are written into the
    archive file of its day and that file's transaction is COMMITTED (FULL
    sync: on the medium) - only then the store deletes them, and moves
    `k_done` (every chunk up to it has left) or `leg_step` in the same
    transaction. A crash or power cut between the two leaves the rows in both:
    at the next start, before anything reads the archives, `recover()`
    removes from this store's archives every segment the store still holds
    (chunks past `k_done`, legacy steps past `leg_step`), a file left without
    segments, and `*.bha.tmp` (a file being made). A crash inside the archive's
    transaction: SQLite rolls it back (its journal: the start opens every
    archive for writing first - a read-only open can't roll a hot journal
    back, the file would list as damaged), the store still has the rows. Nothing is in both, nothing in neither;
  - the store's delete FAILS after the archive's commit (a full disk, an I/O
    error - round 4): the segment just written is removed from its file at
    once (the store's `k_done` / `leg_step` say it did not leave; a file made
    for it and left empty goes too); if that fails too, `recover()` runs
    before the next rotation step. A delete whose outcome is not known (the
    receiver stopping while the archive thread waits for the worker) is left
    to the next start's `recover()`, which decides by the store's state. A
    unit is never archived twice;
  - between the archive's commit and the store's delete the rows ARE in
    both places - the readers take only the segments that have left the
    store (below, "What reads the archives"), so nothing is read twice;
  - archives off (`BRG_ARCH_MB:0`): the unit is deleted (the rule before,
    now in recording order) - not during the grace (below);
  - the disk: an archive write leaves 100 MB free (`RESERVE`, as an
    export's) plus half the unit. Short of it: when deleting this store's
    OLDEST archive files can make that room, they go until it is there (the
    oldest data first: older than anything in the store); when it can't - the
    disk is full of something else (recordings, another program), or a file
    of the folder can't be read now (it may be an older one of this store) -
    NO archive is deleted and the unit itself is deleted, not archived (the
    store keeps its limit); the status' arch err: "the disk is nearly full:
    the oldest recording is deleted, not archived". This happens in the grace
    too: a full disk would otherwise lose the NEWEST rows (the store's writes
    fail). (Before round 4 every archive went first, also when that could
    not make the room, and then the unit as well - the reviewer's finding 3);
  - an archive that can't be written for another reason (a read-only
    folder, an I/O error, a store page that can't be read): the rows stay in
    the store and the error is the status' arch err ("cannot write the
    archive: ..."); the next check tries again. `BRG_HIST_MB` bounds the
    store always (round 4, finding 5): when the writes have failed in 3
    passes in a row (`ARCH_FAIL_MAX`; a pass every 60 s) or the store is 10 %
    over its limit (`OVERSHOOT`), a unit that can't be archived is deleted
    (also in the grace) - arch err "cannot write the archive (<why>): the
    oldest recording is deleted, not archived". Each unit tries the archive
    first: the first write that works ends it (the count starts again).
- **The archive files** (`bearing_archive/<YYYY-MM-DD>.bha` in the working
  directory - Docker: `/data/kraken_doa/bearing_archive/`, gitignored): one
  per UTC day of data. A day that leaves in several units is appended to its
  file, one SEGMENT per unit, while that file is the newest archive (this
  store's, of that day, under 4 % of the archive limit - at most 256 MB:
  round 4, so a file is at most ~8-10 % of the limit and one deletion of the
  retention never takes more; 40 MB at the default); a new file
  `<day>_2.bha` after that, or after the clock went back into a day already
  archived (recording order is kept: a file holds consecutive units). Why the UTC day: the stamps are UTC; a local day is 23 or 25 h
  twice a year and repeats an hour at the fall-back; receivers in several
  time zones agree; the page shows the times in local time anyway. Why
  files per day and not per size: a day is what a user looks for ("last
  Tuesday's"), the age limit counts days, a day of one VFO at 1 s is a few
  MB - and a size cap keeps a heavy day's file bounded.
- **Retention of the archives** (the same pass, after the rotation): the
  files in recording order (`seq`, given when a file is made: one more
  than every file there); over `BRG_ARCH_MB` (default 1000 MB, 0 = archives
  off, 20 - 1,000,000) the oldest files go until the folder is under it;
  `BRG_ARCH_DAYS` (default 0 = no age limit, 1 - 36500) keeps the files of
  the newest N DAY LABELS recorded (walked newest first; the first file
  whose day would be the N+1st and every older one go) - days RECORDED, not
  calendar days: no clock decides, a receiver off for a month keeps its
  last N days of data, and a clock that jumps cannot make old data look
  old. Only this store's readable files count and are deleted (round 4,
  finding 10: an archive of another store copied in by hand, or one of a
  newer archive version, is never deleted by the limits or the disk - it is
  the user's, listed with `ours` false, deleted by hand); the victims are
  always the oldest in seq order; none goes while a file of this store (or
  one never read here) can't be read NOW - a passing error, an I/O error, a
  lock: it may be an older one - for at most `DAMAGED_PASSES` (3) passes,
  then it counts as damage and the rest go on (round 5; arch err "an archive
  could not be read now: the archive limits wait"); a file the system
  refuses to remove stops them there. What
  survives (round 4, finding 4): a file is at most ~10 % of the limit it was
  written under (the 4 % cap + one unit's archive: measured 7-9 % at real
  sizes; at the test's tiny limits a file's fixed ~28 KB of SQLite pages
  adds to it), so one deletion takes at most that; the file just appended
  to is never deleted while an older one exists (it has the highest seq); a
  limit LOWERED below old files' sizes deletes whole files as before. The
  age limit (`BRG_ARCH_DAYS`) applies with archives off too (round 4,
  finding 9: archives turned off keep their files, but an age limit set for
  privacy still deletes the old ones).
- **The deletion grace** (main's decoder-log rule): after a change of
  `BRG_HIST_MB`, `BRG_ARCH_MB` or `BRG_ARCH_DAYS` from a page or the
  assistant (not the startup replay), nothing is deleted for 10 minutes
  after the LAST change (`KRAKEN_LOGRET_GRACE_S` shortens it for tests, the
  same variable as the logs'): the rotation still archives, the archive
  limits and the deleting rotation wait (`arch.grace` in the status says
  until when; `held` in the pass). A mistyped 1 MB deletes nothing before it
  is corrected. Then a pass runs by itself. Only a full disk and failing
  archive writes delete earlier (above). The grace holds across a restart
  (round 4, finding 16): the store keeps the limits the last pass that
  could delete applied (meta `lim_applied`); a start with other limits
  (changed while the receiver was off, or a page changed them and the
  receiver restarted within the grace) begins with a full grace.
- **Defaults, why**: `BRG_ARCH_MB` 1000 = twice the store: the disk use by
  default is at most ~1.5 GB (~5 % of a 32 GB card), measured (below) at
  ~3-7 MB per VFO and day at 1 s - a few hundred VFO-days; the user asked
  for rotation instead of deletion, so archives are on. `BRG_ARCH_DAYS` 0:
  the size bounds the disk; an age limit is for those who must not keep
  old positions longer than N days.
- **Round 5** (2026-11-26, after the second review: unreadable files, an older
  store put back, the grace, downloads):
  - **A file that can't be read harms nothing but itself.** The listing
    classes each failure: DAMAGED for good (SQLite: not a database, corrupt /
    malformed, no such table - an empty file -, another format; a block that
    does not decode - a reader that meets one notes it for the listing until
    the file changes) or PASSING (busy, locked, an I/O error, cannot open now);
    a passing error that lasts `DAMAGED_PASSES` (3) rotation passes counts as
    damage - counted across starts (the passes so far and the pass each
    passing error was first met in are kept in the meta `arch_known`: a car
    whose trips are shorter than 3 passes still gets there). Every read of a
    file's contents gives its reason (a corrupt page of its segment table is
    damage at once, not a passing error). Such a file is listed (`ok` false, `damaged`, `err` "cannot be read
    (<why>): delete or replace it" / "could not be read now (<why>): try
    again"), named in the status from the moment a listing sees it (a rescan -
    the page's `BRG_ARCH_LIST` -, a pass; `arch.bad`, and `arch.err` when no
    pass error is shown), never deleted automatically, Delete works; its bytes
    do not count against the limits (as another store's files). It stops
    nothing: the retention and the disk rule go on among this store's readable
    files (oldest first among them) - a DAMAGED one at once; one of this store
    that can't be read NOW (a passing error) makes them wait that pass ("an
    archive could not be read now: the archive limits wait" / "... the rotation
    waits": the oldest first can't be told), at most `DAMAGED_PASSES` passes,
    then it is damage and the rest go on. A file the system refuses to remove
    stops the deletions there ("cannot delete the archive <name>: the archive
    limits wait"): no newer file goes before an older one. The files' last
    known state (name, seq, store, day, span, newest chunk) is kept in the
    store's meta (`arch_known`) across starts: a file of this store that was
    readable and is not now makes only the readers of spans that overlap its
    last known span fail or flag - this store's newest file, the one a
    rotation appends to, every reader: its rows since it was last read are
    known to none but itself (the export: 500 naming it, "try again" for a
    passing error, "delete or replace it" for damage); a file never read here
    that SQLite finds damaged - junk, another program's file, an empty file,
    whatever its name - is needed by no span and is no part of any day; one
    never read here that fails with a PASSING error may be this store's (its
    known state lost with a crash before it was kept): a reader of any span
    says so (try again), a day's open / delete too when the name is of that day.
    A folder that could not be listed to its end is not "no files": a reader
    says try again, the retention and the disk rule wait. A file of this
    store readable again (put back, replaced, a passing error over) or copied
    in, with a seq older than the newest a pass saw: the next pass runs the
    recovery first, so its segments count (as below: k_extra / leg_step) -
    until then, at most one pass (60 s), readers do not see its rows (they
    would take them for rows the store still holds).
  - **The archives are the authority for what was committed.** At a start (and
    after a failed delete) a segment the store's state does not count as left
    is compared with the store: when the store holds its range and every one
    of those rows is in the segment (an interrupted rotation), the store's
    copies go; when the store holds none, the segment counts as left (meta
    `k_extra`: chunk ranges only the archives hold - an older copy of the store
    put back, a store moved away and back); when the store's chunks of those
    numbers hold other rows (a store moved away while a new one archived chunks
    of the same numbers) they move after every archived one (renumbered, their
    order kept). `k_done` = the store's oldest chunk - 1, `k_next` and
    `seq_next` after the archives'. Nothing archived is removed; the status
    says once (`arch.notice`) "an older copy of the recording was found: n
    archived part(s) it still held were removed from it, m part(s) only the
    archives hold are kept - no row was lost". A file not readable at that
    moment keeps its numbers: its last known `seq` and newest chunk (meta
    `arch_known`, which holds `k1` now) count for `seq_next` / `k_next` - a
    new chunk never takes a number a damaged file holds (put back later, the
    two would be one chunk). An older store of FORMAT 1 / 2 put back (a backup
    from before its conversion) continues the lineage of the archives there
    too (it took a new store id before: every row of it was archived a second
    time under another store, and the rows recorded after the backup - only
    in the first lineage's archives - were out of the readers' view); its rows
    the archives hold go: the old-format rows by the recovery (`leg_step` 0:
    each legacy segment against the store's rows of its span), the last 600 s
    (the chunk its conversion makes) by key against the lineage's chunk
    segments - a one-off read of those archives at that start.
  - **The grace is 10 minutes of the receiver RUNNING** since a page's change,
    counted at every write of the store (FLUSH_MS) and kept in the store's meta
    (`lim_pending`, `grace_run_ms`) across starts - not the wall clock (a Pi
    without a clock battery), not one process's steady clock (a car whose trips
    are shorter than 10 minutes). Until it has passed, per limit the LOOSER
    of the applied (`lim_applied`) and the page's value is in force (round 6,
    finding 2 of the third review: "the limits applied before stay in force"
    kept deleting after the user LOOSENED a limit - archives switched on, a
    limit raised, the age limit removed, each took 10 min of running while ~5 %
    of a full store went every pass): the store's and the archives' limit the
    larger (archives on over off), the age limit off or the longer - the store
    and the archives are bounded by those, and nothing is deleted that either
    set would keep; the page's apply in full at the next pass after the grace.
    A change that deletes less in every respect applies at once (no grace); a
    change back to the applied limits ends the grace; a change within it
    starts it again. A start credits FLUSH_MS (the count since the last
    write may be lost with the power): the page's limits apply after at most
    10 min of running plus one pass, and not before 10 min minus 5 s per start
    in between. Limits changed while the receiver was off: a new grace. A new
    store (none there, or moved away) applies its limits at once.
  - **The size limit never deletes the newest file** (it leaves when newer
    data stands behind it): a limit below the newest file's size keeps that one
    file. The age limit may (its day is older than the newest N).
  - **Downloads**: copied on their own thread (SQLite's backup, 1 MB a step,
    from a read-only connection). Writers of a file and copies of it exclude
    each other - every writer: the rotation's appends, a repair, the hot-journal
    rollback, the listing's read-write fallback, a frequency's deletion. The
    rotation never waits for a copy: while one of the newest file runs, the
    next unit starts a new part; any other writer asks the copy to stop (within
    one step; its download answers 503 "busy: the archive was being changed -
    try again"). A copy waits for a writer's step (one unit). The copies' bytes
    at one time are capped at 1 GB (503 "busy: other archive downloads are being
    prepared"); 507 when a copy would take the disk under the reserve (100 MB)
    plus one rotation unit. Held copies are NOT free space (round 6, finding 4:
    counted as free, they let the disk rule archive into a disk without room
    when it filled from elsewhere meanwhile): when the disk is short, the disk
    rule takes every held copy back FIRST - one being made stops (503 "busy:
    the archive was being changed - try again"), one being sent ends (the
    connection is closed before the body's end: the client sees a failed
    download, never a short file taken for whole) - then measures the real
    free space again: a download never makes it delete, and never makes a
    write go into a disk without room. A copy waiting for a lock another
    program holds stops when the receiver stops (finding 5: the stop waited
    for the lock).
  - **Questions** name a VFO 0..15 (a number beyond the receiver's VFOs is
    refused: no answer); one page holds at most 2 kinds x 16 queued.
- **Round 6** (2026-11-27, after the third review, FINDINGS3):
  - **A recovery is complete, or nothing is archived or deleted** (finding 1:
    a rotation cut between the archive's commit and the store's delete, the
    cut file held by another program at the next start - the recovery skipped
    it and said success, the next pass archived the unit again: 480 rows
    twice, for good). While a file that may hold a cut rotation's segment -
    this store's, or one never read here - can't be read NOW (a passing
    error), `recover()` is INCOMPLETE: it settles nothing (only `k_next` /
    `seq_next` move past the numbers the files are known to hold) and every
    pass tries again before anything else; until it completes no pass
    archives or deletes ("the recovery is incomplete (the archive <name>
    could not be read now (<why>)): the rotation waits" in `arch.err`). A
    recovery that fails outright (a folder that can't be listed, the store's
    reads failing) at the start does the same - the start sets it, it is no
    longer only logged. The wait is bounded as every unreadable file is: the
    pass count goes on while the rotation waits, after `DAMAGED_PASSES` (3)
    passes the file is damage and the recovery completes without it (then the
    store's limit holds again - the unit is archived anew). When every file
    is readable again no row is in the archives twice nor in the store and an
    archive: a file that comes back is settled against everything archived
    while it was away - segments of this store whose chunk ranges overlap
    (the cut segment, and the unit archived again elsewhere: the ranges may
    differ) keep each second and DoA row once (in the oldest file's segment),
    each minute where it is most complete; a block is rewritten without the
    rows another segment keeps, or deleted, a segment without blocks deleted
    - one transaction a file (the writers' registry: never during a copy).
    Overlaps are rare; only their segments are read.
  - **The grace** (finding 2): per limit the looser of the applied and the
    page's value (above).
  - **A file never read here whose passing error lasted `DAMAGED_PASSES`
    passes is junk for the readers** (finding 3: a copy dropped in with no
    permission failed every export for good): no span needs it, no day has it;
    it stays listed with its text ("cannot be read (<why> (for 3 passes)):
    delete or replace it") and Delete works. Before those passes it is
    missing for every span (it may be this store's - its known state lost).
  - **Held copies are not free space** (finding 4, above), the copy stops with
    the receiver (finding 5, above).
  - **Delete of a day is all or nothing where the receiver can know** (finding
    6): refused up front, nothing deleted, while one of its parts is read by
    this receiver's own export or copied for a download ("<file> is being read
    by an export or a download - try again when it has finished (nothing
    deleted)"). On Windows another program's open handle can still stop the
    removal of a part after others went ("cannot delete <file>: <why> (k of n
    parts deleted)"); on Linux / macOS a part another program holds open is
    removed (the program keeps reading its copy).
  - **An archive of a NEWER version of this program** (finding 7) is listed
    "written by a newer version of this program (archive version N (this
    program reads 1)): kept, not read" - never "delete or replace it" (after a
    downgrade that text would have deleted newer recordings); like damage it
    stops nothing, is needed by no reader and is never deleted automatically
    (`damaged` true, `newer` in the listing).
  - **An export reads only the archives its span touches** (found by a directed
    test of the fuzz's excuse "an export may fail while a failure is armed":
    an export of the store's last minutes failed when an unrelated older
    archive could not be read): a file whose seconds lie outside the span is
    not opened; rows that leave the store during the export come with the
    store's state (the listing is read again then - adopt) - a new part the
    span touches is read.
  - **What the randomized test excuses, and why nothing hides there**: an
    export may fail while a failure is armed - a directed test shows an export
    of a span no failing file is in succeeds and is complete while every
    archive read fails (`exp_clean`); a reader may say "not ok" with a damaged
    file in its span - one over a span without the damaged or held files is
    ok and complete (`rd_clean`); rows only in a damaged file are out of reach
    by definition (they come back with the file: C3 above, `rec_damaged`);
    P2's floor moves on every unit deleted unarchived - only the disk rule and
    failing archive writes past OVERSHOOT / the fallback delete unarchived
    (P14 bounds those, `rv_disk` / the disk scenarios test them); P4 / P8 /
    P10-P13 are skipped for a pass with a failure armed or the disk short -
    the next pass without one is checked in full, so a defect that only shows
    in a faulty pass AND is undone by the next clean one would not be seen
    (none is known; each property also has a directed test without faults);
    P22's excuse "the pass made a newer file" - a directed test of the size
    limit below the newest file's size with and without a newer file made in
    that pass (`p22_pass`).
  - **Found by the round-5 test itself**: a failing `stat` while a new
    archive's name was chosen made an existing archive's name look free - the
    new file REPLACED it (its rows lost): a name is now taken only when it is
    known to be free and the rename never replaces a file; the custom failure
    codes (1000, 1001) were below SQLite's extended codes (an I/O error of an
    access check, 3338, counted as damage); the listing ignored a failing
    directory listing (files silently missing for readers and the retention);
    an older-format copy of the store put back after its conversion took a new
    store id (above: its rows archived twice, the newer rows out of view -
    found by the receiver-level restore test, `t/t_restore.sh`); the
    retention went on to NEWER files when the system refused to remove the
    oldest one (P2b); a file of this store whose known state a crash lost
    and that failed with a passing error at the next start was taken for junk
    - its rows silently missing from readers (R1 / R2); the chunk an older
    store's conversion made of its last 600 s (`rebuild_k`) could be archived
    in one unit with later chunks - an export then left out its rebuilt
    seconds (R2; a unit now ends at that chunk, and a renumbering moves
    `rebuild_k` with it); a frame stamped before 1970 went into the NEXT
    second (`t_ms / 1000` truncates; R1); a corrupt page of an archive's
    segment table read as a passing error (no reason was kept); the limits in
    force went through a text of 3 decimals of MB (`lim_applied`): a limit
    could act up to 1 KB lower than set (P12; 6 decimals now - a byte -, a
    value kept with 3 is read as the same limits); a rotation that published
    a changed archive list between its units did not tell the pages (the
    pass's own publish at its end then saw no change - `t/t_rescan.sh`, a
    file added by hand: no list until a page asked). Found by the time-bounded
    long run on 5af55f4: an older copy put back a SECOND time - after the
    first, the rotation archived the copy's chunks 623-625 and 634 as ONE
    segment 623-634 around numbers only the archives held (626-633); the
    recovery took that range for a collision and renumbered the store's
    chunks from 623 on, the copies of 626-633 and later with them: 873 rows
    in the store and an archive, then twice in the archives (P1, B2). A unit
    is now of consecutive chunk numbers only (a segment holds every chunk of
    its range), and a collision is judged after every proven copy is gone -
    then chunk by chunk (a chunk of the range every row of which the segment
    holds is a copy and goes; only the rest move: a segment written before
    this rule may span numbers it does not hold).
    This store's newest file failing (a `stat`) while its last known span was
    from before its rows came (listed between its creation and its first
    segment's commit): an export skipped it (R2, rows left out) - the newest
    file of this store now counts for every span. A damaged file put back
    while a fresh store had begun (its legacy steps / chunks unknown to it):
    its rows were never counted as left - readers skipped them for good (R1;
    the recovery now runs when such a file comes back). An older copy whose
    rows lay in ONE archived segment together with rows recorded after it:
    the status said nothing (B4 - one segment the store still held passed
    for an interrupted rotation); a segment that holds every row of the
    store's range and more now marks an older copy. Limits now whole bytes
    (0.12288 MB acted as 122,879.99 bytes: a store or folder at exactly its
    limit counted as over, P4). Found by the second 3 h run (on 98d6a18):
    the store moved away, a fresh store of the lineage archived meanwhile
    (its chunks took the numbers the disk rule had freed), the store moved
    back - all of the other copy's units lay below the store's `k_done`, the
    status said nothing (B4): a file of this store with a `seq` at or past the
    store's `seq_next` (one it never made - an interrupted rotation leaves one,
    every row of which the store still holds) with a segment the store holds
    none of now marks an older copy. A read while the check for an
    archive's hot journal failed (`xAccess`, after a crash in an append) gave
    a block that did not decode, and the file was called damaged at once -
    "delete or replace it" for a passing error (U4; the next writer rolled the
    journal back and the file read whole): a block that does not decode is
    damage when it fails twice, the file unchanged between - the first time
    says "try again".
    Accepted, not changed (decided): a DoA row whose (t, track) is written
    again (the clock went back over it) while its unit is between the
    archive's commit and the store's delete - an export that read the store
    then has the new row only; the old one lives on in the archive (the
    writer replaces a key in the store by design: "a row written again is a
    new recording"). Found by a directed test (below): an older copy of the
    store put back while the archive made after it could not be read at the
    start - that archive's chunks were never counted (the pass's recovery ran
    only for a file older than the newest one seen), so a new chunk could
    take a number it holds (B3) and the status said nothing (B4); a file of
    this store the store never made (`seq` at or past its `seq_next`)
    readable at a pass now runs the recovery, and the notice of a recovery
    run by a pass reaches the status too.
- **Round 7** (2026-11-27, after the fourth review, FINDINGS4):
  - **No archive file loses a row to another file that is not provably the
    older original of the same recording (W1)** - finding 1: a spare copy of
    an archive in the folder (`cp 2025-11-24.bha 2025-11-24-bak.bha`) was
    taken for an overlap and the ORIGINAL emptied when the copy's name sorted
    first; deleting the copy lost the day. Now:
    - readable files of one store with one `seq` are COPIES of one file: one
      is the file (the one with a name this program gives - `<day>.bha`,
      `<day>_<n>.bha` -, then the first name), the others are listed "a copy
      of <file>: not counted" (`copy_of`, store ""): no reader reads them, no
      limit counts them, the recovery never rewrites them, nothing deletes
      them automatically; Delete works. (SUPERSEDED by round 8: which file is
      the recording's is no longer inferred from names, name order or what is
      readable - the record decides; a copy is a file every segment of which
      a recorded file holds);
    - an overlap is settled only between files of DIFFERENT `seq` of this
      store, and a row leaves the LATER file only when a file of an earlier
      `seq` holds the same row - its key AND its contents (a minute that is
      more complete in the later file stays there: "minutes kept where most
      complete" is gone) -, every block of the earlier one read and decoded
      first (one that does not decode: nothing moves, the file counts toward
      damage);
    - the sentence the tests check (in the randomized test as W1, in directed
      tests with copies sorting before and after, three copies, a copy of a
      file with a true overlap, a copy taken while a rotation appends, a copy
      cut short): after any sequence of copying, renaming, moving away and
      back, putting back from a backup - archive files and the store -
      followed by any number of recoveries, every file that existed before
      still holds every row it held, or a file of an EARLIER `seq` of the same
      store holds that row (or the store does: a unit's segment removed when
      its store delete failed).
    Why the guarded rewrite and not readers that skip rows already seen from
    an earlier segment (the design the coordinator preferred): every reader
    would have to skip them - the exports' merge, the seconds' and minutes'
    readers, the days' sums, the limits' bytes, `tools/bh_archive.py` and any
    program a user opens a file with -, each a new place to count a row twice
    or skip one; duplicates arise only from one case (a cut rotation's file
    unreadable at the next start, damage after 3 passes, the unit archived
    again, the file back later), and the rewrite settles it in one place, one
    transaction a file, from the later file only, for rows an earlier file
    provably holds.
  - **A recovery that cannot complete stops nothing for long** - finding 2:
    one block of the cut segment that does not decode made every recovery
    fail, the store grew without bound. A failing recovery (any reason: a
    file that can't be read now, a block that does not decode - counted
    toward that file's damage, twice and the file is damage, then the
    recovery completes without it -, a write error or a full disk during its
    own work, a store read error - a failed read of the store's state is now
    an error, not "nothing to recover") holds the rotation, the retention and
    the disk rule back for at most `RECOVER_WAIT` (3) passes in a row; then
    they run again ("the recovery is incomplete (<why>): the rotation goes on
    without it"), the recovery tried first at every pass until it completes -
    a unit archived again meanwhile is settled then (rows stay in the earlier
    file). The store's limit holds throughout. The damage is named per FILE
    (the listing has no finer unit): its other rows are out of reach until
    it is replaced or deleted.
  - **Archives switched on is a change with a grace for the files there** -
    finding 3: with archives off the existing files had no size bound, a
    size limit is a tightening for them. Within the grace the store's
    rotation archives at once (archive instead of delete: the looser rule),
    the retention gives the existing files no size bound; after it, the
    limit applies. Archives switched on with a limit larger than what is
    there: a grace that deletes nothing (`arch.grace` shows it).
  - A download being sent is never closed by the disk rule after its body
    completed (finding 4: the flag is set when the body ends).
  - The limits and a file of this store whose known state was lost (finding
    5): one that has failed with a passing error for 3 passes is junk for
    the readers - its rows are left out of exports and readers without a
    word there; the status names it (`arch.bad`) for as long as it is in the
    folder.

- **Round 8** (2026-11-27, after the fifth review, FINDINGS5) - **the design
  rule (ID): the program's own record of its files is the authority.** Five
  rounds in a row a file a user copied, renamed, restored, or another program
  touched in the folder broke something, each time through a rule that
  inferred a file's role from its name, its name order or its readability
  (FINDINGS5 finding 1: `cp 2025-11-24_3.bha 2025-11-24_10.bha` made the
  spare "the" file, the next unit was appended to it and deleting "the
  spare" lost 420 s; a spare `x.bha` of the newest part took the unit while
  the original was locked by another program, then was "a copy: not counted"
  - 600 s invisible, one Delete from gone). The inference is gone. **Start
  here when changing this code.**
  - THE RECORD (`arch::Record`, the store's meta `arch_files`): for every part
    the program made, the name it gave, the file's identity (POSIX inode; none
    on Windows - the segments alone) and the segments it committed there
    (`seg`, chunks `k0..k1` or legacy step, `t0..t1`); the part the next unit
    may be appended to (`newest`); the recovery's failures in a row
    (`rfails`). A unit's segment is recorded in the SAME transaction as the
    store's delete of its rows (`drop_unit`): the record names exactly the
    segments that left the store into that file. The recovery's adoptions are
    in the transactions of the store changes they go with; what the listing
    changes (a file gone, a new identity) is kept with `arch_known`.
  - K1 **the program appends only to the part the record names as the newest
    - the same name, the same identity, holding exactly the segments recorded
    there.** Missing, unreadable now, another file in its place, a segment
    more (a cut rotation's) or fewer: the unit goes into a NEW part. It never
    writes into any other file. After the commit the file at that name is
    checked (same identity, the segment in it); else the unit stays in the
    store ("the archive <name> was changed while the unit was written: the
    unit stays in the store") - a part replaced or moved over while a unit
    was written into it loses nothing (the segment, when the same file is
    there, is taken out again as after a failed delete; when the file there
    can't be told, the recovery settles it before the next unit).
  - K2 the recovery reads and rewrites only recorded files (the overlap
    settlement: between recorded segments; a cut rotation's segment it
    settles - the store's copy of its rows deleted, or its range counted as
    left - is recorded in its part). A segment of a recorded file the record
    does not name whose chunks have left the store (a cut segment whose unit
    was archived again elsewhere while the file was unreadable) is a
    leftover: not adopted, not read while a read segment holds its chunks.
    Parts the store never committed (seq at or past its `seq_next`: a crash
    after a new part's first commit, a store older than its archives put
    back) are adopted - of each such seq the file with the most segments.
    A file of this store the record does not name counts for the store's
    chunk numbers only: its chunk range holding other rows than the store's
    renumbers the store's chunks (as for a recorded file), a range only it
    holds counts as left (its rows are read from it); rows the store holds
    too stay in the store - they go into a part of the program's, never does
    the store come to rely on a file the user keeps.
  - K3 **the limits and the disk rule delete only recorded files** - the
    form of the name plays no part: a file the program did not record,
    whatever its name (a program-style one included), is never written,
    rewritten or deleted automatically; only a Delete command removes it (a
    frequency's Delete also deletes that frequency's rows from the files the
    readers read - the user asked for that). The one exception: a part the
    program created in the same step and whose unit could not be committed
    (empty again: removed - as before).
  - K4 **no reader hides recorded data and none counts it twice**
    (`rot::store_files` - the readers' plan - gives each file a `skip` set,
    `File::set_skip`): a segment is read once - the record's segments from
    their recorded file (one of each chunk range); one no recorded file
    provides now (not readable, replaced) from any file of this store holding
    that chunk range; then segments the record does not name - in unrecorded
    files, a recorded file's leftovers - that have left the store, the widest
    first, never one whose chunks a chosen segment holds. A file is "a copy
    of <file>: not counted" only when every one of its segments is in a
    readable recorded file (the same chunks; other contents: "a copy of <file>
    from before it changed: not counted"); a file of this store holding
    segments the recorded files lack is listed "holds recordings the
    recording's own files lack: kept, read - outside the limits" and never
    offered as safely deletable. (A segment of an unrecorded file that only
    partly overlaps a read one is not read: its other chunks are hidden - it
    needs a cut rotation, the file unreadable, the unit archived again AND
    that file renamed or copied by hand.)
  - K5 a recorded file replaced under its name (identity changed, or
    segments the record names missing: an older backup put back) is not
    appended to (K1), is read as what it now is (its segments the record
    names), its new identity recorded; the segments it lacks stay in the
    record - read from another file that holds them, else "not readable" for
    the readers of their span (`missing`) and listed: "replaced: N recorded
    part(s) of it are not in this file - not readable: put the right file
    back if you have it".
  - Migration (a store from before, no `arch_files`) - round 9: conservative,
    never clever. The record is made at the first recovery / pass: of each seq
    a single readable file is recorded; of several, the one `arch_known` names
    (the file it was before), if just one - else none; a file of the folder
    unreadable at that moment: its seq (when known) is recorded for none, and
    when its seq is not known only files `arch_known` names are recorded. No
    name's form is used. "`arch_known` names" means the store's `arch_known`
    as it was at the start - not a file this run listed - and while the store
    has no record its `arch_known` keeps only the names it held (a run that
    stops before the record is made can't make a spare "known" for the next;
    the 30-minute run, seed 13008 on `0ad8d5b`: a spare recorded, then cut
    short by the user, the readers told). What is left out is unrecorded - read, never written
    or deleted automatically: the safe side -, and the status says so once
    ("the archives' record was made: N part(s) recorded, M file(s) left out
    (<why>) - they are read, never written or deleted automatically"). No part
    the migration records is appended to (a new part next).
  - D1 (finding 3) **one bad block costs one block**: a block that does not
    decode is skipped and counted (`note_bad_block`), every other row of the
    file is still read; the answer is flagged ("some of the archive <name>
    could not be read (a block that does not decode)"); the file is listed
    "partly damaged: N block(s) cannot be read - keep it; replace it from a
    backup if you have one" (`bad_blocks`: blocks that failed twice, the file
    unchanged - once may be a read that went wrong; the recovery reads such a
    block a second time at once; counted until the file changes). An export
    skips such a block and ends `done` with `err` "some of the archive <name>
    could not be read (a block that does not decode)" (the file is complete
    but for that block's rows).
    "cannot be read (...): delete or replace it" only for a file nothing can
    be read from. The recovery never takes a segment with such a block for a
    copy of the store's rows (it can't tell which rows it holds): the store
    keeps them, the unit is archived again into a new part; the settlement
    leaves such a block as it is.
  - Finding 2: the recovery's failures in a row are kept in the record
    (`rfails`, written at once) - a receiver started again before 4 passes
    counts on.
  - Finding 4 (a unit archived twice into the same file) cannot occur after
    K1: a file holding a cut rotation's segment holds a segment more than the
    record names - the unit archived again goes into a new part; the readers'
    plan reads one segment of each chunk range anyway.
  - The status's totals: `arch.limited` (the recorded files - what the limits
    count), `arch.hand` (this store's files the program did not record:
    outside the limits), `arch.copies`, `arch.other` (other stores'),
    `arch.unreadable`, each `{bytes, files}`; their bytes add up to
    `arch.bytes` (the folder).

- **Round 9** (2026-11-27, after the sixth review): **the record forgets a
  part only when the program removed it or the user said so** - a listing
  that does not show a file proves nothing about the recording. Round 8
  erased a recorded part from the record at the first complete listing
  without it: the folder moved away to be copied and put back, a start with
  the folder on a drive not mounted yet (an empty folder made and listed), a
  backup tool deleting and re-creating files - and every part came back
  unrecorded, "kept by hand": the limits and the disk rule covered nothing
  archived before, and on a short disk the NEWEST recording was deleted
  unarchived instead of the oldest file (the reviewer's `rv_forget`: 15
  recorded, the folder away for one listing, 0 recorded after). Now:
  - a recorded part not in the folder stays in the record, MISSING: listed in
    its day (`missing` true, 0 bytes, "missing from the folder: put it back -
    it is still part of the recording"); when a file of its name comes back
    with its store and seq it is the recorded part again (a new inode taken,
    fewer segments: K5, replaced); a file of another store or seq under its
    name - one the user put there: the part is forgotten, the file judged on
    its own. New parts never take a recorded part's name;
  - the limits and the disk rule take a missing part in its oldest-first
    place: reached, it is forgotten (nothing to unlink, no bytes freed) and
    the rule goes on - the record stays bounded, oldest first holds; a part
    forgotten that way and put back later is a file a person put there (kept
    by hand) - the limit had let it go;
  - Delete of a missing part (or of its day) forgets it; whatever the program
    removes - the limits, the disk rule, Delete, a part a frequency's Delete
    or a failed step left empty - is forgotten with it;
  - readers: a missing part's segments are read from another file that holds
    them (K4), else the readers of their span are told (a recorded part not in
    the folder); a day with a missing part can't be exported (the error names
    it) unless another file holds every segment of it (a part renamed by hand:
    its rows are read from there); K1 with the newest part missing: a new part;
  - the recovery never waits for a missing part; its numbers still count;
  - what the program forgets is also written to the folder's journal
    (`bearing_archive/.record_forgotten`, "<store>\t<seq>\t<name>" a line;
    past 1 MB it moves to `.record_forgotten.old`, both read): a store put
    back from a backup, whose record still names parts the program removed
    since, forgets them again at its first listing instead of listing them
    missing for good. A folder moved away takes its journal with it. The
    journal is written BEFORE the program removes or forgets a part, and
    nothing is removed or forgotten when it can't be written (a removal
    then fails as any other - the limits wait; Delete says "the archive
    folder's journal (.record_forgotten) cannot be written"): a crash after
    the removal, or a journal that could not be opened, would leave a store
    copy put back listing the part missing for good (the 30-minute run,
    seed 13019 on `0ad8d5b`). A recorded part missing from the folder is
    forgotten when the journal names its store and seq under ANY name (the
    user renamed the part, another copy of the store recorded and removed it
    under that name: seed 14009 on `0558959`);
  - a file of this store the record does not name that can't be read NOW
    (a passing error, not damage) tells the readers of its span to try again
    - it may hold the only copy of rows (kept by hand); before, an export
    started during such an error ended 200 without them (seed 14020 on
    `0558959`). Damaged for good, such a file still stops nothing;
  - a reader never takes a segment of chunks the store never made (all at or
    past its `k_next`) for the store's rows: the store lost while the whole
    folder was away, a fresh one began the lineage again at chunk 1, the
    files came back while that pass's listing failed - before, readers
    skipped the files' rows silently until the next pass counted them; now
    they read them (the store holds no row of such a chunk). The pass's "a
    file back" check keeps what the last complete listing saw while its own
    is cut short (found by the randomized test with the away action, seed
    9524 history 7, on `b583bb1`);
  - A1 (an older copy of the store put back adopts the parts another copy
    made since - seq at or past its `seq_next`) adopts a part only when it
    is the one readable file of its seq and no file of that seq known to the
    store can't be read now: of several (a spare of a part), none - never by
    the name's order as before (the 30-minute run, seed 13008 on `0ad8d5b`:
    the spare `2026-11-24_12.bha` adopted for `_4`, then cut short by the
    user - the recording's readers told); the recovery's "an older copy of
    the recording was found" now also counts the archived chunk ranges the
    store holds in files the record does not name (one range: an interrupted
    rotation; two: an older copy - a spare of a part is the same range);
  - the recovery's chunk-by-chunk copy check (round 8) takes a store minute
    row for a copy when any segment of this store's archives holds that
    minute: a minute's row moves to the chunk of its newest second, so an
    older copy of the store holds an older version of a minute in a chunk
    whose archived segment lacks it (the newer version went with a later
    chunk) - the chunk was taken for "other rows" and renumbered, its seconds
    and DoA rows then in the store and an archive, read twice (seed 13009 on
    `0ad8d5b`). A minute no archive holds still keeps the chunk (kept,
    renumbered, as before);
  - an export running while rows leave the store takes the readers' new plan
    for the files it already has (before: only files new to it were added,
    with their plan; a segment skipped at its start - the store holding the
    rows then - stayed skipped in every file of it, so rows that left the
    store into a segment those files held were read from none: an export of
    200 without them. Found after the A1 change above, seed 9531 history 6:
    three unrecorded files of one part, the store's copy of its chunk
    archived during the export). A file no longer in the plan gives nothing
    more.
  The migration made conservative (above).
- **Known limits** (after round 9; the independent review found the store fit
  to run on a user's recordings - these are left as they are, written down
  for the user and the next developer):
  1. **A seq used again after an older copy of the store is put back.**
     `recover()` sets `seq_next` past the seqs of the files in the folder but
     not past the seqs the journal (`.record_forgotten`) names as removed. So
     after an older store copy is put back and a day is then deleted, new
     parts can take seqs the journal names. If such a part is later moved out
     of the folder and back while the journal is there, it comes back "kept by
     hand": read, nothing lost, but outside the limits for good (the user can
     Delete it when it is no longer wanted). The fix when someone wants it:
     make `seq_next` exceed every seq the journal names for this store.
  2. **A journal that cannot be written** (a read-only archive folder):
     nothing is removed or forgotten, so the archives grow until the disk
     rule acts; the disk rule cannot delete either, and deletes the store's
     unit unarchived instead (the store stays bounded). The status then reads
     "cannot delete the archive X: the archive limits wait", which does not
     name the journal as the cause. What to do: make `bearing_archive/`
     writable again (and `.record_forgotten` in it); the limits catch up at
     the next pass.
  3. **`X-Kraken-Partial` names only the first damaged file** of a read over
     several parts (a day of several parts, a span). The archive list names
     every partly damaged file (`bad_blocks`) - look there for the others.
  4. **P5 "the rotation made no progress"** in the first pass of a converted
     (format 1 / 2) store: seen once in 119 rare-mode histories (seed 16025,
     history 5), not reproduced by the reviewer (legacy rows only, the clock
     3 days and 1 year behind: every pass archived, 18,000 of 18,000 seconds,
     none twice). By reading, a legacy unit always moves `leg_step`, so the
     check can only fail on a stale read. The message shows for one pass,
     nothing is lost, the next pass goes on. Not diagnosed. It reproduces
     every time in the job's randomized test (2026-11-29, on 6cd21b0):
     `BHF_RARE=1 bh5 16025 5 quick` - history 5, its first pass.
  5. **The migration of a store with archives from before round 8** decides
     conservatively and may leave files unrecorded. What the user sees: once,
     the status notice "the archives' record was made: N part(s) recorded, M
     file(s) left out (<why>) - they are read, never written or deleted
     automatically"; the files left out are listed "kept by hand" (or as
     copies) and read as before. Nothing to do; they count against no limit -
     Delete them by hand when they are no longer wanted.
  6. **A legacy step held only by unrecorded files** (2026-11-29, the
     reviewer's note on the fix in 6cd21b0): a legacy step below a recorded
     one is settled from the files that hold it, recorded or not. When a part
     and its spare are both unrecorded (an older copy of the store put back,
     and a spare made of a part archived after it), the store's copies of
     that step go and the rows live in those files; neither is labelled a
     copy - both are listed as kept by hand ("holds recordings the
     recording's own files lack") and are read; deleting both loses that
     step. Rare; the listing's text is the protection.
  - **Not verified**: a Raspberry Pi, real hardware (a KrakenSDR feeding the
    receiver), the MinGW / zig (glibc) / macOS syntax checks, ThreadSanitizer
    on the whole receiver.
- **D2** (round 9, found by the PAGE worker on `f4d20dc`): **a reader that
  skips a block is never silent.** The bug: the archive thread republished
  the list only when a file's name, seq, size, time, identity, `ok` or `err`
  changed - not `bad_blocks` (nor the record's kinds). A rescan right after a
  block was damaged (the file's new identity taken, no bad block known yet)
  made every later listing "the same": the file was never listed partly
  damaged, however often readers skipped the block. Now:
  - the list is republished when any field it shows changes (`bad_blocks`,
    `recorded`, `replaced`, `hand`, `copy_of`, `missing`, the day, ...);
  - a block's second failure with the file unchanged (the count that lists
    it) republishes the list at once and pushes it to every page - after at
    most 2 reads that met the block, whatever the order of listings and reads;
  - the counts are kept in `arch_known` (a line "?<name>\t<bytes>\t<mtime>\t
    <ident>\t<block>:<times>,...") - a file stays listed across starts while
    it is unchanged; changed, it is counted again;
  - every answer that skipped a block says so to its consumer: the
    histogram's flag, an export job's `err`, and the stream
    (`GET bearing_history/export`, File mode's Open) the response header
    `X-Kraken-Partial: some of the archive <name> could not be read (a block
    that does not decode)` (absent when nothing was skipped; the file is
    complete but for that block's rows - the answer starts when the file is,
    so the header is known before the body).

- **Properties, round 4** (2026-11-26, after the review of round 3): the
  randomized test drives the RECEIVER'S OWN code now (`t/fz/bh_fuzz.cpp` in
  the job's scratch includes `bearing_history.cpp`: the worker's `take` /
  `flush` - its chunk logic -, `arch_pass` as the archive thread runs it,
  the drops through the worker, the readers `each_sec` / `each_min` and the
  export job `job_step`), on one thread interleaved at every named point of
  a rotation step: the writer flushes, a reader reads, an export steps
  while a unit is being archived, between the archive's commit and the
  store's delete, while the delete's transaction is open. Failures are
  RETURNED errors too (a VFS that makes store / archive writes, reads or
  syncs fail - SQLITE_FULL, I/O errors) besides crashes; starts from stores
  of format 1 and 2 (legacy rows, some stamped years in the clock's future
  or before 1970), clean restarts, a store moved away (a new one continues
  the archives), starts with archive reads failing, an archive of another
  store in the folder. The properties added (each with a mutant that the
  test catches - "Test history"):
  - R1 the histogram's / lobe's reading sees every stored second exactly
    once at every point (also between an archive's commit and the store's
    delete), every minute at least once and no more often than stored, or
    says that an archive could not be read;
  - R2 a full export (also with `spans=`) has every row present from its
    start to its end exactly once - also rows a rotation moved while it
    ran -, no row twice, none that was never there, and rebuilt rows only
    for seconds of the old format (below); a failure only with a reason (a
    failure injected, an archive deleted meanwhile);
  - P3L legacy rows leave in the pass's order (stamped later than now + 10
    min first, then by time);
  - P10 the newest archive is never deleted while an older one stays; P11
    one deletion takes at most 10 % of the limit (+ a file's fixed pages);
    P12 the retention deletes no more than it must;
  - P13 a disk short for others: no archive deleted for it; never archives
    deleted and the unit deleted too (none archived);
  - P14 archive writes failing: the store stays within 110 % of its limit
    after 3 failing passes;
  - P16 the age limit applies with archives off; P17 the grace holds across
    a restart; P18 another store's archive is never deleted; P19 a new store
    continues this store's archives, whatever a foreign file's seq; P20 a
    start loses nothing (a read error is not "an empty file"); P21 every
    stored row's chunk is listed (else it could never leave).
- **Properties, round 3** (for ANY contents and ANY clock; the randomized test,
  `t/rot_fuzz.cpp` in the job's scratch, drives `rot::pass` / `recover` on
  real SQLite stores and archive folders - histories of 50-2000 flushes of
  1-3 tracks, clocks that jump by hours, days, years and before 1970,
  stores converted from format 2, random limits, the grace, disk shortage, a
  read-only archive folder - with a crash injected at a random one of the
  named points of a rotation (`arch::crash_point`: a block written, the
  archive's commit before / after, a new file before its rename, the store's
  delete before / after its commit), then `recover()` as at the next
  start):
  - P1 no row is both in the store and in an archive (nor twice in the
    archives);
  - P2 no row is in neither unless an allowed deletion removed it, and what
    was deleted is the oldest in recording order (while archives are on: the
    rows present are exactly those after some point; with archives turned
    off the store deletes its oldest while older archives stay - P2b: what
    left the archives is older than what is in them);
  - P3 the newest recorded data never leaves the store while older data is
    in it;
  - P4 bounded: after a pass that could delete, on a disk with room, the
    store is under its limit or holds only the protected newest chunks
    (stated overshoot: the last 600 s recorded - at every frame x 6 VFOs
    ~48 MB, at 1 s x 12 VFOs ~2 MB - as the trim rule's), and the archives
    are within their size and day limits;
  - P5 progress: over the limit with something movable, a pass moves at
    least one unit (or says why: an error, the grace);
  - P6 the newest chunks holding the last 600 s recorded never leave;
  - P7 archives never reordered: in seq order their chunk ranges grow,
    within a file too;
  - P8 nothing is deleted in the grace (but for a full disk);
  - P9 a full disk deletes the oldest data first (archives before the
    store's rows);
  - and progress per step: a unit that takes no chunk stops the pass with
    an error (a mutant that took the newest chunk looped 100,000 times
    without one - caught since).
- **What reads the archives** (seamlessly: the page needs no special case).
  Every reader takes ONLY the segments that have left the store (round 4:
  `Seen`, the store's `k_done` / `leg_step` read with its rows - a segment
  past them is a copy of rows the store still holds: between an archive's
  commit and the store's delete, after a delete that failed, after a crash
  between the two), from a FRESH listing of this store's files (not the
  status' copy, published after a rotation: a file made a moment ago - its
  rows already deleted from the store - is read), and says so when a file
  of the folder can't be read now (flag 2 / an export's error - not
  "nothing there"). The listing (`arch::list_files`, cached by name, size
  and time) keeps only files it read whole: a file whose values (`seq`,
  `store`, `day`, its segments) could not be read is listed not-ok and read
  again at the next listing (round 4: a transient read error was cached
  for good - the file listed with seq 0, an export then read it as another
  file and left its rows out). A file's span is that of its segments with
  rows (times before 1970 are negative: such a file listed t0 = 0 and an
  export's count skipped it):
  - the histogram (`BRG_HIST_Q`) - the store's rows and this store's
    archives' of the span, per second or per minute; the trailer's flags say
    when rows came from archives (1) or an archive could not be read (2). The
    worker answers it (the store's only deleter: the state it reads holds
    for the whole answer). Per minute it inflates only the frame asked for
    (round 4: the minutes' blocks are codec 2 - each frame's histograms
    deflated apart; the full zoom-out of 400 days of one track's minutes,
    noise-like histograms: 3.8 s -> 0.95 s on the x86 test machine, ~4-5 s on
    a Pi 4 estimated from its ~4-5x). A page has at most one question of a
    kind (`BRG_HIST_Q`, `BRG_HIST_AT`) per VFO queued for the worker: a newer
    one replaces a queued older one, which gets no answer (a page that asks
    faster than it is answered no longer grows the worker's queue - its
    flushes and the rotation's deletes waited behind it). Its "north" vote
    reads the archives' seconds when the store has none of the span (round
    4, finding 13: an archived span at a per-minute zoom was labelled as
    from north);
  - the lobe at a time (`BRG_HIST_AT`; `"arch":true`);
  - exports (files and streams) of a span: the store's rows and the
    archives' merged in time order (`Merge`: a block is decoded when the
    merge reaches its first row; at most one block per track open); `&arch=`
    reads one archive (any store's); `&spans=` keeps the rows of the
    timeframes. Round 4 (finding 7): each page of the store is read in one
    read transaction with the store's state; when a rotation step moved rows
    since the last page (`k_done` / `leg_step` moved), the segments that left
    are added to the merge - their rows after the last page's end (those up
    to it came from the store) - and a file made meanwhile joins the list (a
    file is its name AND its seq: a deleted file's name can come again for
    another). Before, rows still ahead of the store's cursor that moved to an
    archive mid-export were in neither source. The seconds REBUILT as rows
    (a history from before the DoA rows existed, format 1) are only those of
    the old format (finding 1): before `recs_since`, rows from before format
    3 (legacy; in an archive: its legacy segments) or of the chunk the
    conversion gave the last 600 s of an older store (`rebuild_k`), with no
    DoA row in their second (in the archive: of the same segment - a unit
    moves a second's rows of every table together). An archive keeps its
    store's `recs_since` / `rebuild_k` (meta), a new store continuing the
    archives takes them. Before, a new store (recs_since = now) rebuilt every
    archived second as a made-up "VFO 0" row next to the real one. An
    export whose listing of a file or its blocks fails (a read error, a
    file deleted meanwhile) fails (500) - it does not leave those rows out;
  - the archives are opened per question and closed (never held: an
    archive can be deleted - on Windows not while open). An append keeps
    its transaction in memory (`cache_spill` off): a reader waits for its
    commit only, not for the whole append (measured: questions during an
    append, at most 0.76 s, none missed a row).
  - `trimmed` now means "nothing before this is stored anywhere": once
    something was deleted (the store with archives off, an archive by its
    limits or by hand, a full disk; meta `lost`), the oldest second of the
    store and of this store's archives, never later than the clock.
- **Listing and managing** (protocol 3, "For the page"): `BRG_ARCH_LIST`
  (every file: day, span, rows, seconds, its tracks, bytes, what it took in
  the store, open, ours, ok; round 4: the request RESCANS the folder - a
  file put there by hand (a backup restored, another receiver's archive),
  removed, replaced or truncated is listed as it is now, without a restart:
  a stat per file, a file opened only when its size, time or identity
  (POSIX inode and status-change time: a copy with the same size and time
  is read again) changed; on the archive thread - between two units of a
  rotation too -, the answer sent to every page by the 200 ms timer; every
  pass also rescans and sends the list when it changed, so the list is the
  set the retention saw; `ver` moves only when the set changed - measured
  in `t/t_rescan.sh`, see the test history), `BRG_ARCH_DELETE:<name>` (on the archive
  thread: never while a rotation writes; refused during a playback),
  `GET /bearing_archive/<name>` (a COPY of the file, made on the archive
  thread - every write of an archive runs there, so the copy is never of a
  file in the middle of an append; between two units of a rotation too, so
  a download waits for one unit, not the whole rotation - measured: 0.13 s,
  136 copies of the file being appended to during a rotation, every one a
  consistent archive; then sent and removed; 503 when 8 wait already, 507
  without room for the copy - round 4, finding 14), the file to keep: an SQLite file
  any tool opens, `tools/bh_archive.py` makes the legacy CSV / SQLite of it
  without this program), `BRG_ARCH_EXPORT:<name>:<fmt>` (the legacy file
  made by the receiver, into `doa_recordings/` - then Download / Replay as
  any recording), `&arch=` (open it as a log in File mode). Delete this
  frequency's history (`BRG_HIST_DELETE`) now deletes it from this store's
  archives too (their blocks of that track; a file left empty goes).
- **Another store's archives**: every archive names its store (meta
  `store`, a random id made with the store). The Live graph and spans read
  only this store's archives (a copied-in file or one of a store that was
  replaced: listed with `ours` false, opened / exported / deleted, never
  mixed into the graph - its track numbers mean other frequencies). A
  store made NEW while archives are there (bearing_history.sqlite deleted)
  continues the store recorded in the folder (`bearing_archive/.store`,
  written at every start - round 4, finding 10: before, the file with the
  highest seq won, so a foreign file copied in took over and this store's
  own archives dropped out of the graph; with no `.store`, the newest file's
  store): its id, its chunk numbers (k_done = the newest archived chunk and
  at least its `rebuild_k`, so `recover()` never takes an archived segment
  for an uncommitted one and no new chunk takes an old number), its tracks
  (imported: the same frequency continues its history across the archives),
  its `recs_since` / `rebuild_k`.
- **Migration and downgrade.** A store of format 1 or 2 is converted in
  place the first time this program opens it: the new columns added
  (`ALTER TABLE ... ADD COLUMN`, NULL in the old rows - no rewrite of the
  data), the `chunks` table, meta `format` 3, a store id; its rows stay where
  they are as legacy rows, except those of its last 600 seconds recorded
  (the trim rule's `recent`) which become the first chunk (protected as
  before). Nothing is deleted or rewritten by the upgrade; the first
  rotation archives the legacy rows day by day. A store of a NEWER format
  (a later program wrote it) is refused by this one: not opened for
  writing, nothing deleted, the status says so. An OLDER program (b31c652)
  opening a format-3 store: its prepared INSERTs name 14 / 7 / 17 columns
  of tables that now have more - the prepare fails, its open() reports
  "cannot open bearing_history.sqlite", it records nothing, trims nothing
  (its trim only runs on an opened store) and exports nothing: safe, no
  corruption (checked: below). Its own archives are invisible to it.

## Archive format (version 1)

An archive (`bearing_archive/<YYYY-MM-DD>[_<n>].bha`) is an SQLite 3 file
(rollback journal, `synchronous=FULL`, `auto_vacuum=INCREMENTAL`) - any
SQLite tool opens it; `tools/bh_archive.py` (Python's standard library only)
writes its legacy rows as the legacy CSV or SQLite log (`info` / `csv` /
`sqlite`), so a kept archive is readable without this program.

- `meta(key, value)`: `format` "kraken_doa bearing archive", `version` 1,
  `about` (a sentence pointing here), `store` (the id of the store that wrote
  it), `seq` (its place in recording order: one more than every archive
  there when it was made), `day` (UTC, YYYY-MM-DD), `created` (ISO time),
  `recs_since` / `rebuild_k` (round 4: its store's - which seconds an export
  rebuilds as rows: "What reads the archives").
- `tracks(id, freq_hz, tid)`, `strs(id, s)`: the store's track ids and
  station IDs its rows name.
- `segs(seg, k0, k1, leg, t0, t1, recs, secs, mins, raw, made)`: one per
  rotation step - the store's chunks k0..k1 (leg 0), or `leg` = the legacy
  step (rows from before format 3); t0 / t1 its first / last second; rows of
  each table; `raw` about the bytes they took in the store.
- `blocks(id, seg, tbl, track, t0, t1, n, codec, data)` + an index on (tbl,
  track, t0): tbl 1 = per-second rows (`secs`), 2 = legacy DoA rows (`recs`),
  3 = per-minute rows (`mins`); the rows of ONE track, t ascending (t0 / t1 the
  first / last row's t: seconds, recs ms), at most 3600 / 4096 / 1440 rows.
- `data` (codec 1): `u8 tbl, u8 1, varint n, varint length` + the zlib
  stream (level 6) of the columns, in this order:
  - an integer column: `u8` 0 (no NULLs) | 1 (a bitmap of the present rows
    follows, LSB first) | 2 (all NULL); then each present value as a zigzag
    varint - raw, or the difference from the previous present value (the
    columns marked "d" below);
  - a REAL column (bit-exact): a bitmap of the rows whose value differs
    bitwise from the row before (the first always set), `u8` 4 (every
    stored value is a float32 exactly) or 8, then the stored values as byte
    planes (all first bytes, then all second bytes ..., little-endian);
  - a 360-value matrix: `u8` predictor (0 none, 1 the bin to the left, 2 the
    same bin of the row before, 3 both: left + (up - up-left)), then n x 360
    residual bytes (value - prediction, mod 256);
  - tbl 1: t d, nf, snr, sq, conf, pk d, flags, lat d, lon d, hdg d, spd d,
    sig, hg d, hc d, hf d, hb (integers; NULL as in the store), then a
    bitmap of the rows with a lobe and the matrix of their lobes;
  - tbl 2: t d, vfo d, dt, freq d, ant d, sid d, hs d (integers), brg, conf,
    pw, lp, lat, lon, hdg, smax (REALs), the matrix of the spectra (the
    SQLite format's u8 blob);
  - tbl 3: t d, nsec, non, nfr, snr, ngps, ncmp, nfix (integers), then for
    hist, hraw, hgps, hcmp, hfix each: a bitmap of the rows that have it and
    its matrix (codec 1 - files of round 3; still read).
- `data` codec 2 (round 4, the minutes - `blocks.codec` says which): `u8 3,
  u8 2, varint n, varint 6`, then six parts, each `varint raw length,
  varint deflated length` + its zlib stream: part 0 = the integer columns
  above + the five presence bitmaps, parts 1-5 = the matrices of hist,
  hraw, hgps, hcmp, hfix. A reader inflates part 0 and the frame it asks
  for (a histogram needs one of five: the full zoom-out ~4x faster).
- Every length and count is checked when read (an archive is a file: a
  damaged block is refused - its rows are missing from that answer, the
  histogram's flag 2 says so - never read as other rows; no row of a
  refused block is kept). Everything sized from a block is checked BEFORE
  anything is allocated (round 4, finding 12): at most 8192 rows
  (`BLOCK_ROWS_MAX`; the writer puts 4096 at most), the inflated length at
  most 700 bytes a row (2000 for the minutes) and at most ~1040 x the
  deflated length; a made-up 260 KB block that claimed 1e6 rows and 256 MB
  made the decoder allocate ~0.5 GB before refusing it (peak RSS 509 MB) -
  now refused at 4 MB; the largest block the checks accept costs ~22 MB. Checked with a
  randomized round trip (`t/codec_rt.cpp`: blocks of 1-600 rows with noise,
  jumping lobes, NULLs, NaN / inf / -0.0, int64 extremes, a byte flipped, a
  block cut short, garbage appended) and on every real store measured (0
  mismatches).
- A row depends on the rows before it only inside its block (differences,
  "up" prediction): a damaged block costs that block (one track, at most an
  hour of seconds / 4096 rows / a day of minutes), nothing else.

## The bearing frames, receiver side (round 3, 2026-11-25)

The user (2026-11-25): "Can we have an option to switch between the raw
bearing, and the heading adjusted bearing on the bearing history graph
(choosing between heading sensor options)?". Until then the store kept ONE
heading per second (the one the receiver used, `hdg` + the flags) and turned
the lobes to north by it: a later choice between heading sources was
impossible.

- **What is kept now** (format 3), per second (`secs`): the lobe as before
  (as recorded: from north by the heading used, relative without one), the
  heading used (`hdg`, flags F_NORTH / F_COMPASS / F_STATIC / F_MANUAL), and what every
  source said at the second's last frame: `hg` the GPS course, `hc` the
  compass heading, `hf` the fixed heading (centideg, NULL = that source had
  nothing), `hb` their bits (1 GPS course present, 2 it passes the heat
  map's gate - >= 2 m/s, turning <= 8 deg/s -, 4 compass present, 8 fixed
  present; NULL = a second from before format 3). Per minute (`mins`): the
  histogram as recorded (`hist`) and the same histogram in the other frames
  - `hraw` relative (whenever the minute had frames), `hgps` / `hcmp` /
  `hfix` from north by that source (only when some frame had it; each
  frame's relative lobe turned by that source's heading of that frame) -
  with `ngps` / `ncmp` / `nfix` the frames that had it. Cost: the minutes
  ~0.2 MB per VFO and day more (a second histogram, the others only where
  a second source exists); the seconds 1-4 bytes.
- **Where the sources come from**: rdf_mapper's sampler (10 Hz) keeps the
  station's track (`Fix`): besides the heading `resolve()` gives (the one
  used: a static location's fixed heading, else gpsd's compass when it
  sends ATT, else the GPS course), now gpsd's GPS course (`track`, valid
  while moving) and compass (`ATT heading`) separately, each interpolated to
  the frame's time like the position. A static location has only its fixed
  heading (gpsd is not read for it, as before).
- **Which north**: the GPS course is from TRUE north (gpsd TPV `track`).
  The compass heading is what gpsd's ATT `heading` reports: a magnetometer
  gives MAGNETIC north unless the device corrects it itself; nothing in the
  suite applies a declination (no `declination` / `magvar` anywhere but the
  ILS plugin's own option for VOR radials) - so north by compass and north
  by GPS course differ by the local declination (plus the compass' mounting
  error). The fixed heading is whatever north the user measured it from.
  The words on the page: "relative bearing" (raw: from the array's front),
  "bearing from north" by a named heading; never "compass bearing" for a
  bearing from north.
- **Where the turning happens**: aggregates in the receiver, single lobes in
  the page.
  - The histogram (`BRG_HIST_Q:...:<frame>`): per second the receiver turns
    each second's lobe (relative = as recorded turned back by `hdg`; by
    source s = relative turned by s's heading; linear between the 1-degree
    bins) before it sums; per minute it takes the minute's histogram of that
    frame. Aggregates can't be turned afterwards (a minute of a turning
    vehicle mixes headings), hence the receiver; the per-minute histograms
    per frame keep long spans as fast as before. Cost (x86, measured
    `t/turn_bench.cpp`): a second's turn 0.95 us (360 interpolations) - the
    longest per-second histogram (33 h, 120,000 seconds, read from the
    archives in ~0.25 s) +~0.11 s in another frame; per minute none (another
    blob); a Pi 4 ~5x.
  - The lobe at a time (`BRG_HIST_AT`), the live frames: one lobe each, sent
    as recorded with every heading of its moment (`hdgs`, the frame's
    trailer); the page turns it (360 values).
  - A second / minute without the chosen frame's heading contributes
    nothing in that frame; the trailer's per-row coverage says how much of a
    row had it, flag 4 that some row lacks it - the page says so instead of
    guessing.
- **Old data** (recorded before format 3): relative and as recorded are
  exact (the lobe turned back by the stored `hdg`: the peak exact to
  0.01 deg, the shape resampled once more); from north by the source that
  was USED is the same as as-recorded (exact); by another source: unknown
  (`hdgs.all` false, coverage 0). Old MINUTES have only the as-recorded
  histogram: at spans of an hour and more (per-minute rows) only "as
  recorded" is available for them (coverage 0 in the other frames - zoom
  in to per-second rows, which are turned).
- **The legacy rows** (`recs`) keep ONE heading as the capture makes it
  (`DOA_value.html`'s fields: the GPS one or the compass one, the other 0):
  the exports stay as the old logger wrote them, to the bit (the reference
  comparison). The other sources of a row's second are in `secs`.

## Data points (job 438fcc9a round 4, 2026-12-17)

Since 2026-12-17 the DoA recording's rows are DATA POINTS: the windows of
each VFO's recorder's gate (*mobile-df.md* *Data points*), not frames at an
interval. The per-frame feed (`bhist::music_frame` and its pacing grid,
Feed 2 above) is gone; rdf_mapper's sampler calls `bhist::point()` with
each window's row (Record on; nothing in a debug playback). The 8081
DOA_value.html line, the web mapper and `capture_doa_records()` are
unchanged (their rows keep "R").
- **The row** is the legacy row, rounded at creation as every format prints
  it (heading 0.1 deg, lat / lon 1e-6, conf 0.01, the spectrum's shift
  `smax` 0.01 dB, dt 0), so the store, the CSV and the SQLite export hold
  the same values. Its spectrum: the mean of the window's frames in dB
  (array frame, every frame of the window), u8 + `smax` in the store. The
  heat map's record is READ BACK from it (`row_q_u8` / `row_q_text` -> `q`
  integer 0.01 dB -> `row_to_lobe` at the row's heading), live and in a
  replay alike.
- **Its facts, `recs.hs`** (= `DoaRecord::row_flags`; `PT_*` in
  `bearing_history.hpp`): bit 0 compass (as an older row's hs), bit 1
  `PT_POINT` (every data point; without it a row is a frame's, from an older
  recording, and replays as it always did), bit 2 `PT_MAP` "a bearing of
  the map" (off: no usable heading, or a stretch that ended before it
  covered its distance because the station stopped or turned, its age, a
  Reset, a station / settings change, a retune, the VFO gone), bits 3-5 the
  heading's source (0 none, 1 GPS course, 2 compass, 3 static location, 4
  typed), bit 6 by time, bits 8-17 the frames in its lobe (> 0: the
  spectrum holds the lobe; capped 1023), bits 18-27 all its frames.
- **A point with no frame in its lobe** (bits 8-17 = 0: a parked
  GPS-course station, a typed heading's station moving, a no-lobe stretch
  between two lobes) has NO usable heading: its heading fields are 0 (not
  north) and its spectrum is in the array frame. Read the flags before the
  heading: the kind bits then name the station's heading source, not a
  heading. The page's replay reads such a row as one without a heading
  (heading and bearing from north NaN, as a legacy row with none; its
  array-frame bearing kept); it is never on the map (bit 2 off: "data
  points not on the map").
- **Exports:** CSV field 14 is `P<row_flags>` for a data point (decimal),
  "R" for a frame's row as before; SQLite `entries.row_flags INTEGER` (NULL
  for a frame's row; an older file gets the column by `ALTER TABLE`;
  `format_version` stays 1). `tools/bh_archive.py` reads both (`point(hs)`
  -> map, kind, mode, frames, all_frames) and writes them back alike.
- **`LOG_INTERVAL:`** is the period of the gate's time mode, 0.1-3600 s
  (default 1; live values are clamped into it, a saved value below 0.1
  loads as 0.1); status `interval_ms` stays. With it `LOG_GATE:` and
  `LOG_GATE_M:` (*mobile-df.md*). Under the old row interval (0.001-60 s)
  what follows in *The DoA recording* about the pacing grid is history.
- **Thinning** (a span streamed with `every` > 1): the gap is `every` x the
  span's mean row spacing ((t1 - t0) / rows), not x the interval. A thinned
  replay drops points, so it is not equal to live (the page says
  "thinned").
- **Rows that arrive late (A4).** A data point's time is the mean of its
  frames, so it is stored up to its window's length after that time (90 s
  at most by distance, the period by time). What depends on time order:
  - the store's readers, rotation and trim go by chunk (recording order),
    not by row time: a late row is read, rotated and trimmed with its
    chunk; `trimmed` = the oldest row time left (MIN(t)) - nothing to fix;
  - the archives' day files are named by the chunk's day: a row up to 90 s
    late across midnight lands in the next day's file (its time is right);
  - an export or a replay "up to now" does not hold the window still open
    (it is a row only when it closes);
  - a legacy `LOG_START` / `LOG_STOP` session takes the rows stored while
    it runs (by sequence): its file can hold a row with a time before its
    start, and the window open at `LOG_STOP` goes into no session file
    (the store has it).
- **The Android app** with `P<n>` in field 14 / `row_flags`: not known
  (not tested).

## The DoA recording: rows, exports, the legacy session

(Until 2026-12-17; the rows are data points since - *Data points* above.
The exports, the legacy session and the status below still hold.)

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
  - A span the limits deleted: `trimmed` (since round 3: nothing before it in
    the store or the archives) - an export with no rows whose span ends
    before it says "no longer stored: the limits deleted the history before
    <time>" (HTTP 410); a span reaching into it gives the rows still there
    (`first` = the first row's second). A span the store rotated out is read
    from the archives (round 3): no 410 for it.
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
  `BRG_HIST_DELETE:<vfo|-1|T<track>>`, `BRG_HIST_EXPORT:<t0>:<t1>:<track|-1>:<csv|sqlite>:<name>`,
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
  Unchanged by the 2026-11-22 rework. Since 2026-12-04 `<vfo>` may be
  `T<track>` and `BRG_HIST_TRACKS:<req>` lists the tracks ("Earlier
  frequencies" below).
- Round 3 (protocol 3): `BRG_ARCH_MB:`, `BRG_ARCH_DAYS:` (persisted, in the
  schema after BRG_HIST_MB:), `BRG_ARCH_LIST`, `BRG_ARCH_DELETE:`,
  `BRG_ARCH_EXPORT:` (query commands: not echoed, not saved - answered by
  `{"brg_arch":..}` and the status' `arch.last`), the `<frame>` field of
  `BRG_HIST_Q` / `BRG_HIST_AT`, the route `GET /bearing_archive/<name>` and
  the export route's `arch=` / `spans=` - "For the page", Protocol 3.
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
  `interval_ms` (`LOG_INTERVAL:<s>`, 0.001-60; a live 0 or less: 0.001 - since 2026-12-17 the data points'
  period, 0.1-3600, with `gate` = `{mode, m, s, eff, why}`: *Data points*), `bytes` used of `mb` MB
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
  A block of an archive that did not decode is skipped (its rows are not in
  the file): the answer then carries `X-Kraken-Partial: some of the archive
  <name> could not be read (a block that does not decode)` (round 9, D2).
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

### Protocol 3 (2026-11-25): archives, rotation, the bearing frames

What a receiver with archives (round 3 of the Bearings window) adds. Detect
it by `brg_hist.v >= 3`; a receiver at `b31c652` has no `v` (and `interval_ms`
-> protocol 2: everything above, nothing below). Times are epoch seconds of
the receiver's clock (`now`), bearings degrees clockwise.

**The words.** A *relative bearing* (frame `raw`) is the bearing from the
array's front (its reference direction: ANT0 of a UCA, the broadside of a
ULA), clockwise, as the antennas measured it - 0 front, 90 right, 180 back,
270 left. A *bearing from north* is the relative bearing + a heading. The
headings by name: the **GPS course** (gpsd TPV `track`: the direction of
travel over the ground, from TRUE north - it exists only while moving and
is reliable only above ~2 m/s), the **compass heading** (gpsd ATT `heading`:
a magnetometer's reading - MAGNETIC north unless the device itself corrects
it; nothing in the suite applies a declination: no `declination` / `magvar`
anywhere but the ILS plugin's own VOR option), the **fixed heading** (the
Station Information's typed heading of a static location - whatever north
the user measured it from). *As recorded* = what the receiver used for each
second (the station's resolve(): a static location -> the fixed heading;
GPS -> the compass if gpsd has one, else the GPS course; none -> the array
frame, i.e. the relative bearing).

**(d) Status** `{"brg_hist":{...}}` - every field of protocol 2, plus:
- `v`: 3.
- `trimmed`: from now on "nothing before this second is stored ANYWHERE" -
  neither in the store nor in an archive (0: no claim: nothing was ever
  deleted). An export / histogram before it finds nothing (410 as before).
- `oldest`, `bytes`, `mb`, `file`: the store's own, as before (the store
  holds the newest data; the archives the older).
- `arch`: `{mb, days, bytes, files, oldest, newest, ver, busy, pct, grace,
  err, bad, notice, last}` -
  `mb` the archives' size limit (`BRG_ARCH_MB`; 0 = archives off: the oldest
  data is deleted when the store is full, as before), `days` the age limit
  (`BRG_ARCH_DAYS`: keep the archives of the newest N DAYS RECORDED - day
  files counted newest first by their day, no clock involved; 0 = none),
  `bytes` / `files` what the archive folder holds now (every archive file,
  this store's or not), `oldest` / `newest` the first / last second in this
  store's archives (0 = none), `ver` (a number that changes whenever the
  list changes - round 4: only then, also for a file changed by hand and
  seen by a pass or a `BRG_ARCH_LIST`: ask `BRG_ARCH_LIST` then), `busy` ("" | "rotating" |
  "deleting"), `pct` (of the running step, 0-100), `grace`
  (0, or when a page's new limits apply - round 5: after 10 min of the
  receiver RUNNING since the last change, counted across restarts; until then
  the limits applied before stay in force, their deletions happen; the value
  is now + the running time still due, so it moves while the receiver is off;
  the page can say "the new limit applies at hh:mm"), `err` (the last rotation / archive
  error, "" = fine; the texts, round 4: "the disk is nearly full: the
  oldest recording is deleted, not archived" (the disk can't take the
  archive and deleting this store's archives can't make the room - was "the
  disk is full: the oldest recording was deleted, not archived"), "cannot
  write the archive: <why>" (the rows stay in the store), "cannot write the
  archive (<why>): the oldest recording is deleted, not archived" (writes
  failing for 3 passes or the store 10 % over its limit), "cannot delete
  from the store: <why>", "cannot read the store: <why>", "cannot read the
  store's size: <why>", "cannot read the store's state: <why>" (`<why>` is
  SQLite's message of the read that failed, e.g. "disk I/O error"), "cannot
  repair the archives after a failed delete"; round 5: "cannot list the
  archive folder now: the rotation waits" / "...: the archive limits wait",
  "an archive could not be read now: the rotation waits" / "...: the archive
  limits wait" (a file of this store failing with a passing error: for at
  most 3 passes - was "an archive could not be read: the archive limits
  wait", for ever; damage stops nothing now), "cannot delete the archive
  <name>: the archive limits wait"; round 6: "the recovery is incomplete
  (the archive <name> could not be read now (<why>)): the rotation waits"
  (nothing archived or deleted until it completes - at most 3 passes) and
  "the disk is nearly full" cases now take download copies back first;
  round 9: `missing` `{files}` - recorded parts not in the folder (no bytes;
  not in `files`, which counts the folder's files);
  round 8: `limited`, `hand`, `copies`, `other`, `unreadable` - each `{bytes,
  files}`: the files the record names (what the limits count), this store's
  files the program did not record (outside the limits), copies, other
  stores' files, files that can't be read; their bytes add up to `bytes`
  (e.g. "archives 812 MB of 1000 MB - 2 files kept by hand, 95 MB"); new
  `err` texts: "cannot write the archive: the archive <name> was changed while
  the unit was written: the unit stays in the store";
  round 7: "the recovery is incomplete (<why>): the rotation goes on without
  it" (it failed for 3 passes in a row; tried again every pass), <why> can be
  "cannot read the segments of <file> (a block that does not decode)", "cannot
  read the store's state: <error>", a write error, a full disk; when no pass error is shown, a file that
  can't be read for good: "<name> cannot be read (<why>): delete or replace
  it" (+ " (and N more)"); a page shows the text as it is), `bad` (round 5:
  every file the listing can't read, from the moment a listing sees it - a
  rescan or a pass: `[{name, text, damaged}]`, text "<name> cannot be read
  (<why>): delete or replace it" (damaged: not a database, cut short,
  malformed, empty, another format, or a passing error that lasted 3 passes)
  or "<name> could not be read now (<why>): try again", round 6: or "<name>
  written by a newer version of this program (<why>): kept, not read" - an
  archive of a newer version, `damaged` true and `newer` true - also in the
  archive list's entry: a page offers no "delete or
  replace" advice for it), `notice` (round 5:
  "" or, once a run - round 6: also from a pass's recovery -, "an older copy of the recording was found: n archived
  part(s) it still held were removed from it, m part(s) only the archives
  hold are kept - no row was lost"), `last` `{id, cmd, ok, msg}` = the answer to the newest
  `BRG_ARCH_*` command (refusals come here: the page's own command never
  gets a reply of its own).
- `hdg`: the headings now `{used, gps, gps_ok, compass, fixed}` - `used`
  "gps" | "compass" | "fixed" | "none", the others degrees or null (`gps_ok`:
  moving at >= 2 m/s now; the per-second `hdgs.gps_ok` also checks the turn
  rate, <= 8 deg/s, the heat map's gate).
  For the frame choice: offer a source that exists.

**(e) Commands** (text; a refused `BRG_ARCH_MB` / `BRG_ARCH_DAYS` leaves the
status' value as it was - the receiver logs the reason; `BRG_ARCH_DELETE` /
`BRG_ARCH_EXPORT` answer in `arch.last`, refusals too):

| Command | What |
|---|---|
| `BRG_ARCH_MB:<MB>` | Archive size limit, 0 (off) or 20-1000000, default 1000, persisted (replayed after `BRG_HIST_MB`). Lowering it deletes the oldest archives - 10 min after the last limit change (`arch.grace`). |
| `BRG_ARCH_DAYS:<n>` | Keep the newest n days recorded, 0 (no day limit, default) or 1-36500, persisted; the same grace. |
| `BRG_ARCH_LIST` | `{"brg_arch":{ver, dir, files:[...]}}` to every page (below); round 4: the folder rescanned first (files added, removed, replaced by hand listed as they are; the answer within ~200 ms, after the current rotation unit). |
| `BRG_ARCH_DELETE:<name>` | Delete one archive file (`arch.last`; refused: an unknown name, during a playback, while a rotation writes that file; round 4: "busy: try again" when 32 of the archive thread's jobs wait). |
| `BRG_ARCH_DELETE:<day>@<store>` | Round 4: delete a whole DAY of one store - every part (`days[].ref`), all or nothing: refused, nothing deleted, when a part of that day can't be read - a file of this store that was readable (round 5: a file never readable, junk named for the day, is no part of it) ("a part of the day can't be read: the archive <file> cannot be read (<why>): delete or replace it (nothing deleted)", "... could not be read now (<why>): try again ..."), for an unknown day ("no such archive day: ... (nothing deleted)"), round 6: while a part is read by this receiver's own export or copied for a download ("<file> is being read by an export or a download - try again when it has finished (nothing deleted)"), during a playback, "busy: try again"; on the archive thread, so never while a rotation writes one of its parts (it waits for that step). The parts go oldest first; a file the system refuses to remove stops it ("cannot delete <file>: <why> (k of n parts deleted)" - the newest parts stay). Done: "<day>@<store> deleted (n parts)". |
| `BRG_ARCH_EXPORT:<name>:<csv\|sqlite>[:<file>]` | Make a legacy file of one archive's rows in `doa_recordings/` (default `<day>.csv` / `.sqlite`, a NEW name) - the same machinery and status as `BRG_HIST_EXPORT` (`brg_hist.export`; then the file is an ordinary recording: Download, Replay, Delete). |
| `BRG_ARCH_EXPORT:<day>@<store>:<csv\|sqlite>[:<file>]` | Round 4: the same for a whole day of one store - every part read together, each row once, in recording order (default name `<day>_<first 8 of the store id>.csv` / `.sqlite`; refused: "no such archive day"). |
| `BRG_HIST_DELETE:<vfo\|-1>` | As before, and now also that frequency's (or every) part of this store's archives. |

`{"brg_arch":{"ver":7,"dir":"bearing_archive","files":[{"name":"2026-11-24.bha",
"day":"2026-11-24","seq":3,"t0":1795478400,"t1":1795564799,"bytes":4718592,
"rows":86391,"secs":86400,"raw":21495808,"tracks":[{"track":2,"mhz":433.05,
"tid":"","rows":86391,"secs":86400}],"open":false,"ours":true,"ok":true,
"err":"","store":"2180dafece6e1e20","dayref":"2026-11-24@2180dafece6e1e20","part":1,
"parts":1}],"days":[{"ref":"2026-11-24@2180dafece6e1e20","store":"2180dafece6e1e20",
"day":"2026-11-24","ours":true,"open":false,"parts":1,"files":["2026-11-24.bha"],
"t0":1795478400,"t1":1795564799,"bytes":4718592,"rows":86391,"secs":86400,
"raw":21495808}]}}` - newest first (`seq` = the order the receiver archived them:
recording order). `day` = the UTC day of the data (a day's data that took
several rotation steps is ONE file while it is under 4 % of the archive
limit - round 4; then `_2`, `_3` ...; also after the clock jumped back into
a day already archived),
`t0` / `t1` its first / last second (as recorded: after a clock jump they
can lie outside `day`), `rows` legacy rows, `secs` per-second rows, `raw`
what it took in the store (compression = raw / bytes), `open` = the newest
(rotations may still add to it today), `ours` = written by this store (its
data reaches the Live graph and spans; another store's archive - a copied
file, a store deleted and made again - is only listed, opened and
exported), `ok` false + `err` = damaged (not readable: listed so it can be
deleted). Round 5: such a file's `err` is "cannot be read (<why>): delete or
replace it" or "could not be read now (<why>): try again", `damaged` true /
false; its `store`, `day`, `seq`, `t0`, `t1` are its last known ones when it
was readable before (else "", "", 0); `dayref` "", `part` / `parts` 0 - it is
in no day (`days`); its bytes don't count against the limits (as another
store's files); it is never deleted automatically; `BRG_ARCH_DELETE:<name>`
deletes it.

A DAY as a whole (round 4): with the file cap a day is often several files
(at the default 1000 MB a file stops at 40 MB; 4 VFOs at 1 s are ~50 MB a
day; at a 20 MB limit a day is dozens of files). A day is the files of ONE
store with that `day` label - two stores' files of the same day (another
receiver's archive copied in) are two days, never mixed. Each readable file
carries `store` (the id of the store that wrote it), `dayref`
(`<day>@<store>`, the day's reference), `part` (1, 2, ... in recording
order = `seq` order) and `parts` (how many); a file that can't be read has
`store` "", `dayref` "", `part` / `parts` 0 (it is in no day). Round 7: a
COPY of a file (the same store and seq: a spare copy, a backup put back
beside it) is listed `ok` true, `store` "", `dayref` "", `copy_of` "<the
file's name>", `err` "a copy of <name>: not counted" - in no day, counted by
no limit, read by no reader (an export of it by `arch=<name>` still reads
it), never deleted automatically while the file it copies is there (when
that file goes, the copy is the file at the next listing: an ordinary
entry); Delete works. Round 8 (the record decides - no name's form, name
order or readability): `recorded` true on a file the record names (the
recording's own: the limits count and delete only these); a COPY is a file
every segment of which a readable recorded file holds - `copy_of` the
recorded file's name, `err` "a copy of <name>: not counted" or, with other
contents (a track deleted since, rows settled), `copy_diff` true and "a copy
of <name> from before it changed: not counted" - whatever its name, also
`<day>_10.bha`; a file of this store with segments the recorded files lack
(a renamed part, a spare whose file has gone or is replaced, unreadable)
is in its day, read, `hand` true, `err` "holds recordings the recording's
own files lack: kept, read - outside the limits" - never deleted
automatically, not counted against `BRG_ARCH_MB`, not offered as safe to
delete; one with no segments: "holds no recordings: not counted"; a
recorded file replaced under its name: `replaced` (the number of recorded
segments it lacks), `err` "replaced: N recorded part(s) of it are not in this
file - not readable: put the right file back if you have it"; a readable
file with blocks that do not decode: `bad_blocks` N, `err` "partly damaged: N
block(s) cannot be read - keep it; replace it from a backup if you have one"
(the rest of it is read; an export that met one ends `done` with that text in
`err`; a stream answer carries it in `X-Kraken-Partial`; listed after at most
2 reads that met the block - the list is then pushed to every page unasked -
and kept across starts while the file is unchanged: D2). Round 9: a recorded part missing from the folder is listed - `ok`
false, `missing` true, `recorded` true, `bytes` 0, in its day (`dayref`,
`part` / `parts` count it), `err` "missing from the folder: put it back - it
is still part of the recording"; Delete of it (or of its day) forgets it
("<name> (missing from the folder) forgotten"); it is also in `arch.bad`
with `missing` true. A file of this store the record does not name that can't be read
stops nothing (no "the rotation waits", no reader flagged - what matters of
it, a recorded segment only it held, is flagged as the record's). `days`
(newest first) sums each day: `ref`, `store`, `day`, `ours`, `open` (it
holds the newest file of this store: rotations may still add a part),
`parts`, `files` (names, part 1 first), `t0` / `t1` (the span of its parts
with rows), `bytes`, `rows`, `secs`, `raw` (sums). Every action takes the
day: `&arch=<day>@<store>` opens it (every part read together: each row
once, in recording order; the row cap and `max=` thinning apply to the day
as a whole), `BRG_ARCH_EXPORT:<day>@<store>:<fmt>` makes its legacy file,
`BRG_ARCH_DELETE:<day>@<store>` deletes it (all or nothing, above); a
single file's name keeps working everywhere. Download stays per file (a
consistent copy each). Outside the program a day's parts are read together
by `tools/bh_archive.py csv|sqlite|info -o <out> --day <day> --of <store>
<folder or files>` (several files merged in time order; it refuses files of
two stores without `--of`).

**(f) Routes**
- `GET /bearing_archive/<name>`: the archive file (an SQLite file of
  compressed blocks - the format below; `tools/bh_archive.py` turns it into
  a legacy CSV / SQLite without this program). Host / Origin checks, the
  token as `/recordings/` (`X-Kraken-Token`); no `X-Kraken-Export` needed
  (a plain file). Round 4: the answer is a consistent COPY made on the
  archive thread (the receiver's only writer of archives) - also of the
  newest file while a rotation appends to it; it starts after at most one
  rotation step (~0.1-1 s; longer for a file of hundreds of MB: the copy's
  time). New answers: 503 "busy: other archive downloads are being
  prepared" (8 waiting), 507 (no room for the copy), 404 (deleted meanwhile).
  Round 6: a download being sent can be ENDED by the receiver (the disk
  became short: the copies are taken back first) - the connection is closed
  before the body's end (Content-Length not reached); a page or a client
  takes that as a failed download, never as a complete file. A copy being
  made then answers 503 "busy: the archive was being changed - try again";
  so does one waiting when the receiver stops.
- `GET /bearing_history/export?...` as before, plus two optional parameters:
  `&arch=<name>` - only that archive's rows (File mode: open an archive as a
  log - `t0=0&t1=4102444800&track=-1` takes all of it; `max=` thins as
  before; an archive of another store too); round 4: `&arch=<day>@<store>`
  - a whole day of one store, every part (404 "no such archive day: ...";
  500 "a part of the day can't be read: <file> (<why>)" when a file named
  for that day can't be read - the day is not given without it); `&spans=<a>-<b>,<a>-<b>` (<= 64
  spans, epoch s, decimals allowed) - only the rows inside these timeframes
  (the selection's rows for the heat map, R4: ONE request for every selected
  timeframe; `t0` / `t1` still bound it). Without `arch` a span reads the
  store AND this store's archives (a span the store rotated out is still
  exported - no 410 until it is past `trimmed`).

**(g) Per page (transport level, as before)**
- Round 4: ONE question of a kind (`BRG_HIST_Q`, `BRG_HIST_AT`) per page and
  VFO waits for the receiver at a time: a newer one from the same page for
  the same VFO REPLACES one still waiting (not yet started), and the
  replaced one gets NO answer (the one being answered is answered). A page
  should not send a new question while one is pending (the newest answer
  carries its `req`); one that does gets the newest answered.
- `BRG_HIST_Q:<req>:<vfo>:<t0>:<t1>:<rows>[:<frame>]` - frame 0 as recorded
  (the default; protocol 2), 1 relative, 2 GPS course, 3 compass, 4 fixed.
  The answer (binary type 12 sub 1) is unchanged up to the marginal; then a
  trailer: `u32 0x33544852` ("RHT3"), `u32 frame` (as applied), `u32 flags`
  (1 = some rows came from archives, 2 = an archive of the span could not
  be read - those rows are missing; round 4: also when a file of the folder
  can't be read now, or the store's state can't - 4 = some rows lack the
  frame's heading),
  `f64 arch_t1` (the newest second of this store's archives; 0 none: rows
  at or before it may be archived), `f64 trimmed`, then `rows` x u8 `cov`
  (the share of the row's seconds with frames that had the frame's heading,
  255 = all; rows without frames 0). The cells of a row are in the asked
  frame: the receiver turns every second (and every minute: the minutes
  store a histogram per frame) - aggregates can't be turned afterwards. A
  receiver at `b31c652` ignores the 7th field (its `stoi` stops at the
  colon) and sends no trailer: then the cells are as recorded.
- `BRG_HIST_AT:<req>:<vfo>:<t0>:<t1>:<bearing|-1>[:<frame>]` - the bearing in
  that frame. The answer adds `"arch":true|false` (the second came from an
  archive) and `"hdgs":{"used":"gps|compass|fixed|none","gps":deg|null,
  "gps_ok":bool,"compass":deg|null,"fixed":deg|null,"all":bool}` (`all`
  false: a second recorded before protocol 3 - only the heading used is
  known, the other sources are null because they were not recorded). The
  `lobe` and `peak` stay as recorded; the page turns them: relative = as
  recorded - `hdg` (no `hdg`: they are relative already), by source s =
  relative + `hdgs[s]` - for the 360-value lobe: relative[r] = recorded[(r +
  hdg) mod 360], by s[k] = relative[(k - hdgs[s]) mod 360] (linear between
  bins for a fractional heading: the receiver's own turning).
- `BRG_HIST_LIVE` frames (sub 2): unchanged up to the lobe (byte 424), then
  `f32 gps` (NaN = none), `f32 compass`, `f32 fixed`, `u32 hflags` (1 GPS
  course present, 2 it passes the gate, 4 compass present, 8 fixed present):
  the page turns each frame's lobe for the chosen frame.

**(h) Compatibility.** An older page (b31c652) with this receiver: it
ignores `v`, `arch`, `hdg`, `brg_arch`, the trailers and the new JSON keys;
its Replay / export spans now also reach archived data; its sidebar shows
the store as before. This page with a `b31c652` receiver: no `v` - offer no
frame but "as recorded" (and say why), no archives, send no `BRG_ARCH_*`
(they would be echoed as unknown commands, harmless), no `arch=` / `spans=`
(ignored there: the whole span would come - filter the rows in the page if
you must use spans against it).

### Earlier frequencies (2026-12-04)

A frequency's history stays in the store (and its archives) after every VFO
has left it. The Bearings window (Live, coherent mode) lets the user pick
such an "earlier frequency" and use it like a VFO's history.

(2026-12-15, timeline round 2: the VFO select and its "Earlier frequencies"
group are GONE. An earlier frequency is now a block of a lane - the
"Earlier" lane, or a decimator's lane with the receiver's lanes - chosen by
a press on it, or the frequency filter; see "Lanes (round 2, L2-L4)" under
"The window as a timeline". The pick `bhUi.tk`, its view, its End, its
moment, Export and Delete below are unchanged; what this paragraph says of
the select is history.)

**Behaviour.** The VFO select keeps its VFO entries first, as before; then an
`<optgroup label="Earlier frequencies">` lists every listed track with no
VFO on it, by frequency, labelled `433.0500 MHz · 14:02` (when it was last
recorded; with the date when not today). Picking one shows its history at
once: the view ends at the track's last recorded second (`last + 1`) with
the user's span, Now reads End and is lit while the view is there (it goes
back to that end, never live). The live plot's place says
`<MHz> · not recorded now` and `No VFO on it` (`Nothing recorded then` for a
moment without a stored second; why there are no live bearings is in the
caption's title) and draws there the moment pointed at or clicked (its lobe,
a small polar; `bhTkLive`) - no VFO's DoA display shows it. With its IDs
list under it and the window not maximised that place is one line ("Not
recorded now · no VFO on it", `.tkq`, 22 px) until a moment is kept (a
click): the list gets the room (fix round 3, N5: at 1600 x 1000 2.5 of 6
rows showed under a 140 px placeholder); a hover does not grow it, so the
list never jumps with the pointer. Scrub, click,
zoom, drag, the frame, Replay (`History <MHz> MHz`), Export (`#dr-x-vfo`
lists it, `<MHz> MHz (earlier)`) and Delete (the Recording popover: "Delete
433.0500 MHz's history") work on it. The closed select is widened to show
the pick's frequency with its unit (at most 170 px; the phone layout keeps
one line).

The pick is `bhUi.tk = {id, mhz, t1, last}` (remembered with the window's
other choices): the track, its frequency, the end of its view - its own -
and its last recorded second while no VFO was on it (its End); the VFO
choice's view (`bhUi.live` / `t1`) is kept for when that comes back and is
read only through `bhLive()` / `bhRange()` (the caption's "– now" too).
`bhVfo()` then returns the string `'T<track>'`, which the wire forms take as
they are. A record from before the frequency was kept (`trk` alone) is
dropped: the VFO choice, live.

**Wire additions** (old forms unchanged):
- status `brg_hist.tracks_ver` (u32, random start): changes whenever the
  list below would - an entry added or gone, a VFO onto / off a track, an
  earlier frequency's frequency / first / last; not for a watched track's
  growing `last` (no change every second). Its presence is the capability.
- `BRG_HIST_TRACKS:<req>` (per page) ->
  `{"brg_hist_tracks":{"req":R,"ver":V,"ready":true,"tracks":[{"track":3,"mhz":100.100000,"first":1796300672,"last":1796301688,"vfo":-1}, ...]}}`
  (`vfo` the VFO on it now, -1 none; `ver` equals the status' `tracks_ver`
  of the same moment). The answer is made on the uWS loop from the cached
  list (no store read). The page fetches it only while it needs it (the
  window shown in Live mode in coherent mode, the Export popover open, or a
  remembered pick waiting for it) and `tracks_ver` differs from the `ver`
  it holds: at once when the need starts or a pick waits, otherwise at most
  once per 3 s (`BH_TK_GAP`; a trailing timer fetches the newest version in
  the end); an unanswered question is asked again after 5 s.
- `BRG_HIST_Q:<req>:T<track>:<t0>:<t1>:<rows>[:<frame>]` and
  `BRG_HIST_AT:<req>:T<track>:<t0>:<t1>:<bearing|-1>[:<frame>]`: that
  track's history. The binary header's `vfo` is -1 and `track` the one
  asked; `brg_hist_at` gains `"track"` (every answer: the track read).
  `T` + decimal digits, > 0, nothing else (`T0`, `T-3`, `T 2`, `T5x`, `t5`
  are dropped, no answer). Questions by track share ONE place in the
  per-page queue (slot 16, beside the 16 VFOs'): at most one waiting
  `BRG_HIST_Q` and one `BRG_HIST_AT` by track per page, a newer replacing
  the waiting one - the queue's bound grows from 2 x 16 to 2 x 17.
- `BRG_HIST_DELETE:T<track>`: delete that track's rows in the store and in
  this store's archives (as a VFO's delete; the archive files left empty
  go). Refused (logged "Rejected control message", nothing done) during a
  playback, for a malformed track - anything but `T` and 1-19 digits that
  fit an int64 is refused as `BRG_HIST_DELETE:T<track>`, a 20-digit or
  out-of-range number included - and for a track the store does not know
  ("no such frequency's history (track N)").
- Query commands: none of these is echoed, saved or replayed; nothing new
  is persisted. The AI assistant's tools are unchanged (they use VFO
  numbers).

**What is listed (the receiver, `tk_build_locked`).** Track `id` is listed
iff its `tid` is "" (talker tracks are not) and it has DATA: (1) a row in
the store - `st_has`, the set of tracks with minutes in the store, kept by
the worker (every flush adds the tracks of the seconds / minutes it wrote)
and rebuilt by a scan (`store_scan`: `SELECT DISTINCT track FROM mins` on
the archive thread's read-only connection, at start and after every
rotation pass that archived or deleted; changes made meanwhile are
replayed onto its result: tracks written added, tracks deleted removed,
the worker's open minutes added) - or (2) seconds or minutes in an archive
file of THIS store (`files[]` with `ok`, not `missing`, `store` = ours,
`TrackInfo.secs > 0 || mins > 0`; copies of the store counted as the
readers count them). The minutes suffice for (1): every watched second
makes its minute, written at or after its seconds' chunk, so a track with
seconds in the store has a minute there or still open in the worker. A
track with only legacy `recs` rows (a format-2 store's DoA rows, no
seconds) is not listed: the graph has nothing to show for it. Order:
frequency ascending, then track id. `first` / `last` are `tracks.first_s /
last_s` (as recorded; a rotation does not move them). Until the first scan
after a start has finished, `ready` is false and the list empty; a failed
scan keeps the previous set (one stderr line, at most every 10 min) and is
retried. Without the archive thread's read connection (it failed to open)
the scan still runs and fails at once - said at most once every 10 min
("no read connection to the store"), the list stays not ready and pages show
the VFO choice (below).
A stop while a scan waits for the worker is not a fault: nothing is said.

**Invariants** (tested, below):
- the list equals the model: tracks with tid "" and seconds / minutes in
  the store or this store's archives, by (frequency, id); `vfo` = the VFO
  whose track it is now;
- `tracks_ver` moves exactly when the list (with the rule above for
  watched tracks' `first` / `last`) or `ready` changes; an answer's `ver`
  is the status' of that moment;
- not ready -> empty list;
- a VFO claims the nearest free track within CLAIM_HZ (5 kHz) - free = no
  VFO, tid "" - a tie to the higher id; it keeps its track within
  RETUNE_HZ (10 kHz); a new track gets max id + 1;
- the page: the view of an earlier frequency ends at `last + 1`, never
  past now, never live; a pick that is gone from a READY list (deleted,
  rotated out) or a receiver without `tracks_ver` falls back to the VFO
  choice (`bhUi.tk` null, no error);
- a VFO of this page is on a track only on evidence of NOW (one function,
  `bhTkOwner`, for the group and the takeover): the receiver names it for
  the track (its status entry, at the track's frequency within 50 Hz, or
  the list entry's `vfo`) AND the page's own VFO of that number is tuned
  (`decimatorInfo`: the centre + its offset - the true RF the receiver's
  `watch()` takes, also with the Wideband variant) within RETUNE_HZ (10 kHz)
  of the track's frequency; a VFO whose frequency the page does not know
  owns nothing. The status' `vfos[]` is a VFO number's current OR LAST
  track - the receiver keeps a removed VFO's entry for ever and a new VFO
  gets the smallest free number - so a number alone is no evidence: a
  removed VFO's frequency is an earlier one; a VFO added with its number
  elsewhere takes nothing; a VFO with DoA off on its frequency still owns
  its track; calibration or a mode change (every `live` false, the list's
  owners -1 a while) moves nothing. A listed track is in the group iff no
  VFO of this page is on it;
- the takeover: when a VFO gets onto the picked track (it claimed it: tuned
  within 5 kHz) it becomes the selection at once and the same history
  continues; if the pick's view was at its End (`tk.t1 >= tk.last + 0.5`;
  `tk.last` is remembered with the pick, so this holds after a reload too -
  the status may name the owner before any list) the view follows the
  present (live, Now lit); if the user had moved back in time, the view
  stays where it was (Now unlit; Now / End then goes live). A VFO retuned
  away from its track behaves as before (its new track);
- the pick's identity is its track AND its frequency: a listed track with
  that id more than 1 Hz off (another store's track) falls back exactly as a
  missing one;
- outside coherent mode, and before the first status that says whether the
  receiver has the list, the window equals the one without this feature:
  the select on the VFO, no group, the store line and Delete of the VFO -
  the pick stays remembered and comes back in coherent mode (no question is
  asked before that first status, about a second: the only difference, on
  the wire);
- one "pending" state (`bhTkPending`): a pick in coherent mode before the
  first status, or on a receiver with the list while the list is not known
  (not yet fetched on this connection, or not ready). While pending the
  histogram question is only marked (`bhQWait`, nothing asked, no live
  subscription; the group shows the pick by its MHz); once the list is
  known it is asked (`bhTkKick`) - also after a reconnect, where the
  question out on the old socket is forgotten. A pick pending more than
  15 s (`BH_TK_WAIT`) after a status with the capability is shown as the
  VFO choice (still remembered); a ready list resolves it then. A receiver
  whose list never gets ready (no read connection) therefore shows the
  VFO choice 15 s after every reconnect or page load. `bhTkKick` acts only
  when a question waited: a page that never picked does per status what it
  did before the feature (2 side-panel renders, 2 draws with the window
  open, as main's);
- the side panel's cost per status, moment or wheel step does not depend on
  the list's length: the group's HTML is built only when its inputs change
  (the list's version and readiness, the page's VFOs and which tracks they
  hold, the calendar day, the clock offset, the pick) and the select's DOM
  is touched only when what it shows changed (the same list answered again:
  the same option nodes - an open list stays open). Titles set by the
  feature are compared with `tipText()` (the page's tooltip adopts them);
- the moment's lobe drawn in the live plot's place, its peak line and the
  graph's bin of the same row are at the same bearing in every frame, with
  and without a heading: a stored moment's lobe is already turned to the
  frame (bin = bearing); a replay row's spectrum (array index j,
  counter-clockwise from the front) is at bearing `R - j`, R the row's
  heading in the graph (`bhRpHvOf`, the one `bhRpAdd` uses) - `bhMomentLobe`.

**Compatibility.** This page with an older receiver (no `tracks_ver`): no
group, no `BRG_HIST_TRACKS`, no `T` form sent, a remembered pick falls back
to the VFOs and is forgotten (it can never be resolved there). An older page with this receiver: it ignores `tracks_ver` and
`brg_hist_at.track`, sends no new form. An older receiver given the new
forms: `BRG_HIST_Q` / `BRG_HIST_AT` by `T` are dropped (its `stoi` throws),
`BRG_HIST_TRACKS:` is ignored, `BRG_HIST_DELETE:T5` is refused as
malformed - nothing deleted (all four checked, Test history).

**Other modes.** Recording happens only in coherent mode (`watch()`
returns in independent / wideband scan / sweep mode), so outside it no
track grows; the list and the `T` forms work in any mode on the receiver
side, and the page offers the group in coherent mode only, like the
history graph itself. Showing it in the other modes would be a page change
of one condition, but the window says "Bearing history needs the coherent
mode" there.

### IDs in the history (2026-12-05)

Every ID a decoder names (a talker of *doa-per-talker*: a P25 unit, an aircraft's ICAO address, an ISM device ...)
gets its own bearing history on the frequency's track, next to the VFO's seconds: per ID and second with a new
result, its bearing, confidence and how many frames / packets it is from. The page can list a frequency's IDs, draw
their bearings over the graph, show who was on the air at a moment and draw one ID's own history
(`bearing_ids.hpp`, `bearing_history.cpp` "IDs in the history", rdf_mapper's `talker_frames`).

**What is recorded.**
- A point = (track, ID text, second): the bearing = the peak of the ID's own MUSIC spectrum (parabolic, as a VFO
  frame's `pk`), as recorded (from north by the heading used when the frame had one - F_NORTH -, relative
  without); n = the frames / packets its results are from (summed). No lobe per ID (the page draws a line) - until
  2026-12-20: each ID's own lobe of every second is kept since ("The lobe per ID (2026-12-20)").
- **How results become one bearing** (one rule, everywhere: a second's results, a second split over two rows, a
  piece's mean, a trace row): each result weighs its n - the bearing is the direction of the sum of n x its unit
  vector (a circular mean: 350 and 10 deg are 0), the confidence the n-weighted mean (0..1, stored 0..255).
  `bids::mean_deg`: a sum shorter than 1/10,000 of its weight (results that cancel, 10 and 190 deg) or not finite
  has NO bearing - never 0 deg: such a second is no point (not stored; an ID with no point left is not in the
  piece), such a mean is "none" (a head's 3600 / -1, a trace row's 0xFFFF, a list's null). Rows (`IDT`) weigh
  each POINT once (its n is already in its bearing).
- The headings: per piece-second once, shared by its IDs - as a VFO second keeps them (the last result's heading
  used and its sources hg / hc / hf / hb; F_POS / F_NORTH / F_HDG_OK only when every result had them - also over
  two rows of the second -, F_STATIC / F_COMPASS the last's).
- The station's position (fix round 1, R16): with F_POS, the last result's lat / lon (1e-7 deg, the VFO seconds'
  unit) kept with the second's headings in the piece's head - the ID's moment (`BRG_HIST_AT I...`) answers it, also
  when the track has no second then (a packet ID heard while the VFO's MUSIC did not run, or its second not
  stored): that is why it is kept with the piece, not looked up in the track's seconds. It comes from
  `hist_frame`, the station state a VFO frame of that moment gets (the location source: static or GPS), so both
  moments of one second give the same lat / lon (tested end to end, `t_rxfix`). A piece written before this
  round (head version 1) or a second without F_POS: `lat` / `lon` null. Its cost is per track and second, shared by the IDs (not per ID): a second whose
  position equals the previous one's (a static station) costs nothing - only the piece's first such second, 2
  varints (~8 bytes a track-minute); a moving station ~4-6 bytes a second raw (zigzag differences of 1e-7 deg), at
  most ~0.5 MB a day per track heard all day. Measured (`t_fix pos`, one ID heard every second, a piece's head
  deflated): 45 bytes without a position, 55 static, 67 moving. Decision 5's budget (<= ~40 MB a day at 100
  aircraft; 27.4 MB measured) holds: a static station adds ~0.01 MB a day, a moving one <= ~0.5 MB.
- Every bearing frame is answered as for a VFO second (`sec_frame`): relative =
  as recorded - the heading used; GPS course / compass / fixed = relative + that source's heading of the second
  (unknown then: null). Invariant (tested, `t_inv`): one transmitter heard by a VFO and as an ID - the ID's bearing
  and the peak of the VFO second's stored lobe in each of the five frames within 1 deg (0.21 deg at most, a heading
  turning 12 deg/s frame by frame), or both unknown.
- Which results: a transmission talker's frames (time = the frame's stamp - FRAME_LAG_S, the VFO seconds' clock);
  a packet talker's bearing each time `TalkerDoa::update` recomputes it (<= 1 a second, when new packets came) -
  its time = the air time of its newest packet (`Packet::stamp_ms` - its `lag` s: how far the packet's end lies
  behind the stream's newest sample when the plugin reported it), not `spec_ms` / `last_ms` (when the receiver
  computed: 1-2 s after the air, a bearing in the wrong second); n = the packets since the last bearing. Every
  packet gets its lag, ring or not (fix round 1, R4): a packet the plugin coded itself (its own covariance -
  ADS-B's default `pulse_doa`, DAB TII, cells, DTV - no ring kept) is measured against the VFO stream's head:
  the pipeline offers `TalkerDoa::add_block` every block (not only while it keeps a ring), which notes the head
  (`head_pos_` / `head_rate_`) before anything else; lag = (head - the report's `end`) / rate, as a ring
  packet's. Only a report without stream positions, or one past the stream's head or > 60 s behind it,
  keeps the report's time. Measured (`t_r4`, the six aircraft): pulse_doa on / off - the status' `pk.lag_med`
  the same within 5 ms both ways - 11 / 14 ms median / max each (before: null with pulse_doa on, every coded point
  stamped at the report; the first try of the fix, the head noted only while a ring was kept, failed this test
  the same way).
  Not: spatial talkers (mobile DF records: their IDs live for one run), the unnamed talker ("" / "?"), volatile
  IDs.
- The label (2026-12-15, R5): a talker's label sent in a decoder's private scope that is not kept
  (`label_private`, `decoder-secrets.md`) never reaches the store - `rdf_mapper` passes `tdoa::history_label(f)`:
  "" for such a frame (the flag rides on `TalkerFrame` from the span / packet / spatial report). The ID is recorded
  with no label. The directory's label is the latest non-empty one, so a label learned in the clear earlier stays
  (an empty one never erases it) and a private one can never overwrite it; the same ID heard in the clear later gets
  its clear label. Tested (`t_privlabel`: the real `TalkerDoa` - transmission, coded packet, spatial - then
  `id_frame` to the directory; the private labels in none of the store's bytes). Fixed with it: since the granted
  stream came in from main, a default-stream packet talker's air time was never set (`commit_packet_locked`
  returned before it) - no packet talker of the default stream had a point in the history; set before the branch now.
- Not stored when the VFO's seconds are not (`id_frame`): the history off, `BRG_HIST_IDS:0`, before
  `settings_restored()`, calibrating, a debug playback; outside the coherent mode / with DoA off there are no
  talker bearings. After a retune (decision 4, fix round 1 R14) - the VFO moved past RETUNE_HZ: a result of samples
  from before the move (the old frequency's, up to ID_MOVED_MS 30 s before it) is dropped, and so is one of
  samples in the retune hold (`id_vfo_hold`: from the move until the first `watch()` that sees the VFO's DoA
  current - not stale, or RETUNE_GRACE_MS 6 s over - the span the VFO's own seconds are not stored either). Tested
  end to end (`t_rxfix`, P25, 8 retunes at every phase of the calls): no point on the new frequency's track, none
  on the old track while the VFO was away. The first second or two after a retune can lose a point.
- `BRG_HIST_IDS:0|1` (settings key `brg_hist_ids`, default 1; the startup replay applies it first): 0 = no new ID
  points, everything stored stays readable.

**The store** (additive tables; an older program never reads them):
- `idp(t, track, k, n, hd BLOB, pts BLOB)`, unique `(t, track, k)`, indexes `(track, t)`, `(k)`: a piece = a
  track's points of one UTC minute (t = its first second) in one chunk k. The worker keeps a minute open while
  results can come (a minute + ID_HOLD_S 30 s after its end; at most ID_OPEN_MAX 4,000 open) and writes it whole
  into its row at every flush (5 s) - only ever a row of the open chunk. A minute's piece is ONE row (fix round 3,
  T1): the chunk changes every 60 s of writing wherever that falls in the minute, and the piece's row in the
  earlier chunk then JOINS the open chunk's - written there whole and deleted from the earlier chunk in the same
  transaction (its bytes leave that chunk's count) - while the rotation cannot take that chunk: the store holds
  it and fewer than PROTECT_S (600) seconds are recorded after it. The rotation never takes the newest chunks
  holding the last 600 s; the seconds after a chunk only grow and chunks leave oldest first, so such a chunk was
  protected in every state the archive thread may have read, and none of its rows can be in an archive copy
  waiting for its delete (`t_fix joinsafe`: a late result that `drop()` writes between the archive's copy and the
  store's delete goes beside the row, never takes it out of the chunk). The key's other rows join the same way
  (a restart within the minute, a piece retired and come again: read, added to, deleted). A row in a chunk that
  may be leaving keeps its points, and what came since goes into a row of the open chunk (a second can then be in
  two rows) - in practice a result some 10 minutes of recording late. So a piece moves with its chunk (rotation,
  archives, `recover()`, deletes) like the seconds. `n` = its points. Before fix round 3 a chunk change split
  nearly every minute's piece over two rows (writes every 5.0-5.2 s, so the change wanders through the minute),
  and every question decoded every point of every ID of those minutes (the review: 9,520 of 10,080 minutes of a
  7-day store in two rows; IDQ 7 d 2.3 s and cut - the table under "Wire"). A store written before stays so -
  also after the rotation archived those minutes: the archive keeps both pieces of a minute and the reader
  combines them (the last review: 24 h x 100 IDs written by fbf6ba81's writer, all but 10 min archived - IDQ 24 h
  366 ms, IDT 717 ms, against 36 / 51 ms from this writer) - until those minutes are deleted with their archive
  files; they are read right, the slow way (`t_fix seedcmp` on `seed_ids.py --layout split`). No released
  receiver wrote such a store (the IDs are first released with this writer). A row of the key in the open chunk that this program cannot decode (a later head version,
  damage) is never overwritten or deleted by the writer (fix round 2, S4), nor a row of an earlier chunk by a
  join: the piece waits and a new chunk starts, so its points go into a row beside the foreign one (`t_fix v3`: a
  version-3 head kept byte for byte, the 20 points since in a row of their own; before, the `INSERT OR REPLACE`
  replaced it). The new chunk's write follows in the same flush (fix round 3, T3): before, it waited for the next
  flush, and a stop - whose last flush is one write - left those points neither written nor counted (`t_fix
  stop3`: 10 of 10 stored after the stop's write; fbf6ba81: 0, none counted).
- **A second split over two rows** (fix round 1, R6) - one rule, in `each_piece`, so every reader (IDQ, IDT, an
  ID's history, its moment, the moment's IDs) sees a key's rows as ONE piece
  (`bids::combine`): the same second's points combine as results do (by n: the bearing the n-weighted vector sum,
  the confidence the n-weighted mean, n summed; cancelling: no point), the second's headings are the later row's
  with F_POS / F_NORTH / F_HDG_OK ANDed (the worker's `merge_into` ANDs them the same way when it adds to a stored
  row); then the head's sums are formed again. Which rows: `each_piece` reads the store's rows and the archives'
  blocks as ONE stream, newest first (fix round 2, S3: the store's rows by t descending, the blocks by their
  newest minute descending, the store first on a tie); a minute goes to the reader once no source left unread
  can hold it (the newest minute a source not read yet may hold - the next store row's, the next block's newest
  - is below it), with all its rows and pieces combined; a store row alone in its minute (`GROUP BY t` finds the
  keys with several) goes straight on. Tested: every answer of a store whose every second is split over two
  chunks equals the same results' unsplit (`t_fix old:split`, the writer before fix round 3, 4 seeds x 120 random
  questions; the randomized `t_ids` checks every point and each key one piece - a third of its seeds with the
  writer before, a third joining only within a few seconds recorded after a chunk). A key's rows combined cost
  every point of every ID of the minute, whatever the question asks; since fix round 3 the writer leaves a key one
  row but for the cases above, so a question reads what it says below - the per-minute forms heads only, a
  question with handles those IDs' points, an ID's moment its own (`t_fix layout`: a store the real writer made in
  the worker's loop order - a write every 5.0-5.2 s, a chunk every 60 s of writing -, every form's answer the same
  as the same points in one row a minute, the same ID sections decoded - none by the per-minute forms -, the same
  bytes read, the same time; fbf6ba81: 172 of 180 minutes in two rows, every form x 2-10 the time).
- `hd` = the head (version 2; version 1 heads still read): per ID its text, plugin, packet flag, points, first /
  last second, the last point's bearing / confidence / n, the circular mean of its points (3600 = none); then per
  bearing frame f its sums (fix round 1, R5): fc[f] the points with that frame's heading known (stored only when
  not all), fmn[f] the mean of those points each turned by ITS OWN second's heading (0.1 deg, as a difference from
  the recorded mean turned by the last second's heading - ~1 byte), fr[f] its resultant length (u8, 255 = all
  alike, 0 = none); then the seconds' headings and positions (R16). `pts` = per ID one section (length first: a
  reader skips the IDs it doesn't want): a 60-bit mask of its seconds, the bearings in 0.1 deg (the first, then
  the differences the short way round, zigzag varints), the confidences (u8), the n (varints). Each blob =
  varint(raw size << 1 | stored) + deflate (zlib level 6) - kept as it is (stored) unless deflate saves a quarter:
  noisy points deflate by ~15 %, and inflating them was 3/4 of a day's traces. The frame sums and a static station's position cost +0.4 % on the seeded ADS-B
  day (`idp` + indexes 27.49 MB instead of 27.37 MB a day).
- `chunks.bytes` counts a piece's row as its blobs + 60; a row rewritten adds only the difference (fix round 1,
  R11: within 0.0 % of the rows' real bytes, `t_fix bytes`; before, every rewrite added the whole row - a minute
  rewritten at every flush counted ~10 x: a chunk of 1,003 real bytes as 10,440); a row joined into a later
  chunk's takes its bytes out of its chunk's count (fix round 3: a chunk whose rows all joined later ones counts 0).
- `ids(track, tid, label, plugin, packet, first_s, last_s, npts)` WITHOUT ROWID, key `(track, tid)`, index
  `ids_last(last_s)`: the directory - the latest label, first / last second and `npts` = the seconds with a point
  (`recorded` on the wire), each (ID, second) counted once: at a write the worker counts the seconds not counted
  before (a mask per open piece and ID, filled from all the key's rows when the piece is opened again). One
  exception: a second heard again after its minute's rows were archived (the clock set back over an hour) counts
  again. Written only with a point (an ID whose results all cancelled gets no entry). Kept across hour gaps,
  restarts, `TalkerDoa` forgetting an ID, rotation: the history of "track + ID text" goes on. Pruned
  (`ids_prune`, every BOUND_MS and after a rotation's delete): an entry whose last second is older than everything
  the recording holds (the store's oldest second / minute / piece, this store's archive files' t0 - 120 s - also
  a file that holds only ID blocks: its oldest block's t0 (R8) -, a unit archived whose file the list doesn't
  show yet) - it has no point left; never while one of this store's files can't be read. Heard again: a new
  entry of the same key. The ID texts are bound and read by length (R13): "AB" and "AB<00>X" are two IDs.
- **Bounds while recording** (fix round 1, R1): at most ID_OPEN_MAX 4,000 open pieces, ID_PTS_MAX 120,000 points
  held in them (tested when a result is taken: a write that reads rows back for late results can hold more until
  the next result lets them go - the last review saw 151,300 once, at 1,700 IDs a second with 5 % of them also
  70 s late), ID_RES_MAX 100,000 results waiting for a write; beyond, a result is given up. A write that fails
  (the disk full, the store read-only) gives up every piece that waited for it, as the VFO's seconds are given up
  ("N seconds lost"); every result given up - a full queue, a cap, a failed write, the open pieces dropped when a
  debug playback starts or ends (`drop_open`, fix round 2 S4: before, not counted; `t_fix v3`) - is counted in
  the status' `ids.dropped`. So while the store can't be written the memory and a flush's work stay bounded (measured,
  `t_fix wfail 6000 100`: 6,000 minutes of 100 IDs unwritable - 36,000,000 results, all counted dropped; RSS
  +5 MB at most, a flush <= 7.4 ms, the same at the end as at the start), and when it can be written again
  recording goes on without a restart; nothing is written twice and nothing of the failing time appears (every
  (ID, second) sent while writable held once with its n). What the caps cost while the store CAN be written (fix
  round 2, S5; `t_fix caps`, the worker's own loop order - every result taken, watch, close, a write every 5 s,
  the retiring every second -, N IDs each with a result in every second, 5 minutes): the points held peak at
  ~67 x N (a minute's piece is held until 30 s after its end; the next minute's beside it), so nothing is lost up
  to ~1,700 IDs heard every second (1,700: 0 of 510,000 results given up, 113,900 points held at most); from
  ~1,800 the points cap (ID_PTS_MAX) gives up results where the held points peak - first seconds 1-3 of each
  minute (1,800: 1.1 % of the results, 1-2 seconds a minute short; 2,000: 5.3 %, seconds 0-3 and 58), and at
  2,500 IDs every second 20.6 %, 13 seconds of every minute (0-3 and 48-59, the reviewer saw 47-59). ID_RES_MAX
  (100,000 waiting) is not reached by any of these (10,000 waiting at most at 2,500). Every result given up is in
  `dropped`. For results that come within their minute these numbers hold at EVERY phase of the writes in the minute since fix round 3 (T2; `t_fix capsw
  N 1`: the recording started at each of the 60 seconds of a minute, stored + given up = taken, the directory's
  counts = the store's): at the points cap the worker first lets go of the pieces already written (at most once a
  write; a later result of such a minute reads its row back, as after the retiring), so the cap counts
  only the pieces that hold an unwritten result - each whole, the written part of its minute too (a piece with
  one unwritten result is not let go) - 1,600 and 1,700 IDs: 0 given up at all 60 phases; 1,800:
  0.89-1.12 % (the worst phase 1); 2,000: 4.36-5.31 % (phase 1). Late results lower these numbers, because a
  result for an earlier minute brings that minute's whole piece back (the last review's probe, 5 % of the IDs
  also sending a result 70 s late: 1,200 IDs 0 given up; 1,400 IDs 5.3-7.0 % at phases 7 / 22 / 37 / 52; 1,700
  IDs 7.1-7.2 % at phases 7 / 22, 0 at phases 0 / 37 / 52), and the write reads rows back: a write at 1,700 IDs
  a second 14.5 ms mean / 40 ms longest without late results, 28-31 / 56 ms with them (x86). Round 2's sentence held at one phase only: the
  writer before (fbf6ba81, `t_fix_old capsw`) held a written piece until it retired, and the minute's chunk change
  freed what the rows of the chunk before held - wherever the change fell in the minute, so which seconds were lost
  depended on the phase: 1,300 IDs 0 at every phase, 1,400 up to 0.14 % (phases 5-9, the seconds where the held
  points peaked), 1,700 IDs 8.9 % at phase 5 (phases 5-14 lost 2.3-8.9 %, the other 50 nothing - round 2 had measured phase 0). With the minute's piece one row (T1) the chunk change no longer
  frees anything, and without the letting go the cap was reached from ~1,400 IDs at every phase (4.3 %). While unwritable, `t_fix wfail 10 2500` holds at most 120,000 points / 60,000 waiting results, a
  failing flush <= 61 ms. (Before fix round 2 this said the caps were reached at ~650 IDs a second - a model,
  not a measurement.)
- Archives: table `idblk(id INTEGER PRIMARY KEY, seg, track, t0, t1, n, data BLOB)` + index `idblk_q(track, t0)`
  in the day file, written in the unit's transaction (blocks of <= 60 pieces of a track: codec 1, count, per
  piece zigzag t0, k, the two blobs). Readers take a block only of a committed segment of the file (JOIN segs) and
  of a track still in its `tracks` (an older program's `drop_tracks` / `drop_uncommitted` leave the rows), and
  only what `Seen` says the store no longer holds. `recover()` settles a segment's ID pieces with its rows (the
  copies the segment holds deleted from the store); a track delete drops its blocks; a file holding only ID blocks
  is not "empty". `tools/bh_archive.py info` lists a file's ID pieces per track. An ID question opens only the
  files whose ID blocks' minutes meet its span (fix round 2, S2): the file list knows each file's oldest and
  newest ID minute (`FileInfo::id_t0` / `id_t1`, `MIN(t0)` / `MAX(t1)` of its `idblk` - read from the blocks
  themselves whenever the list reads the file, so a file written by any earlier version that has the table gives
  both; nothing new is stored in the file), and each such file is opened once a question. Measured (`t_fix
  files 20`, the reviewer's recipe: 20 day files, a question about the last minute in the store): 0 files opened
  by each of the four forms (dba4767f: 20 each), 0.30-0.40 ms (dba4767f: 4.8-5.5 ms; the reviewer's 200 files:
  41.7 ms, 6b8e7f30 2.2 ms); a question about day 1's or day 10's quarter hour opens its one file and finds its
  900 points (dba4767f: 3 and 12 opens). R8 holds: the file of only ID blocks is found by the pruning (`id_t0`)
  and by a question about its time (`t_fix prune`).
- Startup: pieces an older program left (their chunk no longer in `chunks` - it rotated without knowing them):
  the ones an archive holds deleted, the others renumbered into new chunks.
- `BRG_HIST_DELETE:<vfo>` / `T<track>` / `-1` delete the IDs with the rows (store + archives); no per-ID delete.

**Wire** (every question per page, the answer only to the asker, queued like `BRG_HIST_Q` - one per page, kind and
slot, the newest replacing: kinds Q / AT / IDQ / IDT, slots the 16 VFOs, "by track", "by an ID": <= 4 x 18 a page).
Each question has its own bound (fix round 1, R2): spans of an ID's own history and traces at most `ID_SPAN_MAX_S`
= 7 days, an ID's moment and the moment's IDs at most `ID_MOMENT_MAX_S` = 3600 s (one graph row: a 7-day view
of 200 rows is 3,024 s a row) - longer: refused with `brg_hist_ids_err`; an IDQ over 7 days answers from the
directory. And every question reads at most `ID_READ_MAX` = 64 MiB of pieces (heads, points, archive blocks;
each row or block counted before it is read, so never more): it reads NEWEST FIRST (fix round 2, S3), and where
the next row or block would pass the limit it stops and its answer says so (`cut`, flag 16). A cut answer is
the newest part of the span, whole, and nothing older: every minute from the span's end back to where reading
stopped with all its points, no point of an older minute (a minute an unread block might still add to is left
out too). So under a cut: a list's (IDQ) `l` / `brg` are each ID's latest point in the span - only `pts` / `f`
count the part read, and an ID heard only before it is missing; trace and history rows from row 0 (the newest)
up to the row holding the stop are as uncut, that row partly, the older rows empty; an ID's moment is the point
nearest the bearing (or the middle) among the part read; the moment's IDs are each ID's latest point. Never an
ID without points (an IDT whose IDs are picked lists only IDs with points in the part read). A trace answer
whose pieces pass `ID_KEEP_MAX` (96 MiB held in memory) reads the part its first pass answered a second time
(S1): it answers exactly as the one pass under the same limit, and reads at most twice the limit, 128 MiB (the
second pass never more than the first). The worst cases measured are in the table below. A malformed question gets no answer: every
number field digits only (no space, no sign but a t0 / t1 minus, no trailing text), the subject a VFO number or
`T` + digits, an ID moment's bearing a decimal number and nothing else (fix round 1, R12). `<subject>` = a VFO
number or `T<track>`.

- `BRG_HIST_IDQ:<req>:<subject>:<t0>:<t1>:<max>:<frame>[:<filter>]` - the IDs. `max` 1..500, `frame` 0..4 (0 as
  recorded, 1 relative, 2 GPS course, 3 compass, 4 fixed), `filter` = the UTF-8 text as hex (<= 100 bytes: ID or
  label contains it, ASCII case ignored). t0 < t1 (whole epoch seconds, digits only): the IDs with points in [t0, t1); `0:0` (the whole
  recording) or a span over 7 days: the directory (mode "dir": its entries, overlapping the span; no bearing). Answer (JSON):
  `{"brg_hist_ids":{"req","vfo","track","t0","t1","frame","mode":"span"|"dir","total","n","arch","ok","cut",
  "ids":[{"h","id","label","plugin","packet","first","last","recorded","pts","f","l","brg","conf"}],"ms"}}` -
  `total` IDs found (before the cap), `n` listed, `arch` some came from archives, `ok` false: a piece of the span
  could not be read - an archive, or a row of the store this program cannot decode, a later head version or damage
  (fix round 3, T4: before, such a row was skipped and `ok` stayed true; the same for IDT's / an ID's history's
  flag 2 and the moment's IDs' `ids_ok`; an ID's moment has no such field, for an archive neither), `cut` true: the read limit was reached (span mode; the IDs of the newest part read, their latest
  points the span's, their counts the part's). Per ID, by
  mode (R7):

  | field | span mode | dir mode |
  |---|---|---|
  | `h`, `id`, `plugin`, `packet` | handle, text, plugin, packet talker | the same |
  | `label` | the directory's latest ("" without an entry) | the directory's latest |
  | `first` / `last` / `recorded` | the directory's: the whole recording (the span's own when it has no entry) | the directory's |
  | `pts` / `f` / `l` | its points / first / last second IN THE SPAN | the same as `recorded` / `first` / `last`: the whole recording |
  | `brg` | its latest point in the span, deg in the frame (null: that heading unknown then) | null |
  | `conf` | that point's, 0..1 | null |

  Order: `pts` descending, then `l` descending, then the ID text. Span mode reads only the pieces' heads for whole
  minutes inside the span (the edge minutes' points decoded). Dir mode reads only the directory (`cut` false).
  One ID text under two plugins in the span: `plugin` is the newest piece's (since fix round 2's newest-first
  reading; before, the oldest's); `label` stays the directory's latest.
- `BRG_HIST_IDT:<req>:<subject>:<t0>:<t1>:<rows>:<frame>:<max>[:<h1>,<h2>,..]` - traces. `rows` 1..2000, `max`
  1..64; the handles: those IDs (others' handles dropped), else the IDs with the most points in the span (IDQ's
  order). The SAME row grid as `BRG_HIST_Q`, ends included (R9): row r = [t1 - (r+1) bin, t1 - r bin), bin = (t1 -
  t0) / rows, row 0 the newest; rows under 60 s: a point at second t in row floor((t1 - t - 0.5) / bin); rows of
  60 s or more (flag 8): a minute in the row of its middle, floor((t1 - (minute + 30)) / bin) - a middle at t1 is
  row 0, one at t0 in none - as `BRG_HIST_Q`'s per-minute rows (tested: IDT's minutes per row = Q's watched share,
  t1 walked across minute middles, `t_fix grid`). Per ID and row: the circular mean of its points' bearings in the
  frame, each point turned by its OWN second's heading (R5: rows of 60 s or more from the heads' frame sums - the
  same mean, within 0.06 deg over the five frames for a station turning 30 deg a minute, `t_fix frames`; the rule
  before took the minute's mean as recorded turned by its last second's heading: off by up to 14.8 deg there), and
  the points with that frame's heading known; a row whose points cancel: 0xFFFF with its count. Answer: binary,
  little-endian: `u32 12, u32 3, u32 req, i32 vfo, i64
  track, f64 t0, f64 t1, u32 rows, u32 frame, u32 nids, u32 total, u32 flags, u32 ms` (64 bytes), then per ID
  `u16 len, handle, u16 len, ID text, rows x u16 bearing (0.1 deg; 0xFFFF none), rows x u8 points (<= 255)`.
  flags: 1 some from archives, 2 a piece could not be read (an archive, a row of the store that does not decode), 4 cut by the cap, 8 per-minute means, 16 cut by the
  read limit (ID_READ_MAX: rows 0 - the newest - up to the stop as uncut, that row partly, the older ones empty;
  the IDs picked from the part read). Cap: min(max, 64, 290000 / (3 rows + 96)) IDs (<= ~300 kB).
- `BRG_HIST_Q:<req>:I<track>.<hex>:<t0>:<t1>:<rows>[:<frame>]` - one ID's own history in type 12 sub 1 (the
  layout of a VFO's, vfo -1, the track): watched = the track's seconds / minutes (as for `T<track>`), heard = the
  share of the row's watched seconds the ID has a point in, snr the track's; the cells: each point a Gaussian of
  sigma 2 deg (+-6 bins, normalised) weighted (conf + 1) / 256 - a point ~1 in the row's sum -, the cell of its
  bearing at least 1 (never drawn empty); coverage = the share of its points whose frame's heading was known. The
  `RHT3` trailer's flags: also 16 = cut by the read limit (the rows from the newest as for IDT); 2 also a row of
  the store that does not decode (T4). Rows longer than a minute may differ from dba4767f's in the last bit of a
  float (fix round 2's newest-first reading sums the minutes in another order).
- `BRG_HIST_AT:<req>:I<track>.<hex>:<t0>:<t1>:<b>[:<frame>]` - the ID's point in [t0, t1] nearest b in the
  frame (b < 0: the one nearest the middle); t1 - t0 <= 3600 s: `{"brg_hist_at":{"req","vfo":-1,"track",
  "id":<handle>,"tid","found","t","brg","rec","conf","n","north","static","hdg_ok","hdg","lat","lon","arch",
  "hdgs":{"used","gps","gps_ok","compass","fixed","all"},"cut"}}` (`brg` the frame's, `rec` as recorded; `lat` /
  `lon` the station's position that second, deg - the same fields and units as a VFO's moment -, null when the
  recording has none for it (no position then, or a piece written before fix round 1); `cut` the read limit
  reached - the point is then the nearest among the newest part read, not necessarily of the whole span; found
  false: nothing else but `cut`).
- `BRG_HIST_AT:<req>:<subject>:<t0>:<t1>:<b>:<frame>:1` - as before (the VFO's / track's second) plus the
  moment's IDs: `"ids":[{"h","id","label","plugin","packet","t","brg","conf","n"}],"ids_total","ids_ok","ids_cut"` -
  each ID with a point in [t0, t1] (one row: the page's row span; t1 - t0 <= 3600 s, longer: refused - the
  question without `:1` keeps its 40 days), its latest point there; newest first, then the ID text; at most 200;
  `ids_cut` the read limit reached (the IDs of the newest part read, each with its latest point). (Also when the
  subject's second isn't found.)
- The handle `I<track>.<the ID text's UTF-8 bytes as lowercase hex>`: any text (spaces, dashes, colons), <= 600
  characters. It stays valid across the directory's pruning (the points carry the text); an unknown one answers
  `found:false` / empty rows.
- Refused (form right, span too long): `{"brg_hist_ids_err":{"req","q":"BRG_HIST_Q"|"BRG_HIST_AT"|"BRG_HIST_IDT",
  "err":<text>}}` - texts: "an ID's history: at most 7 days a question", "ID traces: at most 7 days a question",
  "an ID's moment: at most 3600 s a question", "a moment's IDs: at most 3600 s a question".
- Status (`brg_hist`): `"ids":{"v":1,"on":<BRG_HIST_IDS>,"span_max":604800,"dropped":<results given up>}` - the
  page's capability test (v 1 = everything above). `dropped` counts every ID result given up since the start: a
  full queue, the recording caps, a write that failed (R1), the open pieces a debug playback's start or end drops.
- Worst cases (fix round 3; the worker itself, x86 dev machine under load ~8-15, best of 3; `t_fix hostile ...
  loop`). Two dense stores, written by the real writer in the worker's loop order (a write every 5.0-5.2 s, a chunk
  every 60 s of writing, a VFO frame every second - the layout a receiver makes; 0 minutes in two rows): 7 days of
  100 IDs each heard EVERY second (60 M points, `idp` 64 MB, heads 10 MB), and 2 days of 600 IDs every second
  (104 M points, `idp` 107 MB, heads 16 MB - past the read limit for points). Each cell: that store / the same
  points seeded one row a minute without frames (`t_fix hostile` without `loop`, the table's store before fix
  round 3 - its 8472af7f numbers were 1.6 / 3.2 / 225 / 475 / 225 / 112 / 577 ms for 7 d x 100):

  | question | 7 d x 100 IDs | 2 d x 600 IDs |
  |---|---|---|
  | `BRG_HIST_AT ...:1` (the moment's IDs), 3600 s | 9.5 / 1.8 ms (the loop store's frames: its seconds read too) | 19.6 / 9.5 ms |
  | `BRG_HIST_AT I...` (an ID's moment), 3600 s | 4.2 / 4.4 ms (before R2: 649 ms over 7 days) | 20.2 / 20.6 ms |
  | `BRG_HIST_IDQ` 7 days, span mode, max 500 | 282 / 241 ms | 470 / 425 ms |
  | `BRG_HIST_IDT` 7 days (per-minute rows: heads only), 2000 rows / 1000 rows frame 1 | 604 / 610 ms - 512 / 515 ms | 854 / 861 ms - 824 / 827 ms |
  | `BRG_HIST_IDT` 33 h (every point), 2000 rows, 64 IDs | 295 / 233 ms | 1092 / 1104 ms, cut: two passes (its pieces past ID_KEEP_MAX), the newest part, every listed ID with points (fix round 1: 384 ms, 47 IDs with NO point) |
  | `BRG_HIST_IDT` 33 h, 2000 rows, 1 handle | 147 / 116 ms | 612 / 628 ms, cut (the newest part) |
  | an ID's `BRG_HIST_Q` 7 days, 2000 / 1000 rows | 775 / 737 ms - 601 / 656 ms | 608 / 611 ms - 633 / 629 ms |

  The worker's layout costs 1.0-1.3 x the one-row store here (its store is bigger - every second's frames between
  the rows -, the controlled comparison is `t_fix layout`: the same frames on both sides, <= 1.3 x + 2 ms, checked).
  On fbf6ba81's writer that layout was the review's finding (`p_ans make2 ... drift`, 7 d x 100 IDs every second,
  9,520 of 10,080 minutes in two rows - the same recipe on this code, 0, `r7`): IDQ 7 d 3355 ms and cut -> 333 ms
  whole, IDT 7 d 2000 rows (heads only) 6917 ms cut -> 661 ms whole, IDT 24 h 1440 rows 1062 -> 65 ms, IDT 33 h
  1648 -> 333 ms, an ID's Q 7 d 3186 ms cut -> 765 ms whole, AT I 20 -> 4.4 ms, the moment's IDs 29 -> 2.3 ms.

  The bound behind every row is the read limit: a question reads at most 64 MiB of blobs (a trace answer whose
  IDs are picked and whose pieces pass ID_KEEP_MAX: the same part twice, at most 128 MiB), so its time is at most
  what reading and decoding that takes - for points ~0.5 s a pass here (the 33 h rows, cut); heads decode slower
  per byte (each ID-minute ~9 bytes): the 7-day per-minute questions reach ~0.7 s at 16 MB of heads and, on a
  store denser still (~740 IDs heard in every minute of 7 days: 64 MiB of heads), ~5 s (not measured on a Pi;
  expect several times that there). Where a 7-day head form's time goes (S5, `t_fix headcost` on the 7-day store
  of 100 IDs x 2 points a minute, 1,008,000 ID-minutes): reading the heads 10 ms, inflating them 144 ms, decoding
  them 164 ms - of the IDT's 580 ms; the review measured these forms 16-40 % slower on dba4767f than on 6b8e7f30
  (IDT 7 d 571 -> 797 ms on its 40-day store): that is the version-2 head (R5's frame sums and R16's positions:
  more bytes per ID-minute to inflate and parse) - no cheap cause found, nothing taken. This round's reading order
  changes nothing measurable (the same 40-day store, dba4767f / 8472af7f one after the other: IDQ 351 / 323 ms,
  IDT 7 d 2000 rows 752 / 718 ms, 1000 rows frame 1 685 / 768 ms, 33 h 157 / 118 ms, Q 421 / 393 ms - within the
  machine's noise). A realistic day (the seeded 24 h ADS-B track, 100 aircraft) answers in <= 120 ms (Test
  history).
- An older receiver: `BRG_HIST_IDQ` / `BRG_HIST_IDT` are not on its transport list (no answer); `I...` in
  `BRG_HIST_Q` / `BRG_HIST_AT` makes its `stoi` fail (dropped); `BRG_HIST_AT ...:<frame>:1` is answered as
  `...:<frame>` (its stoi reads the frame and stops). An older page with this receiver: sees nothing new.

**Older program on this store** (main 9d6f2523; tested): it opens the format-3 file, records, rotates and archives
its own rows; the ID tables stay as they were (its rotation leaves `idp` rows whose chunk it archived - this
program settles them at its next start: archived copies deleted, the rest renumbered; its size check counts the
ID tables, so while they alone pass its limit it archives its own rows down to the last 600 s); its delete of a track
leaves that track's ID rows (and `ids` entries, pruned later); its `drop_tracks` / `drop_uncommitted` in an
archive leave `idblk` rows the readers skip. Nothing it does corrupts or wipes either part.

**The page** (kraken_doa.html, the section "IDs in the history" before `bhInit`; the Bearings window, Live mode).
- When: only in coherent mode, with a status whose `ids.v` >= 1 (`bhIdCap`), the window open in Live, no replay
  as the graph, a subject the status lists with its track (`bhIdSubj`: a VFO or `T<track>`) - `bhIdNeed`. Then
  one probe per frequency (`IDQ ..:0:0:1:0`); the IDs become part of the window (`bhIdShown`) only when the
  frequency's recording holds IDs (the probe's `total`), the span's list has some, an ID is picked or the
  filter has text. Until then, and on an older receiver, the window is the one without IDs - nothing else sent,
  drawn or mutated (tested against the base page, `t_noid`); the probe repeats every 10 s at Now (a decoder's
  first ID shows within ~10 s; measured with the P25 scene on a fresh store: the units in the list 2-13 s after
  the page was up - 33 s with a 30 s probe), every 30 s in the past - also while the frequency holds IDs: "has IDs"
  is re-derived both ways, so when none is left (deleted, rotated out) and nothing is picked or typed the window
  is the one without IDs within one probe period; a delete from this page's Recording popover forgets what was
  known at once and probes again (`bhIdDeleted`).
- Nothing about IDs is ASKED until THIS connection's receiver says so (`bhIdCapKnown`: a status received on the
  current socket - unknown from the socket's close, `onclose`; the page's reconnect step `bhReconnect` runs in the
  new socket's `onopen`, before any of its messages, so it never throws away a status that came - the receiver
  sends one unasked ~200 ms after the open): until then nothing ID-related is sent (no `IDQ` / `IDT`, no check, no
  `I...` subject, no `:1`; `bhIdPump` / `bhAtPump` keep what is wanted, `bhOnStatus` sends it). What is SHOWN
  follows the last status's capability (`bhIdCap`) - through a reconnect the old receiver's, held until the new
  status: the list, the IDs tab, a pick's graph (its subject unchanged, nothing emptied) and a kept moment stay;
  the pick is checked again after the status (`bhId.recheck`, its view not moved) and let go only when that check
  says it is gone - or, on a receiver without the capability, forgotten. A reconnect asks each thing once: the
  histogram at the open (after AUTH), the IDs' questions after the status; a frequency known to hold IDs is not
  probed again (its list and traces come with the histogram's question); a click's question out on the old socket
  is asked again whole (its row, its part).
- (Since 2026-12-15 ("IDs as sub-lanes", the timeline's round 2 L5) the control, the IDs tab and the list pane are gone: the IDs are sub-lanes under the selected lane, chips at the playhead and the IDs list popover - see that part.) The control (`#bh-idm`, next to the frequency selector): Whole signal / Every <kind> (N) / the picked ID
  (`bhUi.idm`, `bhUi.id`). N = the span's IDs (the list's `total`) - only from an answer to the filter typed
  ("N found" with a filter; no count while that answer is out: a list of another filter is not the span's); the
  kind named as the DF panel's "Every ..." (`rdfKinds`: aircraft, radio, device ...; "talker" when mixed).
- The graph (`bhIdMode`): '' the whole signal (as without IDs); '*' every ID - the heat dimmed (`BH_ID_DIM`), the
  traces over it in the DF panel's colour of each ID (`rdfTidColor`, factored out of `rdfTalkerColor`), on the
  histogram's own row grid (`bhGrid` - the same t0, t1, rows as its `BRG_HIST_Q`), lines split where the bearing
  jumps more than 180 deg (the 359/0 wrap: to the plot's edges, never across it) and at rows without a point
  (`bhLineRuns`, shared with the peak line, which is hidden in this mode); a single point a short dash; a point at
  north is drawn at both edges, as the heat's cell 0 is, half a line inside the plot (visible). The traces are
  drawn into an image once per answer and graph size (`bhIdTrImg`, key = the answer's content `ck`, width, height
  x pixel ratio), over the part of the answer's span the graph shows, at the graph's own resolution - never more
  than width x height x ratio pixels, whatever span the answer covers; a wheel / drag step only places that image
  (scaled / moved) until the new answer comes - only its rows the graph shows, without smoothing like the
  histogram's image (smoothed, the scaling of 2.5 M device pixels cost a wheel step 7.2-8.9 ms at 900 x 700 and
  pixel ratio 2 in software raster; so 1.8-2.6 ms, 2.4-2.8 with a row hovered - `t_v2c`; the lines look stepped only while
  scaled); the row hovered or focused in the list: its one trace drawn over
  the image at each draw (`bhIdTracePath`) - the other 63 are not drawn again. Measured (`t_v2b` = the review's
  `t_v2` with the answer's new fields, real time, 64 traces; and `t_p8` on the page itself, 300 IDs, Every, at
  the rows the page asks - the graph's height in pixels, 172-173 at 1600 x 1000 -, ratio 1 and 2): see "Test
  history", fix round 1. What is drawn belongs to what is shown (`bhIdTrCur`, `bhIdListCur`): the traces on the
  graph, the strips in the list and a pointed moment's IDs come only from traces of the filter typed and the
  graph's frame; a filter typed or cleared ends with that filter's traces asked (also in a view that does not
  move; a lost answer is asked again); while they are out none are drawn (the dimmed heat); a filter matching
  nothing: none, at once. 'p' one ID: the graph's subject is its handle (`bhGSubj` ->
  `BRG_HIST_Q:..:I<track>.<hex>:..`), the caption names it ("<name> on <frequency>", tooltip `BH_CAP_TIP_ID`).
- (Gone since 2026-12-15, L5: the popover `#bh-idpop` holds the list.) The list (the live pane's IDs tab - `#bh-ptabs` Live | IDs N; the pane 1.35x wider while it shows; on an earlier
  frequency below the polar plot): the span's IDs from `IDQ` on the graph's grid (max 300, "N of M" over that),
  each row: the colour, the DF panel's name (`rdfTalkerName`) with its icon, the bearing of its latest point in
  the span (the graph's frame), the time it was last heard, a 48-px activity strip (its trace's rows, else its
  first to last point in the span, paler) and a tooltip with the label, plugin, the span's and the recording's
  times. Order (`bhIdOrder`): points in the span descending, then the name shown, then the ID text; frozen while
  the pointer is over the list or the keyboard moves in it (a new answer updates the rows in place, new IDs at the
  end) - `bhId.freeze`: the keyboard's freeze from a key in the list (or the focus brought in by Tab) until 5 s
  after the last key (`BH_ID_KEY_HOLD`) or the focus leaving; a row focused by a click freezes nothing of its own -
  the pointer leaving the list ends the freeze and the live order is back at once (`bhIdKbMark`, `bhIdKbEnd`). A pick = press and release on the same row (a drag / scroll / cancelled pointer picks nothing).
  Rows are rebuilt only when what they show changes: a key of the answers' content (`ck`), the filter, the pick,
  the clock's minute and day - and the order itself (the pointer entering or leaving the list rebuilds nothing
  when the order stays). The columns drop by the list's own width (container queries) in this order: the last
  heard time first (under 280 px - the strip's right end and the tooltip say it; the room goes to the name: the
  decoder's icon hides, the strip is 40 px), then the bearing (under 200 px); the colour, the name and the strip -
  the ID's timeline - stay to the last. At 1600 x 1000 (the list 218 px) a row shows colour, name (the callsign
  with its ICAO whole), bearing and strip; at 390 px no horizontal scroll. The last heard time is HH:MM today,
  else its day. Scrollbars thin in the side column's colours. Third-party text (IDs, labels) only through
  `digEsc` / `escapeHtml`; a long name is cut with an ellipsis in the list, the moment's readout and the polar
  plot's marks (no text leaves its box).
- The keyboard: the list is a `listbox` of `option`s (the search results another); Tab reaches it (one row in the
  Tab order: the focused, the picked or the first), Up / Down / Home / End move, Enter / Space picks - again: the
  whole signal; the focused row is outlined (`:focus-visible`), its trace highlighted as a hovered row's, and the
  focus stays on its ID through a rebuild of the rows.
- The filter (`#bh-idq`): asks the list again with the text (`IDQ ..:<hex>`, <= 100 bytes cut at a character),
  then - when that list is here - the traces for the filtered IDs (their handles) and searches the whole recording (`IDQ 0:0:50:..:<hex>`, the
  results under the list on two lines: name, recorded first - last); a result picked: the view moves to its last
  heard second (an earlier frequency's End; a VFO's ID heard within 120 s: Now).
- The IDs at a moment: pointing reads them from the traces already there (the traced IDs at the trace row under
  the pointer, only from traces of the filter and frame shown) - nothing is asked per pointer move; a kept moment
  (click) asks `BRG_HIST_AT ..:<frame>:1` and takes its `ids` (complete up to 200, "+N" beyond; `ids_cut` - the
  receiver's read limit - said as "a part"; on a row longer than an hour - a 30-day view, a 7-day graph of few
  rows - the click finds the moment over the whole row exactly as pointing does (the same question, `:1`-less,
  taken from the cache when pointed at), then asks its IDs second over the hour around the moment FOUND, inside
  the row (`bhAtIdsOf`; `BH_AT_ID_MAX` = 3600 s, the receiver's bound: never a longer question) and says so:
  "heard 04:28 – 05:28: a part of the 5.5 h row" - at most two questions, the moment kept from the first answer,
  its IDs joining it; an answer without IDs is never cached under a key with them). Either way the IDs
  are lit in the list (`.at`), named in the readout and drawn in the moment's polar plot as marks in their colours
  (`PolarPlot.draw` marks). A pointed moment never under-reports: when the traces are cut (64 of N) the readout
  says in its text that it is a part - "3 of 64 traced · up to 12 more may have been heard: click for all", or
  "None of 64 traced · ..." - the "more" = the list's IDs not traced whose first..last point in the span holds the
  moment, plus the IDs beyond the list's 300; the wire has no per-row count of IDs (a gap, below). A crowded
  moment keeps its lobe readable (`bhMarksDraw`): names for at most 5 (`BH_MARK_NAMES`: the one hovered or focused
  in the list first, then by confidence), each cut to fit and kept inside the canvas, the others a short tick at
  the rim; the readout says how many.
  An ID's own moment (its graph, pointed or kept alike; the same 3600 s bound - on a longer row the hour at the
  pointer, moved onto the ID's first to last heard in the span when the pointer is outside it; not found there:
  "Not heard 04:28 – 05:28: the hour asked of the 5.5 h row ..."): its bearing and confidence as the
  polar's line, no lobe (the answer has none); on the map exactly as the frequency's moment - one code
  (`bhMapDraw`): from the station's position that second (the answer's `lat` / `lon`) the bearing line in the
  frame's north reference, the dot, the label with the ID's short name; "Not on the map: no position" only when the
  recording has no position for it (null), "... no heading" when the frame has no north reference then (the
  relative frame, no heading). An ID heard without a bearing (null): "no bearing", the position alone on the map,
  a flat polar (no lobe and no mark - before, such a moment threw in `bhApplyPolar`). Not found in a cut answer:
  "Not heard in what was read (the receiver's read limit)".
- One ID picked (`bhUi.id` = {mhz, tid, t1, last, label, pl, pk}: the frequency + the ID text, never a bare
  handle): on a VFO while it was heard within 120 s (`BH_ID_HEARD`) and the view is at Now the graph follows the
  present; otherwise its own view end (`bhIdOwnEnd`, like an earlier frequency's End) at its last heard second.
  A press picks a row of this connection's answer as it is (the row is the receiver's word: no check; its view's
  end from the row's last heard second). A pick restored at load or after the lost state heals is checked before
  it becomes the graph's subject (`IDQ 0:0:500:0:<hex>`, `BH_ID_CHECK`: every ID holding its text, the receiver's
  cap) and follows the present only if that answer says it was heard within BH_ID_HEARD (`bhIdEndOfPick`); one
  shown through a reconnect stays the subject and is checked again after the status (its view not moved). A pick is
  dropped only on evidence about THAT ID: an answer to the check asked for the pick current when it arrives (its
  ID text and frequency), complete (not cut: `ids.length >= total`, no unreadable archive) and without it - gone
  from the recording: the whole signal, no error. Kept in the settings: on the next load the graph waits for the
  status (one pending mechanism, `bhPending` = the earlier frequencies' or the pick's); a receiver without IDs:
  forgotten; no answer to its history / check in 15 s (`BH_ID_WAIT`): the whole signal for now (`bhId.lost`,
  cleared on a reconnect or a new pick).
- Every and a pick are remembered WITH their frequency (`bhUi.idmMhz`, `bhUi.id.mhz`; 4 decimals as the status'):
  when the subject's frequency is another one by any route (the selector, the active VFO followed, a retune, a
  takeover, a reload) it is the whole signal and both are forgotten; a subject not resolved yet (an earlier
  frequency's list or the status not here, a VFO not listed yet) changes nothing and forgets nothing.
- (Until 2026-12-15 - replaced by ONE view for every subject, `bhViewSet`: "The window as a timeline".) Each view had ONE owner of its end (`bhEndOwner` = the picked ID's, the earlier frequency's or the VFO's;
  `bhEndOf`, `bhSetEnd`, `bhEndHome`, `bhVfoEndSet`): every writer - wheel, drag, the pan buttons, Now / End, the
  span select, a takeover - goes through it. Outside the owner a view's end is written only where that view is
  made: a pick (`bhIdPick`; `bhIdEndOfPick` when its check answers, only a view the user has not set), an earlier
  frequency chosen (`bhSetVfo`) or a remembered one without its end (`bhTkResolve`); every later change of
  `bhUi.live` / `t1`, `bhUi.tk.t1` or `bhUi.id.t1` goes through the owner. For every subject at any time: the range ends at the present <=> `bhLive()` <=> Now lit <=> the
  caption says "now" <=> the periodic re-ask runs (tested as a table: 4 views x 2 starts x 9 writers). A pick and
  everything done under it leave the VFO view's own end as it was; an end within 1.5 s of the present (a pan
  forward, a drag to the top) is the present.
- Spans up to the receiver's `span_max` (7 days) - the span select's "7 days" included - ask at most `span_max`:
  the grid's rows are whole minutes and its end is rounded up to a row, so `bhGrid` cuts the row or two past it at
  the old end (604,800 s asked, not 605,340; the graph's bottom pixel or two empty) - the list, the traces and an
  ID's history work there as at 3 days. Over it: no traces, no ID history asked (they would be refused); the graph
  shows the frequency, the caption says "<name>: zoom in" / "no traces: zoom in", the list is the receiver's
  directory - the whole recording's IDs, `IDQ` over 7 days - and its header says so ("over 7 days: the whole
  recording's", and "no traces over 7 days" with Every ID). Traces are drawn and counted only of the span the list
  shows (`bhIdTrCur`: none over `span_max`, none whose span differs from the list's by more than a row and a
  half): the traces' cap ("traces: 64 of N") is said only where traces are drawn (Every ID). A refused question of
  the pick's history (`brg_hist_ids_err`) is said ("The receiver refused <name>'s history for this span (<its
  text>): the whole signal is shown"), never a silent fall back.
- Questions: per kind (q = probe / check / list / find in that order, t = traces) one in flight, the next built
  when sent (a moving view ends with its newest), >= 300 ms apart (`BH_ID_GAP`); a question not answered in
  `BH_Q_LOST` is forgotten (and asked again if still wanted). None while the window is closed, in File mode,
  outside coherent mode, without the capability (or before this connection's status says it) or a subject. A `brg_hist_ids_err` ends the question (an ID's history refused: the whole
  signal; a moment refused: nothing waits for it, the next is asked). The histogram's rows at most 999 with the
  capability (an ID question <= 1000 rows). Every question is strictly formed (integers as digits - the grid's
  ends, rows, the moment's seconds and bearing; the filter lowercase hex): the receiver answers nothing else
  (tested: every question of `t_wire` against its grammar).
- The receiver's read limit (its fix round 1: 64 MiB a question): an `IDQ` answer with `cut` - the count "at least
  N", the control "(N+)", the header "list: a part (read limit)"; traces with flag 16 - "traces: a part (read
  limit)" (also with "N of M"), and a pointed moment's IDs "of what was read: a part"; an ID's history (the
  `RHT3` trailer's flag 16) - the caption's words "a part: the receiver's read limit was reached - the rest of the
  span is not in it". Never shown as the whole.
- A bearing can be null anywhere (heard, no bearing): "—" in the list, no mark and no "0°" at a moment, no trace
  point (a trace row 0xFFFF with a count lights the strip only), "no bearing" for an ID's moment. Dir mode (0:0,
  over 7 days): the rows' counts and times are the whole recording's (their tooltip says "In the recording"), no
  strip, no bearing.
- Replay, Export and Delete stay the whole signal's (the frequency's rows): Replay's tooltip says so while an ID
  is picked, Delete's that it deletes the whole signal and every ID; nothing claims to be the ID's. Replay's
  pre-check (`bhRpEstimate`, "too long for a replay") works with a pick: the ID's histogram's watched seconds
  (`mon`) are the frequency's.
- The live frames (`BRG_HIST_LIVE`; since 2026-12-15 no IDs tab - always subscribed in LIVE): not subscribed while the IDs tab stands in the live plot's place (a page that
  does not show it does not fetch it); the Live tab subscribes again and the receiver sends its ring first
  (LIVE_ROWS a VFO, `seq` 0): the waterfall is whole at once. The replay's estimate keeps the last frame rate seen.
- The frequency select (P20): as wide as "D0 1090.0000 MHz" (its frequency and unit) where the top line has the
  room - the Recording text whole beside it (`bhHeadFit`, measured, not tried); else as before (102 px, the
  frequency cut): at 1920 and 2560 px whole; at 1600 px not - the top line is 549 px, the wider select (+32 px)
  would cost the Recording text its "every 1 s" (it already drops "since ..." there). An earlier frequency's select
  is wide as before.
- The Recording popover: the IDs switch (`#dr-ids`, `BRG_HIST_IDS:0|1`) shown only with the capability; the
  Bearings window's store lines say "N ID results not kept" beside the store's error when the status'
  `ids.dropped` is above 0 (its tooltip: the queue full, the caps, a failed write).
- Gaps of the wire (reported, not worked around): an ID's moment has no lobe (closed 2026-12-20: "The lobe per
  ID"); `BRG_HIST_IDT` has no per-row count
  of the IDs heard (a pointed moment of a cut
  trace set can only say "up to N more may have been heard" - a u16 per row would make it exact, cheaply: the
  pieces' heads are read anyway).

**Not in this round** (decision 9): per-ID export files (cheap: an `idp` reader exists - a CSV per ID is ~60
lines), the map replay per ID (the replay's bearing lines would take an ID's points instead of the lobe peak - a
page change plus `BRG_HIST_AT` per second, which exists), a per-ID delete (needs rewriting the pieces of a key:
moderate), IDs in `BRG_HIST_LIVE` (moderate: the open pieces are in the worker), the AI assistant (an MCP tool over
`ids_list` / `id_at`: cheap).

### An ID on every frequency, jumping to activity (2026-12-06)

Two additions for the page, reading only - nothing is stored differently (`bearing_history.cpp` "an ID on every
frequency, jumping to activity": `x_dir` / `x_tracks`, `ids_where`, `x_hist`, `x_at`, `ids_traces_x`,
`each_heard_min`, `sec_mask`, `next_run`, `activity`; `bearing_ids.cpp` `xhandle` / `parse_xhandle`,
`plugin_ok`, `unhex_lc`). The contract both authors worked from was the orchestrator's NAV_WIRE (job c76725df);
this is the wire as built - where it differs from that file, the paragraph says so ("deviation").

1. **One ID across frequencies.** The history is keyed by track (a frequency) + ID text, so a trunked radio that
   talks on another voice channel at every call has its history on several tracks. One radio = the same ID text
   AND the same plugin (the directory `ids` holds both; "1203" of `p25` on two channels is one radio, "1203" of
   `ism` something else; an empty plugin matches only entries without one). `BRG_HIST_IDW` lists its tracks; the
   handle `X<plugin>.<hex>` asks the existing forms over all of them, reading only the points its plugin reported
   (every ID entry of a piece's head carries its plugin; fix round 1, F6). **The limit**: the directory is keyed
   (track, text) and keeps the LATEST non-empty plugin, so a text heard on ONE frequency under two decoders in
   turn (a VFO whose decoder was changed: "1203" of `dmr`, later "1203" of `p25`) has one entry there, under
   `p25`: `BRG_HIST_IDW:..:dmr:..` does not list that track and `Xdmr` does not find the dmr era there (its points
   are stored; the `I` handle of the track - the text under any plugin - shows both eras); `Xp25` reads only the
   p25 points on it. A directory per (track, text, plugin) would lift it - a change of what is stored, outside
   this work (`t_nav plug` fixes the behaviour). The filter itself works per ID per MINUTE piece: a piece (one
   minute of one track) keeps ONE plugin per text too - the latest non-empty one reported in that minute
   (`Piece::add`, `bearing_ids.cpp`). So (a) a text reported under two decoders within one minute counts that whole
   minute under the later one (the review's `plug2`, `out2_plug2.txt`: "1203" of `dmr` 1200..1229 s, of `p25`
   1230..1259 s - `Xp25` counts 1200..1259, `Xdmr` nothing); (b) points reported with an empty plugin before the
   decoder named itself count, in the minute it named itself, under that decoder, and in a minute of their own
   under none that the track's directory entry has ("77" without a plugin 100..199 s, of `p25` 300..399 s on
   another minute: `Xp25` finds 300..399 only, `X.` nothing); the `I` handle shows every point.
2. **Jumping to activity.** `BRG_HIST_NEXT` finds the nearest run of heard seconds before / after a time over the
   subject's whole recording; `BRG_HIST_ACT` counts heard seconds per row over a long span (the overview strip).

**Indexes** (additive, built at the store's open - `CREATE INDEX IF NOT EXISTS`, an older program ignores them):
- `ids_tp ON ids(tid, plugin)`: the directory's entries of an ID text without a scan (IDW, the X handle's
  tracks). The directory is keyed (track, tid): without it IDW scans every entry.
- `mins_on ON mins(track, t, non) WHERE non > 0`: a track's heard minutes in time order without reading the
  minute rows (their histograms are inline in the row: a scan of `mins` reads them). Partial: only heard minutes,
  so a long silence costs nothing to skip.
Built on a store of 300,200 directory entries + 80,640 minute rows: 162 ms once (the first open after the
update); on the review's 1.14 GB store (real-size minute rows) 2.6 s cold, 0.34 s with the file in the page
cache - once, at the first open after the update; query plans checked (`t_nav idw`: `SEARCH ids USING INDEX
ids_tp (tid=?)`, `SEARCH mins USING COVERING INDEX mins_on (track=? AND t>? AND t<?)`). The write path with
them: a flush of 16 minute rows 0.47-0.57 ms against 0.31-0.34 without (the review's measurement; `mins_on`
is updated per heard minute row). Each is built on its own after the schema (fix round 1, F7): one that cannot
be built (a full disk, an object of its name in the way) is said in one stderr line and the store opens and
records as before; the questions that use it still answer, from the tables (IDW / the X tracks a scan of `ids`,
NEXT / ACT of a VFO the minute rows) - slower, never refused (`t_nav idxfail`). The scan is NOT charged against
the read limits (fix round 2, G3 - said, not changed: it is one SQLite step that cannot be cut midway; only the
rows it returns are charged): the review's `p_nav noidx 500000 4 300000 48` (2,000,000 minute rows, warm cache) -
NEXT of a track 206-221 ms against 0.1 with the index, ACT of a track whole 256 ms against 24, IDW / NEXT of an X
113-118 ms against 0.1. Only after a failed build, which stderr says; every open tries to build it again.

**"Heard"** - one meaning per subject, the seconds its `BRG_HIST_Q` rows count as heard (`on`):
- An ID (`I` / `X`): a second with a point of it (any track of an X handle; a second heard on two tracks is ONE
  heard second in NEXT / ACT, and both points count in the X history).
- A VFO / track: a watched second with a MUSIC frame (`secs.nf` > 0; per minute `mins.non`, the seconds of the
  minute with frames). A watched second WITHOUT a frame is one whose MUSIC did not run: the VFO's squelch was
  closed (the FFT squelch, or the Digital squelch of a decoder, which publishes the VFO's DoA only while it has
  the signal - `publishFromCovariance`). So with the squelch OFF every watched second is heard (the e2e test's
  P25 VFOs: one run over the whole 130 s, `t_nav_e2e`), and NEXT / ACT of a VFO tell "the VFO was on that
  frequency with DoA", not "a signal was there"; with a squelch on (the trunk following's voice VFOs always have
  one: the Digital squelch for a digital traffic channel, the FFT squelch for an analogue one -
  `trunk_follow.cpp`, `DEC_SQUELCH_METHOD` "FFT" with `ANALOG_SQ_DB`) they find the transmissions. The page should
  say what it jumps to for a VFO.
- NEXT and ACT of a VFO also read the worker's open minute (its closed seconds are in the store): a run that
  ended a few seconds ago is found, and counted (fix round 1, F5; before, ACT counted closed minutes only and a
  VFO heard for 40 s answered `0:0` with nothing).

**Wire** (on the transport list: `BRG_HIST_IDW:`, `BRG_HIST_NEXT:`, `BRG_HIST_ACT:`; the X handle rides on the
`BRG_HIST_Q:` / `BRG_HIST_AT:` / `BRG_HIST_IDT:` entries). Every question runs on the worker thread in the
per-page queue (`post_question` kinds 4 IDW, 5 NEXT, 6 ACT; slot = the VFO, `Q_VFOS` for a track, `Q_ID` for an I
/ X handle and IDW: a newer question of the same kind and slot replaces a waiting one). **A replaced question gets
no answer.** Every `T<track>` shares ONE slot (`BRG_HIST_ACT` of T1 and T2 sent at once: a question still waiting
when the next came is replaced - in the review's queue test, before the worker ran, only T2's was answered;
`out_queue.txt`, nothing says a question was replaced), and every `I` / `X` handle and
`BRG_HIST_IDW` share another: a page that asks about several tracks or IDs at once sends them one after another
(the next when the last is answered), or keeps the req of each and asks again for one not answered.

- Status (`brg_hist`): `"ids":{"v":1,"on",...,"across":1}` and `"nav":1`. A page shows the controls only when the
  key is in a status received on the current socket.
- Subjects: `<vfo 0..15>`, `T<track>`, `I<track>.<hex>`, `X<plugin>.<hex>`. `<hex>` = the ID text's UTF-8 as
  lowercase hex pairs, not empty, <= 600 characters; `<plugin>` `[a-z0-9_]*` (<= 32), `X.<hex>` = the empty
  plugin; the first `.` separates (a plugin has none). In the new forms an `I` handle must be written as the
  receiver writes it (lowercase, the track's digits without a leading 0): else no answer. A VFO number 16 or more
  (the receiver's question slots: 0..15): refused, `{"brg_hist_ids_err":{"req","q":"BRG_HIST_NEXT"|"BRG_HIST_ACT",
  "err":"no such VFO: <n>"}}` (deviation: the contract's "unknown subject" refusal, made concrete - a VFO 0..15
  that does not exist answers `found` false / zero rows, as Q does). An unknown track or ID: an answer with
  nothing in it (as the ID forms). IDs off (`BRG_HIST_IDS:0`) refuses nothing: the stored ones answer.
- Times (fix round 1, F9): a time beyond 2^53 s (either sign) makes a question malformed - no answer - in every
  form that takes one: `BRG_HIST_Q` / `BRG_HIST_AT` (VFO, track, I, X), `BRG_HIST_IDQ`, `BRG_HIST_IDT` (here
  new: they took any 64-bit time, and `BRG_HIST_AT:..:X..:9223372036854775000:9223372036854775000:-1` overflowed
  in `0.5 * (t0 + t1)` - UBSan, the review); NEXT / ACT take at most 12 digits, the exports' spans end by 2100
  (as before). Nothing else changes for the old forms: every time a page sends is far below.

`BRG_HIST_IDW:<req>:<plugin>:<hex>` - where the ID was heard (the directory only, the whole recording):

    {"brg_hist_idw":{"req":3,"id":"1201","plugin":"p25","total":2,"n":2,"tracks":[
      {"track":4,"mhz":460.125,"vfo":1,"h":"I4.31323031","label":"Unit 1201","packet":false,"first":s,"last":s,
       "recorded":k}, ...],"ms":0}}

`tracks`: newest `last` first (then the track), at most 64 (`n`; `total` = all); `vfo` the VFO on the track now,
-1 none; `mhz` the track's frequency (6 decimals); `h` its I handle; `label` the latest; `recorded` = the
directory's `npts`. Nowhere: `total` 0, `tracks` []. Malformed (no answer): not 3 fields, a plugin outside
`[a-z0-9_]*`, the hex empty / odd / uppercase / over 600.

**The X handle** - over the tracks of the ID whose directory first..last meets the span (the reading's start
first: newest `last` first - clipped to the span's end - for the backward forms, oldest `first` first - clipped to
its start - for NEXT forwards), at most 64 (`X_TRACKS_MAX`); more: the cap is said (below). Among tracks alike
(heard on both sides of the span's end: the directory's first..last says no more) the ones with the most points
recorded (`npts`), then the lowest track number (fix round 1, F10; before, the lowest track numbers - a past span
with more than 64 such tracks could leave out the ones heard in it). The rule that remains: with more than 64
tracks alike, the 64 busiest over the whole recording, which need not be the busiest in the span - the cap is
then said (`cut_cap` / flag 4 / 64; `t_nav xcap70`). The read limit (64 MiB, `ID_READ_MAX`) holds over all its tracks
together (`each_piece_x`: one reading of every track's pieces and blocks, newest first - a cut is the newest part
of the span over all of them). Same bounds as an I handle (history / traces <= `span_max`, moments <= 3600 s).
- `BRG_HIST_Q:<req>:X<plugin>.<hex>:<t0>:<t1>:<rows>[:<frame>]` -> type 12 sub 1 as an I handle's, header vfo -1,
  track 0: the points of all its tracks in one histogram (a second heard on two tracks: both points count -
  the row's heard share is capped at 1 - 255 - as before); watched = the
  union of its tracks' watched seconds (rows under a minute: a second watched on two tracks once; per-minute rows:
  the minutes' sum, at most the row's length). `RHT3` trailer flag 64 = more than 64 tracks in the span
  (deviation: the contract named "flag 4 / `cut_cap`", but the trailer's 4 is taken; 64 is new).
- `BRG_HIST_AT:<req>:X<plugin>.<hex>:<t0>:<t1>:<b>[:<frame>]` -> an I handle's moment answer with `"id"` = the X
  handle, `"track"` / `"mhz"` those of the point found (none: `"track":0`, `"mhz":null`), `"plugin"` echoed,
  `"cut_cap"` (more than 64 tracks). The point nearest `b` over every track (b < 0: nearest the middle).
- `BRG_HIST_IDT:<req>:X<plugin>.<hex>:<t0>:<t1>:<rows>:<frame>:<max 1-64>` (exactly these 7 fields; no handle
  list) -> type 12 sub 3, header vfo -1 track 0; each entry one TRACK: first string `I<track>.<hex>`, second the
  track's frequency in Hz as decimal text ("460125000"); rows = that track's trace of the ID, on the grid and with
  the rules of `ids_traces` (the same float table: an entry equals that track's `BRG_HIST_IDT` trace of the I
  handle - tested); entries newest heard (in the span) first; `total` = tracks with a point in the span; flag 4 =
  more tracks than listed (the cap min(max, 64, 290000 / (3 rows + 96)) or more than 64 in the directory), 8
  per-minute rows, 16 the read limit, 1 / 2 as before.

`BRG_HIST_NEXT:<req>:<subject>:<t>:<dir>:<gap>` - the nearest run of heard seconds beyond `t`:

    {"brg_hist_next":{"req":10,"vfo":-1,"track":0,"h":"<subject as sent>","t":t,"dir":-1,"gap":30,"found":true,
      "t0":s,"t1":s,"n":k,"to":s,"arch":false,"ok":true,"cut":false,"cut_cap":false,"ms":1}}

- `dir` -1: the newest heard second < t, extended backwards while two neighbouring heard seconds are at most `gap`
  apart; 1: the oldest > t, forwards. `t0` / `t1` the run's first / last heard second (inclusive), `n` its heard
  seconds. `vfo` the VFO asked or -1; `track` the VFO's / track's / I handle's track, 0 for X; `cut_cap` only for
  X. `t`: digits (<= 12) with an optional fraction of 1-9 digits, floored; `dir` exactly `-1` or `1`; `gap` 1-86400
  (digits, <= 5). Anything else: no answer.
- Searched: the subject's whole recording (store and archives) from `t` away, in reading order, within the read
  limit `NAV_READ_MAX`: 6 MiB a question (fix round 2, G2; 2 MiB in fix round 1, F1; before, `ID_READ_MAX` 64
  MiB). A bound on the work, not on time: counted before each unit is read, in a unit of the time of one byte of
  an ID piece's head (`ID_READ_MAX`'s byte, ~15 ns on the dev machine), each charge the MEASURED cost of what it
  charges (`t_nav cost`; the table under **Costs**): a store query of ten minutes' seconds 520 + 5 a row it passes
  + 11 more a heard row (~7.8 us, 75 ns, 165 ns), a store minute row 9 (~140 ns), an archive block of minutes its
  bytes, an archive block of seconds 18 a row + 17/32 a byte (~270 ns a row decoded, up to ~8 ns a byte inflated),
  an ID piece its head / points bytes, an archive ID block its bytes. 6 MiB = 80-125 ms of the costliest
  readings here (load 3-4: heads of 100 IDs a minute, ~20 ns a unit - 8 MiB took 163-166 ms there, over the
  150 ms budget, in the first final run -, archived seconds with noisy lobes, a damaged store's empty queries). The same store gives the same answer, cut at the same place, whatever the machine's load - a time
  bound would not, and could not be tested. Before fix round 2 a store row of seconds counted 400 (it takes
  ~0.2-0.4 us): 2 MiB was 5-9 ms of a store's reading (the review); an archive block of seconds counted its bytes,
  at least 32 a row (fix round 1: by its bytes alone 2 MiB held 30 days of a steady beacon, 1.4 s - `beacon 30 7 30
  0 30`).
- A step's first unit is read whatever it costs (fix round 2, G1): the first minute the reading reaches (a minute
  row, an archive block of minutes, an ID piece or archive ID block), and the first heard minute's seconds - the
  bound applies between units, never inside the first. One layout takes that over the budget (the third review,
  2026-12-07, not fixed): an X handle's first unit is one archive ID block PER TRACK, up to 64 - with 64 archived
  tracks of 300 IDs a minute a step counts 13.8 M (2.2 x the bound) and takes 214-286 ms, at every step of the
  walk (3-5 steps, 425-690 ms in all); the answers stay right. Within budget at 32 tracks x 300 IDs (94-138 ms),
  64 x 100 (87-108 ms) and for the same tracks still in the store (101-124 ms): the threshold is about tracks x
  IDs a minute > 6,400, archived. Before, a block was refused whole: a step whose first
  partly heard minute had its seconds in two archive blocks charged over the limit together answered `cut`,
  `found` false - and so did every repeat (the review's beacon heard 60 s of 61 with random lobes, 1.49 MB a
  block); an I / X NEXT on a busy track (300-500 IDs a minute) answered `cut`, `found` false after ~10-14 h of
  heads with nothing to continue from (`p_nav busyid`).
- `to` (fix round 2, G1; in every answer): the second the search reached - dir -1: every second in [`to`, `t`) was
  searched; 1: every second in (`t`, `to`]. `found` true: the run's far end (`t0` for -1, `t1` for 1). `cut` true +
  `found` false: where to ask again from - never `t`. Neither: the recording's edge searched to (dir -1 its first
  second, 1 its last; `t` when `t` lies beyond it or there is no recording).
- `found` false, `cut` false: nothing beyond `t`. `cut` true + `found` false: nothing heard in what was read - from
  `t` to `to`. `cut` true + `found` true: the run is the nearest, AS FAR AS READ: `t0` / `t1` are heard seconds and
  `n` the heard seconds between them - exactly (fix round 1, F3; before, a minute taken by its count put the end on
  the minute's near edge and its whole count into `n`). A run complete before the limit is never `cut` (its next
  heard second was seen beyond the gap, or nothing unread can join it). The search never skips: a cut means it
  stopped at the limit, never a further run reported as the nearest (R-cut).
- **A walk** (what a page does with a cut; `walk_to` in `t_nav` is the model): ask again with `t` = `to` while the
  answer is `cut`. With nothing found yet, `cut` + `found` false says "nothing back to `to`" (forwards: "nothing
  up to `to`") and the page asks again from `to` - a press may take a bounded number of steps, then say so and
  offer more. With a run found (dir -1; 1 mirrored): an answer whose run ends (`t1`) within `gap` of the run's far
  end continues it - add its `n`, its `t0` is the far end now, nothing counted twice, nothing skipped; an answer
  with nothing within `gap` of the far end (found false with `to` at least `gap` beyond it, a run further away, or
  not `cut`) completes it. A walk finds exactly what one unbounded search finds (`t_nav walk`: every subject kind,
  limits from 0 to the real one, both directions, 3,840-4,800 walks a world; `busy`, `beacon3` - the review's
  `busyid` / `beacon2` worlds).
- `ok` false: a file the search REACHED could not be read (an archive file listed unreadable, or failing to open,
  in the part read; fix round 1, F8; before, any such file in the search's direction made it false even when the
  run was found complete in a newer one); or a heard minute it read to the second has none of its seconds
  anywhere (minute rows that say heard seconds the store and archives do not hold - a damaged store; fix round 2,
  G4; before, `ok` true and the minute skipped as silent). Such a store's empty queries are charged (520 each), so
  its search is bounded like any other: `t_nav year 30 1` (a year of minute rows heard 30 s each, no seconds) -
  steps of 88-98 ms, `ok` false, the whole year in 6 steps (the third review; `year 20 7`: 4 steps of 78-84 ms;
  before: 121-300 ms a step, `found` false with `ok` true - the review); BRG_HIST_ACT
  says it with flag 2. `arch`: archives were read.
- How (VFO / track): its heard minutes from `mins_on`, the open minute and the archives' minute blocks (only the
  blocks' integer columns: `File::block_cols`), merged in reading order; a minute whose seconds are all heard, or
  whose unheard ones are fewer than the gap and which lies within the gap of the run, is taken by its count; the
  run's ends and any minute that may break it are read to the second (`sec_mask`: the store's seconds, ten
  minutes at once, and the archives' blocks of seconds of every file meeting that minute - a minute's seconds can
  be in two chunks, one archived). Archive files are opened only when the reading reaches them, each ONCE a
  question whatever reads it (`NavFiles`: the minute blocks, the blocks of seconds, the ID blocks - before, every
  minute read to the second opened its file again, 26 times a file in the review's beacon). (An ID / X: the
  pieces' heads give first / last / points per minute; the points are decoded only where the head cannot answer:
  the minute holding `t`, a minute heard on two tracks whose first..last overlap, a minute whose points may hold a
  gap wider than `gap` inside. Its archive files too are opened in reading order, by the newest - forwards the
  oldest - minute their ID blocks hold, and none after the reading stops (fix round 1, F2; before, every file
  whose ID blocks met the span was opened first: 200 files for the newest call).)

`BRG_HIST_ACT:<req>:<subject>:<t0>:<t1>:<rows 1-2000>` - heard seconds per row, binary type 12 sub 4,
little-endian, 64-byte header then rows x u16:

    u32 12, u32 4, u32 req, i32 vfo (-1 none), i64 track (0 for X), f64 t0, f64 t1, u32 rows, u32 flags,
    f64 c0, f64 c1, then rows x u16 (heard seconds in the row, saturating at 65535; row 0 the newest)

- The grid is BRG_HIST_Q's: row r = [t1 - (r+1) bin, t1 - r bin), bin = (t1 - t0) / rows. Rows under a minute:
  every heard second in its own row - row for row BRG_HIST_Q's heard rows, except a second whose middle lies
  exactly on a row edge (below: they may differ by a row there - 38 of 120,176 heard rows under a minute in the
  review's `small`; never when a row is a whole number of seconds). Rows of a minute or more (flag 8):
  each minute's heard seconds in the row of ITS MIDDLE - for every subject, an I / X too. BRG_HIST_Q's rows put
  each point (an I / X) in its own second's row, so where a row boundary cuts a minute the two can differ by a
  row (the review's `out_wire3.txt`: of 210 heard rows 10 only in Q, 13 only in ACT): ACT is the overview, Q the
  history. A span not on whole minutes: its first / last minute counted only when its middle is inside - for an
  X, from every track heard in those minutes, also one heard there only before `t0` / from `t1` on (fix round 1;
  before, its tracks were those heard within `t0..t1`, and such a minute lost that track's count). A row's edge:
  ACT computes rows in integers (a second's middle, a minute's middle, times 2), so a second exactly on an edge
  goes to the same row on every machine and build; BRG_HIST_Q divides in floating point (`-ffast-math`): there
  the two may differ by a row (fix round 1: found by the review's small world at 2000 rows of 135 s). `t0`, `t1`,
  `rows` are answered as asked except `0:0`.
- `0:0` = the subject's whole recording; the header's t0 / t1 say which span, rounded out to whole minutes (so a
  minute's row is the one of its middle; deviation: the contract left the rounding open). A VFO / track: from its
  oldest minute held (the archive files' - also one not readable now, by its last known tracks or, not known,
  from the track's first second -, the store's and the worker's open minute; not before the track's first
  second) to its last second (the open minute's end); an I handle: its directory entry's first..last; X: the
  union of its tracks' entries. Nothing: t0 = t1 = 0, c0 = c1 = 0, rows of 0. `t0`, `t1` <= 12 digits, rows <= 4
  digits; t1 > t0 or 0:0, else no answer.
- `c0..c1` the part the counts cover (rows older than c0: unknown, not silent). A VFO / track: its whole span
  (c0 = t0) unless cut; an ID / X: at most the newest `span_max` (c0 >= t1 - 604800), less under a cut.
- Flags: 1 archives used, 2 something the answer needed could not be read (a file in its part of the span; its
  rows count what was readable), 8 per-minute rows (a minute in the row of its middle - always with a bin >= 60
  s; the counts exact), 16 cut by the read limit (c0 says from where; older rows 0), 64 more than 64 tracks (X;
  deviation: an additive flag the contract did not name). 32 ("coarse": a VFO's minute count spread over its
  seconds) is no longer sent (fix round 1, F4: a minute heard 10 s was 0 in every row of 2000 rows of 30
  minutes; a page may keep reading it as before - it never comes). A VFO / track counts the open minute's stored
  seconds too (F5). A VFO / track under a minute: a minute heard throughout from its count, every other heard
  minute from its seconds (`sec_mask`), newest first, within `ACT_READ_MAX`: 10 MiB counted with NEXT's charges,
  ~150 ms of the costliest reading here (fix round 2, G2; before, 4 MiB with a store row of seconds at 400 - the
  newest 12.3 h of 33 h x 2000 of a beacon in the store, 37 %, in 5-9 ms; the review). One question a view, not a
  walk: its bound decides what the page shows. The page asks `0:0` with the strip's pixels as rows, so a recording
  under ~33 h gets rows under a minute. 33 h x 2000 whole (`t_nav beacon3`, load 3.6): a signal in the store (any:
  a beacon heard 7 s of every 30 s for 10 days, 15.7 ms), a signal archived heard 7 s of every 30 s (69 ms), the
  steady beacon's 30 days archived, the review's layout 2; NOT whole: a signal archived heard most seconds
  of every minute, but not all, with noisy bearings - the bound holds about 65,000 archived heard seconds at such
  lobes (~160 units a second), so the cut starts at roughly 55 % duty and depends on the bytes a row (58 s of 60,
  60 of 61: the 33 h cost 260-280 ms to read here - cut at ~57 %, the newest ~19 h, in 150 ms; 16 h x 1000 whole,
  124 ms; 40 s of 60: cut at ~82 %, 148 ms - the third review) and with random (incompressible) lobes (stored by deflate,
  ~2.8 ns a byte, charged as noisy ones, 3x their time: the newest 42 % in 47 ms; 16 h x 1000: 88 %). A minute heard
  throughout is taken from its count, so a signal heard EVERY second costs nothing here. (A decoder of a block's
  `t` / `nf` columns alone - they come before the lobes - would make these whole; not done in this round.) Beyond
  the bound: cut (flag 16, c0 the end
  of the minute where it stopped: every row from c0 on is exact). An ID / X under a minute: the exact seconds with a point (from the points); a
  minute or more: from the heads (points per minute; a minute heard on two overlapping tracks read from its
  points, a second once).
- Cost (VFO / track, rows of a minute or more): the heard minutes' index and the archives' minute-block columns -
  no block of seconds, no histogram is decoded (rows under a minute read the partly heard minutes' seconds, within
  `NAV_READ_MAX`); the budget asked for no archive block decoded "unless measured cheap": the minute blocks'
  integer columns (part 0 of a CODEC_MINS block, ~115 bytes a file-day for one VFO) are read - 200 day files in
  36-49 ms, 23 kB read (`t_nav files`), so they were kept rather than a file-range estimate.

**Costs** (the worker itself, x86 dev machine under load ~4-10, best of 3; `t_nav idw`, `t_nav files 200`, `t_nav
host 7 100 [x]` - the stores built by the real writer in the worker's loop order: a write every 5.0-5.2 s, a chunk
every 60 s of writing, archives by the rotation):

  | question | store | time | read |
  |---|---|---|---|
  | `BRG_HIST_IDW`, a text on 200 tracks (64 listed) / an ordinary one / one nowhere | 300,200 directory entries over 200 tracks | 0.14 / 0.03 / 0.01 ms | the index |
  | `BRG_HIST_ACT` VFO `0:0`, 2000 rows (its whole recording) | a VFO heard ~13 min a day for 200 days: 200 archive day files + the store | 36-49 ms (two runs) | 200 files opened, 23 kB |
  | ... the last 30 days, 720 rows / the last day, 1440 rows / the last hour, 3600 rows (coarse) | the same | 8.7 / 1.9 / 1.9 ms | 30 / 1 / 1 files |
  | `BRG_HIST_NEXT` VFO from the end, gap 60 (the newest call) | the same | 3.8 ms (before the lazy opening: 52 ms, every file opened) | 2 files, 107 kB (the store's seconds of the run's ends) |
  | ... from the middle back, gap 60 / forward, gap 1 / from before the start | the same | 4.7 / 4.5 / 4.7 ms | 4 / 2 / 2 files |
  | ... the worst case: a second VFO watched as long, heard only on the first day - from the end back, every file's minute columns read | the same | 33 ms | 200 files opened, 16 kB |
  | `BRG_HIST_ACT` X / I `0:0`, 2000 rows (heads, the newest `span_max`) | 7 d x 100 IDs every second, one track (`idp` 64 MB, heads 10 MB) | 208 / 210 ms | 10 MB of heads, 0 points |
  | `BRG_HIST_ACT` I, the last hour, 3600 rows (points) | the same | 4.4 ms | 386 kB, 61 ID sections |
  | `BRG_HIST_ACT` VFO `0:0`, 2000 rows | the same | 1.7 ms | 161 kB |
  | `BRG_HIST_NEXT` X / I from the end, gap 1 - ONE run over the whole week (the worst case within `span_max`) | the same | 227 / 210 ms | 10 MB of heads |
  | `BRG_HIST_NEXT` X from the middle, back (half the week) | the same | 108 ms | 5 MB |
  | `BRG_HIST_NEXT` VFO from the end, gap 1 (the whole week one run) | the same | 1.8 ms | 422 kB (minute index) |
  | `BRG_HIST_ACT` X `0:0` / I (one of its tracks) | 7 d x 100 IDs every second, on 2 tracks 20 min each in turn | 240 / 117 ms | 10 / 5 MB |
  | `BRG_HIST_NEXT` X, the whole week one run (back / forward) / I (its last 20-min run) | the same | 220 / 233 / 1.1 ms | 10 MB / 21 kB |
  | `BRG_HIST_Q` X 7 days, 1000 rows / the sum of the two I handles' | the same | 669 / 324 + 359 = 683 ms (0.98 x) | 63.7 MB (the limit: 64 MiB) |
  | `BRG_HIST_IDT` X 7 days, 2000 rows / the sum per track | the same | 253 / 128 + 120 = 248 ms (1.02 x) | 10 MB of heads |
  | `BRG_HIST_AT` X 3600 s / the sum per track | the same | 3.9 / 1.3 + 2.4 = 3.7 ms (1.05 x) | 386 kB |
  | `BRG_HIST_IDW` (2 tracks) | the same | 0.0 ms | |
  | **Fix round 1** (load 12-20; `t_nav beacon 10 7 30 1 30`, `t_nav idfiles 200`; the review's numbers at load 21 beside) | | | |
  | `BRG_HIST_NEXT` VFO, gap 30, a beacon heard 7 s of every 30 s for 10 days, noisy bearings (every minute read to the second - the worst reading) | 10 day files, 54.7 MB | 19-21 ms a step at load 8 (cut at 2 MiB, ~8 h); the walk from the far end 29-30 steps; before: 770 ms here, 1740 ms in the review, 50.6 MB, 260 file opens | at most 2 files opened a step (each once) |
  | ... steady bearings for 30 days (rows of under a byte: counted by the rows) | 30 day files, 1.8 MB | 17-21 ms a step at load 11, 42-43 steps; by the bytes alone (the first fix) 1.4 s, the whole 30 days in one answer | at most 2 files a step |
  | ... gap 1 (the newest burst) / gap 86400 (every minute by its count) | the 10 days | 0.5 / 7.9 ms (load 12; the re-review: 0.4 / 14.2 ms at load 11.5) | 0 / 10 files |
  | `BRG_HIST_ACT` VFO 0:0, 2000 rows / the last 6 h, 2000 rows (by the second) / the last 30 h (by the second) | the 10 days | 5.2 ms (load 27) / 13.0 / 40.2 ms (load 8); the 30 h cut at 4 MiB counted, the newest 19 h covered (flag 16); the steady beacon's 30 h whole, 31 ms | 10 / 1 / 1 files |
  | `BRG_HIST_NEXT` VFO / I / X from the end, gap 60 (the newest call) | a VFO heard ~5 min of 25 a day for 200 days with an ID, a second VFO every 3rd day: 200 day files + the store | 6.8 / 2.4 / 2.6 ms; before: 6.5 / 55.5 / 53.8 ms (review: 4.5 / 38.9 / 62 ms) | 1 / 1 / 1 files; before 2 / 200 / 200 |
  | ... from the start forwards / from the middle back / forwards | the same | VFO 7.1 / 7.8 / 6.0, I 2.4 / 2.5 / 2.2, X 2.6 / 2.7 / 2.4 ms; before I / X 28-55 ms | 1 / 2 / 1 (VFO), 1 (I / X); before 100-200 |
  | `BRG_HIST_ACT` VFO / I / X 0:0, 2000 rows | the same | 47 / 4.5 / 4.6 ms (review: VFO 61 ms) | 200 / 7 / 7 files |
  | `BRG_HIST_Q` X the last day, 1440 rows / `BRG_HIST_AT` X the last hour / IDW | the same | 9.6 / 2.4 / 0.2 ms | 2 / 1 / 0 files |
  | **Fix round 2: the charges** (`t_nav cost`: every question unbounded, best of 5, load 3.6; the time of a kind = the question's time over its count, where it is nearly all the question reads) | | measured | charged (units of ~15 ns) |
  | a store query of ten minutes' seconds, rows or none | a year of minute rows heard 30 s each, no seconds: 52,560 empty queries + 525,600 minute rows, 485 ms | ~7.8 us | 520 |
  | a store row of seconds passed / heard | a 2-day beacon in the store heard 7 of every 30 s / 58 of 60: 33 h x 2000 by the second, 118,798 rows, 15.3 / 25.1 ms | ~75 ns / ~165 ns more | 5 / +11 |
  | a store minute row | a year of minute rows heard throughout (by their counts): 525,600 rows, 67-76 ms | ~140 ns | 9 |
  | an archive block of seconds: a row / a byte | steady bearings (rows under a byte): 118,195 rows, 31.5 ms; noisy 7 of 30 s: 6.9 MB, 67 ms; noisy 58 of 60 s: 28.6 MB, 258 ms; random lobes: 42.2 MB, 120-142 ms | ~270 ns a row; ~5-8 ns a byte (noisy), ~2.8 (random: stored by deflate) | 18 a row + 17/32 a byte |
  | a byte of ID heads (store) / of an archive ID block | a track with 500 IDs a minute for 6 h: 1.31 MB of heads, 20.1 ms / archived 1.83 MB, 22.5 ms | 15.4 / 12.2 ns | 1 / 1 |
  | time over charge, every question measured | the above, 23 questions | 11-16 ns a unit (random lobes 5.8: overcharged) | |
  | **Fix round 2: the bounds** (NEXT 6 MiB, ACT 10 MiB; `t_nav beacon3` / `busy` / `year` / `host`, load 3.1-3.3; walks from the far end, best of 3) | | | |
  | `BRG_HIST_NEXT` VFO / track, gap 30, the beacon heard 7 s of every 30 s for 10 days, archived day by day / all in the store / half and half | 10 day files / the store / 5 files + the store | the walk 8 steps, the worst 74-79 ms / 2 steps, 95 ms / 5 steps, 81-86 ms (fix round 1: 29-30 steps of ~20 ms) | |
  | ... heard 58 s of every 60 s, 2 days archived / 60 of 61, random lobes / steady for 30 days | 2 day files 42.8 MB / 62.9 MB / 30 files 1.8 MB | 5 steps, the worst 88-94 ms / 7 steps, 29-36 ms / 8 steps, 88-96 ms | |
  | `BRG_HIST_NEXT` I / X over a busy track (300 IDs a minute for 2 days; 500 for 12 h), from past the ID's last run back and from before its first forward | the store | 2 steps, the worst 89-91 ms / 1 step, 40-41 ms - found (cd13d162: `found` false, `cut` true) | 6.29 / 2.62 M units a step |
  | `BRG_HIST_NEXT` X over the week-long run of 100 IDs a minute (`host 7 100 x`) | `idp` 64 MB | <= 150 ms a step (8 MiB: 163-166 ms) | 6 MiB a step |
  | `BRG_HIST_NEXT` VFO over a damaged store's year (minute rows heard 30 s each / 20 s every 7th, no seconds) | the store | steps of 94 ms / 81-82 ms, `ok` false - the author's check stops after 3; the whole year is 6 steps (461-494 ms) / 4 steps (256-267 ms), the third review (the review on cd13d162: 121-300 ms a step, `ok` true) | |
  | `BRG_HIST_ACT` VFO, the newest 33 h x 2000 (by the second) | the beacon 7 of 30 s: in the store / archived / half and half; 58 of 60 archived; random lobes; steady 30 days | 15.2 ms / 68 ms / 15.2 ms (the newest 33 h in the store); 145 ms cut at 57.6 % (16 h x 1000 whole, 123 ms); 47 ms cut at 42 % (16 h x 1000: 88 %); 31.8 ms - every whole one exact against the model, a cut one from c0 on | |

  Budgets (the work order's; the target is a Pi 4, 3-5 x slower): IDW <= 5 ms - 0.14 ms; X forms <= 1.3 x the sum
  per track - 0.98-1.05 x (checked by `t_nav host 7 100 x`); ACT of a VFO over 200 files <= 150 ms - 36-49 ms; ACT of an
  ID / X on 7 d x 100 IDs <= 300 ms - 208-240 ms, but 326 ms for X on 2 tracks (I 155 ms) in the final run at load
  ~11 (every time there ~35 % up, the ratios unchanged: Q X 918 / 885 ms, IDT X 322 / 328 ms): the budget is NOT
  met under that load. Its cost is the heads: a piece's head holds every ID of its minute (here 100, ~500 bytes),
  inflated and decoded whole for one ID (`bids::dec_head`) - a decoder that skips the other IDs' entries is the
  lever, not built (the I forms share it); NEXT within a day <= 30 ms - 1-5 ms, the worst case over 200 files 33 ms (checked by `t_nav
  files`, also that a search opens only the files it reaches). Over ~300 ms: an X's `BRG_HIST_Q` over 7 days of IDs heard every second, as the I handle's own (600-775
  ms in fix round 3's table): it decodes every point (the history's cells need them) and the read limit bounds it
  (64 MiB over all tracks together - here just under it; more and it is cut, flag 16). Since fix round 1 every
  NEXT stops at `NAV_READ_MAX` (6 MiB counted since fix round 2, 80-125 ms of the costliest readings here): a
  run longer than that holds is answered `cut`, as far as read (the week-long run of 100 IDs above: 6 MiB of its
  10 MB of heads a step, where it was 220 ms), and the page walks on from `to`. The "worst case 33 ms" above was not
  the worst case: the review's beacon took 1740 ms (F1). On a Pi 4 (~3-5x slower, not measured) a step is
  ~0.3-0.6 s: the bound is a count, so it holds the same place there.
  In the e2e test (two P25 VFOs, 130 s): every new form answered in 0.2-1.4 ms over the socket.

**Trunked voice VFOs** (the premise of the X handle; `docs/dev/trunk-following.md`, `trunk_follow.cpp`): a voice
VFO is an ordinary decimator (`DecimatorManager::addDecimator`) set up with the same commands a page sends, so
its frames reach the history like any VFO's, and its frequency picks its track like any VFO's (`track_for`: the
VFO's track while it stays within RETUNE_HZ 10 kHz; beyond, a free track within CLAIM_HZ 5 kHz of the new
frequency, else a new one). So each voice channel of a 12.5 / 25 kHz system has its own track and the radio's
history is spread over them - what the X handle joins. Found on the way, not changed (storage is not in this
work's scope):
- Channels closer than 10 kHz (6.25 kHz systems - NXDN48, dPMR): a voice VFO moved to the neighbouring channel
  stays on its track (the move is under RETUNE_HZ), whose frequency stays the first channel's: two channels'
  history on one track, `mhz` the first's. The X handle still finds every point; per-channel separation is lost.
- Parked between calls the voice VFO is not decimated (`inst->enabled` false) but its MUSIC stays enabled, so it
  stays WATCHED on the last call's track (rows with nf 0 - not heard). Its track's watched time is not the
  channel's air time; heard seconds are the calls (the Digital squelch).
- The retune hold drops the first ~1 s of a call's points (`id_vfo_hold`, the ID rules above); talkers of P25
  come from its voice LC, so a call's ID points start with the first decoded LC.

**Tests** ("Test history": "An ID on every frequency, jumping to activity").

### Lanes by decimator, a moments window (2026-12-15)

The Bearings window as a timeline (TL_SPEC): one lane per decimator showing which frequency it recorded when,
the frequency filter (the subject `T<track>` as before), and the map at the playhead. The store used to keep
which decimator fed a track only in the legacy rows (`recs.vfo`). This section adds that bookkeeping, a
subject for a lane, a window of moments and the station's place in the moment answers. Everything is
additive: today's forms answer as before, and an older page or receiver ignores what it does not know.

**Capabilities** (status `brg_hist`): `lanes: 1` = `BRG_HIST_LANES` and the `L<vfo>` subject. It is present
once the lanes table exists and the rebuild of an older store (below) has finished: at once on a new store,
a few seconds to minutes after the start on an older one. `play: 1` = `BRG_HIST_ATS` and the moment answers'
`pos`, present while the store is open. A page uses a form only after seeing its key on the current socket.

**Bookkeeping** (`Worker::lane_sec`, `lane_load`, `lanes_prune`, `lanes_drop`; table `lanes`).
`lanes(id INTEGER PRIMARY KEY, vfo, track, t0, t1, src)`, indexed on `t0` and `(vfo, t0)`. A run means
decimator `vfo` fed `track` over seconds `[t0, t1)`. `src` is 0 when written as it happened and 1 when
rebuilt; `vfo` -1 means the decimator is not known (rebuilt only).
- **Written with the seconds it holds.** The seconds of every flush (`ready`, each carrying its decimator)
  extend their decimators' runs in time order, and the runs that changed are written in the same
  transaction as the seconds. A failed write writes neither, and the runs are written again next time.
- **When a run goes on and when a new one starts.**
  - A run continues while the same decimator writes seconds on the same track at most `RUN_GAP_S` (30 s)
    after its last one.
  - A new run starts on: another track, a longer break, a clock step back (a second before the run's
    start), or `RUN_MAX_S` (1 h) of length. In the last case the next run starts exactly where the old one
    ends, so a reader of `[a, b)` looks only at runs starting in `[a - 1 h, b)`.
  - A second of ANOTHER decimator on the run's track ends the run for good, so a run never claims a second
    that another decimator recorded.
  - This covers every case in the work order:
    - a retune within `RETUNE_HZ` keeps the track, so the run goes on;
    - a retune beyond it moves to another track, so a new run starts;
    - VFO removed, DoA off, recording off: no seconds, so the run ends at its last second (after more than
      30 s the decimator's next second starts a new run; within 30 s on the same track it goes on - nobody
      else wrote there);
    - a decimator removed and re-added under the same index is the same lane: the lane is the index;
    - debug playback (sandbox): nothing is written, so no runs;
    - a restart mid-run: each decimator's newest run is loaded at the start and continued by its next
      second within 30 s (tested: one run across the restart);
    - a clock step forward: a break; back: a new run (the two may overlap, both are read).
  - The store keeps meta `lanes_k`, the chunk up to which the lanes are kept, in the flush transaction.
- **Kept through rotation.** The runs are not chunked and never move into archives. They stay in the store
  and are pruned (`lanes_prune`, with the directory's pruning) below the recording's oldest second: the
  store's oldest second or minute, this store's archive files' oldest `t0`, or a unit just archived that the
  file list does not show yet. Nothing is pruned while a file of this store is unreadable or missing. A
  middle archive day deleted by hand leaves its runs in place, and they find no rows. A run is ~40 bytes.
  Measured: 4 decimators for 7 days are 1,250 runs, and an hour of a trunk follower hopping every 2-5 s is
  ~790 runs.
- **The three deletes.**
  - `BRG_HIST_DELETE:<vfo>`: the runs of that VFO's track.
  - `T<track>`: the runs of that track.
  - `-1`: every run.
  - Each one runs in the delete's own transaction (`delete_store_part`); the in-memory runs and the
    rebuild's open stretches of those tracks go too.
- **The rebuild** (`rb_plan`, `rb_step`, `rb_close`).
  - When it runs:
    - on a store with no `lanes_k` (written before this version): everything before this start;
    - on chunks above `lanes_k` (an older program wrote after this one - the store's `chunks` and the
      archive record's segments): their span.
  - It reads one hour of the span per step on the worker, with ~100 ms of steps per loop turn, and does
    not run during a playback. Each hour reads the minutes recorded (`mins` and the archives' minute
    blocks: integer columns only) and the legacy rows' `(t, track, vfo)` (store and archives). Measured:
    6 h of 5 decimators, archived hourly, rebuilt in 8 steps, 47 ms in all.
  - How a minute of a track gets its decimator:
    - frames of one decimator: that decimator;
    - no frames, between two minutes of the same decimator in one unbroken stretch of recorded minutes:
      that decimator (the track was recorded without a break, and a track has one decimator at a time);
    - frames of several decimators, or no frames on one side: not known, so `vfo` -1. This is the
      "earlier" lane, never guessed.
  - Rebuilt runs have minute resolution.
  - Rebuilt runs take their ids from the live writer's counter (`lane_next_`), never SQLite's own. Before
    fix round 1 (A1) the live writer's next run could take a rebuilt run's id and replace it
    (`INSERT OR REPLACE`), so the old part lost its lanes in the same session.
  - A stop cuts the rebuild short: meta `lanes_rb` stays, and the next start deletes its `src 1` runs and
    does it again.
  - **A part it could not read** (an archive not readable then, a record incomplete; fix round 1, A3): the
    hour's stretches are closed, and the hour is kept in meta `lanes_gap` ("lo hi;lo hi", merged). The rebuild
    then finishes and `lanes: 1` appears, but the gap's lanes are **not known**. They are rebuilt (`rb_plan_gaps`:
    the gap's `src 1` runs deleted, rebuilt as above) at the next start, and while running once every file of
    this store reads again: **one gap at a time**, oldest first (fix round 3, C4: before, the hull of all gaps
    was rebuilt, which marked the live hours between them unknown and wrote rebuilt runs over their live
    runs). A gap ends at its first live (`src 0`) run, and is dropped when nothing is left before it: where the
    live writer recorded runs the lanes are known, never rebuilt or answered unknown. A retry that fails again
    waits twice as long as the one before, from `RB_RETRY_MS` (10 min) up to a day, and back to 10 min when
    the store's archive files change (names, readable / missing, sizes); a span that never reads stays **not
    known** for good. One stdout line per change of state (the first failure says so; the following failed
    retries are silent; a success says it again) - fix round 3, C5: before, every 10 min for ever with 2
    lines each. A gap that succeeds lets the next one start at the next turn of the run loop. Pruning drops
    the gap's part below the recording.
  - **Lanes not known** (`lane_unknown`): a gap, and while a rebuild or retry runs, the part not written yet:
    from the first minute of the oldest stretch it still holds open (`rb_unknown_lo`; a decimator recording
    without a break keeps its stretch open from the start of the span - fix round 2, B1), or an hour before
    its position if that is older, to its end - **until its last stretch is closed**: after the step that read
    the last hour the stretches still open are written only by the closing step, so the span stays unknown
    until then (fix round 3, B2: before, it was answered known and silent between those two steps). Every
    lane answer marks such a span (below); none draws it as silence.
  - A retry cut short by a stop is resumed at the next start as a retry (meta `lanes_rb` ends in " g"):
    `lanes: 1` stays, the part not done is unknown (fix round 2, C6; before, `lanes` was absent until it ended).
  - Measured: 99.2 % of the watched seconds were attributed, 0.8 % were "earlier", 0 to a wrong decimator.

**`BRG_HIST_LANES:<req>:<t0>:<t1>:<cols>`** → `{"brg_hist_lanes":{req, t0, t1, cols, from, lanes:[...],
earlier?, blocks, cut, ok, ms}}`, answered on the worker, with the audio columns then on the audio store's
reader (`baud::lane_audio`).
- **Arguments.** `t0` < `t1` are epoch seconds (a fraction is floored); `cols` is 16-2000. A span over 400
  days is refused (`brg_hist_ids_err`, q `BRG_HIST_LANES`). Malformed forms get no answer.
- **Columns run oldest first.** Column i is `[t0 + i·w, t0 + (i+1)·w)`, with `w = (t1 - t0) / cols`.
- **Which lanes.** `lanes` lists every decimator that exists now (`now` true), then every other one with a
  run in the span, by index. A lane without a run in the span has `blocks` [].
- **`track` / `mhz`** only while the decimator records now: the recording on, not a debug playback, its
  track's live VFO, and the decimator seen within `GONE_MS` (3 s). Absent otherwise (fix round 1, B5: before,
  they stayed while the recording was off).
- **Blocks** (`{t0, t1, track, mhz}`, `t1` exclusive):
  - in time order, clipped to the span;
  - one decimator's runs on one track that touch are one block;
  - a block still being recorded (its decimator feeds that track now, its end within 30 s of now) ends at
    the receiver's present;
  - neighbouring blocks that are each narrower than a column (and less than a column apart) are merged into
    `{t0, t1, "track":0, "mhz":null, "k":n}`; a single narrow block keeps its track;
  - **blocks of one lane never overlap** (fix round 1, C6; round 2, B2). Rebuilt runs have minute
    resolution, so a decimator that changed frequency inside a minute has two runs over that minute, and a
    clock step back can overlap two live runs. Only the overlap is a block `{t0, t1, "track":0, "mhz":null,
    "k":2}` (the order of the frequencies there is not known); before and after it each block keeps its
    track. (Round 1 merged the whole of both blocks, and the merge chained: an upgraded store showed every
    retuned decimator as one track-0 block over its whole history.) The `L<v>` forms over the overlap answer
    from both tracks (each run counts on its own track). A live retune overlaps by a few seconds (the old
    frequency's frames still on their way): an overlap under `LANE_CLIP_S` (10 s) starts the newer block where
    the older ends - the divider sits at the old frequency's last recorded second -, both keep their tracks.
- **`earlier`** (absent when there are none): `{blocks, act, aud?}` with no `vfo` / `now`. It has one block
  per track and stretch, and its blocks are not merged. It is also present, possibly with `blocks` [], when
  the span meets lanes not known (above), so that a span without any lanes still shows `--` there.
- **The block cap.** At most 4000 blocks over all lanes. Beyond that, `cut` is true, the newest blocks are
  kept, `from` is the end of the newest block dropped, and the blocks are clipped to it. Otherwise `from` is
  `t0`.
- **`act`**: per column, the share of its seconds heard on the lane (BRG_HIST_ACT's "heard": nf > 0), 2 hex
  digits, `ff` = all.
  - Columns of 60 s or more: a heard minute counts whole in the column of its middle when it meets a run of
    the lane on its track. A minute shared by two decimators (a retune inside it) counts for both.
  - Shorter columns: every heard second inside a run, in its own column (exact).
  - Reading: newest first in slabs (3 h for short columns, at least a day for long ones), every lane's part
    of a slab before the next older slab, within `ACT_READ_MAX` (10 MiB, charged as for BRG_HIST_ACT). If the
    limit is reached, the slab being read is incomplete, `from` moves to its end and `cut` is true.
- **`--` columns.** Columns starting before `from` are `--`, in `act` and in `aud`. So are columns that meet
  a part that could not be read:
  - an archive of a track that failed: the lane's runs on that track in that slab;
  - a heard minute whose seconds are nowhere: that minute;
  - the runs themselves not read: every column;
  - lanes not known (the rebuild's gap, or its part not reached yet): those columns in EVERY lane and in
    `earlier` (fix round 1, A3).

  `ok` is false in each of these cases. The reader knows these parts, so it never draws them as silence.
  A column that is `--` in a lane's `act` is `--` in its `aud` too.
- **`aud`**: the same per column for the seconds with stored audio (the audio store's `chunks` by track,
  `t` .. `t_end` ms, clipped to the lane's runs).
  - The key is absent while the audio store is not open: audio never switched on since the start, or no
    store. With audio off but a store, it is present.
  - The audio read is not bounded by the read limit: a track's chunks in the lane's runs, by the index
    `chunks_track`. The audio store's own size limit bounds it to ~70 h of audio at 500 MB.
  - It waits on the audio reader behind `GET /bearing_audio` and `BRG_AUD_Q`, one per page: a newer LANES
    question of the page replaces the one waiting, which then gets no answer (its question was superseded at
    the history's queue too). Fix round 1, C8: before, every one was queued with the fetches, without a
    bound. A waiting lane gets a turn after 4 fetches / BRG_AUD_Q answers (`LANE_TURN`, fix round 2, C5), so
    a page that keeps fetches queued delays LANES by at most 4 of them; a lane's read is an index scan of a
    few tracks, so every answer stays complete (no answer with `aud` unknown after a timeout).
  - A run's chunks that the audio store could not read (a damaged file, an I/O error, the store locked past
    the reader's 2 s) make that run's columns `--` (C9). An audio store that could not be opened (the writer's
    fault in the status' `audio.err`, or the reader's own open failing), with the recording on **or off**:
    every column `--` (fix round 2, C4; fix round 3, C7: before, absent with the recording off). `aud` is
    absent only when there is no audio store (recording never switched on).

**`L<vfo>`, a lane as a subject** (`vfo` 0-15; 16+ is refused as an unknown VFO where the form refuses, else
malformed). It means the union over the decimator's runs of (that run's track, that run's time). Plain
`<vfo>` keeps its meaning (the track the VFO is on now). The questions about a lane have their own queue
slot per page (`Q_LANE`), shared with BRG_HIST_LANES, so a page asking `0` and `L0` does not replace one
with the other.
- **`BRG_HIST_Q:<req>:L<v>:...`**: one histogram across the retunes. The header has `vfo` -1 and `track` 0.
  Per-second rows take each second from the track the decimator was on then. Minute rows take every minute
  meeting a run of the lane on its track (the minute rule above). The north vote looks at the runs' newest
  seconds in the store.
  - **Read once per track and bounded** (`lane_histogram`, fix round 1, A2): newest first in slabs (1 h for
    second rows; for minute rows a day or an eighth of the span). In a slab every track of the lane is read
    ONCE over the slab and its rows kept where a run covers them. Before, every run was read on its own,
    which re-read the same archive blocks hundreds of times for a hopping decimator (the reviewer's 34 s).
  - Within `LANE_READ_MAX` (12 MiB, charged per row read); the first slab is read whatever it costs, and
    it is at most a day (fix round 2, C2: minute rows' slabs are a day or an eighth of the span, so before
    a 400-day span read 50 days unbounded); the minutes that start before t0 are read with the slab before
    them. A slab not read whole is not used: trailer flag **16** (cut).
  - **`from`** (fix round 2, C3): after the protocol-3 trailer (after its per-row cov bytes) a lane's Q
    carries `uint32 0x31464C52` ("RLF1") and `float64 from`, epoch s: reading stopped at `from` (t0 when not
    cut). Minute rows take a minute by its middle, so a cut minute-row answer's `from` is its last slab's start
    + 30 s, at most t1 (fix round 3, C3: before, the slab's start, and the row holding a minute begun in the
    30 s before it was counted whole while it lacked that minute - row 399 of 500 had 190 against 255). Rows wholly newer than `from` are whole; the row holding `from` is partial; older rows are empty.
    **A page draws the rows from the one holding `from` on as unknown**, never as silence. Older pages read
    the answer from the start and test the trailer with `byteLength >= o + 28 + rows`: the 12 bytes after it
    are never read (the old-form regression is byte-identical; only `L<v>` answers carry them).
  - Trailer flag 2: an archive not readable, or the span meets lanes not known.
- **`BRG_HIST_AT:<req>:L<v>:...`**: `{"brg_hist_at":{req, "vfo":-1, "h":"L<v>", track, ..., cut, ok}}`.
  `track` and `mhz` are those of the second found; `track` is 0 when nothing is found. `:1` (IDs) asks about
  the found second's track.
  - Read as BRG_HIST_Q of a lane (`lane_at`): newest slabs first, each track once per slab, within
    `LANE_READ_MAX` and at most 50,000 seconds looked at. `cut` true: the moment is the best of the newest
    part read. `ok` false: an archive not readable, or the span meets lanes not known.
  - A tie goes to the older second, as for a track.
- **`BRG_HIST_NEXT`**: `vfo` -1, `track` 0, `h` "L<v>". It walks away from `t` in slabs of an hour
  (`lane_next`, fix round 1, C7): in a slab every track of the lane is read once (its heard minutes; the
  seconds of a minute only when a run covers it in part or it is not wholly heard), the lane's heard seconds
  of the slab put together and offered in reading order. Stretches without a run are skipped (the next run
  by the `lanes` index). A break between runs is a break of heard seconds. It reads within `NAV_READ_MAX`,
  the first slab whole; a slab not read whole is not used. `to` / `cut` mean what they mean for a track. When
  nothing is found and nothing is cut, `to` is the lane's last (forwards) or first (backwards) second. `ok`
  false: an archive not readable, or the part searched meets lanes not known: from `t` to `gap` + 1 s beyond
  the far end of the run found (where the lanes beyond are not known the run may go on there); nothing found:
  to where the search stopped when cut, else everything beyond `t` in the direction asked (fix round 3, B1:
  before, up to the run's far end or the lane's edge, so a run that met a gap, or a search that ended at the
  lane's edge next to one, said `ok` true; fix round 2, C1: before that, any unknown part between `t` and the
  lane's end, so a gap that never closes made every NEXT past it `ok` false). Before, each run was read
  on its own (`each_heard_min` once per run: 1.06 s, 6.3 MB on the reviewer's hop store).
- **`BRG_HIST_ACT`**: binary type 12 sub 4 with `vfo` -1 and `track` 0, with the heard counts as LANES `act`
  on the ACT grid (rows newest first). `0:0` means the lane's runs' whole span, in whole minutes.
- **`BRG_HIST_IDQ`**:
  - Span mode only: `0:0` or a span over `span_max` is refused (brg_hist_ids_err), because a lane's IDs need
    their points.
  - The answer carries `"vfo":-1,"track":0,"h":"L<v>","mode":"span"`.
  - One entry per (plugin, ID text) with points inside the lane's runs. `h` and `x` are its X handle (a pick
    follows it everywhere); `hs` lists its I handles on the lane's tracks.
  - `first` / `last` / `recorded` / `label` come from the directory entries of those tracks.
  - Every point of the span's pieces is read (a minute can straddle a run's edge), newest minute first,
    within `ID_READ_MAX` (`cut`: the newest part). `ok` false also when the span meets lanes not known.
- **`BRG_HIST_IDT`**: binary type 12 sub 3 with `vfo` -1 and `track` 0. Each trace's handle field is the X
  handle, followed by the ID text, with means from the points inside the runs. The optional handle list
  takes X handles; I handles are ignored. Cap and flags are as for a track (flag 2 also over lanes not
  known). Rows run newest first, as BRG_HIST_Q's.
- **The export.** The route `track=L<v>` and `BRG_HIST_EXPORT:<t0>:<t1>:L<v>:<fmt>:<name>` give the legacy
  rows of that decimator in the span (`recs.vfo`). The count is exact: store rows by `vfo`, archive blocks
  decoded and counted by `vfo`. So the progress reaches 100 %, and a lane with no rows answers 404 "no DoA
  rows in this span", as a track does. Rows rebuilt from seconds (spans from before the DoA rows were kept)
  name no decimator, so a lane's export neither counts nor writes them. A step reads at most 8 chunks' worth
  of rows, passing over the other decimators'. It reads `recs.vfo`, not the lanes, so lanes not known do not
  change it. An archive of this store that cannot be read is 500 "read error: the archive <name> could not be
  read now ...: try again", never 404 (tested: the span inside the file, a span before any recording, and a
  decimator with no rows - an unreadable file's span is not known, so it meets every span).
- The audio forms take a track: a block names its track.

**`BRG_HIST_ATS:<req>:<subject>:<t0>:<t1>[:<frame>]`** → `{"brg_hist_ats":{req, h, t0, t1, at:[...], n,
cut, ok, ms}}`, for every subject kind.
- `t1 - t0` must be at most 120 s, else it is refused (brg_hist_ids_err, q `BRG_HIST_ATS`).
- `at` holds, oldest first, one object per stored second in `[t0, t1)`: exactly what BRG_HIST_AT answers
  for that second alone with bearing -1, without `req`:
  - VFO: `{"vfo":v,"track":...}`;
  - `T`: `{"vfo":-1,"track":...}`;
  - `L`: `{"vfo":-1,"h":"L<v>","track":...}`;
  - each followed by AT's members from `found` on, including `pos`.
  - `I` / `X`: id_at's / x_at's object for that second, including its own `"cut":false`.
- `ok` is false when a part could not be read; for `I` / `X` that is the points' archive (fix round 1, B4:
  before, `ok` stayed true). BRG_HIST_AT of `I` / `X` now carries `"ok"` too, false in the same case.
- A VFO / track / lane has an entry only for seconds with a lobe (frames). A watched but silent second, for
  which AT answers `found:false`, has none. An ID has an entry for each second with a point of it.
- It is one reading of the window (`each_sec` per track part, or one `each_piece_x` pass with the first
  point read per second - AT's tie rule).

**The station's place at a moment.**
- What existed before: BRG_HIST_AT already carried `lat` / `lon` (the second's stored position, null when
  not known), `hdg` with `north` / `static` / `hdg_ok`, and the `hdgs` object (every heading source of that
  second). The I / X AT carried the same from the piece's heading record.
- Added: `"pos":{"lat","lon"}`, or null when not known, in every found moment answer (lobe AT, ATS, I / X AT).
  It is the same values as `lat` / `lon`, in the object the map wants.
- Nothing leaves the receiver that the export route does not already give the same page: position and
  headings are in every exported row.

**Costs** (x86 dev machine, load 4-7 from other jobs; 7 days of 4 decimators, one retuning every 30 min over 3
frequencies, 840 runs; every second heard by a coin flip - the worst case for per-second reading; archived
daily, 63 MB of store and archives; the best of 3; `t_lanes cost 7 50`):

| Answer | Span | ms | Read (counted) |
|---|---|---|---|
| LANES, 2000 columns | 7 days (coarse: 302 s) | 15 | 53 KB |
| LANES, 2000 columns | 1 day (fine: 43 s) | 219 | 6.7 MB |
| LANES, 500 columns | 1 day (coarse: 173 s) | 2 | 5 KB |
| LANES, 2000 columns | 1 hour | 12 | 0.3 MB |
| LANES, 2000 columns, a trunk follower's hour (~400 blocks) | 1 hour | 19-20 | - |
| BRG_HIST_Q `L3` (336 runs), 500 rows | 7 days | 29 (was 192) | 4.2 MB (LANE_READ_MAX 12 MiB) |
| BRG_HIST_Q `T<track>` (as before), 500 rows | 7 days | 21 | |
| BRG_HIST_ACT `L3`, 2000 rows | 7 days / 1 day (fine) | 6 / 57 | 14 KB / 1.7 MB |
| BRG_HIST_NEXT `L3` backwards from the end, gap 5 | - | 4.6 (was 0.3: a whole hour's slab now) | 130 KB |
| BRG_HIST_NEXT `L3` forwards from the start, gap 600 (one run of 7 days) | - | 237 (cut, asked again) | 6.3 MB |
| BRG_HIST_AT `T1` / `L3`, one second | - | 0.1 / 0.1 | |
| BRG_HIST_ATS `T1` / `L3` across a retune, 120 s | - | 0.4 / 4.4 | |
| BRG_HIST_ATS `L3`, 120 s 3 days back (archived) | - | 5.3 | |

The 7-day rows were measured again after fix round 1 (`ta/out_fix1_cost7.txt`); the others did not change.
**A hopping decimator** (the reviewer's store, fix round 1: VFO 0 a trunk follower hopping every 2-5 s over
40 frequencies, 20,229 runs a day, archived every 6 h / daily; `t_rev hop <h> <arch h>`, load 4-7):

| Answer | 24 h / 6 h | 72 h / 24 h | 168 h / 24 h | Before (24 h) |
|---|---|---|---|---|
| BRG_HIST_Q `L0` whole span, 500 rows (minutes) | 42 ms | 118 ms (cut) | 143 ms (cut) | 9.8 s |
| BRG_HIST_Q `L0` last 24 h, 2000 rows (seconds) | 230 ms (cut, 12.6 MB) | 159 ms (cut) | 163 ms (cut) | 34.2 s |
| BRG_HIST_AT `L0` whole span, b -1 / 90 | 208 / 217 ms (cut) | 134 / 141 ms | 159 / 169 ms | 30-33 s |
| BRG_HIST_AT `T<track>` whole span (as before) | 70 ms | 66 ms | 70 ms | |
| BRG_HIST_NEXT `L0` from the start, gap 600 | 137 ms, 2.2 MB | - | - | 1,058 ms, 6.3 MB |
| BRG_HIST_ACT `L0` whole span, 2000 rows | 121 ms | 23 ms | 67 ms | |
| BRG_HIST_ATS `L0`, 120 s | 1.3 ms | 1.5 ms | 1.8 ms | 46.8 ms |

(NEXT after C7 on the 24 h store only; the 72 / 168 h runs predate it: 520 / 668 ms.)

Under the read limit an answer takes a bounded time whatever the store. A page asks for LANES when its view
changes (debounced) and at most once a minute otherwise, so the costliest answer, a view of 1-1.5 days at 2000
columns (per-second columns), takes about a quarter-second of the worker at worst, once per view. A lane's
BRG_HIST_Q and BRG_HIST_AT read each track once per slab within `LANE_READ_MAX` (fix round 1, A2), so no lane
question holds the worker longer than ~0.25 s at load ~5 on this machine (the bound reached: 12 MiB counted,
the reviewer's hop store below) - about one X handle's step. Longer
spans read minute counts (the `mins_on` index and archived minute columns) and cost a few ms; what they
lose is the minute rule above. An ATS window of 120 s costs about as much as 5-50 BRG_HIST_AT questions of
one second (one reading of the window instead of 120).

**Not done / limits.**
- The minute-resolution rule of the rebuild (overlaps shown as one block of unknown order).
- A hand-deleted middle archive leaves its runs.
- The `aud` read has no read limit (bounded by the audio store's size); it waits behind the audio fetches,
  one per page.
- A lane's BRG_HIST_Q / AT over a long span of a hopping decimator is cut (flag 16 + `from` / `cut`): the page
  draws the rest unknown and asks a shorter span.
- The gap retry runs at every start and while running once every file reads, one gap at a time, backing off
  from 10 min to a day while it fails (tested, fix rounds 2 and 3). A span whose archive never reads again
  stays not known: `--` in LANES, flag 2 / `ok` false in the `L` forms.
- A lane's IDs are read from points, never from heads, so they cost more than a track's.
- I handles in a lane's IDT handle list are ignored.

**Tests** ("Test history": "Lanes by decimator, a moments window").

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
  modes" below): the VFO select (and its Earlier frequencies, "Earlier
  frequencies" above); the span (10 min .. 90 days;
  the mouse wheel over the histogram zooms around the pointer, a drag - the
  left button with Select off and no Ctrl, the right, the middle - moves it
  in time), Earlier / Later (`chev-l` /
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
  `BRG_HIST_DELETE` only if the VFO still watches the track it asked about
  (an earlier frequency: `BRG_HIST_DELETE:T<track>`, by its track).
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
  is drawn dotted meanwhile). A left click pins (a tap on touch). (Until
  2026-11-29 a left drag scrubbed and its release pinned, and a finger on
  touch the same; now a left drag - one finger - moves the graph in time,
  below: scrubbing by a drag is the replay's timeline bar's. Moving the
  mouse through the graph still points at each moment - the earlier
  decision, "running the mouse through the history graph scrubs the
  timeline", was about moving, and stays.)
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
  using the right or middle mouse button"; 2026-11-29: "when select is not
  used, make it so that the left mouse still moves the bearing history up
  and down"): the gestures on the graph -

  | Gesture on the graph | Select off, no Ctrl / Cmd | Select on, or Ctrl / Cmd held |
  |---|---|---|
  | move without a button | points at the moment | as off |
  | left click (no movement beyond 3 px) | pins (a replay: the playhead goes there) | selects the row there (Select on: a tap on a timeframe removes it) |
  | left drag | moves the graph in time (new; until 2026-11-29 it scrubbed) | makes a timeframe |
  | right / middle drag | moves in time | moves in time |
  | right click (no movement) | removes the timeframe under it (if there is one) | as off |
  | wheel | zooms (Shift: in time) | as off |
  | one finger (touch) | a drag moves in time, a tap pins | a drag selects, a tap removes / selects |
  | two fingers | move in time | move in time |

  A left press is a click until it moves 3 px at any point (the right
  button's rule, `bhPress` -> `bhGrabStart`); the gesture stays what it
  became (Ctrl pressed or let go in the middle changes nothing; a drag that
  ends outside the graph ends there - the pointer is captured; a lost
  capture / pointercancel ends it). While it moves nothing is pointed at
  (`bhGrabStart` ends the pointing, as the right drag). The cursor: a grab
  hand over the graph (`bhSelCursor`), grabbing while dragging, "copy" with
  Select on or Ctrl held. Only time moves (the bearing axis is fixed). The
  canvas is `touch-action:none`: a finger on it never scrolled the page, so
  one finger moving the graph takes nothing from scrolling. What a user
  loses: a left (or one-finger) drag no longer scrubs the moment along the
  graph - pointing by moving the mouse, a click / tap, and the replay's
  timeline bar (a drag there scrubs, unchanged) remain. A right or middle button drag on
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
- Replay (D5, 2026-11-22 stage 2; `bhReplay`, the panel's button). **Since stage 4 (2026-12-15)** a span of the
  recording is never the graph's: `bhReplay(rng)` loads the selected ranges (or the view) as a heat map on the MAP
  only, from the range bar / the "..." menu (*The map, ranges, files (stage 4)*); the fetch, the row limit and the
  refusals below hold, the controls under the graph, "a replay of the recording shown", Replay of its part and the
  refresh button are history. As built in stage 2: the span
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
    refresh button (`#lr-newer`, gone in stage 4): the span from its start to now again, the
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
  its VFO's DoA display (`bhRpHold`; gone in stage 4 with `bhRpHeld` / `bhRpAttach` / `bhRpMoment`: a history
  replay is a heat map on the map and holds nothing) and the Replay's fetch (`bhRpFetch`).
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
  | To the end - the transport's >| (after next) or the End key (`t_toend`, 2026-11-29) | The playhead on the replay's last row (the timeline's end: a thinned replay's last kept row, after the pauses' shortening) by the seek the timeline's drag uses (`lrToEnd` -> `lrSeekAxis(lr.A1)`): the graph's playhead, the timeline's handle, the moment's text and the map at once; the heat map, the track, the power dots, the bearing lines of all of it (with a selection: every selected row). Playing: it stops there as at its own end (the play button says play). At the end already: nothing (no redraw). Live: the end of the span fetched, not now - the graph's Now (its own button in the side column) goes to the present. A replay loading: the transport belongs to the one shown; a new one comes with its own |
  | A left drag on the graph, Select off and no Ctrl (`t_ldrag`, 2026-11-29) | The graph moves in time as with the right button (Live: following the present stops, Now brings it back; a replay: inside its span, the playhead stays); a left click still pins; Select on or Ctrl: a timeframe, no move |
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

**Stage 4 (2026-12-15): the Live | File switch is gone** - `bhMode`, `bhSetMode`, `kraken_bh_mode`, the `.bh-seg`
CSS and the other mode's dot. The lists below open from the "..." menu's "Open a recording file..." (`bhFilesSet`),
a file shows in the recording's timeline with "Back to live", and what the window shows is derived (`bhModeNow()`):
*The map, ranges, files (stage 4)*. The rest of this section is the design as built in round 3.

The user's wishes 4 and 5 (the recording's controls into the window; two
flows: live, and a file to analyse), 2 (timeframes that feed the heat map),
3 (time on the scrub bar) and 1 (the raw or the heading-adjusted bearing,
and the words). The design: R1 - R5, R8, R9 of the round's brief.

- **Live | File** (`bhMode`, `localStorage` `kraken_bh_mode`; `bhSetMode`,
  `bhLayout` / `bhLayoutClasses`): a two-button switch in the panel's top
  line after "Bearings ?". Live is this receiver's recording - the live
  waterfall, the graph following the present, rewinding, a replay of a
  span (the Replay button; since 2026-12-15 the "..." menu's "Heat map of the view on the map") while recording goes on. File is a log to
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
  - **A fixed station** (`LR_PLACE_MAX` 600, after c90cac8's `PLACE_M`;
    since stage 2 the places are the linkage rule of "Stage 2 on the page"
    below - this paragraph described stage 1's 30 m grid, which the review
    found split a jittering station): with a selection the rows that stand at
    one place are not dropped as "slower than 7 km/h" but combined per place:
    one record per place, its rows' lobes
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

### Stage 2 on the page: protocol 3, archives, the review of 6901ca1 (bt3-page, 2026-11-26)

The page side of "Protocol 3" above (`bhP3()`: `brg_hist.v >= 3`); against a
`b31c652` receiver or main's nothing of it is offered or sent.

- **The frame in Live.** The one control (`#bh-frame`, `bhUi.frame`) now also
  turns the recording: its graph through the question's frame field
  (`BRG_HIST_Q:...:<frame>`, `BH_FRAME_CODE`: 0 as recorded, 1 relative, 2 GPS
  course, 3 compass, 4 fixed; the receiver turns the aggregates), the live
  waterfall's frames (each frame's lobe as it came - `r.lobe0` - turned by the
  page from the headings after the lobe, `bhTurnLobe` / `bhLiveTurn`; a frame
  without the chosen heading: an empty row, counted in the caption) and every
  moment (`BRG_HIST_AT` asked in the frame, its lobe and peak turned from the
  second's `hdgs`; `bhTurnPeak`; a second without that heading: shown as
  recorded with a note, `frameMiss`). The answer's trailer (`RHT3`) is read:
  the frame as applied, the flags, `arch_t1`, `trimmed`, each row's share with
  the heading (`cov`): the caption says the rows left out ("· 66 rows without a
  GPS course"; when no row of the view has it: "no row here has a GPS course
  (none then, or recorded before protocol 3: only the heading in force was
  kept)"). "By fixed heading" is the recording's only - the fixed heading the
  receiver stored with each second; for a log it is not offered (the legacy
  formats don't carry it; today's setting is never applied to old rows - the
  review's finding 4). A `b31c652` receiver: "as recorded" only, the control
  off, its tip says why; no frame field is sent.
- **The recording's state and limits** (the chip, the gear's popover,
  `drArchText` / `drArchRender`): the store - stored of its limit, since when
  -, and the archives - bytes of their limit, the number of files, the oldest
  day kept; a rotation or a deletion running with its percentage ("archiving
  42 %" goes into the chip right after the state, before the stored figure);
  the grace after a limit change ("A limit changed: nothing is deleted before
  23:44 - then what is over the limits goes"); errors first, with the warning
  icon - they mean data is being lost (the disk full, archive writes failing);
  the refusal of the newest `BRG_ARCH_*` command with its name. The archive
  limits by size (`BRG_ARCH_MB`, 0 or 20 - 1000000; 0 says: "No archives: when
  the recording is full, its oldest data is deleted") and by days
  (`BRG_ARCH_DAYS`, 0 or 1 - 36500, the newest days recorded); a value out of
  range is refused with the page's dialog and the field shows the receiver's
  value again. The chip's parts: [archive error] [archiving N %] stored/limit,
  archives n/limit, every N s, since (the oldest second kept anywhere).
- **Archived days in File** (since round 4 a day is several files: listed by
  DAY - "FINDINGS5 and the receiver's round 4" below; `#bh-farch`, `BRG_ARCH_LIST` - asked when File's
  lists show and again whenever `arch.ver` changes, `bhArchAsk`): a day a row
  (its date, rows, frequencies, size; "being added to" for the open one,
  "another store's", "not readable: ..." for a damaged one). Open: the day
  through the export route (`&arch=`, `max=` the replay's cap: thinned like a
  span of the recording) - a day over the cap asks first ("holds about N rows
  - at most 120,000 open here, so it opens with every kth row. For all its rows
  open a part ...") and "Which part" offers the whole day, one frequency or a
  quarter of its time; the controls say "an archived day of this receiver's
  recording · N rows (every kth row: a big day - open a part of it ...)". .bha:
  the archive file itself (its tip: an SQLite file of compressed blocks,
  `tools/bh_archive.py` turns it into a CSV / SQLite DoA log without this
  program). CSV: `BRG_ARCH_EXPORT` - a legacy file of the day among this
  receiver's files (its progress under the list). Delete: the page's dialog;
  off, with the reason in its tip, while a rotation writes that file.
- **Rewinding into the archives.** The receiver's history question reads
  through the archives, so panning and zooming back simply work; on the
  graph a dashed line marks `arch_t1` ("archived" under it: older rows may come
  from the archives), the caption says "partly from archives" (flag 1) or "an
  archive could not be read: rows missing" (flag 2), and an answer that reads
  archives and is late (> 700 ms) puts "Reading archived days…" over the plot
  while the page goes on working. Pointing (`"arch": true` moments), Replay
  and a selection work there as anywhere: a Live selection on a protocol 3
  receiver fetches the view and its timeframes as `spans=` (one request; the
  covering span stays for `b31c652`).
- **One history question in flight** (the review of bt3-store, item 1; `bhQFly`,
  `bhQWait`, `BH_Q_LOST` 20 s): while a question is out a newer need only marks
  itself waiting and goes - with the view as it is then - when the answer
  comes; an unanswered question is given up after 20 s. Measured (`t_qfly.py`,
  answers held back 8 s, a minute following the present with wheel turns): 5
  questions sent, never two out at once; answers lost altogether: a question
  every 20 s (3 in 45 s); answers back: the graph updates again.
- **A file a Live replay closed** (the coordinator's point 6; `bhFileGone`,
  `bhGoneRender`): one replay at a time stays, but File's lists then say
  "<name> was closed: a replay of the recording opened in Live (one replay at a
  time) - its 2 timeframes are kept for it" with a press to open it again
  (this receiver's file or archived day: fetched again; a file from this
  computer: the Open dialog - the browser cannot read it again by itself); its
  selection comes back with it.
- **The review of 6901ca1** (FINDINGS4.md; `t_review4.py`, all pass):
  1. (Superseded by the stay-point rule: "FINDINGS5 and the receiver's round
     4" below.) Places: the 30 m grid anchored at the first selected row split a station
     with 3 m of GPS noise into four places. Now a rule with properties
     (`lrPlaceGroups`, `lrPlaceLatLon` in the worker): single-linkage groups -
     two rows linked when at most `LR_PLACE_LINK` 20 m apart; a group is a
     place when it has at least `LR_PLACE_MIN` 3 rows and none is more than
     `LR_PLACE_R` 30 m from its centre. (a) rows all within 20 m of one another
     are one place wherever they are and however turned (no grid, nothing
     anchored to a row); (b) order-free - so free of how the selection is cut
     into timeframes; (c) a row in at most one place; (d) two stations whose
     rows are more than 20 m apart are two places; (e) a drift wider than 30 m
     around its centre is no place (its driving rows go to the gate, the slow
     ones are left out), nor is a lone row or pair 20 m from the rest (a GPS
     outlier); (f) a place's rows go into its record only, never into the gate
     as well, whatever speed their position noise gives them. The numbers: a
     stationary receiver's fixes scatter by a few metres (95 % within ~5-10 m:
     pairs within ~20 m); 30 m is the engine's own place. `t_placeprops.js`:
     2,000 generated scenes (one station at any place and turn, two stations
     20-80 m apart, two tight clusters within 20 m, short and long drifts,
     outliers; shuffled, moved, turned; three lat / lon places incl. the
     antimeridian and 78 deg N), 0 failures; 8 mutants each caught (the old
     anchored grid; neighbour cells only one away; no width check; no size
     check; the cell side 20 m; a leader rule; only the first pair of two
     cells tried; the centre = the first row). Results: fixed_jit.csv (+-3 m
     of noise) 1 place, 1 record, 100.2 deg +-4.0, no row to the gate (was 4
     places and 7 rows to the gate as well); fixed_still.csv 99.9 deg +-4.2;
     one timeframe or five: the same place and rows.
  2. A stored selection holding no row of what is shown (another signal; a
     Live timeframe outside the fetch) used to become "all rows". Now the
     effective selection is the stored one as it is (the widening of (s3) is
     the gesture's): no row is used and the window says so ("1 timeframe · 10
     min · 0 rows · none of this signal" / "none of what was fetched"; the heat
     line "the selected timeframes hold no rows of this signal"), the
     timeframes still drawn where their times are in view. (s9) in the rule:
     `lrSelRowsIn` - none selected: every row; any selected: exactly the rows
     inside, none when no row is - never every row; a mutant ("a selection
     with no row in it lets every row through") caught by (s9).
  3. Every mark in the graph's frame: the playhead's ring and the replay's
     moment (`bhRpBrgOf`: the frame's heading + the relative bearing) -
     hdgs.csv by compass 110 deg, by GPS 70, relative 60, as recorded 70, each
     the row's value in that frame; the recording's moments and the live
     waterfall's rows are turned at their source (above), the peak lines come
     from the turned cells / lobes.
  4. No "by fixed heading" for a log (above).
  5. Lows: a fetch finishing while the user went to File does not pull the
     window to Live (Live's dot says it); Ctrl + wheel over the timeline is
     prevented (no browser zoom); a right press that moved 3 px or more at any
     point is a drag, wherever it ends; a combined bearing whose rows don't
     agree (circular SD over `LR_PLACE_SD` 20 deg - a single transmitter's rows
     gave 4-6 deg in every scene and log here, two transmitters taking turns
     77-94 deg) reads "the selected rows point in different directions (+-94
     deg): more than one transmitter?" and the map draws the spread, not a line
     (fixed_two.csv: +-93.9 deg); the MUSIC DoA display's "Compass (N/E/S/W)"
     option reads "From north (N E S W)" and its tip says it labels the dial
     from north - "not the compass sensor" (its value `compass` and the
     commands unchanged).
- **Tests of stage 2** (scratch; the saved run of the final commit): the
  frame on the recording against the STORE worker's two scenes, through
  the page (`t_frames3.py`): a fixed station (the array turned to 40 deg,
  the station's fixed heading 40, A at 60 deg from north): as recorded and
  by fixed heading - the graph's ridge, the waterfall, a pointed lobe - 60
  deg, relative 20 deg, GPS course / compass: no row, said; a drive with a
  compass at the course + 7 deg: the graph by compass 7 deg from by GPS
  course in 105 of 105 rows, the waterfall's frames 200 of 200, a pointed
  lobe 46.1 / 53.1 deg; as recorded = by compass; a span recorded before
  protocol 3 (a converted b31c652 store): as recorded, relative and fixed
  drawn, GPS / compass "no row here has ...". Rotation with the page open
  (`t_rot.py`, the slow medium: every fsync 50 ms): the archive limits by
  typing (5 MB refused with the page's dialog, 2000 MB and 3650 days taken,
  the grace said), the store's limit typed down to 20 MB - the chip read
  "archiving 0 % ... 72 %" while it ran, then the archives (2 files, 5 MB);
  the graph of a span before and after its rows were rotated out: 172
  rows, cells identical, now "partly from archives"; pointing there: an
  archived moment; Replay of it: 249 rows (the saved runs, final_a1e7706 /
  final_56792ef `t_rot.out`; an earlier report's 1,565 came from a standalone
  run on an older store); a Live selection there:
  `spans=`, its rows used; File: the two days listed, one opened (76,412
  rows), a quarter of it (20,196 rows), its .bha fetched whole, a CSV of
  it made and listed, deleted through the dialog. A day over the cap
  (`t_s2misc.py`): the dialog and Open thinned. Compatibility
  (`run_compat3.sh`): this page with a b31c652 receiver and with main
  b3c405c's - as recorded only, no archives, nothing of protocol 3 sent, a
  selection and Replay working (b31c652), the legacy logger (main's); the
  b31c652 page and main's page with the protocol 3 receiver
  (`t_oldpages3.py`): ALL OK.

### FINDINGS5 and the receiver's round 4 on the page (bt3-page, 2026-11-26)

The second review of stage 2 (FINDINGS5.md) and the STORE worker's round-4
contract (bt3-store fefab54, merged with main e44378e). Supersedes the place
rule of "The review of 6901ca1" item 1 above (single linkage, 56792ef) and
the "more than one transmitter?" reading of its item 5.

- **The place rule, restated: stay points on the track over time**
  (`lrPlaceStays`, between the markers `// ---- the place rule` and
  `// ---- (the end of the place rule) ----`; `t_placeprops2.js` cuts it
  out). A standing receiver's antenna does not move when its GPS fix does:
  standing is a fact about the TRACK OVER TIME, not about how close the fixes
  lie. Steps, linear in the rows:
  1. time order (ties by position: the arrival order does not matter); a
     local metric frame round the time-first row (longitude unwrapped);
  2. the track smoothed: a running median per axis over +-`LR_STAY_W` 30 s
     (at least 2 rows a side, at most 121 rows) - a jump of a few seconds and
     the noise go;
  3. stays: from an anchor row the run goes on while the smoothed position
     stays within `LR_STAY_D` 30 m of the anchor's; cut to its rows within
     40 m of its centre up to the first time they leave for longer than a
     jump (`LR_STAY_JUMP` 10 s: the smoothed track lags into the drive before
     and after a stop, and over a drive out and back past it); then to its
     first part where no half-minute walks (every 30 s and 15 s window, half
     a window apart, whose line moves faster than `LR_STAY_WALK` 0.35 m/s by
     6 standard errors marks its walking half; a window that turns - a
     parabola through its rows bends by 5 SE at more than 0.35 m/s - marks
     itself; the noise: the run's steps' scatter); a run is a stay when it
     lasts >= 30 s, has >= 3 rows and its rows stood still (`still()`: a
     least-squares line through their own positions - jump rows cut - travels
     at most `LR_STAY_V` 0.1 m/s x the duration + 3 m + 4 SE of its slope x
     the duration, the noise measured round the line; and 80 % of the rows
     within 40 m of the run's centre); a run at the start / end of the rows
     must not go on with the motion of the rows next to it (`goesOn()`: the
     last half minute of a slow walk);
  4. places: stays whose centres lie within `LR_STAY_M` 40 m (single linkage
     over the stays' centres, a grid of 40 m cells: linear);
  5. the rows between two stays of one place are its own when they last 10 s
     or less (a jump) or when their smoothed track stayed within 50 m of the
     centre without moving; the first / last rows of all join the place next
     to them when they are a jump (10 s or less) or when the rows from there
     into the stay stood still (within 30 s or 6 rows, no gap over
     `LR_STAY_GAP` 5 min);
  6. a place's run of rows with rows before / after it gives back its moving
     end rows (the smoothed track moves 9 m + 0.6 x the place's scatter in
     30 s, or the rows' own positions there did not stand still); what is
     left must still be a stay. A place's position: the median of its rows'
     own positions.
  The envelope E it is held to (FINDINGS5 A): standing receivers with noise
  sigma 0 - 10 m per axis, a slow wander up to 15 m (periods 10 min - 2 h),
  jumps of 20 - 100 m lasting 1 - 5 s on ~0.4 % of the rows; 30 s - 16 h;
  rows every 1 s, 5 s, 60 s or irregular (gaps up to 5 min); drives at 15 -
  120 km/h (noise up to 5 m) with stops of 20 s - 30 min, turns, a return
  along the road, a loop; walks at 0.5 - 1.5 m/s with a pause, and walks out
  20 - 150 m from a pause and back to it; two stations 30 m - 3 km apart; a
  station left and come back to hours later; anywhere (85 deg, the
  antimeridian), any orientation, any arrival order. Properties: (p1) a
  standing receiver is one place holding all its rows, jumps too - every
  scene up to sigma 5 m, >= 999 / 1000 at sigma 10 m; (p2) a stop of a
  minute or more in a drive is a place (its rows from 20 s after its start
  to 20 s before its end) and the driving rows more than 30 s from a stop
  are in no place; (p3) one place one view; two stations 80 m or more apart
  two places; a station come back to one place; (p4) a walk is no place: its
  rows more than 30 s from a pause are in no place - except a walk out and
  back to a pause's spot: its rows within 40 m of the spot may be that place
  (a receiver carried about within the place's radius), and its turn (its
  rows within 20 s or 25 m of where it turned) may be a place when the walk
  is slow for its noise - in about a third of such walks in E (counted and
  stated apart, not a failure: a walk at 0.9 m/s with 3 m of noise bends
  through its turn by ~3 standard errors in a half-minute window; 5 are
  needed for a station's 16 h of windows to stay one place); (p5) every row in at most one place;
  (p6) a place's position within 5 m + 3.7 x 1.25 sigma / sqrt(rows) of the
  truth; (p7) the same places whatever the order the rows came in, wherever
  on Earth and however turned; (p8) 57,600 rows at one place and 2 x 20,000
  rows 27.5 m apart well under 1 s; (p9) the noise at which (p1) fails 1 %.
  Numbers: see the test history (round 3, FINDINGS5).
- **The directions** (`lrDirections`, between `// ---- the directions rule`
  and its end marker; `t_dirprops.js`): what a place's rows say about the
  direction, instead of one bearing +- SD (FINDINGS5 B: "115 deg" where no
  row pointed). On the circle of the rows' sorted peak bearings (only
  differences count: it turns with them, the rows' order does not matter;
  arcs counted with prefix sums - 57,600 rows in ~0.1 - 0.3 s): candidates
  densest first (a triangular kernel over +-3 deg) whose +-12 deg window
  holds 15 % of the rows and 5 or more; a candidate's peak: the mean of the
  rows within +-6 deg, moved there until it stays, then the same weighted by
  closeness over +-12 deg (a smooth kernel rests at one point), then one step
  of the plain +-12 deg mean - its bearing (+- the SD of those rows), whose
  share must still hold; a further direction 20 deg or more from every one
  taken with a DIP between them (the rows in the middle third of the arc
  between under half of those within the same width round the smaller, by 3
  x the square root of their sum: a sparse spread has bumps, not
  directions). 'one': one direction holding 50 % of the rows and falling off
  on both sides (each shoulder, 12 - 24 deg out, under 15 % of its rows give
  or take 3 x their counting noise); 'several': two or more, each falling
  off so on its outer side; else 'spread': the smallest arc holding 90 % of
  the rows and its trend in time (a circular-linear correlation about the
  arc's middle over 0.7). Properties against an envelope (one transmitter:
  scatter 0 - 8 deg, up to 10 % outliers, 30 - 5,000 rows; two: 25 - 180 deg
  apart, each 20 % and 30 rows or more, scatter up to 6 deg and a sixth of
  their separation, up to 5 % outliers; a spread: 50 - 200 deg, moving
  through it or anywhere in it, 100 - 5,000 rows; any orientation, any row
  order): (h1) every stated bearing has 5 rows and 15 % of the rows within
  +-12 deg; (h2) one transmitter is 'one' (within 3 SD / sqrt(rows) x 1.5 +
  1.5 deg), never 'several'; (h3) two are 'several', both named within 4
  deg; (h4) a spread is 'spread', its from - to holds 90 % and lies within
  the arc, its trend named right and only where there is one, its words
  name no transmitter; (h5) turned and shuffled: the same description,
  turned. Below the envelope the test reports instead of failing (one
  transmitter of 10 - 30 rows not 'one' ~0.2 %, a spread of 30 - 100 rows
  not 'spread' ~1.5 %). (h6) the engine gets the place's rows' MEAN lobe
  (every direction they saw, as strong as they saw it) - what is said agrees
  with what is used. The page's words (`lrPlaceWords`): "combined bearing
  100.2° ±4.0° · 300 rows", "2 directions: 100.2° (50 %), 129.9° (50 %)",
  "the rows' bearing moved from 67° to 147°" / "the rows' bearings spread
  over A° – B°" - described, not diagnosed. The map (`lrDraw`): the mean
  lobe as a fan from the place, a labelled line per named direction, the
  spread's label; a spread gets no line.
- **File's lists are the window** (FINDINGS5's task 1, 3d15de5): with no
  file loaded File shows its two lists side by side the full width -
  Archived days (`#bh-farch`, flex 1.4) and Files on this receiver
  (`.bh-frx`, flex 1) - each with its own buttons and its own scroll, four
  rows of each in view at the usual heights (`lrPanelFit` asks for the
  height the lists lack, by the W10 rule: nothing covered); under 520 px
  one at a time by tabs (`.bh-ftabs`, the counts on them); on a phone one
  under the other; a column too narrow for its buttons' words shows the
  icons alone (`.tight`). Keys in a list: arrows, Home, End, Enter (open),
  Delete. The "was closed" notice is one line.
- **Archived days are DAYS** (round 4: a file stops taking appends at 4 % of
  the archive limit, then `<day>_2.bha` ...; bt3-store 4ee5876): the rows are
  the receiver's `days` ({ref `<day>@<store>`, store, day, ours, open, parts,
  files, t0, t1, bytes, rows, ...} - its figures as it gives them, never
  names parsed), a day's parts the files whose `dayref` is its `ref`, in
  `part` order; a file in no day (one that can't be read: `dayref` "") is a
  row of its own, so it can be deleted. A row: the day, its span, rows,
  frequencies (the parts' tracks), total size, the number of parts, its state
  (being added to, another store's, N parts not readable - a part's `err` as
  the receiver says it); the selected day's parts under it, each with its own
  Open and Download (.bha stays per file: the button downloads a one-file day
  or the part selected). Open, CSV and Delete act on the day through its
  reference: `&arch=<day>@<store>` (every part together, each row once; the
  row cap and `max=` over the day - the over-cap dialog counts the whole
  day), `BRG_ARCH_EXPORT:<day>@<store>:csv:<file>`, `BRG_ARCH_DELETE:<day>@<store>`
  (all or nothing; a refusal - a part that can't be read, "busy: try again" -
  is said under the list). A receiver without `days` (fefab54 and before): one
  row per file, nothing said of parts, the file's name for every action.
  Refresh (the list's own button, and the tabs') sends `BRG_ARCH_LIST` every
  time (the receiver rescans its folder: a file copied in by hand is listed);
  an answer that comes late or unasked is taken (the selection kept while its
  day is listed).
- **The receiver's words** (round 4): an `arch.err` is shown as the receiver
  says it (escaped), FIRST - in the chip (`#bh-rec-t`) and as the
  popover's first note; those that mean data is being lost (`bhArchLoss`:
  "... deleted, not archived", "cannot read the store...", "an archive could
  not be read ...", "cannot repair the archives ...") in the chip's warning
  style (`.loss`); a refusal of this page's archive command (`arch.last`,
  e.g. BRG_ARCH_DELETE "busy: try again") under the list; the download's
  answers in words (`bhArchDlWhy`: 503 / 507 / 500 the receiver's text -
  round 5 -, the page's own words only for an empty body; 404 "not on the
  receiver any more"); the histogram's flag 2 "some of it could not be read (an archive,
  or the store's state): its rows are missing"; export 500 texts as they
  come.
- **Round 5 on the page** (bt3-store 56f3c7e): every text below is the
  receiver's, shown as it comes (escaped).
  - **Loss or waiting.** `bhArchLoss` (the warning style: `.loss` on the
    chip, `e` with the warning icon in the popover) = data is being lost or
    a file is lost until someone acts: "... deleted, not archived", "cannot
    read the store...", "cannot repair the archives ...", "<name> cannot be
    read (<why>): delete or replace it" (+ " (and N more)"), and an older
    receiver's "an archive could not be read: ..." (without "now": it waited
    for ever). `bhArchErrWait` (the caution style: `.wait`, `--warn-t`;
    `w` in the popover, no icon) = nothing lost, the receiver waits and
    tries again by itself: "an archive could not be read now: the archive
    limits wait", "an archive could not be read now: the rotation waits",
    "cannot delete the archive <name>: the archive limits wait", "cannot
    list the archive folder now: <...>", and a file's "could not be read now
    (<why>): try again". Any other `arch.err` (e.g. "cannot write the
    archive: <why>": the rows stay in the store) keeps the plain error style.
  - **`arch.bad`**: each file in the popover's notes (damaged first: the
    warning style; passing: plain); with no `arch.err`, the chip carries them
    too - one damaged file by its text, more as "N archives cannot be read:
    delete or replace them" in the warning style (a damaged file is never
    only behind the popover), passing ones in the caution style. A note that
    the `arch.err` already names is not said twice.
  - **The list**: a file's `err` at its row - damaged in the warning style
    with its own Delete button at the row (the file's name in the dialog,
    `BRG_ARCH_DELETE:<name>`), passing plainly in the caution colour, no
    button. A file in no day (`dayref` "": junk, a copy) is its own row under
    the days, named by its file name. A day with a part that can't be read
    says "the day can't be opened or deleted whole: open its readable parts
    one by one" at its row; the day's Open is disabled unless a readable part
    is picked, each readable part keeps its own Open / Download; the
    receiver's refusal ("a part of the day can't be read: ...") comes as
    `arch.last` under the list, as before.
  - **`arch.notice`**: a line at the top of the Bearings window
    (`#bh-notice`, `role=status`, not an error) and a note in the popover,
    both with a close button; dismissed, that text is not shown again in this
    browser (`localStorage` `kraken_bh_notice`; a new notice shows).
  - **Downloads**: 503 and 507 show the receiver's text as it is ("busy: the
    archive was being changed - try again", "busy: other archive downloads
    are being prepared", "not enough free disk space for a copy of the
    archive"); the page's own words only when the body is empty.
  - **The grace** is 10 minutes of the receiver's RUNNING time: the receiver
    gives `grace` anew in every status (now + the running time still due);
    the time is redrawn from each status and stays true after a restart
    (tested: stopped 60 s, the grace moved ~60 s later, the minutes left the
    same). Wording since round 6 (below).
  - **VFOs 0..15, 2 kinds x 16 questions**: the page asks only for VFOs the
    receiver lists (`decimatorInfo`, ids 0..15 - `MAX_DECIMATORS` 16) and
    keeps one question of each kind out at a time, so neither limit is met.
- **Round 6 on the page** (bt3-store 4dc433c):
  - **The grace only after a tightening**: `arch.grace` is 0 after a change
    that deletes less (applied at once) - the page says nothing about
    waiting; with a grace (a tightening, or a mixed change) it says "A limit
    was tightened: nothing more is deleted than before until HH:MM (about N
    more minutes of the receiver running) - then what is over the new limits
    goes, the oldest first" - true because each limit in force meanwhile is
    the looser of the old and the new. Tested on the receiver: 1000 -> 1500
    MB no grace and nothing said; 1500 -> 1100 the grace and the text; back
    to 1500 the grace ended; size up + a day limit set: a grace.
  - **A newer version's archive** (`newer` true - also `damaged` true -,
    "<name> written by a newer version of this program (<why>): kept, not
    read"; `bhArchNewer`): never styled as damage and never "delete or
    replace" - the popover note plain, the chip plain (a damaged or a passing
    file leads it if there is one), its row in the list plain with "kept for
    the newer version" and NO Delete at the row; the list bar's Delete stays,
    with its ordinary confirmation. Tested with a real file (a `meta`
    version 2) in the TEST receiver's folder.
  - **"the recovery is incomplete (...): the rotation waits"**: a waiting
    text (`bhArchErrWait`: the caution style), nothing lost.
  - **The notice while running**: a dismissed notice is forgotten when the
    receiver's `arch.notice` is empty again, so a later one with the same
    words shows again.
  - **A download the receiver ends** (disk pressure: the connection closed
    before Content-Length): `bhArchDownload` reads the body, and a body that
    breaks off or is shorter than Content-Length is a failed download -
    "the receiver ended the download before the end of the file (x of y) -
    nothing was saved; try again" - never saved as the whole file. A day's
    Delete refused while a part is read ("<file> is being read by an export
    or a download - try again when it has finished (nothing deleted)")
    comes as `arch.last`, under the list in the receiver's words.
  - **A day over the receiver's read cap** (`STREAM_MAX_READ` = 2,000,000
    rows, `BH_RP_MAX_READ`): its Open says before any fetch that it "can't
    be opened whole" and offers its parts (a frequency, a quarter, a file,
    a CSV) - it offered "Open thinned", which the receiver refuses with 413
    (a day of 30 copied parts, 2.29 million rows); a quarter (573,090
    rows) opens thinned by the day's reference.
- **Rounds 7 and 8 on the page** (bt3-store 3953359: the program's own
  record of its files):
  - **A readable file with a note** (`ok` true, `err` set - `bhArchNote`),
    at its row (one part) or counted at its day ("1 part kept by hand",
    "2 parts partly damaged"), each part's text with the parts:
    - a copy (`copy_of`, `copy_diff`; store "", in no day): plain, "a copy
      of <name>: not counted" - not "another store's", no Delete at the row;
    - kept by hand (`hand`: in its day, read, outside the limits): the
      caution style, its text, NO Delete at the row and no "spare" wording;
    - replaced (`replaced` N) and partly damaged (`bad_blocks` N): the
      caution style, their texts ("keep it ..."), never "delete";
    - "holds no recordings: not counted": plain.
    Only a file nothing can be read from keeps "delete or replace it" in the
    warning style with its Delete at the row.
  - **The Delete dialog says what is lost**: a day with files kept by hand
    "N of its files are kept by hand: they hold recordings the recording's
    own files lack - they are lost with them"; a copy "It is a copy of
    <name>: the recording keeps its own file".
  - **The totals by kind** (`limited`, `hand`, `copies`, `other`,
    `unreadable`; `bhArchTotals`): the chip "archives 812/1000 MB + 2 files
    kept by hand, 1 copy" (the limited bytes against the limit), the
    popover "812.0 MB of 1000 MB · 5 files · since ... · 2 files kept by
    hand, 95.0 MB · 1 copy, 12.0 MB". A receiver without them: the folder's
    bytes as before.
  - **Error texts**: "cannot write the archive: the archive <name> was
    changed while the unit was written: the unit stays in the store" a
    waiting text; "the recovery is incomplete (<why>): the rotation goes on
    without it" a LOSS text (the damaged file's other rows are out of reach
    until it is replaced or deleted); "...: the rotation waits" stays waiting.
  - **An export done with an err** ("some of the archive <name> could not be
    read (a block that does not decode)"): "<name> · rows · size - done, but
    <err>" in the caution style - not a failure; the same for a day's CSV
    under the list.
  - **The grace's wording**: archives switched on (the limit from 0 to a
    value - by this page's control, or seen in the status; the receiver
    gives the grace anew each status, drifting by a second: matched within
    8 s) - "Archives switched on: the recording archives at once; the
    archived days already there are kept until HH:MM (about N more minutes
    of the receiver running) - then the limit applies to them, the oldest
    first" (a change within it starts the grace again, still from archives
    off: the wording stays true); any other grace - "A new limit applies at
    HH:MM (...): until then nothing more is deleted than before - then what
    is over it goes, the oldest first".
  - Tested on the TEST receiver: a spare copy (listed as a copy, not counted,
    "+ 1 copy" in the chip); one block of rows damaged (`blocks.data`
    overwritten) and read: "partly damaged: 1 block(s)", the day's CSV done
    with the note; the part renamed by hand (kept by hand, in its day, the
    Delete dialog); archives switched on from 0 (a receiver started with
    archives off): the grace and its wording. Found there, for the receiver:
    when the folder is rescanned (`BRG_ARCH_LIST`) between a file's change
    and the reads, the damaged block is skipped by every read (72,316 of
    76,412 rows) and never listed (`bad_blocks` stays 0, no `err`) - the
    page has nothing to show. (Fixed in round 9: the list is pushed with
    `bad_blocks` after at most 2 reads, in either order - tested.)
- **Round 9 on the page** (bt3-store 3e91c0a):
  - **A recorded part missing from the folder** (`missing` true, `ok`
    false, `recorded`, bytes 0, in its day; also in `arch.bad`): never
    "not readable" or damage - the caution style. Its day says "1 part
    missing from the folder: put it back - still part of the recording"
    (a day with every part missing: only that text - no rows or
    frequencies to say), its part line the receiver's text with Open /
    Download off, no Delete at the row; the day's Open stays on (the
    receiver refuses it only when no other file holds the part: its text
    is shown, "the archive X is missing from the folder: put it back - it
    is still part of the recording"). The chip: "N parts missing from the
    folder: put them back ..." (caution) when no other file problem leads,
    and in the totals "+ N parts missing from the folder" (`arch.missing`;
    `arch.files` counts the folder's files only); the popover a caution
    note per part. The Delete dialog: "The part is missing from the folder:
    Delete only removes it from the recording's list - no file is deleted"
    (or "N of its parts are missing ... only removed from the recording's
    list"). Tested: the archive folder moved away (every part missing, the
    chip's figure) and back (recorded again); one part moved away and its
    day deleted from the page - the receiver answers "<day> deleted (1
    part)" (by the file's name it says "<name> (missing from the folder)
    forgotten"), the row goes; the file put back afterwards is a file kept
    by hand.
  - **The record's notice** ("the archives' record was made: ...") is shown
    as `arch.notice` (once, dismissible); a Delete refused because the
    journal (`.record_forgotten`) cannot be written comes under the list in
    the receiver's words.
  - **D2: a skipped block is never silent.** `X-Kraken-Partial` on a stream
    answer (an archived day or part opened, a span replayed) is kept with
    the loaded replay (`src.partial`): its source line says "N rows read -
    some of the archive X could not be read (a block that does not
    decode)", the graph's replay caption shows it in the caution style. It
    names the first damaged file only - the note does not claim to be the
    whole list. The list's "partly damaged" comes pushed (no Refresh).
    Tested on the TEST receiver with and without a rescan between the damage
    and the reads: both opened days carry the note, the list says
    "partly damaged: 1 block(s)" without a Refresh.
- **The replay's Power dots follow the selection** (the user, 2026-11-29: "If
  we've selected only part of the bearing history / timeline, don't show those
  unselected GPS power points on the map"): with timeframes selected - a
  file's in File, the recording's in Live - the map's Power dots are drawn for
  the rows inside them only, by the heat map's rule (`lrSelRowsIn` via
  `lrPowSelK`, cached per selection and signal: nothing selected = every row;
  something selected = exactly the rows inside, possibly none). The colour
  scale stays the log's (the 5 - 95 % range of the signal's power, as the
  Power tip says - "over this log's range"; the tip adds "with timeframes
  selected, only the rows inside them"), so a dot keeps its colour when the
  selection changes. Unchanged: the track (the route, whole - where the
  selection lies on it stays readable), the bearing lines and the lobe (they
  follow the playhead), the playhead's marker, Follow's framing. Nothing else
  reads the dots (no hover or click on a dot; no count or min-max text of
  them). The thinning (at most ~4,000 dots) counts the selected rows. Live with
  a selection fetched as `spans=` (the view and the timeframes): dots only in
  the timeframes, not in the rest of the view. Tested by counting the dots
  `lrDraw` makes against the rows that should have one (`t_power.py`).
- **One question of a kind per page and VFO** (round 4: a newer one REPLACES
  one still waiting, which gets no answer): the page never has two of a kind
  out - `BRG_HIST_Q` waits for its answer (`bhQFly`), `BRG_HIST_AT` too
  (`bhAtFly`) - so its own question is replaced only after it gave it up
  (20 s / 1.5 s), and then the newer one, the one answered, is the one it
  takes. A frame change, a VFO change or a pan while one is out waits
  (`bhQWait`) and goes with the answer. `bhQFly` is now also ended by a short
  or odd answer (before any size check), forgotten on a reconnect (the graph
  asked again 0.4 s after it, after AUTH), and never set while no socket is
  open (FINDINGS5 C: the graph fed again 0.4 - 0.5 s after a reconnect, was
  ~20 s).
- **File's "was closed" notice** (`bhFileGone`) is forgotten when stale: the
  Live replay that closed it is closed, another file is opened in File, the
  receiver's file or archived day is no longer there; its selection is given
  back only to the SAME file (`bhGoneSame`: a receiver's file or day by its
  name on the receiver; a file from this computer by its name AND its size in
  bytes, its rows and its first and last time).
- **A pointed live row without the chosen frame's heading** shows its lobe
  and bearing as recorded with the note "By GPS course: no such heading then
  - shown as recorded", as a `BRG_HIST_AT` moment does (the note is new for
  both: `frameMiss` was set but not shown).

### FINDINGS6 and the place rule as safety and yield (bt3-page, 2026-11-26)

The coordinator's reading of d912143 (the place rule's properties were of the
wrong kind: split them, then prune) and the reviewer's FINDINGS6. Supersedes
the place rule of "FINDINGS5 and the receiver's round 4" above (its walk
windows, turn check, out-and-back cut, `goesOn()` and end trims are gone).

- **The place rule, held to SAFETY then YIELD** (`lrPlaceStays`, between the
  markers; `t_placeprops3.js` cuts it out). Safety, zero failures on every
  seed, judged by the generator's TRUE positions and speeds: (S1) every row in
  a place truly was within R + 10 m (R = 30 m, the engine's place) of the
  place's stated position; (S2) no row in two places, none in a place and in
  the gate's input; (S3) a row truly at 2 m/s or more and truly farther than
  R + 10 m from every place reaches the gate exactly as in the same log
  without its standing rows (where that log has no place of its own truly
  within R + 10 m of the row - a U-turn's); (S4) a truly standing row never
  reaches the gate; (S5) a place's position within 15 m (the GPS's slow
  wander) + 3.7 x 1.25 sigma / sqrt(rows) of its rows' true middle, jumps
  present; (S6) the same places and gate inputs wherever on Earth (85 deg,
  the antimeridian), however turned, in any arrival order; (S7) 57,600 rows
  at one place and 2 x 20,000 rows 27.5 m apart well under 1 s. Yields with
  floors: (Y1) a station is one place holding every row - every scene up to
  sigma 5 m, >= 999 / 1,000 at sigma 10 m; (Y2) a stop of 60 s or more in a
  drive is a place holding >= 90 % of the rows truly within 15 m of it, in
  >= 99 % of stops (20 - 60 s stops reported); (Y3) a spot visited twice is
  one place in >= 99 %; (Y5) a drive's rows at 15 km/h and up, more than 30 s
  from a stop and not where it turns back, are in no place, >= 99.9 % (where
  it turns back - truly within R + 10 m of where it was 10 - 60 s before or
  after - reported apart: S1 allows a place there); (Y4) walks: where their
  rows go, reported. Then pruned: a step stays only if its mutant breaks a
  safety property or pushes a yield under its floor at the standard size.
  The steps (the rule's header says each one's reason):
  1. time order (ties by position); a local metric frame (longitude
     unwrapped, metres east by each row's own latitude) turned onto the rows'
     principal axis;
  2. two smoothed tracks - running medians per axis over +-30 s (near the
     first / last rows as many seconds as there are, 10 s and 5 rows at
     least: a one-sided window moves at half the speed) and over +-10 s; each
     row's noise (its distance from the 10 s track, a running median); a row
     MOVES when the rows round it lie away both from where they were 10 s
     before and where they are 10 s after, by more than 1 m/s x the time plus
     what the noise allows; a JUMP is a run of fixes of 10 s at most farther
     than 20 m and 4 x the noise from both tracks, the fixes either side of it
     together (it stands where the long track is in the tests below);
  3. stays: anchor runs of the long track within 30 m, 15 s and 3 rows or
     more, 80 % of whose own fixes lie within R + 10 m of the run's middle
     and half of whose rows do not move (a logger that writes nothing while
     the receiver stands - the real drive redoubt16sept - leaves a drive of
     13 s between two stops alone in the long window: it stood still there,
     the rows did not; the envelope now has such drives, a third of them);
  4. places: a stay joins the first place whose FIRST stay lies within 40 m
     (no chaining); a place's position the median of its standing rows;
  5. the rows between two stays of a place join it; out from its ends the
     rows within R + 5 m (a moving row R - 5 m), also past a brief excursion
     (10 s or 2 rows) when a row beyond it is within;
  6. the radius, twice: a row out of it leaves the place unless its
     excursion lies between rows of the place and is brief, or is QUIET -
     every row within 6 x the place's noise (the median of its rows' noise),
     or a jump - between rows of the place (a gap in the log) or at the very
     start / end of the rows;
  7. the gate: a row in no place whose speed by the 10 s track is 1.5 m/s or
     more. A selected row in no place that does not move is LEFT OUT - neither
     a place nor the gate's - and counted ("standing, in no place").
  Numbers (final_dd50b24): on 5 seeds x 800 drawn scenes the SAFETY
  properties are NOT yet all held - S1 x23, S3 x21, S4 x8, S5 x14 rows in
  4,000 scenes (fast U-turns right by a stop taken for a jump or a brief
  excursion; two stations 41 - 50 m apart merged where the GPS's wander
  brings them within 40 m; a slow walk's place re-centred on what it kept;
  the gate's 10 s window seeing a stop); the yields met their floors (Y1 999
  / 1,000 at sigma 10, Y2 99.7 %, Y3 100 %, Y5 100 %). Mutants at the
  standard size (one seed, 300 scenes): 18 of 31 caught (the old grid and
  the old single linkage among them), 13 not - steps each added for one
  drawn scene's failure, whose case does not recur at that size. The rule's lines: 351 at
  d912143 (250 of them code; 306 and 215 at 1ee335d), 315 now (217 code):
  the pruned steps went, the noise, moving, jump and quiet steps came with
  the safety properties that needed them.
- **The place rule, finished (the coordinator's decision after three
  rounds): measured, chosen, its limits written down.** The bounds are set
  by what hurts a bearing - H1 every placed row truly within 100 m of its
  place, H3 a place within 50 m of its rows' true middle (50 m moves a
  bearing 1.4 deg at 2 km), H2 one place per row and never the gate too, H4
  the invariances, H5 the cost; the former tight bounds became yields (99 %
  of scenes clean: T1 40 m, T3 the gate as without the standing rows, T4 no
  standing row to the gate, T5 the place's position). The generator is
  physical: a vehicle brakes into a stop and pulls away at 3 m/s2 at most,
  and slows to 15 km/h for a turn back. Two rules existed - the one of
  dd50b24 and a pruned one (11 steps whose mutants were not caught removed;
  three put back, each with its scene: a jump at most 10 s, a jump neutral
  in the radius, a jump that comes back). Both were measured on fresh seeds
  1001 - 1005 x 800 (`t_placeprops4.js`, BCOST=1), and for every place
  holding rows truly over 40 m from it the place's bearing (`lrDirections`
  over its rows, a transmitter 2 km away, 4 deg of scatter) with and without
  those rows:
  | | dd50b24 | pruned (installed) |
  |---|---|---|
  | H1 scenes over 100 m | 2 (110, 137 m) | 3 seeds, 6 rows (109, 136, 137 m) |
  | H4 | 1 (a walk at 84.6 deg, 1 label) | 0 |
  | H2, H5; H3 worst | held; 33.3 m | held; 31.5 m |
  | places with rows over 40 m | 14 | 28 |
  | the bearing they move: largest | 0.9 deg | 1.0 deg |
  | their share of their place | at most 9.9 % | at most 21.2 % |
  | Y1 up to sigma 5 / at sigma 10 | 942 / 943; 4,991 / 5,000 | 942 / 943; 4,996 / 5,000 |
  | Y2, Y3, Y5 | 99.0 %, 100 %, 100 % | 99.3 %, 100 %, 100 % |
  | T1, T3, T4, T5 (scenes) | 99.6, 98.6, 99.9, 99.7 % | 99.2, 98.1, 99.5, 99.7 % |
  A tie on the bearing cost (0.9 against 1.0 deg - under the array's own
  scatter); at a tie the smaller rule: the pruned one (299 lines, 202 code;
  dd50b24's 315 / 217) is installed. Its mutants once, at the standard size
  (fresh seed 3001 x 300; a mutant caught when it breaks a bound or floor the
  rule keeps, or one the rule misses, worse): 18 of 26 caught, the old grid
  and the old single linkage among them. Not caught, each with a comment in
  the rule: the three put back (a jump at most 10 s, neutral in the radius,
  coming back: kept for their scenes, harm bounds); the hop over an
  excursion and a stay's duration (both removed, the fresh seeds moved: a
  place 98.5 m from its truth - H3 - and Y1 at sigma 10 4,991 against 4,996:
  kept); the median position (kept: a short stay's jump drags a mean);
  that no stay chains (no line of code). T3 is under its 99 % floor in both
  (the gate window seeing a stop next to a fast row), Y1 at sigma 5 one
  scene short in both.
- **The place rule's cost bounded by the duration** (the review of
  08d1917: 57,600 rows took 3.2 s at 70 Hz, 120,000 rows 6.6 s - the sliding
  medians' windows grow with the rate): a second holding more than 3 fixes
  is decided on as one position - its MEDOID (the fix nearest the others,
  the earlier at a tie; 50 fixes at most, evenly picked: never a point
  between fixes, as a per-axis median of two receivers' alternating rows
  was, 1 km from both); a second of 1 - 3 fixes keeps them as they are, so a
  log of a row a second or slower is decided on exactly as before. A row of
  a binned second takes its place unless its own fix lies over 100 m (the
  harm bound) from the medoid - another receiver's fix; noise and jumps stay
  with their second. 120,000 rows at 70 Hz: 0.16 - 0.28 s. Property H7
  (`t_placeprops4.js`): the same track at 10 and at 70 rows a second gives
  every row its 1 Hz place; its mutant (the decision on the rows themselves)
  is caught. The fresh seeds 1001 - 1005 x 800 gave the same numbers as
  before, to the row (H1 the same three scenes, the bearing cost 1.0 deg at
  most, Y1 at sigma 10 4,996 / 5,000).
  The log of two receivers merged in alternating rows (2 km apart, `place9_rv.js`)
  gives NO place on the final rule (`places 0 {"-1":1200}`): every second's
  medoid is one of the two, the other's fixes are over 100 m from it, and no
  run holds a stay; the 2 places of an earlier output were an intermediate
  version's (every second binned, the R + 5 m row check).
- **A jump lies near its neighbours in time** (the delivery run's rehearsal,
  seed 20261126 of `t_placeprops4.js`, a 'two' scene: H1 2,123 m). A far fix
  at the first row was a "jump" whenever the next row stood still - however
  long before it: one fix at a station 2.1 km away and 4,000 s before a stop
  was held in the stop's place. A jump's neighbours must now lie within
  max(10 s, 3 x the log's median time between rows) of it, on each side it
  has one (a log of a row a minute keeps its glitches as jumps). Measured on
  20261126 and 1001 - 1005 x 800: H1 on 20261126 held (worst 81.6 m), the
  other seeds' harm bounds unchanged (the same three drive scenes), yields
  identical but Y1 at sigma 10 on 1003 and 1004 (999 -> 998 of 1,000: one
  station row left out, not misplaced); its mutant is caught by H1 on
  20261126, not at the standard size (3001 x 300) - kept, a harm bound.
- **Known limits of the place rule** (measured as above):
  - rows of braking into a stop, of pulling away from it, or of a turn back
    within about 15 s of it can be counted in the stop's place - in simulated
    drives up to 137 m from it; they moved a place's bearing by at most 1.0
    deg (a transmitter 2 km away), being at most a fifth of its rows;
  - two stations closer than about 50 m become one place (the merge is 40 m
    and a GPS wanders up to 15 m);
  - a GPS noisier than about sigma 15 m breaks a station into places or
    leaves rows out (one place in 99 % of stations at sigma 15, 92 % at 20,
    39 % at 25);
  - slow walks (0.5 - 1.5 m/s) mostly become places: 88 - 98 % of their
    rows;
  - two transmitters closer than about 20 deg (80 / 20) to 23 deg (70 / 30)
    are not always told apart, and under about 15 deg never: they read as
    one bearing with a wider stated scatter, or the weaker one's rows are
    said as a spread next to it;
  - yields: a station is one place in 942 of 943 drawn scenes up to sigma 5
    m and 4,996 of 5,000 at sigma 10; a stop of a minute in 99.3 %; a spot
    visited twice 100 %; a drive's rows away from stops in no place 100 %.
  The Select button's help says it: "A stop's bearing comes from the rows
  around the stop (the last metres of braking and the first of pulling away
  can count in it): select the standing stretch itself for the cleanest
  result."
- **The main direction is never lost** (the review of 08d1917, h10): a
  transmitter with a weaker one 15 - 19 deg away (80 / 20, 70 / 30) read
  "spread over 96° - 116°" - the near one sat in the main one's shoulder.
  Now the strongest peak holding 60 % of the rows within +-12 deg
  (`LR_DIR_MAIN`; within its reach, a clump at a spread's edge was named) is
  named whatever its shoulders say; a tight cluster of the
  rest closer than 20 deg to it is said "nearby" (15 % of the rows or a dip
  between them; else it is the direction's own flank); and a direction's
  scatter SAID is the larger of the robust one and the root mean square of
  the rows within 20 deg of it (a neighbour said "nearby" left out of it),
  so a neighbour too close to be told apart widens it ("combined bearing 101.2° ±5.8° scatter" for 80 / 20 at 12
  deg). Told apart (named, or "nearby"), by separation, 10 draws each: 80 /
  20 - never up to 15 deg, 6 - 7 of 10 at 16 - 18, 9 at 19, all from 20; 70 /
  30 - never up to 13 deg, 1 - 5 of 10 at 14 - 19, 7 - 9 at 20 - 22, all
  from 23. h10 checks the main one is stated within its tolerance (or one
  stated bearing's scatter covers both - 3 x it, 12 deg at least) and the
  weaker one is stated, so covered, or inside the rest's arc; mutants: the shoulder rule, the
  scatter said robust only, a cluster on a direction's flank.
- **The directions, the review of 4fc1f45**: "combined bearing" when 80 % of
  the rows with a signal point at it, plainly (the allowance of two counting
  standard errors made it easiest where the evidence was weakest: 6 rows of
  10 were "combined"); below that "X° (60 %)" with the rest. The rest (10 %
  or more - "10 %" is said) is described as what it is: its tight clusters
  (rows 6 deg apart at most, within 30 deg, 3 rows and 3 % of all or more,
  20 deg or more from a named direction - a direction's own flank past its
  reach is no cluster)
  as "12 % at 200°, 12 % at 300°", what is left of it as a spread, a move or
  "elsewhere". Every per cent said is whole by the largest remainder (the
  rule's `pct`): they never add up to more than 100. h7 at small counts (3 -
  40 rows), a rest of two tight clusters, a rest of exactly 10 %; mutants:
  the allowance, no clusters, per cents rounded each on its own, a rest of
  10 % unsaid. The three mutants that had been caught only through the
  allowance: "a wide direction's bearing from the +-12 deg window" is caught
  by h9 (one transmitter of 8 - 10 deg scatter, 100 - 1,000 rows: its
  bearing within 2.5 x scatter / sqrt(rows) + 1 deg; 181 of 2,000 draws
  broke it with the mutant, none with the rule); "the bearing moved on with
  a flat window" by a drawn scene kept in the test (three transmitters at
  160, 300 and 354 deg in 36 rows: all three named - the flat window reads a
  spread); "the share where the candidate was" - its step (the share checked
  again where a candidate settled) is deleted: 20,000 drawn scenes found no
  case that needed it.
- **The directions, round 3** (`lrDirections`): a direction scattering over
  6 deg has its shoulders 2 - 4 x its scatter out (12 - 24 deg cut a
  transmitter of 10 deg's own flank: it read as a spread) and its bearing
  the mean of its rows within its reach (the +-12 deg window left it 7 deg
  off at a scatter of 9); a rest's trend is measured over the rows of its
  arc (a fixed transmitter's flank in the rest hid a sweep). FINDINGS6 1:
  the description accounts for every row - the named shares, and a rest
  over 10 % described ("and 24 % of the rows elsewhere", "the other 27 %
  moved from 12° to 75°"); "combined bearing" only from 80 % (less two
  counting standard errors); three and four transmitters each named, the dip
  tested between NEIGHBOURING directions. FINDINGS6 5: the +- is the rows'
  scatter (1.4826 x their median distance within +-45 deg or half way to the
  next direction), said "±6° scatter". Properties h1 - h8 (h7: the
  description adds up; h8: the stated scatter within a stated tolerance for
  scatters of 4 - 10 deg) on 5 seeds x 3,000 scenes, every mutant caught on
  three seeds.
- **A row without a maximum points nowhere** (FINDINGS6 2): a flat, empty or
  non-finite spectrum gives no lobe and no bearing (`lrParse`: `nosig`),
  whatever the log's bearing column says: not fed, not in a place's shares or
  mean lobe, counted in the heat line ("300 rows without a signal left out")
  and its tip; the row line says "a flat spectrum: no signal, no bearing";
  the same everywhere a peak is taken - `bhArgmax` returns -1 on a flat lobe
  (the live waterfall's peak line breaks there), the history's and the
  replay's peak lines and the span's strongest-bearing tick skip flat rows,
  a moment with a flat lobe says "no bearing" (its map line and label too).
- **More than one transmitter at a place** (FINDINGS6 4): when any place names
  more than one direction or has a rest, the heat line says "the estimate
  assumes one transmitter - select the timeframes of one (the graph's ridges
  show which is which)".
- **One clock** (FINDINGS6 3): every time in the window is local. An archived
  day is titled by its local span (`bhArchSpan`: a date at each end when it
  crosses local midnight); the receiver's UTC day goes in the row's tip ("The
  archive of 2026-11-24 UTC (its rows in your local time above) ...") and on
  its second line, marked UTC, and with the parts ("2026-11-24.bha (UTC) ·
  Tue 24 Nov 13:00 – Wed 25 Nov 01:00"); "Which part" options, the Delete
  dialog and the opened day's title the same. Tested at UTC+13
  (Pacific/Auckland, also across its DST change of 5 April), UTC-8
  (America/Los_Angeles) and UTC (`t_tz.py`, CDP
  `Emulation.setTimezoneOverride`).
- **The lists' buttons** (FINDINGS6 6, `sidebar.md` / `icons.md`): Open,
  Download, CSV and Delete keep their words while the column has room (the
  archive column is 326 px at 1366 x 768, 513 px at 1920); a column under
  440 px (`.tight`) drops their icons and keeps the words - the row fits in
  326 px on one line with 4 px gaps and 5 px padding, "Which part" giving up
  its width first, so four days stay in view; under 300 px (`.tight2`) the
  icons alone - but never on touch (`pointer: coarse`), where no tip shows;
  every icon-only button has an `aria-label` (Refresh, the parts' Open /
  Download - which show "Open" / "Download"). The download buttons say
  "Download" (the format in their tips and names: "Download the archive file
  (.bha)"). The exception: **Export in the title line** (`#bh-xbtn`) is its
  icon alone when the title line is tight (`.bh-head.tight`: 1024 / 1280 px
  with a long recording chip) and on a phone (under 768 px), touch included -
  the line holds Live / File, the VFO and the recording's chip, which need the
  room; its name is `aria-label="Export"`, and a tap opens the Export popover,
  whose heading and button say "Export".
- **The side column's Select** (the screenshots): Select and Clear on one
  line (`white-space: nowrap`), the selection's readout on its own line under
  them, whole at every width (1600, 1366, 390 px).
- **The Open tip over the graph** in the screenshots: only the pointer's rest
  position - a tip shows after the mouse rests on a control (or on keyboard
  focus, `:focus-visible`), never on a click; the tests opened files by
  clicking Open and left the synthetic pointer there (`t_tip.py`: no tip at
  once, the tip after 2 s at rest, gone when the pointer moves off).

### Bigger graph, jumping to activity, an ID on every frequency (2026-12-06)

Carl's three wishes after the IDs (the history graph ~200 px wide at 1600 px; a signal heard a few minutes a day had
to be scrubbed for; a trunked radio's history scattered over its voice channels). The page's half; the wire is the
receiver's section (sections "Jumping to activity" and "An ID on every frequency" of the store's part).

**Maximise** (`#bh-maxbtn` at the end of the window's top line, icons `max` / `unmax`; `bhMaxSet`, `bhMaxApply`;
`bhUi.max`, remembered in `kraken_bh` with the window's other state - an older page ignores the field and drops it
when it saves). In force while the panel shows the Bearings (`bhMaxOn`): another feature of the panel (Decoders,
Transcription) keeps its own height, and the Bearings come back maximised. Maximised, the window is the whole
spectrum + waterfall pane (`.spectrum-panel.bh-max`: the pane's head, its Bands bar and its content - the spectrum
and waterfall, the tuners' panes, the sweep - are `display: none`; the panel's drag edge too); the top bar, the
sidebar, the rail and the DoA / Map pane stay, so a moment is shown there. The big layout (over 768 px): a grid - the
controls and under them the live plot or the IDs list in one column (`clamp(292px, 28%, 340px)`: the list keeps all
its columns - name, bearing, last heard, strip - its container query drops them only under 280 px), the graph the
whole height and the rest of the width; File mode's graph both columns. The graph's rows follow its height as always
(`bhGrid`: at most 999 with the IDs capability, 1000 without - the row caps hold); the graph's canvas measured at 1600 x
1000: 256 x 212 px small, 402 x 799 big (721 rows of 1 h); 1366 x 768: 183 x 212 / 266 x 567; 1920 x 1080: 357 x 212
/ 588 x 937; 2560 x 1440: 558 x 212 / 911 x 1297 (`t_max`). A phone (under 769 px): the panel at least as tall as the content area under the
top bar (`--bh-max-h`, set by `bhMaxPhoneH` on every resize), the graph nearly that tall (scrolled to, it fills the
screen), the IDs list at most 420 px; the page scrolls as before. The moment's note (`#bh-view`) floats over the
screen's foot there (`position: fixed`, at most 35 % of the height, none while empty) instead of keeping 64 px in the
column: no empty height above the IDs list (F12), and still nothing under a finger moves when it appears (the reason
the phone keeps its room; not maximised it still does - `t_f12`). A replay's controls: `lrPanelFit` grows nothing while
maximised (the panel is the pane) - the controls' form as chosen (Less / More).
- What the covered pane does (`specCovered`): the receiver's frames still come and are processed (levels, the noise
  floor, the scanners, Signal ID need them; the FFT stream is not stopped); `specShowMain` draws nothing - no
  spectrum trace (`fftPlot.setData`), no tuning bars, no VFO overlay - and the waterfall keeps each new line in its
  image in memory without putting it on the screen (`addLine` without `putImageData`): restored (`specUncover`), the
  last frame is drawn once and the waterfall is whole, its lines of the covered time included. Independent mode's
  panes and sweep mode's spectrum have draw paths of their own: they go on drawing into their hidden canvases (the
  Bearings graph is coherent mode's; not stopped - more code than it saves there). The pane's canvases keep their
  size while hidden (`syncWaterfallSize` ignores a container under 50 px; the window's resize handler gives uPlot the
  CSS fallback height).
- Esc (`bhEscKey`): one press, one effect - a moment shown (kept, pointed, a held replay) is let go first, as before;
  with none, a maximised window whose focus is inside the panel is restored. Not while a popover, a dialog or a
  select's list is open (`bhEscOther`), not in a field (its own Esc), not with the focus elsewhere on the page.
- Drive mode (its map fixed over everything) leaves the window as it was: maximised before, maximised after.
- The button costs the top line ~36 px. The Recording chip is never cut mid-word (fix round 1, F11): `bhHeadFit`
  drops its parts whole, from the last, and where not even the first fits whole it shows none; where even the
  switch's word ("Recording") would be clipped, the line gets `.tighter` - the state as its dot, as on a phone (the
  word in the chip's tip, still read by a screen reader), the switch and dot keeping their room (`flex: none`; the
  selects give way). Measured (`t_head2`, normal and maximised): 1280 the dot; 1600 the word, none of the figures (an
  ID on every frequency - the IDs' select at its widest - the dot); 1920 all three parts (two in the X view, none with
  a long archive error); 2560 whole. The frequency select stays at its narrow width at 1600 and 1920 (`bhHeadFit`
  widens it only where the chip is whole beside it): P20 changed with the button, accepted.
  Round 2 (seen in the real receiver's 1366 screenshot): with the IDs' control shown, the line fitted that way still
  ran past its room below ~1500 px in the small layout - Recording and Export lay under the maximise and close
  buttons (1280: every case; 1366: the whole signal by 5 px, the X view by 90). `t_head2` only checked the maximise
  button. When the line's VFO part is still wider than its box (`.bh-hl`, measured in `bhHeadFit`, also when the IDs'
  control appears or changes width), the IDs' control goes on a line of its own under the VFO (`.two`, the phone's
  layout), the chip kept as fitted on one line (fitted again on a line that may wrap, its text took the room and the
  VFO part ran to four lines). `t_hx` (every control of the line inside the header, none overlapping another or the
  close button, the VFO part on at most two rows with the IDs' control alone on the second; whole signal, a pick, the
  X view, maximised) at 1280 / 1366 / 1600.

**Go to a date and time** (since 2026-12-15 opened by the transport's time `#bh-clk` and moving the playhead - "The window as a timeline"; until then: no wire; the clock `#bh-gobtn` beside the span select, its popover `#bh-gopop` -
`bhPopToggle('go')`, the page's own popover with `popDismiss`: Esc / a press outside close it, the focus back on the
button). A date and a time field (`type=date` / `time`, seconds) in local time as the graph shows times, filled with the
view's middle when it opens; Enter in either field or Go goes (`bhGoDo`): the fields -> the receiver's clock
(`bhGoTime`: local -> epoch + `bhClockOff`, the inverse of `bhTime`), then the view centred on it with the span kept,
for whatever the graph's subject is - the VFO, an earlier frequency, a picked ID (its own end), an ID on every
frequency. The subject's recorded time (`bhNavBounds`): a VFO's / an earlier frequency's `first` / `last` from the
status / the list, a picked ID's first / last heard (`bhUi.id.first` - from the row picked or the check's answer;
the frequency's first while not known). Before it: the view's bottom at its first second and the window says so
("The recording starts 3 Dec 14:02", an ID: "<name>: first heard ..."); after the end of a subject not recorded now
(an earlier frequency, an ID not heard within BH_ID_HEARD): its end ("The recording ends ..." / "... last heard
..."); in the future: Now ("That is in the future: now") - an earlier frequency its End. Not a date: "Not a date and
time", nothing moves. The words go to the side's status line `#bh-navmsg` (`bhNavSay`, `role=status`, 8 s); the
moment gone to is marked on the graph for 2.5 s (`bhNavMarkSet` / `bhNavMarkDraw`: a bracket in the gutter, a faint
band). Every move goes through the end's owner (`bhNavEnd` -> `bhSetEnd`; since 2026-12-15 `bhViewSet`, one view), so the VFO's own view stays as it was under
a pick or an earlier frequency (`t_go`). Shown only where it acts (`bhNavCan`): Live, coherent mode, the recording's
graph - not in File mode, not while a replay is the graph (its timeline has the transport's own keys), not outside
coherent mode. Also on an older receiver (no wire). Decision: not for a replay - its axis is the replay's playing
time with long pauses cut.

**Previous / next heard and the overview strip** (`bhNavGo` / `bhNavOnNext`, `bhActSync` / `bhActOnBinary` /
`bhOvDraw`; the wire `BRG_HIST_NEXT` / `BRG_HIST_ACT`, NAV_WIRE section 2). Shown with the last status's
`brg_hist.nav` (`bhNavShow`) where the go-to acts (`bhNavCan`); asked only with this connection's (`bhNavCap` =
`bhIdCapKnown() && nav >= 1`: unknown from a socket's close to its first status - the buttons stay, disabled, the
strip keeps its answer, nothing is asked). Decision: shown by the last status as the IDs' controls are - the strip
coming and going through a reconnect changed the graph's height, so its grid, and the IDs' list and traces were
asked twice (`t_fix2b` on the fake with the new keys). An older receiver: no buttons, no strip, nothing sent.
- The buttons (`#bh-prevh` / `#bh-nexth`, a bar with a chevron, beside the pans) ask
  `BRG_HIST_NEXT:<req>:<graph subject>:<t>:<-1|1>:<gap>`: t the view's oldest / newest second, gap = max(10 s, one
  graph row) - so a stretch is what the graph would draw as one. One question out at a time for the subject shown: a
  press while its search is out does nothing (not queued; `aria-busy` on both); a search about another subject (the
  one shown before a change) is let go by the press, which asks for the subject shown (fix round 3, N2 - the
  receiver's queue replaces the waiting one anyway; the buttons are not busy with it). A question unanswered for
  BH_Q_LOST is let go and, for the subject shown, said: "No answer from the receiver" (N3). The stretch found is
  centred with the span kept (longer than the view: its end nearest where the press came from shown, 5 % in) through
  the end's owner (`bhNavEnd`), and marked as the go-to marks. Pressed again in the same direction with the view where
  the jump left it: asked from the found stretch's far edge, never the same stretch twice; any other move, and the
  next press asks from the view again. Not found: "Nothing earlier" / "Nothing later"; `cut` without `to` (an older
  receiver), or with a `to` not beyond t in the press's direction (a faulty one: never a loop): "None within the part
  searched (the receiver's read limit)"; found with `cut` (the receiver's bound on a long search: the run as far as
  it read): shown and marked like any, said "A long stretch: searched as far as <its far end read> (the receiver's
  read limit)", and the next press goes on from that end (`to` when the answer has it).
- The walk (round 4; the receiver bounds every NEXT, so an ID's search on a busy frequency reaches only ~10-14 h a
  question): `cut` + not `found` with a `to` beyond t - the page asks again from `to` by itself (`bhNavAsk`, same
  subject, direction and gap), one question at a time, at most `BH_WALK_N` = 12 questions and `BH_WALK_MS` = 2 s a
  press (`fly.walk`: the questions sent and the press's time). Each answer is held to the press's subject, track and
  view as any (R-shown): a subject change or a move of the view ends the walk (no further question; its
  "Searching..." taken back); a new press while a walk's question (the second or later) is out ends it and goes on
  from where it got (the first question of a press still makes a press wait); a question lost ends it with "No answer
  from the receiver". Meanwhile the button is busy and `#bh-navmsg` says "Searching… back to <to>" ("on to" for
  next). Found: the jump as above. The limit reached, still cut: "Nothing back to <to> - press again to search
  further", and the next press of the SAME button on the same subject and view (`bhNav.resume`) goes on from that `to`;
  the other button or any move of the view: from the view as always. Not cut, not found: "Nothing earlier" / "Nothing
  later". The walk is per press - nothing is asked by a hover, the wheel or a drag. Next from the newest
  stretch of a subject recorded now (a VFO, an ID on a VFO, an ID on every frequency - not an earlier frequency):
  Now. Next while the view follows the present: "Nothing later: the view is at now", nothing asked (F8b). A refusal
  (`brg_hist_ids_err` with q BRG_HIST_NEXT): "The receiver refused the search (...)".
- R-shown (fix round 1, F1 / F8a): an answer belongs to the subject AND the track it was asked about, and to the view
  the press was made on. Used only when it is the question out (req), the graph's subject and its track now are the
  asked ones (`bhActKey`: `<subject>@<track>` - a VFO's number outlives a retune, its track does not; an earlier
  frequency's / a pick's track is in its handle, X is 0), the answer's `h` and `track` are the asked ones, and the
  view is where the press left it (following the present or not, the span, the end within 0.5 s): an answer after a
  retune, another subject or a move of the user's moves nothing, says nothing, marks nothing.
- The strip (`#bh-ov`, a canvas over the graph, 18 px): the subject's whole recording, oldest at the left, its first
  day and "now" (or its last day) labelled at the ends. `BRG_HIST_ACT:<req>:<subject>:0:0:<rows>` with rows = its
  CSS width (<= 2000). Keyed by subject AND track (`bhActKey`, fix round 1 F1): asked at once when either changes (a
  retune under the same VFO number is another key; a subject changing fast: the newest after a second), then at most
  once a minute per key WHATEVER the answer was (F2: `bhAct.asked` holds when each key was asked - a refused or
  unusable answer is not asked again every second; a 1 s timer checks). The answer is kept only when its header names
  the asked track (offset 16) and, for a VFO, the asked VFO (offset 12) - an answer about another track is not kept;
  the last 8 kept, so going back to a subject draws at once. Every kept overview is dropped and asked again at once
  after a delete from this page (`bhIdDeleted` -> `bhActDrop`), when the store moved (`bhActEpochCheck`: the
  archives' `ver` changed, or the receiver's track list lost an entry or an entry's first second or MHz changed -
  round 2: NOT on `tracks_ver` itself, which the real receiver moves whenever a VFO goes onto or off a track, so on
  every restart's VFO claim, and a reconnect asked every overview twice), and after a reconnect (perhaps another
  receiver: asked again after the new socket's status, the kept one drawn meanwhile).
- The receiver's queue (round 2): a newer question of the same kind and slot (VFO 0-15, every track, the IDs) REPLACES
  one still waiting, so a question may never be answered. No control stays busy for it: an overview unanswered for
  BH_Q_LOST (20 s) is let go (`bhActLost`: the kept answer stays, else "not known: no answer from the receiver"; the
  "The whole recording..." text only while it is under that), and a still-waiting overview of another subject is
  forgotten when a new one is sent (its key's `asked` dropped), so going back to it asks at once; the X traces
  (`bhXTrPump`) asked again after BH_Q_LOST with the view kept; previous / next let go after BH_Q_LOST as before.
- What "heard" is (round 2): the buttons' and the strip's titles say what they go by (`bhNavWhat`) - an ID: "<name>
  was heard on this frequency / on any of its frequencies"; a VFO or an earlier frequency: its squelch was open (the
  FFT squelch or a decoder's Digital squelch), and with the squelch off every recorded second counts. Flag 8: "each
  strip column counts whole minutes". (Until the receiver's fix round a VFO's strip also said "Whole minutes are
  counted: the current one may show only when it ends" - the receiver now counts the open minute's stored seconds,
  so the sentence went at the integration, 2026-12-07.)
- An empty answer (t0 = t1 = 0: an unknown subject, nothing recorded - the receiver answers so rather than refusing):
  drawn "Nothing recorded", its title and `aria-valuetext` saying so; no click, drag or key on it. For a subject that
  IS recorded (`bhOvShort`: a VFO the status lists with a first second, an earlier frequency with a VFO on it or
  listed for under a minute) it means it has only just started (the receiver counts the open minute's stored
  seconds, written every few seconds; the strip asks again within a minute): "Under a minute recorded", the title
  "Recorded for less than a minute so far: the overview shows it within a minute" (fix round 3, N4; the words
  changed at the integration with the receiver's fix round). No
  view in a known recording, no value: `aria-valuenow` / `-valuemin` / `-valuemax` are removed (the previous
  answer's stayed). Per row the heard seconds as green density (a heard second in a
  long row still 40 % bright; coarse - flag 32 - paler); outside the answer's covered part (c0..c1 - an ID's answer
  can stop at the receiver's read limit) hatched as unknown, never as silence (R-part); c1 <= c0 (c0 = c1 = 0: nothing
  covered) all of it hatched (F9). A refusal or an answer shorter than its header says is kept as "not known" (F2):
  the strip hatched with the words, not asked again within the minute. What the strip is goes into its title and its
  `aria-valuetext` (`bhOvSay`, set only when it changed): the covered part when not all, flag 2 ("something could not
  be read"; also an amber line along its foot), flag 32 ("coarse: counts estimated from per-minute data"), flag 16,
  "Not known: the receiver refused it (...)"; `aria-valuenow` / `-valuemin` / `-valuemax` the view's middle and the
  recording's ends in epoch seconds (`t_fix3`, `p_act`). The rows' image is made once per answer and width (an
  offscreen canvas); a draw places it and the view's bracket (>= 3 px), so a hover / wheel / drag of the graph costs
  one drawImage. Only the answer to the question out is taken (req), so answers out of order never draw another
  subject's rows. A click centres the view there; a press on the bracket drags the view along (the graph asked at
  most every 300 ms, once at the end - as the graph's own drag); keys on the focused strip (`role=slider`): Left /
  Right a fiftieth of the strip, Home its start, End Now; neither on a strip not known.
- The overview waits for a settled subject (fix round 3, N6): nothing is asked while `bhPending()` (a remembered pick
  or an earlier frequency not checked yet on this connection) - a load asked one for the stand-in VFO it would not
  show, and by the queue rule such a question can replace a wanted one.
- Tests: `t_nav` (33 checks) against a strict fake of NAV_WIRE (`fake_nav.js`: malformed forms unanswered, `X` /
  `I` subjects, held answers released in either order, an ID's answer covering only its newest hour, the overview's
  header naming the subject's track, statuses with `now` in whole seconds), `t_fix3` (fix round 1: late answers across
  a retune for a VFO, an earlier frequency, a pick and the X view; a delete; a moved store; a refusal; a short frame;
  flags; a jump after the user moved), and 10 mutants of these rules (`mut_nav.sh`), each killed.

**An ID on every frequency** (`bhX*`; the wire `BRG_HIST_IDW` and the `X<plugin>.<hex>` subject, NAV_WIRE section
1; hidden without `brg_hist.ids.across` - `bhXCap`, the last status's; asked only with this connection's).
Since 2026-12-15 (L5, "IDs as sub-lanes" below) an X pick is simply THE pick: the X view as a mode, `#bh-idm`'s
"every frequency" option, the X traces (`bhXTrPump`, the colours `bhXColsFor`) and the list pane `#bh-xl` are gone
with their code; IDW, the end rule (`bhXArm` / `bhXEnd`), the X moment, the refused X history and `bhUi.idx` below
still hold. What the X list said is in the IDs list popover's head (the frequencies heard on, each a filter button)
and a row's frequencies column.
- Where it was heard: `BRG_HIST_IDW:<req>:<plugin>:<hex>` for the picked ID (`bhXSync`, from the list's render and a
  1 s tick, never per draw): once per pick, again when the status's `tracks_ver` changed and at most once a minute
  (`bhX.w`). Used only as the answer to the question out (req) and for the ID text AND plugin asked (an answer of
  another plugin is not the pick's: identity is text + plugin); `bhXW()` gives it only for the pick's ID and plugin,
  so a new pick never shows the old one's count. A plugin outside `[a-z0-9_]` cannot be named in the forms: no X.
- With two or more frequencies the control `#bh-idm` offers "<name> · every frequency (N)" (the pick's own option
  then names its frequency), and the list's head says "<name> heard on N frequencies".
- The X view (`bhXOn`: `bhUi.idx` {tid, pl} = the pick's, the pick the graph's, the capability): the graph's subject
  `X<plugin>.<hex>` (`bhGSubj`; `bhIdIsH` takes `I` and `X` - every ID-history path: its histogram, its moment, the
  caption "<name> on every frequency", previous / next and the overview). Its end is the pick's (the 'id' owner,
  `bhUi.id.t1`; since 2026-12-15 the one view, `bhViewSet`) - decision: a mode of the pick, not a fourth owner; unlike a pick on an earlier frequency it may
  follow the present (heard now on another frequency: `bhEndOf` / `bhSetEnd` / `bhEndHome` test `!bhXOn()` beside
  `bhTkOn()`). ONE rule for its end wherever it is set - turned on, loaded with the page (fix round 1, F5: `bhXEnd`,
  written through `bhSetEnd`): from where the ID was heard ANYWHERE (IDW's newest `last`, waited for -
  `bhX.endWait`; the pick's own frequency's last heard, which the pick's check gives first, is not used for an X
  view: `bhIdEndOfPick` leaves it): heard within BH_ID_HEARD - following the present; else a view that shows that
  second stays, otherwise it ends there. The rule applies once, to the view it was armed on (`bhXArm` keeps that
  view - following or not, the span, the end): a view the user moved while the answer was out (a pan, the wheel, a
  drag, a go-to, previous / next, the strip, the span, Now / End) is left alone (fix round 3, N1: a 4 s late answer
  moved a view put at N-40000 to the ID's last second). A reconnect keeps the view as it was. The histogram's header names track 0:
  an X answer is not dropped as "asked before a retune".
- Traces: `BRG_HIST_IDT:<req>:X..:<t0>:<t1>:<rows>:<frame>:64` (`bhXTrPump`: one out, a newer view asked when it
  comes; from `bhIdViewMoved`, so at most every 300 ms while dragging), routed by req (one counter with the IDs'
  questions: never mistaken for Every ID's). One question per view (F7): a view whose question is out or answered is
  not asked again (turning X on asked it twice - `bhXSet`'s own ask after `bhReconcile`); and nothing is fetched for
  what the X view hides - the frequency's IDs list (IDQ) and its 64 traces are not asked while X is on
  (`bhIdViewMoved` / `bhIdSync`), and asked when it is turned off. One trace per frequency (the entry's second
  string, Hz) in its colour, drawn into one image per answer and graph size as Every ID's; the heat dimmed and the
  peak line left out under them; the list's hovered / focused frequency drawn over the others. Colours
  (`bhXColsFor`, F10): within one X view no two frequencies share one while there are no more frequencies than the
  palette's 10 (a frequency keeps its colour from an earlier view where that holds - before, the colours went round
  over the page's life); beyond 10 the least used is shared, the row marked "*" and its title naming the frequencies
  it shares with.
- The list pane (`#bh-xl`, the IDs list and search hidden): a row (a button, `data-k` its MHz) per frequency, newest
  heard first - colour, MHz, the VFO on it NOW or "earlier" (or "not open"), the ID's latest bearing there in the
  span (from the traces), last heard, an activity strip (`bhIdStrip`). Narrow (container queries on the list): under
  280 px the VFO, the strip and the word "MHz" go (the list's head says MHz; fix round 3, N7: at 1280 x 800, a
  130 px list, the number itself was cut "1090.0000 M..."), under 200 px the bearing - the number is never cut. The rows are written only when their HTML
  changed (F3: a status - every 5 s, `now` in whole seconds - rebuilt every row before, and a press across it was
  lost); a press is remembered on pointerdown by the row's frequency and done on release over a row of the same
  frequency (`bhXDown` / `bhXUp` - a rebuild between them loses nothing; released on another row: nothing), Enter /
  Space on a focused row as a click (`bhXClick`, detail 0) - as the IDs list (P14 / C3). The frequency opened is the
  row's (F4, `bhXWhere`): checked against the status' VFOs NOW - a VFO on it: that VFO with the ID picked; none: the
  earlier frequency (the receiver's list, the same MHz) with the ID picked; neither: said ("... cannot be opened
  now"), nothing moves; IDW's `vfo` (up to a minute old) is not trusted. The pick is checked by the receiver as after
  a reload; the control leads back to every frequency. The
  head: "<name> · N frequencies", and "n of N listed" (IDW's 64), "traces: n of N" (flag 4 / total), "a part (read
  limit)" (flag 16), "traces refused", "history: 64 frequencies" (round 2: the X history's trailer flag 64 - more
  than 64 tracks, the 64 heard most recently counted; the graph's words, the strip's title, a moment's readout "Of
  the 64 frequencies heard most recently" from AT's `cut_cap` and a jump's "on the 64 frequencies searched" from
  NEXT's say it too). Narrow (the list pane under 280 px, the small layout at 1366): the VFO and latest bearing
  columns go, under 200 px the bearing too - colour, MHz and last heard always shown.
- A moment (`BRG_HIST_AT` over X, without `:1`; its `track` the point's, so not compared with the subject's): the
  readout "<name> · <colour> 460.1250 MHz · 140.0° · conf 0.78" (`o.xmhz` from the answer's `mhz`); on the DoA
  display and the map as a picked ID's (`bhMomentMarks`). A click keeps it (`bhMomentAlive` takes an X moment while
  the graph shows that X subject - before, it compared the point's track with the VFO's and a click kept nothing).
- A refused X history (`brg_hist_ids_err` for its `BRG_HIST_Q`): said, and back to the pick on its frequency (not
  the whole signal).
- Remembered: `bhUi.idx` {tid, pl} beside `bhUi.id` in `kraken_bh` (dropped on load unless it is the pick's); an
  older page ignores the field.
- Tests: `t_x` (34 checks; the strict fake's X world: one ID on four tracks plus the same text under another
  plugin), `t_fix3`'s F4 / F7 / F10 parts, `px_f3.py` (F3 with a REAL mouse and keys over DevTools) and 10 mutants
  (`mut_x.sh`), each killed.

**A gesture reads no layout after its writes** (fix round 1, F6). A wheel / drag / hover step on the graph, the live
plot or the strip writes the side panel (`bhRenderSide`) and then draws (at once, or in the frame's draw after it);
the draw's first size read (`clientWidth` of a canvas; the font's `getComputedStyle` for a text's width) forced a
layout / style recalculation of the whole page there - 2-5 ms a step in the big layout. The canvases' sizes
(`bhSize`) and the select's font (`bhTextW`) are measured once per layout change and kept: the layout switches mark
them stale (`bhSizeDirty`: maximise / restore, a window resize, the Bearings shown in the panel, the strip shown /
hidden, Live / File, the IDs' pane and control), and a ResizeObserver keeps every other change right (it redraws,
and asks the graph again when its height changed - its rows follow it). A size read in the middle of a switch is
checked in the frame after it (a frame callback in `bhSizeDirty`: every measured canvas read again, redrawn when it
differs): a file opened from the lists left the graph measured 115 px high while the timeline came back, 148 px once
the file's line was in - the same as before the lists, so the ResizeObserver saw no change and the graph stayed a
stretched 115-px bitmap at 1366 x 768 (`t_m5_canvas.py`: every Bearings canvas's bitmap = its box x dpr within 1 px,
a file from the lists / dropped on the map / closed, 1366, 1600, the phone). The wheel's last pointer position reuses the
step's first rectangle (read before any write). Checked, not only timed (`lay.py`: every layout / style read the
page makes in a step, with whether a DOM write came before it): none after a write, for the whole signal, every ID
and the X view at 1600 x 1000 maximised and 2560 x 1440 ratio 1 and 2 (the page of c046dd28: 9 of 18 steps at
1600). Budgets (the fix round's test history): a wheel step of every ID in the big layout 2.6 ms median at 1600
(6.0 before) and 3.4 at 2560 ratio 1 (8.8 before); at ratio 2 the scaled draw itself remains (`bhDrawHist` 4-6 ms).
Round 2: a wheel step drew the graph twice - once in the handler, once in the frame's draw (`flushDraw`); the wheel's
zoom now only marks the draw (`bhDrawSoon`), one draw per step.

### The window as a timeline (2026-12-15)

Stage 1 of the timeline (TL_SPEC, Carl's request of 2026-12-15: "the Bearings window as a timeline"): the graph
turned, ONE clock with a transport, scrubbing and playing at the playhead. The subject is still picked the old way
(the VFO select, its earlier frequencies, the IDs) - lanes by decimator are stage 2, ID sub-lanes stage 3, the map at
the playhead and range actions stage 4.

**The graph turned.** Time runs left to right, the present at the right; the bearing axis is vertical (N E S W or
front / right / back / left at the left, `bhAxisBV`); the bearing histogram of the view is a strip at the graph's
left; under the plot ONE lane row for the subject (heard / not heard / not recorded, as the old act strip) with the
audio line under it, then the time ruler (2026-12-15: the audio line became the waveform strip ABOVE the selected lane's
row - the Lanes' layout below). The drawing code keeps its own frame: `bhGeom()` returns the TURNED frame
(x = bearing, y = time back from the view's end, as before the turn) plus the real rectangles in `g.R`; `bhPlotT`
sets the canvas transform (a clockwise quarter turn), `bhRealT` restores it; text is always drawn in the real frame
(`bhRealOf`). `bhPos` gives both frames and the zone ('m' the plot, 'act' the lanes and the waveform strip, 'ruler',
'marg'). The live bearing waterfall (every MUSIC frame of the VFO, scrolling in the left pane) is gone - decided,
not to be rebuilt: the LOBE AT THE PLAYHEAD replaced it (in LIVE the newest frame, the history graph beside it holds
the time): `#bh-wf` is the lobe plot (`bhDrawWf`) - in LIVE the VFO's newest MUSIC frame in
blue (`BH_LIVE_COL`), else the moment shown in amber (`BH_MOMENT_COL`); its caption "Live ·" / "Past ·" / "Moment ·"
(pointing) / "Replay ·". (2026-12-17, TL3-ROWS: the lobe plot is gone - the MUSIC DoA window shows the stored lobe
in the past; *Closed lanes leave the view, each row its own waveform, the lobe in the DoA window* below.)

**The layout (round 2, L1).** The side column of controls is gone (TL_SPEC 2.1): the timeline (the graph, its lane
row, the ruler, the transport under them) takes the window's width beside a narrow lobe pane (`.bh-pane-w`, 170 px;
200 px while it holds the IDs list - until the lanes' sub-lanes replace it): the lobe plot, the moment text `#bh-view`
under it. Scale, Peak line and the bearing frame are in the head's View menu (`#bh-viewbtn` / `#bh-viewpop`, the
same fields - remembered in `kraken_bh` as before); the zoom presets in the transport row; Select (and the selection's
readout) in the "..." menu until stage 4's range selection. Maximised: a grid of the lobe pane (18 % of the width,
220-300 px) and the timeline. The graph's plot width (the fake receiver, the IDs list shown), small layout before ->
after: 1366 x 768 140 -> 300 px, 1600 x 1000 176 -> 436, 1920 x 1080 362 -> 622, 2560 x 1440 733 -> 993; maximised
1600 344 -> 416, 2560 853 -> 966 (the DoA pane beside the window keeps its width). A press released in the newest
column of the present (a subject recorded now) goes to LIVE, as a player's end; held there it stays PAST.

**The view: ONE owner, `bhViewSet(t1, span)`.** The visible range is `bhRange()` = [t1 - span, t1] with t1 =
`bhNow()` while following (`bhLive()`), else `bhUi.t1`. Every writer - the wheel (zoom around the pointer), a drag on
the ruler, Shift + wheel / a sideways wheel, a pinch / two-finger drag, the presets menu (`#bh-zoombtn`: 10 min, 1 h,
6 h, 24 h, 7 d, All; `bhSetSpan`), the overview strip, previous / next heard (`bhNavEnd`), go-to, a pick, an earlier
frequency chosen, LIVE, the playhead kept in view while playing (`bhPlayKeep`) - goes through it. ONE view for every
subject (decision: the old per-subject ends - `bhSetEnd`, `bhEndHome`, `bhVfoEndSet`, `bhEndOwner` - are gone; a
view does not jump when the subject changes, except where the old rule moved it: an earlier frequency chosen ends at
its last second, a pick moves to its last heard unless that is in view). A t1 within max(1.5 s, span / 500) of the
present follows it. Panning or zooming never moves the playhead. `kraken_bh` gains `v: 2` and the view; for
today's page (`R-old`) the view is mirrored into the old `tk.t1` / `id.t1`; an old record without `v` is read as
before (its `tk.t1` / `id.t1` become the view).

**The clock: ONE owner, `bhClockSet(o)`.** `bhClk` (globals block) = {live, t, play, speed}: LIVE (the playhead is
the present) or PAST (a moment of the recording, paused or playing at 1x / 2x / 4x / 8x). `bhClockSet` alone changes
it - `{live: true}`, `{t}`, `{play}`, `{speed}` - and alone renders the transport (`bhTrRender`), the rail's mark
(`railSync`), starts / stops the play tick (`bhPlayTick`, 100 ms: t += elapsed x speed, at most 1 s a tick), keeps
the playhead in view while playing (`bhPlayKeep`: past the right edge the next stretch, a jump centred), asks the
playhead's moment (`bhClockMoment`) and draws. Where playing ends: a subject recorded now plays into the present and
becomes LIVE; an earlier frequency or an ID not heard now ends at its newest second (`bhClkEnd` from `bhNavBounds`),
paused, "End of this recording" in `#bh-navmsg`. Play in LIVE starts at the view's start. Entering or leaving PAST
changes nothing outside the window (R-live): the recording, the VFO's live audio, the MUSIC DoA display and the map
stay live - a moment of the recording is drawn in the window only (`bhApplyPolar` / `bhHolds` acted for a file
replay's playhead only - removed at the merge of round 2, a file being the window's own timeline since stage 4; the
map draws the playhead's moment in PAST with its badge since stage 4). Closing or hiding the window does not change the clock; the rail's Bearings entry shows a clock mark while
PAST (`rail-brg-n.past`, its title the playhead's time). A socket that closes pauses playing (PAST stays at its
moment); a reconnect keeps the subject, the view and the clock (`bhReconnect` re-asks a question that was out once).
*The fix round after the reviews (G1, F4 (6)):* the playhead's moment is never another second's answer shown as the
playhead's. While the socket is down (`bhClkDown` from `ws.onclose`) or before the new connection's first status, a
second the playhead moves to is not asked into the closed socket: it is held as `bhClkNeed`, the moment shown stays
the last one but the lobe pane says "not connected" (or "waiting…" once open), the moment text leads with "Not
connected: the playhead's moment is asked again on reconnect", the map says "the receiver is not connected"
(`BH_MAP_WORDS.down`). At the reconnect the moments' cache (`bhAtCache`), the windows had (`bhAts.have`), the "not
known" back-off and Mark's runs / rows are cleared (perhaps another store at the same address), the playhead's
second is marked needed, and `bhOnStatus` -> `bhClkNeedAsk` asks it once on the new connection (also
`bhReconcile`). The lanes' and the IDs' answers are not cleared: they are asked again at that status and replaced
by its answers, drawn meanwhile so the lanes never go blank. A question out when the socket closed is asked once on
the new connection (not again by the old wait's timer - before, the old answer stayed shown as the playhead's and
nothing was asked).
*The last round (L1 a): the same question twice.* After a start, a reload or a reconnect the histogram, the IDs'
list and their traces were each sent twice, identically, a few hundred ms apart: a second caller (a status, the
probe's answer, `bhIdViewMoved`) raised the need while the first question was out - the histogram's waited
(`bhQWait`), the IDs' want stayed - and the answer's arrival asked the same view again. Now a need is only kept
waiting if it is ANOTHER question: `bhQuery` compares the question it would send (subject, rows' edges, rows, frame:
`bhQFly.key`) with the one out (`bhQWait = key differs`); `bhIdPump` drops a want raised before the answer to the
same question (request number aside: `K.done = {key, at}`, set only when the answer was taken) came. A want raised
after it asks (the view following the present refreshes its newest row every 5 s: the same text, new data); a
reconnect and a delete forget the answers out (`bhQForget`, `K.done = null`). The tester's "asked twice" after a
reconnect (`t2_rc.py`, 5 s after the reconnect) was that refresh of a view following the present - by design.

**LIVE: one cadence, the newest seconds from the live frames** (2026-12-15, work order TL_LIVE). Measured before
(29a372d0, the FM and P25 scenes, 90 s runs): the receiver sends evenly (the live rows at 5 Hz, the statuses every
1-6 s), but the page drew the timeline only on a status or an answer - its present up to 5.3 s behind, the graph's
newest data 3-7 s old and jumping 5-6 s at each 5 s refresh (18 device px maximised), the ID ticks up to 9 s old, the
audio line up to 108 s old (the lanes' `aud` columns, asked once a minute), the clock text up to 0.86 s past the second
and a second early every ~11 s. What moves when in LIVE now:
- ONE timer (`bhLiveTick`, started by `bhLiveKick` from a status, `bhViewSet`, the window or tab shown, and a 1 s
  check) steps on whole fractions of the receiver's second: every part (graph and its tail, ruler, lanes, sub-lanes,
  audio line, retune lines) is drawn in one `bhDraw` - all with the same present - when the present moved a device
  pixel (`bhPxSec`; at most 10 a second, at least once a second while a pixel is under a second) or live data came
  that can change a pixel (`bhTick.dirty`, at most `BH_TICK_DATA` 0.25 s later: `bhLtCan` - the graph's live tail
  built from the frames, or Hide silence's live runs; a 30-day view's minute rows wait for the pixel step); the clock's text on each new second of this computer's clock
  (`bhTime` shows it; its seconds are not the receiver's). Nothing runs while the
  window is closed, the tab hidden, a file or the past is shown or the view is held (`bhTickOn`); shown again, it
  draws at once. The questions are unchanged (the histogram's refresh every 5 s, the lanes' once a minute).
- The graph's newest rows (`bhLtGet`): the rows the receiver's answer cannot hold yet (a second closes 1.5 s after its
  end, the store flushes every 5 s: an answer asked at a holds every second up to a - 2.5 s; the tail starts at a - 3 s,
  `BH_LT_LAG`) are rebuilt from the live frames (`bhRows`) with the receiver's own per-second aggregation (the
  frames' mean lobe renormalised, weighted by frames x mean confidence; the cells log-encoded on the answer's vmax;
  mon / on / the peak by the answer's rules) and drawn over the answer's rows; the next answer replaces them. Only
  for the live subscription's VFO or its lane, rows of seconds (under a minute: the minutes' rows are another
  encoding), a recording receiver, the answer's frame. The peak line and the selected lane's brightness take the same rows. `t_lt_true.py` holds them
  against the receiver's own rows.
- The sub-lanes' newest ticks (`bhLtIdSample`): the map's talkers (2 Hz, age <= 1 s) for the live VFO, as seconds
  after the traces answer's time (`BH_LT_ID_LAG` 10 s back), until the next traces answer holds them. Bounded: every
  ID's seconds older than 120 s dropped at each sample, an empty entry deleted.
- (Merged with tl-wave: the audio line is the waveform strip above the lane - bearing-audio.md "The waveform strip",
  LIVE. A receiver with the envelope: the strip's own `BRG_AUD_ENV` tail past its final every 1 s, drawn by this
  cadence's `bhDraw`; an older receiver: the line's source below, unchanged.)
- The audio line past the lanes' columns: its own `BRG_AUD_Q` from the columns' known end, asked every 1 s in LIVE
  (`BA_LANE_LIVE`, was 2 s; through `baQPump`, one at a time). Its known end moves in the receiver's commit steps
  (~1-2 s, up to 4 s).
- The receiver's clock (`bhClkBound`): the status' `now` is whole seconds, so one status' offset fell up to 1 s short
  by the phase of the second it was sent in (the present moved back and forth by up to a second). The offset is the
  largest lower bound of the last 30 s (statuses' seconds, the live frames' ms); a status' second + 1.5 s bounds it
  from above (a clock set back starts again); a reconnect starts again.
- What a step draws and what it may cost (2026-12-16, work order TL2-PERF; measured in "The window as a timeline:
  what a LIVE step costs" below). Following the present, `bhDraw` draws with the present on whole device pixels of
  the plot (`bhNowQ`: the pixel the present is in, `Math.ceil` - the floor would hide up to a pixel of the newest
  data). The graph's image - the turned, stretched `drawImage` of the answer that was most of a step's cost - is
  composed once into a canvas of its own at device pixels (`bhGlBlit`) and each draw copies it unscaled to the
  device column where the image begins; the composition is anchored to the image (its fraction of a pixel and its
  length on a 1/1024 px grid), never to the present, so it is the same canvas whenever the image lands on the same
  fraction - a step after any number of steps is pixel for pixel a draw from scratch (`t_pic.py`). Made again for a
  new answer, another size or zoom, another fraction (never during a gesture: drawn as before then), or an image
  longer than 2.2 plots (drawn as before). The overview (`bhOvDrawIf`) and the lobe plot (`bhDrawWfIf`) are drawn
  only when what they show changed (the lobe plot at least once a second). Everything else is drawn as before.
- The governor (`bhGovOk`, `bhDrawSoon`): a step's cost is the span from its frame callback to a message posted from
  it - the frame's whole work, its commit included (the median of the last 5: the window's first draw, its layout
  included, drops out in 3 steps); the steps are at least cost / `BH_GOV_SHARE` (8 %) apart, at most 5 s. A step that
  is itself a long task on a big graph - that median >= 50 ms (`BH_GOV_HEAVY`) and the graph's canvas >= 1 M device px
  (`BH_GOV_HPX`: maximised 2560 x 1440 dpr 2 is 5.1 M, docked 1600 x 1000 0.08 M) - is rationed harder: at least
  max(cost / 4 %, 1 s) apart, about as often as the page redrew before LIVE smooth, until the median falls under 35 ms
  (`BH_GOV_LIGHT`; no flapping). A small graph is never rationed so: its raster is a few ms, a long span there is the
  machine's load. On a heavy graph the data that comes in LIVE - a status (~1.4 s: `bhReconcile` / `bhSync` drew
  twice), the strip's and the lanes' tails, an answer - is drawn at the next step, not on its own (`bhDrawData`;
  maximised at 10 min that was 78-96 whole-canvas draws in 30 s against ~15 steps, ~30 long tasks; now one draw a
  step); not while the user works the graph (`bhGesture`), and at once when the graph was shown again or resized (its
  canvas' size not the last draw's, or no draw within the gap + 1.5 s). `t_gov2.py`: fed 10 / 60 / 40 / 20 ms spans
  maximised - gaps 126 / 1503 / 1002 (still heavy) / 252 ms; docked never heavy; maximised with every draw 60 ms
  longer, steps >= 1.5 s apart and 7 draws to 6 steps in 20 s (docked 99 draws to 41 steps, unchanged); shown again
  on the heavy graph, drawn in 9 ms. A step also waits while a long task ended less than 120 ms ago (at most a second past its
  gap) and, alone in a frame already 12 ms late, for the next frame (three at most). Docked a step costs ~10-17 ms of
  frame span (the steps follow the pixel and the data: 5-6 changes a second); maximised at 2560 x 1440 dpr 2 ~40 ms
  (about two steps a second). `bhGov` holds the counters (cost; base - the span of a frame without a step, for the
  tests -; gap, steps, skipG / skipL / skipR).

**The transport** (`#bh-tr`, under the plots, across the window; a file in the window - stage 4 - is driven by the
same transport, `bhTrFile`: see below): previous heard (`#bh-prevh`, `bhNavGo(-1)`), play / pause (`#bh-play`, `bhPlayToggle`), next
heard (`#bh-nexth`), the speed (`#bh-speed`), the playhead's time (`#bh-clk`: "Live · 01:02:03", in PAST the time and
"(12 min ago)", `bhAgoTxt`; a press opens the go-to popover `#bh-gopop`), the status line `#bh-navmsg`, and LIVE at
the right end (`#bh-live`, `bhGoLive`: the clock to LIVE and the view following, the zoom kept; lit in LIVE). Gone:
the span select, the go-to button, Now / End, the Earlier / Later buttons, the Replay button and its estimate
(`bhRpBtn`, `bhRpEstimate`). What replaced each (decided - not to be rebuilt): the span select -> the zoom button
`#bh-zoombtn` (presets) and the wheel / pinch; the go-to button -> the playhead's time `#bh-clk` (a press opens
go-to); Now / End -> LIVE; Earlier / Later (half a span each) -> the time ruler's drag, Shift + wheel, the
overview strip `#bh-ov` (a click centres the view there, its keys) and two-finger drag; the Replay of a span -> the
playhead over the recording itself (play / scrub) and a range's Heat map on the map. **Previous / next heard** (since the fix round after the reviews, F2 / G3: before, they
searched from the VIEW's edges - in LIVE a run 6 min ago inside a 1 h view was "Nothing earlier", and a pick's walk
skipped runs) search from the PLAYHEAD - in LIVE from the present -, ONE rule for a lane, the filter, a pick, any
zoom: previous = the latest heard stretch that ENDS before the playhead, next = the earliest that STARTS after it;
the playhead goes to its start, the view moves only when the stretch is not in it (the zoom kept). A stretch is the
receiver's run (heard seconds at most `gap` apart, `gap` = max(10 s, a column)). With the playhead on the start of
the stretch found last (`bhNav.last`) the question starts at that stretch's far edge; otherwise a stretch found
within `gap` of the playhead is checked with one question the other way (`chk`: does it go on through the
playhead?) and skipped if it does. So previous then next comes back to the same stretch, and N previous then N next
visit the same stretches in reverse. Next at the newest stretch says "Nothing later: this is the newest heard - LIVE
goes to the present" (it no longer jumps to LIVE by itself); next in LIVE: "Nothing later: LIVE is now". The walk
under a cut (`to`) as before;
Go moves the playhead to the moment typed (outside the recording: its nearest edge, said; in the future: LIVE).
Keys with the focus in the window (`bhClockKey` on `#info-body-brg`; not in a field or a list; Space not on a
button): Space play / pause, Left / Right one graph column, Shift + Left / Right previous / next heard, Home the
view's start, End or L LIVE. The graph takes the focus on a press (`tabIndex` 0).
*A file in the window* (the fix round after the reviews, G2 - before, a file played at 10x while the select showed the
clock's 1x, and the recording's Audio / Skip silence / Mark stayed on screen for a file that has no audio): the speed
select's choices follow what plays (`bhSpeedOpts`, rebuilt only when the set changes): the clock's 1x / 2x / 4x / 8x
(`BH_CLK_SPEEDS`, `bhClk.speed`) for the recording, the file's 0.5x ... 500x (`BH_FILE_SPEEDS` = the strip's
`LR_SPEEDS`, `lrUi.speed`) for a file - the control always shows the speed in force, each keeps its own. `#bh-aud`
(Audio, Skip silence, Mark) is hidden while a file is shown (`baClkRender`). The window's keys in a file
(`bhClockKey` -> `lrKey`, as the file's graph had): Space play / pause, Left / Right the file's previous / next ROW
(`lrStep` - a file is rows, not seconds of a store: a row is its step), Home / End its start / end, L back to live
(closes the file; End stays the file's end as on its graph). A key the graph handled already is not handled twice.
*The user's review's smaller findings (the fix round after the reviews, G5):*
- The lane menu's Earlier counts FREQUENCIES (`bhLnNFreq`: distinct tracks, else MHz) - it said "44 frequencies" for
  7 frequencies in 44 blocks.
- Go-to (`bhGoDo`) never refuses a time the timeline can show: only the store's oldest second bounds it; a subject
  with nothing then is said ("D2: nothing recorded then - its recording starts ..."; an ID: "first heard ...") and the
  playhead goes there all the same (before: clamped to the selected lane's first second).
- The range toggle (`#bh-selbtn`): a drag makes ONE range and the toggle goes off, said ("Range selected: a - b (the
  range button is off again ...)"); a tap on a range removes it, a tap elsewhere scrubs (before, every later tap on a
  phone made a 1-s range).
- The chips under the lobe are the IDs of the playhead's SECOND: paused, the clock's second is asked with its IDs
  (`bhClkAsk` -> `bhAtOf(..., !bhClk.play)`; a pause re-asks the same second with them); playing (the window's ATS
  answers carry no IDs) or a second without a bearing, the traces' row only up to `BH_ID_ROW_MAX` = 10 s wide, else the
  chips say "IDs of this second: zoom in" (`bhIdCoarse`) - at 24 h a chip of an ID heard a minute away pressed to
  "Not heard there".
- The IDs button is shown whenever the window can show IDs (`bhIdNeed() && bhIdCap()`); an empty list says "No ID
  heard on this lane in the view" (or "this frequency").
- The sub-lanes' last row: "N more" in the gutter only (the row is the list's press); over the plot nothing but a
  warning (zoom in, a part not read) - "press: the IDs list" was written across the plot.
- The audio Download of a lane (`baDownload`: the Export's `L<v>`, or All VFOs with a lane as the subject): the lane's
  track at the playhead, or at the first selected range's middle (`bhAudTrackAt`), one frequency a file; the note under
  the button (`#dr-x-aud-note`, `baDlSay`) and the window's readout say which frequency it holds. Before: the VFO's
  current track (a lane that had retuned: another frequency's audio).
- "On how many frequencies" per entry of the IDs list: shown where the wire gives it - a LANE's list (`hs`: the row's
  last column, the tag and N, its tip "On N of the lane's frequencies in the view"); a picked entry from its IDW check
  (every decimator and earlier). A single frequency's list (the filter, an earlier frequency - the reviewer's
  `s17_idlist` was the 154.43 MHz filter) has no per-ID frequency count on the wire: it would take one IDW question per
  entry, so the count comes with the pick (its chip and the list's head), not per row - not built.
*Review B's smaller findings (the fix round after the reviews, F4):* a touch scrub the browser cancels
(`pointercancel`) takes the clock back as a pinch does (`bhScrubUndo` from `bhCancel`), and a pinch whose first finger
had selected another lane puts the selection back (`bhScrub.was.sel`); the Recording popover's Delete names the MHz
("Delete D0 446.0000 MHz's history" - it deletes that frequency's track, not the lane); `bhOnLanes` clamps the
answer's `cols` to what was asked (at most 2000), a span that is not increasing keeps the question's, at most 64 lanes
and 4000 blocks a lane; the play clock is anchored to wall time (`bhPlayAnc`: t at the anchor + elapsed x speed,
re-anchored when another writer moved the playhead, the speed changed or no tick ran for 5 s - a throttled tab's 1 Hz
ticks lose nothing; the recorded audio's speaker clock still drives it while heard). The reconnect (F4 (6)) with G1
above. Removed as unreachable: `bhAxisB`, `bhFixedHdg`, `bhIdOwnEnd`, `bhTextW` (and `bhFonts`), `lrSelNorm`,
`bhLowOn`, the CSS `.bh-msel`, `.bh-selrow`, `.lr-row`, `.bh-xl` in the window keys' list selector (the Export
button's label keeps its `bh-xl` class: its CSS hides the word in a tight head), the comments naming `bhSetEnd` and
`bhMapDraw`.

**Pointing, scrubbing, the moment.** Pointing (a mouse over the plot or the lane row) shows that moment in the lobe
plot and the moment text, as before; a press or a drag there (the left button, one finger) moves the playhead
(`bhScrubTo`: PAST; playing holds while the pointer holds the playhead and goes on from there); a drag on the ruler
pans; the right / middle button drag pans; Select / Ctrl + drag selects as before. In PAST the kept moment `bhPin`
is the playhead's: a press asks it with the bearing pointed at (`bhHistPin`: the strongest second of the row there,
with its IDs); everything else that moves the clock asks the playhead's second (`bhClkAsk`: `BRG_HIST_AT` over that
one second, bearing -1). While playing with `brg_hist.play` in a status on THIS connection (`bhPlayCap`; unknown from
the socket's close to its first status) `BRG_HIST_ATS` windows ahead of the playhead (`bhAtsPump`: [s, s + 120) - the
receiver's most - the next one when the playhead is within 10 s x the speed of the window's end, one out at a time,
lost after 4 s), each second cached as the `BRG_HIST_AT` answer of it (`bhOnAts` -> `bhAtParse`; a second without an
entry is "nothing heard then"; the newest 6 s are asked one by one - still being written); without it one
`BRG_HIST_AT` per second shown. An `_ATS` refusal turns windows off for the connection (one moment a second). The
moment questions share one gap (`BH_AT_GAP` 100 ms, `bhAtLast`: `BRG_HIST_AT` and `BRG_HIST_ATS` TOGETHER at most
~10 a second in any state - `bhMq` counts them, every test session checks its `max`; `bhAtPump` one out at a time,
the newest waiting wins); an answer is shown only for the key asked last (subject, seconds, bearing, frame - R-shown), a late
one is only cached. **Not known** (the fix round after the reviews, F1): an answer with `ok: false` (a lane the
receiver has not read yet - a rebuild, a gap retry, a damaged archive -, an ID's points it could not read) caches its
seconds without an entry as NOT KNOWN with an expiry (`exp`; `bhNokExp`: 5 s, then 7.5, then 10 s while the subject's
answers stay `ok: false`, `bhNokOk` resets; `bhAtCache.get` drops an expired one), and the ATS window counts as had:
the pump moves on, playing goes on through the span, the readout says "Not known: the receiver has not read this
part yet - asking again", the map's badge "not known: the receiver could not read this part (yet) - asking again";
an expired second is asked again (playing: its window from there; paused: `bhPinNokT` at the expiry). Before, a
lane's `ok: false` cached nothing and the same window was asked again at once - 55 - 66 questions a second for as
long as the playhead was near or in the span, "waiting" for good. A window answered `cut` with nothing in it holds
the windows for 10 s (`bhAtsHeld`: the seconds asked one by one). R-wait: the question the playhead waits for (`bhClkW`, globals) marks the lobe plot "waiting…"
after 300 ms; unanswered after `BH_AT_LOST` (1.5 s) the window says "The receiver did not answer - trying again" and
asks again (then 3 s, 4.5 s, at most every 5 s); a refusal says "The receiver could not give this moment (<its
words>) - trying again" and asks again after 5 s; the words stay up at least 2 s and go when the moment comes. Esc
no longer lets the playhead's moment go (the clock is not Esc's; LIVE does). The "..." menu (`#bh-morebtn` /
`#bh-morepop`) keeps what Replay did: "Heat map of the view on the map" (`bhReplay()`, the loader unchanged - the
graph is then that replay's timeline, the strip under it closes it).

#### The audio with the clock (P4, 2026-12-15)

Playing PAST at 1x plays the recorded audio of the subject's track at the playhead (`bhAudTrackAt(t)`: a lane's block at
t - `bhLaneTrackAt`, the earlier frequency's before a retune -, the filter's frequency, an ID's frequency, an ID on
every frequency: the track it was heard on at t; the waveform strip above a lane draws that lane's envelope,
`BRG_AUD_ENV` with `L<vfo>` - an older receiver's the lanes' `aud` columns, `bhLaneAud`), in step with the playhead: while
it is heard the play tick takes the playhead from the speaker clock (`baClkT`, written through `bhClockSet` - the
clock keeps one writer), where nothing was recorded the tick moves it on its own and the audio joins at the next
stored run without a jump. The live audio is silent in this browser meanwhile (the rule of a replay with Audio on);
paused, 2x - 8x, LIVE, the window closed, the socket closed, a scrub held, the recorded audio switched off
(`#bh-aud-on`, the speaker beside the speed): no recorded audio, the live audio as always. Skip silence (`#bh-skip`)
jumps over silences through `bhClockSet`, into the present (LIVE) when nothing is heard up to it. The hooks:
`bhClockSet` -> `bhClockAudio(was)`, `bhPlayTick` -> `baClkT()`, `bhReconcile` -> `baSync()`. (Corrected at the
merge, "The audio merged; the transport's fit" below: the clock is the ONLY driver of recorded audio - a file carries
no receiver audio and a range's heat map never plays; the replay's own audio paths are gone.) Details, the states and
the measured step: bearing-audio.md, "The window's clock as the driver".

**Budgets** (TL_SPEC 6; measured on the dev machine, headless Chromium, the strict fake receiver): see the test
history, "The window as a timeline". What the 5 ms covers: ONE pointer step - the pointer event's handler (capture
to bubble) plus every graph draw (`bhDrawHist`, `bhOvDraw`, `bhDrawWf`) and every histogram image made
(`bhImage`) from that step until the next one - whatever task it runs in: a frame's draw, an answer arriving in
between (`bhOnBinary`, `bhOnAt`, `bhIdOnIds`, ...), a timer. Not in it: the browser's own layout / paint / compositing
after the step, and the answers' parsing outside the draws (`bhOnBinary`'s copy of the rows, the peak line's
argmax). *The last round (L1 b):* a histogram answer during a gesture made its image in the answer's task - 8-9 ms
at 1600 x 1000, 20-22 ms at 2560 x 1440 pixel ratio 2, maximised (the step with it 18-49 ms). Now (a) `bhImage`
reads the cells directly and writes each pixel as one 32-bit word (the same pixels - compared on random rows -,
1.5-2 ms at 2560 x 1440 x 2, under 1 ms at 1600 x 1000); (b) while a pointer gesture is on (`bhGesture`: a scrub,
a drag of the graph, the ruler or the overview, a pinch, a range being drawn, a press) a new answer's image is not
made in the answer's or a pointer event's task: `bhDrawHist` draws the last image of the same subject, frame and
width (`bhImgLast`) at its own times and `bhImgLater` makes the new one in a timer task, at most every
`BH_IMG_GAP` (300 ms); another subject's first image and every image outside a gesture are made at once, and the
gesture's end (pointerup / cancel / lost capture) draws the waiting one in the next frame. Measured with the
reviewer's load (`rb_budget.py`: 6 lanes, 12 sub-lanes, a pick, two ranges, playing): the steps with an answer in
them, image builds counted, median / p95 / max - 2560 x 1440 x 2 drag 2.4 / 4.9 / 4.9 ms, scrub 1.7 / 3.8 / 3.8;
1600 x 1000 x 1 drag 3.4 / 4.2 / 4.2, scrub 1.7 / 3.1 / 3.1 (before: 44.5 / 48.9 / 48.9 and 19.6 / 21.3 / 21.3 for the
drag); the images 3.2-3.6 a second during a drag (as the questions: one every 300 ms).

#### Lanes (round 2, L2-L4)

Under the plot ONE lane per decimator (TL_SPEC 3), on the graph's time axis (one playhead line across the plot and
every lane), then the time ruler. The section "the lanes" of the BEARING HISTORY script; state in `bhLn` (globals
block).

**What a lane shows.** A decimator ("D0", "D1", ...; one closed: "D2 closed", dimmer) as blocks: one per stretch on
one frequency, tinted by the frequency (`bhLnTint`: a fixed data palette `BH_LN_TINTS`, given out in the order the
frequencies are met, the same frequency the same tint while the page is open), its heard share as brightness
(dim: recorded, nothing heard), a stretch narrower than a column (the receiver's merged `k` block - a trunk
follower) grey. Not known is HATCHED, never dark: a `--` column, a column before `from` (a cut), anything outside the
answer's own span. The frequency is written on each block wide enough (at least the label + 8 px). The selected
lane is marked (2026-12-16, below: a filled accent tag behind its name, an accent bar and a frame) and the waveform
strip shows its audio (bearing-audio.md section 8 *The waveform strip*). The layout (`bhLnLay`; 2026-12-16, *The
look*): from the lanes' top down the strip (`baWaveH`: 26 px small, 40 maximised, 16 on the phone and in a low window;
`wy` 0, `wh`) - right under the graph, above ALL the rows, whichever is selected -, then the rows in order, the
selected row's sub-lanes and their "N more" row right under it, then the ruler (until 2026-12-16 the strip sat in front
of the selected row and moved with the selection); the plot gives up the strip's height (`free` counts it), `bhGeom` returns it as `R.ay` / `R.aw`
(turned: `ax0`, `aw`), `bhLnRowAt` takes the strip as the selected row's (press, drag, hover, Shift + drag the same as
on the row). Measured with sub-lanes, a range and a pick, nothing overlapping: 1366 x 768 and 1600 x 1000 small (plot
0-50, strip 52-74, D0 75-87, a sub-lane, D1, ruler 114), 1600 x 1000 maximised (plot 0-464, strip 466-502, D0 503-523,
nine sub-lanes, D1, D2, ruler 701), 2560 x 1440 small as 1600, the phone (strip 78-94, D0 95-115, nine sub-lanes). A
replay or a file keeps the 4 px well under its row (`R.au` 1), a receiver without audio has neither (`R.au` 0). The
plot keeps its floor (`BH_LN_PLOT`; under ~50 px its five bearing letters would touch): where it is already at the floor
- the small layout's 161 px canvas - the strip's height comes out of the lanes' share, one sub-lane fewer (1600 x 1000
small: two sub-lane rows and "N more" instead of three; the IDs' suite `t_ids` expects three there and fails that one
check with a strip, 34 of 34 without); maximised the plot gives it up. The
selected lane's
retunes: a thin line across the plot at each change of frequency with the new frequency at its top (labels never
overlap; `k` merged: "N freq."). A label stands only where its frequency holds for the label's width - never across a
later retune's line, drawn or not (a line within 6 px of the last one is left out) - so in a close group the LAST
retune's label is the one that may show: what holds from there on (`bhLn.retLab` lists the labels drawn). Until the
last round the first retune of a close group kept its label: 459.8 held for 1 s named the next 100 s of 460.1, and
460.1 coming back after 25 s of 459.3 got no label (the orchestrator's acceptance on live P25). Built once per answer and filter as a 1-pixel-wide image per lane (`bhLnImg`), drawn
placed by the answer's own times; the newest stretch of a lane recording now is drawn on to the present; the
selected lane's brightness comes from the graph's own rows where the lanes' answer does not reach (one image per
histogram, `bhLnRowsImg`). Geometry: `bhLnLay` (from `bhGeom`; `g.L` the rows, `g.lz` the lanes' foot) - as many
lanes as leave the plot 56 px and take at most 40 % of the canvas, at most 8; more scroll (the wheel over the names,
Up / Down on the graph select the lane above / below; a mark where lanes are out of sight), the selected one is kept
in sight. The phone (max-width 768 px) shows the selected lane only; its button picks another.

**The subject model.** Exactly one lane is selected (`bhLnSelKey`: `v<vfo>` or `E`).
- With the receiver's lanes (`brg_hist.lanes` 1 in a status on this connection - `bhLnCapKnown`; `bhLnOn` from the
  last status): a decimator's lane is the graph's subject `L<vfo>` (`bhGSubj`): the histogram, the lobe at the
  playhead, the moment (`BRG_HIST_AT` gives the found second's `track` / `mhz`: "D0 462.5000 MHz"), previous / next
  heard, the overview (`L<v>@0`), playing (`BRG_HIST_ATS`). A plain VFO number is no longer the graph's subject while
  lanes are on. `bhTrack` is null for an L subject (its answers come with track 0). A closed decimator stays
  selectable (`bhLn.seen`: lanes the answers named while the page is open). The IDs control and list keep asking the
  VFO's current track (stage 3 turns them into sub-lanes).
- The "Earlier" lane (the answer's `earlier`: runs whose decimator is not known): its blocks are tracks; selecting it
  takes the block at the playhead (the nearest) - the subject `T<track>`, `bhUi.tk` with `flt` false.
- The frequency filter (L3): a press on a block's frequency, a row of "Frequencies" (`#bh-frqbtn` / `#bh-frqpop`,
  the view's frequencies from the lanes' blocks, searchable, the merged stretches counted "N short stretches of M
  frequencies - zoom in") or the lane's menu: `bhUi.tk` with `bhUi.flt` true - the subject `T<track>` (the old
  earlier-frequency subject), that frequency's blocks lit on every lane, the rest dim, the chip `#bh-fchip`
  ("462.5000 MHz x", a press removes it; pressing the same frequency again too). The lane selection stays under the
  filter; previous / next heard select the lane the run found is on (`bhLnFollowRun`; asked again with the lanes of
  the new view when the run is not in the lanes yet). "Not recorded now" is said only when no VFO records it.
- Without the receiver's lanes (804a3c4a, or until `lanes: 1` is seen): lanes from the status' VFOs (the subject
  `<vfo>`; one block: the current frequency's recording, first .. now) plus the "Earlier" lane from
  `BRG_HIST_TRACKS` (tracks no VFO is on); every stage-1 behaviour as before.

**What is asked when** (`bhLnWant` / `bhLnAsk`): `BRG_HIST_LANES:<req>:<t0>:<t1>:<cols>` with cols = the plot's
width (16-2000), only while the window is shown, Live, coherent, no replay, `lanes` known on this connection and the
socket open: after 350 ms of calm when the view changed (`bhViewSet`), when this connection's status first says
`lanes`, when shown again; while the view follows the present at most once a minute (`BH_LN_EVERY`, a 5-s check).
One out at a time (the newest view after it); lost after `BH_Q_LOST`. Only the newest question's answer is kept
(R-shown); a refusal (`brg_hist_ids_err` q `BRG_HIST_LANES`) and a lost answer are said over the lanes, a cut
("Lanes: only since ...") and `ok` false ("some of the recording could not be read (hatched)") too. Pointer moves
ask nothing.

**Cut answers of a lane** (the receiver's read limit for `L<vfo>` Q / AT): a histogram with trailer flag 16 - the
part older than the oldest row read (`H.cutT`) hatched with a dashed edge and "not read (the receiver's read limit) -
zoom in" (zooming in asks again); the caption says "a part"; a moment `cut`: "Not heard in what was read (the
receiver's read limit) - zoom in", a found one "A part: the receiver's read limit".

**The lane's menu** (L4; `#bh-lanebtn` in the transport, "D0" with a chevron, `#bh-lanepop`): every lane (a press
selects it), then for the selected lane: "Export D0's history..." (the Export dialog prefilled: `#dr-x-vfo` = `L0`,
span = the graph's; `drExport` sends `BRG_HIST_EXPORT:<t0>:<t1>:L<v>:<fmt>:<name>`, the file named `..._D0`; an empty
lane: the receiver's "no DoA rows in this span" in the dialog's state line), and for its frequency at the playhead
(in LIVE: its newest in the view): export of that frequency (its track - every decimator's rows), the filter, and
"Delete <MHz>'s history..." (`BRG_HIST_DELETE:T<track>` after the page's confirmation, as before).

**For the audio** (bearing-audio.md): `bhLaneTrackAt(t)` - the track of the selected lane's block at t (0: none, a
merged stretch, not known); `bhLaneAud(key)` - the lanes' `aud` columns of a lane (default the selected): `{t0, t1,
cols, val: Int16Array}` (per column 0-255, -1 not known) or null (no answer, no audio store).

**The small layout when low** (removed in TL3-ROWS round 2: with the lobe plot gone nothing read `.bh-low`; under 250 px of plots - 1366 x 768 gives ~175; `bhLowFit`, `.bh-low`): the lobe stays
beside the timeline, the moment text is two lines under it (scrolls in its box), the chips of the IDs heard at the
playhead one line under that (round 2, L5: the IDs tab and its popover are gone). `.bh-pane-w` clips:
nothing runs under the transport in any size. The head with the VFO select gone: one line at 1600 x 1000 and at 1366
x 768 without the IDs control; two at 1366 with it (the IDs control on its own line) - the recording switch and its
state on the title's line (`bhHeadFit` fits it again there).

Owners: the lanes `bhLn` (`bhOnLanes` writes the answer, `bhLnBuild` the list); the selection `bhUi.vfo` / `bhUi.tk`
/ `bhUi.flt` (`bhLnSelect`, `bhLnFilter`, `bhLnFilterOff`); the view and the clock as before.

#### IDs as sub-lanes (round 2, L5)

The IDs live on the timeline (TL_SPEC 4; work order TL_PAGE4): the IDs tab, the IDs select `#bh-idm`, the list
pane, Every ID's traces, the every-frequency (X) view and the low layout's IDs popover are gone with their code.
The section "IDs in the history" of the BEARING HISTORY script (the render part "the IDs on the timeline" before
`bhInit`).

**What is asked** (`bhIdSubj` / `bhIdCmd` / `bhIdSync`, debounced as before - one question per view and subject,
the newest wins, never per pointer move): the selected decimator's lane: `BRG_HIST_IDQ` / `BRG_HIST_IDT` of
`L<vfo>` in span form (the list is the probe: no `0:0` probe, no check, no find for a lane; a view over
`span_max` asks nothing and the sub-lanes say "zoom in"); the frequency filter and the Earlier lane: `T<track>`
as before; without `brg_hist.lanes` (an older receiver): the VFO's current track's per-track forms (probe, list,
traces). The traces (64) are asked only when the list has IDs; with a pick its X handle is first in the handle
list, then the busiest. Answers are taken by req and subject key (`bhId.sk`): an answer of another lane is dropped.

**Sub-lanes** (`bhIdSubIds`, `bhLnLay`, `bhIdSubDraw`): under the selected lane (after its audio row) one thin row
per ID heard on it in the view - the busiest first (`bhIdBusy`: points in the span, `L._busy` cached per answer;
the pick moved to the top), its name at the left, ticks where heard (the traces' runs, `bhIdRuns`) in the ID's
colour (`rdfTidColor`). The lanes and sub-lanes take at most 55 % of the canvas: two lanes first, then up to
BH_SUB_FIRST (6) sub-lanes, then the other lanes, then more sub-lanes up to BH_SUB_MAX (12); a row 9-14 px
(BH_SUB_H / BH_SUB_BIG), the lanes' rows 14-20 px (BH_ACT / BH_ACT_BIG). A last row (BH_SUB_MORE) says "N more"
(press: the IDs list), "N of M listed" (the receiver's list cap, R-part), "a part (read limit)", "not read yet",
"ticks: n of N" or "zoom in" - only when it has something to say. A press on a row's name or a click (under 3 px
of movement) on its ticks picks the ID (`bhIdSubPress`; `bhDown` / `bhUp`); a press on the last row opens the
list. The geometry (`bhGeom().L.subs`, `bhLnSubAt`, `bhPos().sub`) is computed with the layout, never per pointer
move.

**Chips** (`#bh-chips` under the lobe, `bhIdChips` from `bhIdMarksAt`): the IDs heard at the playhead (LIVE: the
newest 10 s or a trace row; a kept or pointed moment of the lane: its AT answer's IDs, else the traces' row there; a
picked ID's moment: the lane's traced IDs at its time - nothing is asked for them), at most 8 then "+N",
each "name bearing°" in its colour, `aria-pressed` for the pick; a press picks (`bhIdChipClick`). In the low layout
they are one line that scrolls sideways.

**The pick** (`bhIdPick`, `bhIdUnpick`; ONE for the window): a press on a row, a chip or a list entry. With the
every-frequency forms (`bhIdX()`: `brg_hist.ids.across`, the plugin in `[a-z0-9_]`) the pick is the ID's X handle
`X<plugin>.<hex>`: window-wide - selecting another lane, the filter or a VFO keeps it. The graph's subject
(`bhGSubj`) is then its X handle: the graph shows the ID's own history on every frequency (its trace), the other
sub-lanes are dimmed and its row outlined; the lobe shows its bearing at the playhead (an X moment, `bhAtParse`).
Previous / next heard and playing ask NEXT / ACT of the X handle and select the lane of what is found
(`bhLnFollowTrack(track, t)`: the decimator whose block holds that track at t, else Earlier; deferred once until the
lanes' answer comes). Checked and its frequencies read through `BRG_HIST_IDW` (`bhXSync`, 1 s tick, once per pick and
when `tracks_ver` moves); a complete empty answer means gone - said, and let go; nothing else lets go of it but
the x. The transport shows it as a chip "1203 · Unit 1203 x" (`#bh-pchip`, amber while unconfirmed); its x lets go
(the lane's graph again). Remembered in `kraken_bh` as before (`id` = ID text + plugin + the frequency heard last,
`idx` = {tid, pl}) - the page at 804a3c4a reads it as its pick on that frequency, and its own saved pick is restored
here (R-old). An older receiver (no `across`): the pick is the I handle on the VFO's current track, tied to that
frequency as before. An AT / ATS answer of an I / X handle with `ok: false` (the points' archive could not be read)
says "Not known: the receiver could not read the ID's points there" - never "not heard".

**The IDs list** (`#bh-idbtn` in the transport with the lane's count, or "N more"; the popover `#bh-idpop`,
`bhIdRender`): the head "N aircraft / units" and "on this lane" (or the frequency), "N of M listed" under a cap or
a cut; with a pick: "Heard on" and its frequencies (from IDW), each a button that filters the window to it
(`bhLnFilter`); a search (`#bh-idq`, sent as the IDQ filter - the sub-lanes follow it; cleared when the list
closes); rows: colour, the icon and name, latest bearing, last heard, on how many frequencies (`tag` icon + the
entry's per-track handles `hs`). A listbox: arrows / Home / End / Enter as before, the first row focused on open.

**Where the old IDs view's things are now**: the select's modes (Whole signal / Every <kind> / the ID) - the
sub-lanes show every ID's activity and a press picks, the x lets go; Every ID's traces - the sub-lanes' ticks; the
IDs list (pane) - the popover; the X list's frequencies - the popover's head "Heard on" and a row's frequencies
column; the low layout's IDs popover - the same popover; the moment's IDs line - the chips; "N of M" - the
sub-lanes' last row and the popover's head; the latest bearing and last heard - the popover's rows and the chips.

#### The map, ranges, files (stage 4)

Stage 4 (TL_SPEC 5.1-5.3, TL_PAGE5 M1-M4): the map follows the playhead, a selected range has its actions, and a
recording file opens in the same timeline (the Live | File switch is gone).

**The map at the playhead (M1).** In PAST (`bhMapPastOn()`: the window ready, the clock not live, coherent mode) the
map draws the playhead's moment and NOT the live DoA (`rdfDraw` returns at its top: heat maps, lines, estimates, lobes
of the live DF - the "go to the transmitter" button still knows the live estimates). `bhMapPast(c)`, called by
`mapDrawNow` after the replay's drawings, draws the moment of the map's subject `bhMapSubj()` = the pick's
(`bhPickSubj()`: the ONE place the map asks for the pick - the pick's handle or null; the IDs' code answers it) else the
graph's (`bhGSubj()`: the selected lane, the filter's frequency, an earlier frequency): its lobe (not for an ID's
moment: it has none), its bearing to the map's edge (amber `BH_MOMENT_COL`, dashed, a dark edge under it), the station
as a filled dot, a label "Past 17:42:11 · D0 446.0000 84.0°". The station is where it was THEN: the moment answer's
`pos` (TL_WIRE point 7; `bhAtParse` puts it into `o.lat` / `o.lon`, null when the answer says null); without one the
station's position now (`rdfStatus.station`) as a hollow ring, and the badge says "position: now (none recorded then)".
The moment is the clock's own (`bhPin`, asked by `bhClkAsk` / `bhAtsPump`): the map asks nothing of its own. Its states
(`bhMapMoment()`): ok; wait (a second asked over 300 ms ago - the moment before stays for 300 ms, as in the window);
lost (no answer, asked again); refused; none (nothing recorded then); nok (not read); cut (beyond the receiver's read
limit); nobrg (no bearing from north: relative only); nopos (no position then nor now). Every state but ok draws no
bearing; the badge says it in words (`BH_MAP_WORDS`).

**The badge** `#map-past` (top centre of the map, `bhMapBadge`, amber like the rail's PAST mark): "Past · 17:42:11 ·
LIVE" - the time follows the clock (`bhClockMap(was)`, a hook in `bhClockSet`, renders it per second and redraws the
map at a LIVE <-> PAST change; a 500 ms check redraws when the moment's state changed without a new moment: lost,
refused); its LIVE is a button (`bhGoLive`): the clock live, the badge gone, the live DoA drawn at once (the LIVE
change redraws the map: no past line left). A file at its playhead: "File · <time> · Back to live" (M3). The rail's
Bearings shows PAST (the clock icon, amber; its tip the time) and opens the window (stage 1's mark).

**Following with the window closed; nothing for nobody.** The map follows the clock while the window is hidden or
closed (TL_SPEC 1.5). `bhClkSeen()` = the window shown or the map shown (`bhMapSeen()`: the map canvas and `rp-map`):
when neither, `bhClkAsk` asks nothing and lets the old moment go, `bhAtsPump` fetches no window; the map shown again
draws "waiting" and asks the playhead's second (`bhMapPast`, once).

**No trail (decision).** A short fading trail of the last moments was tried on paper and left out: every bearing on
the map in PAST is the playhead's one, so it reads as "this moment from there"; the bearings of a stretch are a
range's heat map (below), drawn with the station's track and the estimate; and a trail made of whatever the clock
happened to ask would look different scrubbing (a few seconds asked) and playing (every second) - two pictures of the
same moment. Screenshot: `rx_m1_past_open.png` (stage 4's test history).

**A range and its actions (M2).** A range is selected by Shift + drag on the plot or a lane (Ctrl / Cmd + drag as
before), a plain drag with the transport's range toggle on (`#bh-selbtn`, the `selr` icon; touch), or the keys `[`
(start at the playhead) and `]` (end at the playhead; `bhRangeKey`, said in the transport's message line). Further
ranges add; a right click on one (a tap with the toggle on) removes it. Each is drawn across the plot AND the lanes
(`bhSelDraw` to `g.lz`, the lanes' foot). Selecting moves neither the playhead nor the clock (`bhSelAddMs` only stores
`bhSelLive`; the earlier automatic fetch of the view plus the ranges is gone). The bar `#bh-rbar` (`bhSelRender`: its
own line between the overview strip and the graph since the audio merge - it lay over the graph's top right, over the
caption and the strip a user pans with; icons only below 760 px of graph but the heat map's name): the readout ("2 ranges · 36 min"), **Heat map on the map** (`bhRangeHeat`),
**Export...** (`bhRangeExport`: the Export dialog with its span "Selected 2 ranges 17:40 - 18:16" - `dr-x-span`
value `sel`, the outer ends: the export takes one span - and the subject, `bhXPre`), **Zoom to it** (`bhRangeZoom`:
the view = the ranges, 5 % either side), **Clear**. The "..." menu's Select, Clear and the readout are gone; its "Heat
map of the view" stays while nothing is selected (`bhRangeHeat(true)`). A file's ranges keep their own heat map (the
file's, as before): the bar shows only the readout and Clear there.

**What a heat map is of** (`bhRangeSubj`): the selected lane (`track=L<v>`: every frequency it recorded), the filter's
frequency or an earlier frequency (its track), the pick: an X pick on the lanes' wire the selected lane (the one its
run was found on - `L<v>`), with the filter on the filter's frequency, an I pick (an older receiver) its frequency -
the export route kept no single ID, so the heat map held every ID on it, and its line said so. Since 2026-12-20 the
route has an ID filter and a picked ID's heat map is that ID's alone ("An ID's heat map (2026-12-20)"); an older
receiver keeps the words above.

**The heat map on the map** is the replay engine's load of the recording (`bhReplay({t0, t1, spans, subj, sel,
label})`, `GET bearing_history/export ... &spans=`) with `src.sel` = the ranges it was made of (`lrSelStored` returns
them: Clear or a new range does not change a heat map already on the map). It never takes the graph: `bhRpView()` is a
FILE only (M3), `bhRpOpen()` is false for it - the window's graph, clock, moment and DoA display stay the recording's.
It is loaded at its end (`lrLoaded`: the heat map, the track, the bearings of all of it) and drawn in the range's look
(`lrRng()` in `lrDraw` / `lrDrawTop`): the track, the bearing lines and the estimate in the range's blue
(`BH_SEL_COL`, the colour of its band on the timeline), the estimate labelled "Range TX", no lobe, bearing or vehicle
at a playhead of its own. **Told apart from the playhead's bearing:** the playhead's is amber (the timeline's playhead
colour), one thick dashed line with a dark edge from a filled dot, with a lobe and a "Past <time>" label; the range's
is blue (its band's colour), thin solid lines from the track, the heat colours and "Range TX". The map's line
(`#map-past`, a second row with a blue edge, LIVE or PAST): "Heat map · D0 · 17:40 - 18:16 · 2 ranges" and Remove
(`lrClose`; the ranges stay). In the window the replay strip shrinks to that line (`.lr-strip.rng`: name, signal,
fit, Remove, More with the layers; no transport, no timeline, no "to the end").

**Where Replay of a span went** (each thing it did, and where it is now):

| Replay of a span did | now |
|---|---|
| "Heat map of the view on the map" (the "..." menu) | "Heat map of the view" (the same menu, nothing selected), or the range bar's "Heat map on the map" |
| selected timeframes fetched at once (`bhSelAddMs`) | selecting fetches nothing; the bar's "Heat map on the map" fetches the ranges (`spans=`) |
| the replay's transport, speed, its playhead as THE moment (the DoA display, the lobe plot) | the window's ONE clock: PAST, play, speed; the map draws its moment (M1) |
| the replay's lobe and bearing at its playhead, the vehicle | the map's amber bearing at the playhead from where the station was then (M1) |
| the station's track, bearing lines, heat map, estimate, power dots, Follow, ±range | the heat map on the map (its line's More: Track, Lines, Heat, ±range, Power, Follow as before) |
| the graph as the replay's timeline (`bhRv`) | the recording's graph stays; Zoom to it shows the range |
| "Load the rows recorded since" (`#lr-newer`) | gone (a heat map is of the ranges selected; select again) |
| Export of the span the replay showed (`drExport` with `bhRpOpen`) | the bar's Export... (the ranges) or the graph's span |
| the replay's audio at its playhead (bearing-audio.md) | the window's clock (PAST, play) - the audio author's `bhClockAudio` |
| Close (the strip's x) | the map line's Remove, or the strip's Remove |

**A recording file in the timeline (M3).** The Live | File switch is gone (its `bhMode` and the remembered
`kraken_bh_mode` with it; an old `kraken_bh_mode` in a browser is ignored, `kraken_bh` is read as before). What the
window shows is derived: `bhModeNow()` is 'file' while a file is open in the timeline, being read, or the files' lists
are shown (`bhFiles`), else 'live'. The "..." menu's **Open a recording file...** (`#bh-openf`, `bhFilesSet(true)`)
shows today's two lists (archived days, this receiver's files - open / download / CSV / delete; Open from this
computer in the head) in place of the plots, with a head line and its x (`#bh-files-x`). A file opened there, dropped
on the window or the map, or opened by the map's Layers -> Replay (with nothing loaded: the lists) lands as before
(`lrLoadBuffer`) - and shows in the SAME timeline: `bhRpView()` (a file only) makes the graph the file's (its own view
`bhRv` on the cut axis, as before), its span the view. **A file's lanes** are its signals (`lr.sigs`: each frequency /
VFO of the log): the graph shows the selected one's row, the signal select in the file's line picks another (the
receiver's lanes and the lane menu are not shown - they are the recording's). The file's line is the replay strip over
the timeline (`.lr-strip.inl`, `order:-1`): "File: <name>", the signal, fit, Close, More (the map's layers); its own
transport, speed, time, "to the end" and timeline give way to the window's transport (`bhTrRender` -> `bhTrFile`):
Play / Pause play the file (`lrPlay`), the speed is the file's (`bhSpeedSet` -> `lrSet('speed')`), the time is the
file's ("File · 14:02:11"), and LIVE reads **Back to live**: it closes the file (`bhGoLive` -> `lrClose`, the lists
closed) and the recording's clock goes LIVE. The bearing audio of a file stays in its line (`baStripHtml`'s buttons are
not hidden - BEARING AUDIO's `baAudOfFile` unchanged).

**The clock rules inside a file.** One writer: the file's playhead `lr.t` is written only by `lrSeekAxis` (the graph,
a drag, play, a step all go through it), as the recording's `bhClk` only by `bhClockSet`; the recording's clock is
left where it was while a file is shown and is back when the file closes. PAST only: a file is never live - the map
hides the live DoA while a file is shown (`bhMapPastOn()` holds for a file) and its badge reads "File · <time> · Back
to live". A range in a file is the file's (its `lr.selT`, its heat map follows as before; the bar shows its readout and
Clear).

**A file's audio.** A DoA log carries no receiver audio: BEARING AUDIO offers its playing for a span of this
receiver's recording only (`baOffered`: `lr.src.kind === 'hist'`), so a file plays silent, as before stage 4 - the
recording's audio in PAST is the clock's (`bhClockAudio`, bearing-audio.md). A range's heat map is a span of the
recording but never plays (no transport of its own; loaded at its end), so it is never heard either.

**The badge under a press.** The badge's words change every second while the clock plays; it changes the words only
(`.mp-t`) and rebuilds a row only when the rows change (`data-k`) - a rebuild between the press and the release of LIVE
lost the click (found on the real receiver).

**What M4 took out** (nothing calls them since M1-M3):

| Gone | Why |
|---|---|
| `bhReplay`'s `refresh` and "the part of a history replay the graph shows" (`sub`) branches, `src.keepT` / `src.play` / `src.now`, `lrLoaded`'s keep-the-playhead path | a span of the recording is never the graph's; `bhReplay(rng)` is the range's heat map only |
| `#lr-newer` ("Load the rows recorded since"), its CSS and its show / hide | its replay is gone |
| `bhRpHold`, `bhRpHeld`, `bhRpAttach`, `bhRpMoment`, the `noAttach` arguments of `lrSeekAxis` / `lrPlay` | a history replay held the VFO's DoA display; a heat map holds nothing, a file's moment was never the display's |
| `bhRpOpen()`'s test (now `false`), its uses in `bhWantView`, `bhCloseHas`, `bhOnReplay`, `bhRpPoint`, `drExport` | same; `bhRpOpen` itself and `baDownload`'s two branches on it removed at the audio merge |
| the Live | File switch (`#bh-m-live` / `#bh-m-file`, `.bh-seg`, the other mode's dot `.held`), `bhMode`, `bhSetMode`, `kraken_bh_mode` (M3) | `bhModeNow()`, `bhFilesSet` |

Kept: the lists (`#bh-files`, archived days / this receiver's files, `bhFileGone`'s "was closed" notice - a heat map
fetched while a file is shown still closes it and the lists say which), the replay engine (`lr*`) for a file and a
range's heat map. Dead since M4 in others' parts: the `src === 'replay'` branches of the lobe pane and `bhHolds` -
removed at the merge ("The parts merged" below); `baDownload`'s `bhRpOpen()` branches went at the audio merge.

`kraken_bh` is unchanged (no `mode` member was ever in it); a browser's leftover `kraken_bh_mode` is ignored (tested:
the page before stage 4 wrote both, with File chosen; this page reads them without an error and shows the recording).

#### The parts merged (round 2: L5 + stage 4)

The IDs as sub-lanes (`tl-ids-s3`) and the map, ranges, files (`tl-map-s4`) were built in parallel on the lanes
(`tl-lanes-s2`) and merged in `tl-merge`, then the receiver's fix round 2 (`tl-rx`).

**Where the two meet.** The pick has ONE answer, `bhPickSubj()` (the IDs' code): the X handle, on an older receiver
the I handle of the selected lane's frequency, or null (nothing picked, the pick not checked on this connection yet,
the view over `span_max`). `bhGSubj()` takes the pick from it, so the graph, the map's moment (`bhMapSubj()`) and a
range's heat map (`bhRangeSubj`) all name the same subject. A moment's `nok` has one meaning in both parts: the
answer's `ok` false - the lobe pane says "not known", the map draws no bearing ("not known"), the ATS cache
keeps the seconds as not known (until their expiry - "Not known" in "The window as a timeline", since the fix round). `bhDown`: a Shift (Ctrl / Cmd, or the range toggle) press on the plot or a lane -
sub-lanes included - starts a range first; a plain press on a sub-lane's name picks, on its ticks scrubs and picks
at the release under 3 px (`bhUp`). On the PICKED ID's own sub-lane a press (name or ticks) keeps the pick (the ticks
scrub to that moment): letting it go is the chip's x and the IDs list's row ("press again to let it go"). `bhLnLay` / `bhGeom` are the IDs author's (rows and sub-lanes), with stage 4's
`bhModeNow()` for the old `bhMode`.

**Resolved by hand** (the two conflicts git saw): `bhAtParse`'s I / X branch - the IDs author's `xtrack` and the one
`nok` both authors added, the map author's note; `bhIdNeed` - `bhModeNow()` with the IDs author's comment. **Merged
silently and wrong:** `bhIdChipMarks` (new IDs code) still read the removed `bhMode` - a ReferenceError at the first
chip render on the merged page; now `bhModeNow()`.

**Closed at the merge:**
- A range's heat map with an X pick on the lanes' wire asked `track=0` ("0.0000 MHz"): `bhIdSubj()` of a lane is
  `{v: 'L<v>', track: 0, lane: true}`. Now the selected lane's `L<v>` (above, "What a heat map is of").
- Dead since stage 4 (nothing makes a moment with `src: 'replay'`): `bhHolds` and its two calls in the DoA handler,
  the lobe pane's replay words and its Live button, `bhMomentLobe`'s replay-row branch, `bhApplyPolar` and
  `bhUnfreeze` (they acted on a replay moment only) with their calls in `bhSetView` / `bhApplyView` / `bhSync`, the
  DoA plot's moment marks (`this.marks`, set only by `bhApplyPolar`) and `.bh-doa-tag`, the replay checks in
  `bhApplyView`, `bhSync` and the frame change.
- A lane Q's `from` (TL_WIRE point 21: "RLF1" + float64 after the trailer's cov bytes, `L<v>` only): `bhOnBinary`
  reads it into `H.from`; a cut answer (flag 16) is unknown from exactly there (`H.cutT`, the hatch in `bhDrawHist`
  and the lane rows' image) - the silent rows newer than it stay known silent. Without it (a receiver before that)
  the old rule: the older edge of the oldest row with anything in it.
- **The transport on one line** (`bhTrFit`): the range toggle, the lane, the filter's chip, the IDs button and the
  pick's chip made it wider than the small layout's pane (1366 x 768: ~570 px; 1600 x 1000 with all three on) - LIVE
  ran out of sight (at 1366 already with the filter alone before both branches) and the pick's chip shrank to an
  empty box. (Superseded at the audio merge by ONE order for the whole transport, the audio's buttons included:
  "The audio merged; the transport's fit" below.) It sheds in steps, each only while the one before does not fit (classes `f1`-`f6` on `#bh-tr`):
  tighter gaps and the chevrons; the span's and the lane's icons; the chips' short names (`data-s`: the pick's ID,
  the filter's MHz without zeros - the whole names in their tips); the IDs count; how long ago; last a second line -
  never anything cut. Measured in the next frame (`bhTrFitSoon`), only when what it holds or the layout changed
  (`bhSizeGen`, the window's width, the texts' lengths) - not per pointer move. The phone wraps as before; the same
  steps keep it to its two lines. The range bar under 480 px hides the heat map's name too (`.nar2`): one line.
- A NEXT answered `ok: false` (the receiver's fix round 3, TL_WIRE point 29: beyond `t` in that direction, or next
  to the run found, the lanes are not known): not found - "Not known later / earlier", the clock stays, never LIVE
  and never "Nothing ..."; found - gone there as before, "Next to it the recording is not known" said
  (`bhNavOnNext`).
- **The lanes of a view brought to now** (`bhLnStale`, the lanes' code, found by `t_ids_rx`): a view following the
  present counted as fresh for `BH_LN_EVERY` (60 s) whatever its end - next heard reaching now from the past with
  the same span kept the past's lanes up to a minute, and a picked ID's lane follow waited on them (the lane stayed
  the one before). A live view is stale now also when the end ASKED (`ans.q1`; the receiver rounds the answer's to a
  column) is farther from the view's end than the answer's age.

**Left open** (found at the merge; fixed at the audio merge - "The audio merged; the transport's fit", F1): playing with a pick, a lane follow at the first second (the playhead's
moment on the other lane: `bhLnSelect` -> `bhReconcile`) freezes the playhead's moment - `bhPin` stays at that second
while the clock plays on, although the one ATS window asked holds every second (`t_ids_rx` "playing with the pick",
reproduced with the receiver's window answer correct: 1201 on 460.125 at +2..+5 s, on 460.075 at +12..+15 s). Before
the `bhLnStale` fix that check passed only because next heard had left the lane on D1, so no follow happened at the
start of the play.

#### The audio merged; the transport's fit (2026-12-15)

`tl-audio-s5` (the recorded audio with the clock, P4) merged into the merged timeline (`tl-merge-s6`), then the
transport's one fit and the open defects. The test history: "The window as a timeline: the audio merged" below.

**One sound** (the audio author's rule A4, what it means now). The clock is the only driver of recorded audio:
`baSync` / `baStart` (one session `baS`, the store `BA_CK`) is the one creator of sound sources, the live audio is
muted while it sounds (`baLiveMute`). A file holds no receiver audio; a range's heat map is a hist replay loaded at its
end and never plays (`lrPlay` refuses `lrRng()`); while a file or its lists are shown the play tick does not drive the
audio (`bhPlayTick`: `bhModeNow() !== 'live'`). So nothing can sound twice, with the heat map on the map, a file open
or in LIVE. Removed as unreachable once the replay stopped being an audio driver: the driver gates (`baOffered`,
`baOn`, `baWant`, `baCtlShown`, `baHeard`), the replay's stretches (`baZones`, `baZAt`, `baZFrom`, `baZTo`,
`baAudOf`, `baRunAud`, `baSpan`), `baTick` (and its call in `lrTick`), `baSkip`, `baRpAsk` / `baRpGet` / `baRp`,
the replay's Mark (`baMark`, `baMk*`, `BA_MK_*`, the 'mk' / 'rp' question kinds, the M key, its target in the audio line - a feature the user had: REBUILT on the clock in the fix round after the reviews, bearing-audio.md principle 8), the
strip's audio controls (`baStripHtml`, `baRender`, `baToggle`, `baSetSkip`, `baFaultText`, the strip's `baFit`, the
`.lr-aud` CSS), the earlier row (`baRowOld`, `baRunNow`, `BA_OLD_TIP`, `baAgeTxt`, `.lr-old`, `lrInfoOld`, the dimmed
rows and the replay's ring), `bhRpOpen()` and `baDownload`'s two branches on it. `baUi.on` stays (read and saved
for the older page). The `bhMode` reads git merged silently into the audio code (`baClkOn`, `baClkKeep`,
`baLaneUnread`) read a variable the timeline had removed: `bhModeNow()`.

**What plays with the pick** (`bhAudTrackAt(t)`): a picked ID's X handle - the track of its moment at the playhead
(`bhPin.xtrack`, within 1.5 s), else the frequency where it was heard then (`bhXW()`, the moment's MHz first); an I
handle - its track; no pick - a lane's block at t (`bhLaneTrackAt`), else the VFO's track. The waveform strip above the
selected lane shows that track's envelope for a pick, the lane's (`L<vfo>`) without one; an older receiver's strip
reads `bhLaneAud()` (TL_WIRE points 26, 33).

**The transport's fit** (`bhTrFit`, one order in one place - replaces the two fits, the timeline's and the audio's
`baFit`, which hid Skip silence and then both audio buttons out of reach). What a user needs last goes first: f1 the
gaps and the chevrons, f2 the span's and the lane's icons (their words stay), f3 the IDs count (the sub-lanes show
them), f4 the chips' short names (`data-s`; the whole names in their tips), f5 how long ago (then in the time's tip),
f6 a second line. On two lines the words come back (f5, f4, f3 while it stays two lines without overflow). No control
is ever hidden; the audio's buttons are part of the order. Asked again by a ResizeObserver on `#bh-tr` and when what
it holds changes (`bhTrFitSoon`). Measured with the pick, the filter, two ranges, the range toggle and the audio on at
once (`s_fit.py`): 1024 x 700 and 1280 x 720 two lines (f1 f2 f6), 1366 x 768 small and maximised one line (f1-f5),
1600 x 1000 one line (f1-f4), 2560 x 1440 one line (nothing shed), the phone two lines (f1-f4); nothing overlaps or
is cut, Tab reaches all 15 controls.

**The range bar's place.** `#bh-rbar` lay over the graph's top right (absolute), over the graph's caption and the
overview strip's right part (the strip is a control: a drag there pans). It is now its own line in the pane's flow,
between the overview strip and the graph, right-aligned: it covers nothing - not the caption, not the strip, not the
plot, not the transport - at the cost of ~28 px of graph height while a range is selected (`bhSelRender` measures
the graph again: `bhSizeDirty`). Under 480 px of graph (the phone, a narrow window) it stays one line: icons only and
the readout "2 · 12 min" (the words in its tip).

**F1. Playing with a pick froze after a lane follow** (`bhClkAsk`). Playing asks the clock's ATS windows; `bhAts.have`
says which window is answered. A follow (the ID heard on another lane's frequency: `bhLnFollowTrack` ->
`bhLnSelect` -> `bhReconcile`) clears the moments' cache, but the subject stays the same X handle, so `bhAts.have`
still held the window: the cache missed, `bhAtsPump` took the window as had and asked nothing - `bhPin` stayed at
the follow's second while the clock played on. `bhClkAsk` now lets the window go when the second it wants is inside
it but not in the cache. The audio needs nothing of its own: `bhAudTrackAt` follows the fresh moment's track.

**F2. A follow onto an earlier frequency selected another one** (found by the test worker on the old receiver: the
lane menu offered to delete 156.8 MHz's history while the moment read 460.0375). `bhLnSelect` took, for the Earlier
lane, the FIRST block holding t and ignored the track; without the lanes' wire the Earlier lane drew every earlier
frequency from its first to its last second, so blocks overlapped as a rule. Now:
- without the lanes' wire each earlier frequency is its OWN lane (`E<track>`, `bhLnSelKey`), the most recently
  heard first, under an "Earlier" heading (a line across and the word in the gutter; the lane menu's list too) - TL_SPEC
  section 6 as written; they scroll like the other lanes, the phone shows the selected one. The word stands in the
  gutter's left only where the name of the row above (a lane's, an ID's, "N more", right-aligned) leaves it room,
  else on the line at the plot's left on a dark box (`bhLnGrpDraw`, drawn after the sub-lanes): the last round's
  picture of the old receiver showed "Earlier" written across the sub-lanes' "2 more" (`t_m3_grp.py`);
- wherever the track is known (a follow; a filter and a restore were by track already) `bhLnSelect(L, t, tr)` selects
  BY TRACK; `bhLnFollowTrack` no longer keeps the selected Earlier lane only because it holds the track somewhere;
- the lanes' wire's Earlier lane holds one block per track and stretch (`bearing_history.cpp`: the earlier lane is
  not cut into overlap blocks like a decimator's) - its blocks CAN overlap: a press there selects the block on top
  (the last drawn holding the time), also on the lane already selected;
- the lane menu's frequency (`bhLnMenuFreq`) on an earlier lane is the graph's (`bhUi.tk`) first;
- the lobe's caption without a moment says "Past · <time>" while the clock is PAST, never "Live".

**F3. The checks that kill the IDs' survivors** (`mut_ids`). Over span_max from a FRESH lane (t_ids' own check passed
because the lane's list from a shorter view was kept), pointer moves along the sub-lane rows themselves (t_ids moved
above them, on the overview strip, where `bhPos` is not called), the pick saved as its X handle at once (`bhUi.idx`,
before its IDW answer). The fourth, "a lane probed with the 0:0 form", is NOT equivalent: the ID questions' wants
survive a change of subject (`bhId.sk`), so a probe wanted for a frequency and held by `BH_ID_GAP` (or a question in
flight) goes out after the subject became a lane - the guard in `bhIdCmd` is what keeps it from being sent as the 0:0
form of the lane; a check puts the page in that state.

**F4. The sub-lanes under the frequency filter** come from the `T<track>` forms of IDQ / IDT (the subject is
`T<track>`); the fake receiver answered every subject from the VFO's frequency's IDs - it answers a `T` / `I` subject
from that track's IDs now (`fake_tids.js`).

**F5. A pinch or a two-finger drag moved the playhead** (the test worker, both receivers). TL_SPEC 2.2: pinching zooms,
a two-finger drag pans, neither moves the playhead - but `bhDown` scrubbed on the FIRST finger's pointerdown, so the
gesture left the clock PAST where that finger landed. The first finger's scrub keeps the clock as it was
(`bhScrub.was`); a second finger within the gesture takes the scrub back (`bhClockSet` to it: LIVE stays LIVE, a PAST
playhead returns to its second), then the pinch. One finger still scrubs at once.

**F6. The lanes after a live retune or a VFO added** (the test worker, the lanes' wire): the lane's newest block and
its menu kept the old frequency (none for a new VFO) until the periodic `BRG_HIST_LANES` 45-60 s later. `bhLnBuild`'s
signature holds the status' VFOs with the lanes' wire too; a live lane's frequency is the status' until the answer
(the block recorded now is drawn in it after the answer's end, the menu in LIVE names it); a change of the status'
VFOs (`bhLnVfoSig`) asks the lanes again, debounced (`bhLnOnStatus`).

**F7.** `bhRpDrawHead` still named the removed earlier row's `old`: every draw of an open file threw (found by
t_file's no-page-error checks on the tip; the cleanup's smoke test had opened no file).

#### Bearing colours (2026-12-15, work order TL_COLOR)

The user: "add some coloring into the timeline like we have with 'bearing colors' ... identify from the spectrum
immediately any transmissions that stand out". A switch **Bearing colours** in the window's View menu (`#bh-bc`,
remembered in `kraken_bh` as `bc`, ON by default; a record without it is on). It is the page's own: it sends nothing
to the receiver and never touches the spectrum's `BIN_DOA` switch. Its legend is the spectrum's ring (`binDoaRing`)
with the frame's words (N E S W from north, F R B L relative) and a line saying which frame
(`#bh-bc-frame`).

**One mapping, the spectrum's.** `bhBrgRgb(b, s)` -> `[r, g, b]` is THE colour function: `b` a bearing in degrees as
the timeline shows it (0..359, the frame of the graph), `s` a strength 0..1 (a column's heard share, a row's level).
Its hue is `bhBrgHue(b) = binDoaHue(360 - b)` - the spectrum colours the MUSIC angle (anticlockwise), the timeline a
clockwise bearing (`bearing_history.cpp frame()`: relative k = 360 - DoA), so a transmitter has the SAME colour in the
spectrum and on the timeline whenever the timeline shows the frame the spectrum colours by (relative; from north on a
station with no heading - measured on a real build: below). In another frame (from north with a heading) the hue is
the bearing as the timeline shows it, and the legend says "Colours from north (frame) - the spectrum colours relative
bearings". Every coloured part calls it (the lanes, the selected lane's rows and live tail, the waveform strip through
`bhBrgCss`, the graph through the table `bhBcLut` built from `bhBcRgb()`); the lobe, the peak line, the map's
playhead, the ID sub-lanes and the overview keep their colours.

**Readability.** The full-strength colour is `binDoaLut` (HSL l 0.55) except hues 230-262 (blue: down to 2.41:1 on
the lanes' `#0b0f14`), lifted toward white in 1 % steps just to 3:1 - same hue, lighter; 327 of 360 hues are exactly
the spectrum's (largest channel change 34). This is where "one mapping" and "3:1" meet: the timeline's blues are a
little lighter than the spectrum's. Strength scales the colour by `0.4 + 0.6 s` (full at s = 1): the faintest column
(a second heard) still has HSL saturation >= 0.62, never grey. Colour-blind users lose nothing: the bearing is still
shown by position (the graph) and in the tips; the colours only add.

**A lane column's strength** (`bhLnShare`, colours on and off - the plain look's `0.3 + 0.7 s` - uniform and
segmented columns, the tail, every lane): `act` is the receiver's heard seconds over the column's LENGTH, at most 255,
so with 1 s rows and 1.29 s columns a steady signal's columns held one or two rows and came out 0.78 / 1.0 - the row
finely striped in two strengths (the coordinator's acceptance at a 10 min view, 466 px). The strength is now the heard
rows over the rows that CAN fall in the column - the row instants in `[c0, c1)` (a second `s` at `s + 0.5`, the
status' row interval apart; a column of a minute or more: the minutes by their middle, as the receiver counts them) -
at most 1; 255 is every row. `[c0, c1)` is the receiver's own column: a segment finer than the second was asked a
column a second and repeated (`src_row`), so a page column maps to that second (`bhLnImg`'s `cbOf`). A column half
heard (2 rows, 1 heard) stays dimmer. `t_steady.py`: see the history.

**What is coloured, with the switch on.**
- Every lane's row: a column with a block, heard (`act` > 0) and a known bearing (`pk`, the lanes' answer) is
  `bhBrgRgb(pk, s)`, opaque (`s`: `bhLnShare`, above); a column recorded but not heard stays as before (plain), not known stays hatched,
  a block dimmed by the filter stays dimmed (`bhLnImg`, its key `:c`). The bearings are asked WITH the lanes'
  question (`BRG_HIST_LANES:...:P<frame>` with the graph's frame, `bhLnAsk`) - up to 2 h never a question of their own; an
  answer whose `pkf` is not the frame asked, or not the frame shown, is not drawn (`bhLnPkOk`) and the lanes are asked
  again when the frame changes (`bhSetFrame`, `bhLnStale`'s `pkQ`). The receiver's lanes share ONE read bound for
  their bearings (TL_AXIS_WIRE 2e), so the cost rule (`bhLnPkQ`, `BH_LN_PK_ALL` = 2 h of the time asked): up to 2 h
  every lane's with the lanes (`P<f>`); over 2 h the lanes' question carries only the selected lane's (`P<f>.<vfo>`,
  the whole bound to itself, at the lanes' full columns - none when no VFO lane is selected; another selection asks the
  lanes again), and every lane's come in a coarse question of their own (`bhLnPcAsk` / `bhLnOnPc`, `bhLn.pc`): uniform
  over the lanes' answer's hull, `cols <= min(1000, span / 60)` (the receiver's minute level), one out at a time,
  again when the answer, the frame or - following the present - `BH_LN_EVERY` moves it on. A coarse column colours the
  heard columns of the lanes' answer it holds (`bhLnPcOf`): the heard seconds of that minute only. `---` (nothing heard
  or the bound spent - `cut:true`) inside a heard column leaves it in the lane's plain heard colour, never as not
  heard; a cut of the bearings alone says nothing over the lanes (the "only since" note is the blocks' cut: `from` >
  `t0`). The LIVE tail (`bhLnTailAsk`) asks every lane's `P<f>` (seconds of span: no cost). `bhLnColsOf` asks the full
  columns (up to 2000) whatever the bearings.
- The selected lane past the lanes' answer (and over an answer without bearings): its heard rows from the graph's own
  peaks (`bhLnRowsImg(H, dark, 'c' | 'o')`: `bhBrgRgb(pk * 360 / cols, on / 255)`); the LIVE tail (`bhLt`, the newest
  rows from the live frames) the same way from the tail's own peak and heard share.
- The waveform strip (`baWaveDraw`): each envelope column in the colour of the selected lane's bearing at its time
  (`bhBcSelAt()`: the lanes' `pk`, else the graph's rows, else the live tail's), one path a colour; where no bearing is
  known the strip's own colour.
- The graph (`bhImage(..., hk)`): hue from the bin's bearing, brightness from the count - one hue x level table
  (`bhBcLut`, 360 x 256 words: level 0 the old palette's floor, then floor + (full - floor) x (0.15 + 0.85 (q/255)^0.7));
  several bins in a pixel take the strongest bin's colour. The live tail's image (`bhLtImg`) the same. The bearing
  strip beside the graph: its bars in the bins' colours (`bhBcPattern`).

**Off**: every pixel as before - the same questions (no `P`), the same images (t_off: the graph, the waterfall and the
overview identical pixel for pixel with the base page, at 1600 x 1000 and 2560 x 1440 dpr 2).

**A receiver without `"axis"`** (804a3c4a; the receiver before the lanes' bearings): no `P` question reaches it
(`bhBcAsk()` = on and `bhStatus.axis >= 1`); the selected lane, the strip and the graph are coloured from the graph's
own peaks, the other lanes stay plain; the switch's title says the other decimators' colours come with the receiver
update.

#### Hide silence (2026-12-15, work order TL_SILENCE)

The user: "add a button that allows users to hide squelched parts of the timeline, maybe just adding a small squiggle
inbetween bursts indicating that some time has passed". Page only; the receiver's side is the segmented axis wire
(`brg_hist.axis` = 1, `BRG_HIST_RUNS`, the `S<a>_<b>_<n>,...` segment lists of `BRG_HIST_Q` / `IDT` / `LANES` and
`BRG_AUD_ENV` with `audio.env >= 2` - "A segmented time axis, heard runs, the lanes' bearings" in the test history).

**The button.** `#bh-silbtn` (squiggle icon `i-hidesil`) right after the zoom button, key **H**, `bhUi.sil` remembered in
`kraken_bh` (off by default); the View menu's **Join bursts closer than** 2 s / 5 s / 15 s / 1 min (`bhUi.silg`, 5 s).
The subject is the graph's (`bhGSubj()`: the selected lane, the filter's `T<track>`, a picked ID's handle). On only
in LIVE-recording mode (`bhSilOn()`): a receiver without `axis` (804a3c4a) - the button disabled, its title "needs the
receiver update", nothing new asked even with it saved ON; a file open in the window - the button hidden.

**One mapping.** `bhSilAsk` asks the runs of the subject over the view plus a margin (`BRG_HIST_RUNS`, gap = the
Join value, at most `BH_SIL_MAX` 400 runs), every `BH_SIL_EVERY` 5 s in LIVE and on a view change outside the runs had
(cached: a drag inside them asks nothing; the old layout stays until the new runs come; a late or other question's
answer is dropped by its req). `bhSilLay(t0, t1, W)` lays the view out as pieces - `h` heard, `u` not known (the
answer's `unk`, `ok` false or `cut`: hatched, never hidden), `w` not asked, `b` a break of `BH_SIL_BW` 10 px - the
shown stretches at ONE scale (s/px); more silences than the width holds are kept as time (the title says so).
`bhAxMake` gives the axis `A`: `A.y(t)`, `A.t(y)` (binary search, O(log n)), `A.idx`, `A.sPx(t)`. Everything that maps
time to x goes through it (`bhXOfT`): the graph, the ruler (labels never across a break; each stretch's start
labelled), the lanes, ID sub-lanes, the waveform strip, the selection, marks, the playhead. `A` is null when nothing is
hidden (one long heard stretch, or the button off): the old formulas, the same pixels and questions (t_offpix, t_core 7).

**Columnar questions.** `bhSilSegs(A, maxN, px, unit, rowS)` turns the shown stretches into a segment list: `n` of a
segment = its share of the pixels, never more than its rows (`bhRowS()`: the status' `interval_ms`) - a column finer than
a row holds a value only where a row's time falls (every lane a comb of 1 px stripes). The same rule with Hide
silence off: `bhLnColsOf()` asks at most one lane column a row - but never under 16 columns, the receiver's uniform
form's minimum (fewer get no answer): a column narrower than a row is then drawn from the row's time (`bhLnImg`: a
recorded-not-heard column takes the heard column it follows within a row - a heard row across all its pixels, no
comb). The segmented form has no minimum; it is asked only with this connection's status (`bhSilCap`). The answers are split per segment (`bhSegSplit`,
`bhOnSeg`, `bhSegWrap`) and blitted per piece (`bhAxBlit`); act / aud / pk come concatenated in segment order.
A segment answered `len 0` (the read bound or the 2 MiB answer bound spent on the newer segments: TL_AXIS_WIRE
"Changed after the review" 1) is not known: hatched on the graph, and on the IDs' sub-lanes (the traces' `unk`) -
never "not heard". The missing segments alone are asked again (`bhSegFillAsk` / `bhSegFillOn` for the histogram,
`bhIdTrFillAsk` / `bhIdTrFillOn` for the traces: fewer segments, so the bound reaches older ones; one question out at
a time, merged into the answer shown), again while a fill answers at least one more segment, at most `BH_SEG_FILL`
(12) rounds; a fill that answers nothing leaves the rest not known until the view's next question.
The envelope (`baWaveAskS` / `baWaveFeedS`): ms segments at device pixels, its tail asked only while audio can arrive
(`baAudArrives`), else filled to the status' final (`baStFinal`).

**The break.** Drawn the same through the plot, ruler, lanes, sub-lanes and strip (`bhSilBreaksDraw`); hover:
"4 min 12 s not heard · 12:03:10 – 12:07:22"; a press puts the playhead at the start of the next stretch
(`bhSilBrkPress`). Another lane's activity inside a hidden stretch is hidden with it (the title says so).

**Whose runs.** The axis is laid out only from the runs of the graph's subject on this connection (`bhSilAns`): another
subject's are kept drawn only while the subject's runs are on their way (no flash) or, after a reconnect, until its
status came; refused or lost (`bhSil.err`), the uniform axis - and nothing columnar is asked on a kept layout.

**Left / Right** step one column of the SHOWN axis (`bhSilColStep`: the segmented histogram's column there); past a
stretch's end the first column of the next stretch (Left: the last column of the one before) - never into a break.

**The clock stays real time.** Scrub, Shift+drag ranges (the bar's real duration), next / previous heard, Mark all,
go-to: a time in a hidden stretch puts the playhead on the break and says "Nothing heard then (a stretch Hide silence
hides)" (`bhSilNothing`); in a silence the axis joins into a shown stretch (shorter than "Join bursts closer than")
nothing is hidden: on a graph row recorded and not heard it says only "Nothing heard then", and the break's words
never stay over it. Playing crosses a break
in `BH_SIL_CROSS` 0.5 s (`bhSilSkipTick`, the playhead sliding over the break) and says "Skipped 5 min not heard (Hide
silence)", whatever the audio's Skip silence says.

**LIVE.** The right edge is the present: the last stretch grows while heard; while quiet a trailing break with "quiet
11 min 48 s" on the ruler. The base's LIVE cadence (every 5 s) with the runs on the same tick.

**Zoom and pan.** The wheel zooms real time around the pointer's time; ruler drag, right-drag and Shift+wheel pan by the
s/px of the stretch the pointer is in; pinch as the wheel.

#### The lanes' tail in LIVE; no slot behind the live tail (2026-12-15, the acceptance's F-A / F-B)

Found on a real TEST build: in LIVE an unselected lane's row lagged up to a minute behind the present (the lanes were
asked once a minute) - live updates came in bursts; and the selected lane had a standing slot of about 2 s between
the lanes' answer and the graph's live tail, its strip plain there.

- **F-B.** An answer's last seconds were not in the store yet when it was asked. The answer keeps `fin` (the time asked
  less `BH_LT_LAG`, 3 s). The selected lane's row and the strip's colour (`bhBcSelAt`) take the graph's rows and the live
  tail from `fin` on, not from the answer's end.
- **F-A.** `bhLnTailAsk` (a 250 ms tick) asks only the TAIL in LIVE: from the first column the page does not have final
  (the answer's or the tail's `fin`) to the present. It asks at most every `bhLnTailEvery()` - clamp(span / 40,
  `BH_LN_TAIL_MIN` 1 s, `BH_LN_TAIL` 5 s) since 2026-12-16 (30 s: 1 s, 2 min: 3 s, 200 s and wider 5 s), or one
  column of the lanes' answer when that is wider (a 24 h view: ~200 s; the stale rule's allowance follows it) - and
  never within that of a NEW view's question (`bhLnAsk` restarts its clock: `bhLn.tat`; `bhLnSameView`: the end or
  following the present, the span, the plot's width (the layout), the bearings asked with it (`pkQ`), Hide silence and its join gap, the graph's subject - a re-ask of the same view,
  Hide silence's ~30 s one in LIVE, neither restarts the clock nor drops the tail merged past its answer's end: that
  had a lane's newest columns ~9 s old), on a fixed grid of whole seconds: the
  store's row while the answer's columns are at most 3 s, else about the answer's column.
  - Form: a receiver with the axis gets one segment `S<a>_<b>_<n>:S:<n>`; an older one gets the uniform form, at least
    16 columns (begun earlier to have them).
  - `bhLnOnTail` merges the answer into `bhLn.tail`: the columns from its start replaced, the tail cut to the view.
  - Every lane row and the Earlier lane draw the tail over the answer (`bhLnTailImg`, on the axis with Hide silence).
  - The right end of a lane recording now: ONE "not known yet" look (the block's tint 0.55 at 0.85 over the hatch) from
    where the answer's columns stop being final (`fin`) to the present, drawn first; the answer's and the tail's columns
    past their `fin` with nothing heard yet are left clear over it (`bhLnPaint`'s `fin`) - a second not in the store yet
    was drawn "recorded, nothing heard" (a darker slot), a tail column past the block's end the plot's dark, and the
    fill from the tail's end on a third shade. The selected lane shows the lanes' columns only before `ta`; from there
    the graph's rows and the live tail alone, over the same fill.
  - The view is no longer asked again each minute while a tail follows the present. It is asked again when the view
    changes, when a segment list changes shape, or when the tail would pass `BH_LN_TAILMAX` columns (a tab hidden a
    long while).
  - Nothing is asked while the tab is hidden, the window is not shown, or in PAST.
- 804a3c4a has no lanes at all (no `BRG_HIST_LANES` in that binary), so there is nothing to follow there.
- **The line: every shown lane row within 7 s of the present in LIVE.** That is the 5 s cadence + the store's lag (about
  1 s) + one row. Measured on the fake receiver (1 s lag): max 5.8 s at a 600 s view and 6.6 s at 120 s. On a real
  kdtl_s with three NBFM VFOs (unselected lane): 5.7 s / 6.4 s on a quiet machine, 7.2 s under a load of about 18. The
  cadence stays 5 s (accepted): with Hide silence on and off, LIVE with recording on and keyed asks 1.22 / 1.57
  questions a second in total.

## Recordings (2026-12-18, bearing_recs.cpp; work order TL3_REC stage 2)

The bearing history and its audio cut into **recordings** a person names, shows, saves as one file and deletes.

**The model.** Every moment belongs to exactly one recording. *New recording* ends the present one and begins the
next at the **next whole second** (a second belongs to the recording its start is in; an audio packet likewise by its
start). What was recorded before the first press is the **first recording** (from the oldest data held; named by its
start). There is no Stop: the Recording switch only pauses (a gap inside the present recording). Recordings never
overlap. A deleted recording stays in the marks as a tombstone, so its neighbour's span never grows over it.

**The marks file** `bearing_recordings.json` (cwd-relative; `.gitignore`d with its set-aside copies):
`{"v":1,"store":"<the store's id>","next":N,"pending":{"op":"delete","v":2?,"id","a","b"}?,"recs":[{"id","name","t0" ms,"del"?,
"saved"?,"kb"?,"ke"?,"ka"?,"part"?,"delw"?}]}` (W7: `delw`, see "A Delete taken at any time" below; `kb` / `ke` / `ka`, round 4: the stores' writing positions when the mark was made - the
bearing store's chunk number and its renumbering count `meta k_renum`, the audio store's newest chunk id; round 5:
`"part":"<why>"` on a recording whose delete stopped part way, the pending entry's `"v":2` - written by this program,
whose delete leaves a mark in the store when it begins removing; a pending entry without it, an older program's, is
taken as begun). Written
as `bearing_recordings.json.tmp`, fflush + fsync, `fs_replace`, `fs_fsync_dir(".")` - **before** the command is
acknowledged, so a mark the page was told about survives a crash. A file of another store (its id differs) is set
aside as `bearing_recordings.<id>.json`; one that does not parse as `bearing_recordings.json.bad` (both start one
recording again). Round 4 (V5) reads it defensively - a mark is taken only if its id is a whole number 1 .. 2^53 not
seen before and its start a whole second between 2000 and 2100 (0 only for the first), later than the mark before it;
anything else is left out with one log line (out of order, overlapping, equal, negative, absurd, fractional,
duplicate); positions that are not whole numbers >= 0 are "not known". More than 100,000 marks, or a file over 64 MB:
set aside as `.bad`. A `pending` delete is honoured only when every mark was taken and it names a listed recording that
has ended, with exactly that recording's bounds - else it is dropped with one log line. A file with marks left out or
its pending entry dropped is kept as `.bad` (what was read) and written again with what was taken. Tested with 12
files (`v5_marks_page.py`, a page connected after the start): before, 8 of the 11 that make no sense removed
recording 2's seconds (all of them, or 60 s of them for bounds a minute off) and one marked the present recording
deleted; now none removes anything, and the valid pending delete finishes at the start. A 4 MB `bearing_recordings.reserve` is kept beside it while the disk has room (8 MB + the stores' 100 MB
reserve): when the marks cannot be written (a full disk) it is removed and the write tried again once - a delete on a
full disk begins (V2); a change that still could not be written is tried again each second (brec's tick). `BRG_HIST_DELETE:-1` leaves one present recording starting at the next second (saved files stay).
A recording with nothing held any more (both limits deleted past its end - the store's or its archives' oldest
second, the audio's oldest) leaves the list by itself; one partly held says so (`bk` bearings kept from, `ak` audio
from).

**The wire** (additive; behind the status key `brg_hist.rec` - a page offers recordings only when it is there; an
older page ignores it; this page on an older receiver shows the old "Since" line and nothing else):

- status: `"rec":{"v":1,"ver":V,"n":count,"cur":{"id","name","t0","start"},"save":{"id","state","file","pct","bytes",
  "err"}?,"del":{"id","state","err","pct"?}?}` - small (sent with every status, ~1.4 s). `ver` moves with every change (seeded
  with the start time: a restart is a new version; also when what the recordings hold has been figured again); `t0` 0
  = the first recording (from the oldest data), `start` its held start (round 3); `n` the recordings the list holds
  (round 3: the present one and those with something held - the popover's "Recordings (n)").
- `BRG_REC_LIST` (answered to the asking page only, websocket_server.cpp): `{"brg_rec":{"ver","now","cur",
  "oldest_b","oldest_a","recs":[newest first, at most 500: {"id","name","t0","start","t1" (null: the present one),
  "present"?,"del_at" (ms: when it may be deleted),"bk"?,"ak"?,"saved"?,"saved_bytes"?,"deleting"?,"del_pct"?,"part"?,"del_stopped"?,"saving"?,
  "bb"?,"ab"?}],"more":n,"settle_s"}}` (round 4: `deleting` with `del_pct` while its delete runs or waits to go on;
  `settle_s` = `SETTLE_S`; round 5: a partly deleted recording - its delete stopped part way - `"part":true` and
  `del_stopped` (why, in a person's words: what is wrong and what to do); an older page shows `del_stopped` alone, as
  before; `saved` only while the file exists - checked at each list, so a zip deleted by the files list, by hand or
  before a restart is not named - and, round 5 N7, `saved_bytes` its size, -1 not known). The page asks when its
  Recordings dialog opens, when `ver` moves while it is open, and every 30 s. The popover's "Recordings (n)" takes the
  list's count while the list is as new as the status (`ver`), else the status' `n` - an acknowledgement's list comes
  up to ~1.4 s before the next status, and for that moment they disagreed (measured: 4-15 of ~78 samples at 50 ms
  after a New recording, 0.05-0.78 s; now 0).
  `bb` / `ab` (round 3): about how many bytes of bearings and of audio it holds - absent until figured:
  - figured on a thread of its own (`size_main`, niced as the save), never on the uWS loop, with the stores' own
    read-only connections: `bhist::span_bytes` (the store's `chunks` table - a row a minute or a MB of writing, its
    bytes - and this store's archive files from the status' listing, each in proportion to its overlap with the
    span) and `baud::span_bytes` (the chunks whose start is in the span, counted on the `chunks_t` index, times the
    store's used bytes per chunk; a stop flag ends it through SQLite's progress handler);
  - cached per recording for its key (the held starts of bearings and audio, its end): an ended recording is figured
    once, again only when its key moves (the limits trimmed it) or after a delete of data (`data_changed`: a
    frequency's history, the audio, a recording - figures made before then and for 30 s are made again); the present
    one again after `SIZE_EVERY_MS` = 60 s (10 s while it held nothing yet, as just after New recording) and 20 times
    the last job's time; a job starts only when the last one
    ended twenty times its own time ago (it reads at most 1/20 of the time). Measured on the user's store copy (40 MB
    + 167 MB, 60 k audio chunks): the count over all chunks ~8 ms (x86, warm).
  - an approximation: the audio's bytes are its share of chunks, not of bytes (chunks of one store differ little).
- `BRG_REC_NEW:<name>` (or bare), `BRG_REC_NAME:<id>:<name>`, `BRG_REC_DELETE:<id>`, `BRG_REC_SAVE:<id>`,
  `BRG_REC_SAVE_CANCEL`: through `ControlHandler::apply_command` (the page, the assistant - refused in Read only by
  its control tools, a script); `is_query_command` (not echoed, not persisted). A page's own command is answered
  on its socket with the list and `"ack":{"cmd","err"}` (the instant acknowledgement with the new list).
- `BRG_REC_DELQ:<id>` (to the asking page): `{"brg_rec_delq":{"id","ok","keep_rows_s","keep_mins_s","arch_s",
  "saved"?}}` - what a delete leaves in the archives (the confirm's words). Round 4 (V10): answered on brec's tick
  thread (`delq_async`), never on the uWS loop - it opens every archive file across the span. Measured on a store with
  30 archived days (a recording over all of them; x86, load 9-11): 6-11 ms on the loop before (under the order's 20 ms
  there, but a Pi 4 is several times slower), now the loop's longest gap around it 10-13 ms - its usual.
- Names: at most 60 characters, control characters (C0, DEL, C1) and broken UTF-8 dropped, spaces at the ends
  trimmed; the page shows them escaped. Empty = named by its start (the page prints it in its own time format).
- Refused in a debug playback: New and Delete. Delete refuses the present recording ("start a new recording
  first"). Until W7 (below) it also refused one being saved, a second delete while one runs or waits to go on
  ("another recording is being deleted - wait for it"; a partly deleted one holds nothing up, round 5), and a
  recording that ended less than `SETTLE_S` ago - since W7 such a Delete is taken and the recording waits to be
  deleted; the delete itself still begins only under these conditions. Round 4 (V9): `SETTLE_S` = max(`BEARING_LATE_S` 150 s, the
  audio's `baud::LATE_MAX_MS` 215 s) + 15 s = **230 s** (was 150 s, less than the audio's lateness): its last minute
  closes 62 s after the minute, its ID pieces 90 s after theirs; an audio chunk is written at most 1 s (its packets) +
  150 s (the timing's hold-back `HOLD_MAX_MS` 120 s, or a stretch's wait `SEG_IDLE_MS` 150 s, the longer) + 60 s
  (`PEND_MAX_MS`, waiting for its track) + 3 s (the queue) + 1 s (the commit) after its start - static_asserts in
  bearing_audio.cpp keep the sum. Tested with a TEST-only hook holding every chunk 215 s (`v9_hold.py`): the delete is
  refused at 150 s, the span's last 65 s of audio (195 chunks) is written between 150 s and 230 s, and after the
  delete at 232 s nothing of the span is left; the round-3 tip deleted it at 150 s and those 195 chunks stayed. The list's `del_at` says when (W7: when a waiting delete can begin; before W7 the page's button was disabled with the time left).

**Delete** (one write path, `bhist::delete_span`; round 4: **in steps**). The rule: a delete either finishes, or stays
visibly pending and is finished later, or is refused before anything is removed - and it never holds the always-on
writers. The job runs on the archive thread (never during a rotation) and hands the worker one step at a time
(`on_worker`): each step is one transaction of at most `DEL_STEP_MS` = 100 ms of work (rows read `DEL_BATCH` = 250 at
a time, the time looked at after each row deleted; then it commits), and the worker serves its frames, its flushes and the pages' questions between steps;
another program's lock is waited for 100 ms at most (`DelBusy`), not the worker's 2 s. Every step is complete when it
commits and does nothing twice when done again, so a delete cut off anywhere (a stop, `kill -9`, a failure) is done
again **from its start** and goes on from what the stores hold.
The steps (round 5 order: **every check that can say no comes before the first removal**):
1. The marks get `pending` (persisted, `"v":2`) first. Not writable: refused, nothing removed (after the reserve,
   above) - except for a partly deleted recording, whose `"part"` (or the pending entry it had) already marks it: it
   goes on (a full disk is when that matters most).
2. The checks - nothing removed yet, so a no here is **refused** on any run:
   - the store's own mark of a begun delete (`meta del_begun_<a>_<b>`, written in step 3) read: a run that finds it
     (or a recording marked partly deleted, or an older program's pending entry) is a run that goes on - it can no
     longer be refused;
   - (V6) the clock: the span is refused when it holds data written after its end mark: a bearing `chunks` row
     numbered after the mark's `kb` whose seconds lie in [a, b - `SETTLE_S`), or an audio chunk with an id after the
     mark's `ka` and its start there (CLOCK_WORDS: "the clock was set back over this recording: its time also holds
     newer data, which a delete would take too - it is kept" - a Pi without a clock chip restarting behind its last
     data). Late rows of the recording itself (written after the mark, within `SETTLE_S` of its end) are not counted;
     marks without positions (older files, the first recording's implicit start) and a renumbered store (`ke`
     differs) are not checked. Old data at new positions is never taken for newer (round 5, N3, below);
   - every archive file the span overlaps opened for writing and tried (`File::drop_check`: what `drop_span` would
     remove counted; a read-only file, or one whose write lock cannot be had - `BEGIN IMMEDIATE` and a no-op write,
     rolled back): "the archive file <name> cannot be changed (read-only) - make it writable, then Delete", "... is
     being copied by a download - Delete again when it has ended", "... cannot be changed (<why>) - make it and the
     archive folder writable, then Delete";
   - the audio store writable (`baud::store_writable`: a read-write open, not read-only): "the audio store (...)
     cannot be written - make it and its folder writable, then Delete";
   - the seconds the archives keep of the minutes across the span's edges read (for step 4 - a block across an edge
     is never removed). (round 6, F2) An archive that cannot be read here refuses ("an archive file holding the minute
     across its edge at <utc> could not be read - make the archive folder's files readable, then Delete"): before,
     the minute was made from the store's seconds only - N5a's split minute with 2026-12-17_2.bha unreadable fell from
     60 to 4 seconds, and a later Delete could not bring them back; now refused, the minute unchanged (60), and after
     `chmod 644` + Delete 55 (`r6/t/f2.sh`). A file that becomes unreadable after the checks: the step reads only
     what was read here.
   - (round 6, F1) **every** archive file of the store readable - not only those the span overlaps: step 7 counts the
     IDs over all of them. The folder listed to its end, no file of this store that was readable before and is not now
     (`store_files_q`'s `miss`), each opened read-only with its ID blocks listed: "the archive file <name> cannot be
     read (<why>) - make it readable (or put it back), then Delete" (or "the archive folder (...) could not be read to
     its end ..."). Before: a file not readable was simply not counted - the IDs heard only in it were removed from the
     directory and the others' counts and times cut, the delete said "done", and nothing put it right afterwards
     (AZ, R2 = 12-16 18:51 .. 12-17 00:00 deleted with 2026-12-17_2.bha unreadable, a file R2 does not overlap: 97
     entries gone against the same delete with every file readable, and against a directory rebuilt from nothing;
     now refused, the directory untouched, and after `chmod 644` + Delete 0 differences - `r6/t/f1.sh`);
3. The store's mark `del_begun_<a>_<b>` written (one transaction - it also proves the store writable: a no is a
   refusal). From here on a failure leaves the recording **partly deleted**; the mark is taken back only by a done
   delete (or a refused run that wrote it).
4. The store, from the span's start: `secs`, `recs`, the `mins` wholly inside, `DEL_BATCH` rows a statement (keys
   read, then deleted by key - no `RETURNING`: SQLite 3.34 on bullseye). Then the minutes across an edge **made
   again** from the seconds they keep - the store's and (round 5, N5) the archives' (a minute the rotation split:
   its first seconds archived, the rest and its row in the store) - in one step; done again it writes the same rows:
   the frames kept / the old row's frames is then 1 - the histogram from their lobes x confidence x frames, an
   approximation (per-frame weights are not stored per second; the other bearing frames' histograms scaled by the
   frames kept). Then the IDs' pieces of [a - 59, b) by the cursor (t, track, k) on `idp_key`: one wholly inside goes,
   one across an edge keeps the points outside; the points each (track, ID) lost are added to
   `del_ids(track, tid, a, b, n)` in the same transaction. Then the lanes' runs cut at the edges (a run across both:
   two rows, the part after keeps the id an open run writes under).
5. The audio, on its store's thread (`Writer::delete_span_step`), steps of 100 ms / 100 chunks with the writer's own
   work (the live chunks, their commit) between them: chunks wholly inside go from the span's start; the step that
   finds none left cuts the chunks across the edges (a chunk across the start keeps its packets before it, one across
   the end its packets from it - a run start, `FLAG_MOVED` -, one across both becomes two rows). A failure's cause is
   read before the ROLLBACK. Not now (a playback's sandbox, the store not open yet, the module stopping): asked again
   - "done" only when the audio store says it is.
6. The archives, a file at a time: the IDs of the ID blocks it will drop noted into `del_ids` first (their points
   counted per ID - `del_note_ids`; done again after a cut it finds the blocks gone and notes nothing twice), then
   `File::drop_span` removes the **whole blocks** inside the span (rows, minutes, ID pieces) and fixes the segments'
   counts / spans as `drop_tracks` does; a file left empty is removed. A block across an edge stays whole - so archived
   rows of the recording up to a block (an hour of seconds per track) stay at its edges, and the **minutes' blocks
   hold a day**: an archived recording's per-minute overview stays unless the day is wholly inside it. The confirm
   says both (`span_edges`) and that a saved zip is NOT deleted with it.
7. The **IDs' directory** (round 5, N2), per track in `del_ids`: ONE read on the job's own read-only connection, in
   one read transaction - the `del_ids` rows grouped per ID, those IDs' `ids` rows, one pass over the track's pieces
   in the store and over its ID blocks in the archives (the reader's rule `Seen::ok`: a block the store still holds is
   counted once) - then short worker transactions (500 entries): an ID with nothing left anywhere removed; otherwise
   its count = what it had - the points noted + what was written since the read (`max(0, live - snapshot)`), its
   first / last = the first / last point kept (those it had when nothing earlier / later is kept outside the span
   it lost); its `del_ids` rows removed with it. The directory then equals one rebuilt from nothing over what is kept.
   (round 6, F1) The read is whole or nothing: the folder not listed to its end, a file of the store not readable now
   (`miss`), or an ID block that cannot be read or decoded - the track's directory is **not** written, the step fails
   with what to do, the recording is partly deleted and retried as the others (a file made unreadable by a TEST hook
   right after the first "archive IDs" step: partly deleted, the directory as before the delete; readable again +
   Delete: done, 0 differences against a rebuild - before: "done" with 97 entries gone for good).
   Before round 5 the archives' pieces were not counted: an ID heard only in the archived part of a recording stayed
   listed with its old count and times.
8. The earlier frequencies' list (`tracks`) figured again from what the store and the archives hold
   (`store_scan`, read off the worker) - not from the run's memory of the tracks it touched, so a run that goes on
   after a stop drops a track the stopped run emptied (round 5, N4).
9. The mark `del_begun_<a>_<b>` taken back; the freed pages given back 1,000 a step; the stats.

**A disk too full to record** (less than the audio's 100 MiB reserve free, round 4 V2): both stores delete in small
steps - one batch each (250 rows, 100 audio chunks, 50 directory entries), and after each 256 freed pages given back
(`incremental_vacuum`) and a passive checkpoint, so the next step writes over the WAL instead of after it: the delete
needs little more room than the WAL already has and frees room as it goes. Tested on a really full file system (a
320 MB tmpfs in an unprivileged user + mount namespace, `unshare -Urm`, filled to 0 bytes free, the user's store copy
in it): before - refused ("the recordings' file could not be written"), nothing freed; after - the reserve gives its
room to the marks, the 9 h recording deleted in 0.6 s, 95 MB free afterwards. With the free-bytes test hook at 50 MB:
deleted both before and after, the audio store 167 -> 167 MB before (nothing given back), 167 -> 75 MB after.
Round 5 (N5, `fullfs_rd.sh`): the same, with a page replaying the recording's audio meanwhile (`/bearing_audio`
windows one after another, ~19-21 k answers, 1.0-2.2 GB read, a timeline question every 0.2 s, all answered): done in
1.0 s, 95 MB free afterwards (the WALs grew from 1.1 + 0.4 MB to 11.9 + 2.2 MB). A reader that holds one snapshot of
both stores for 30 s meanwhile (a long read, as a slow export's) pins the WAL: the delete stops part way ("the disk
is full - free some room, then Delete"), 0 bytes free; once the reader has let go, Delete - also on a disk filled to
its last block again (the marks file then not writable: a partly deleted recording goes on without it) - finishes
it in 1.0 s and 100 MB are free. The round-4 tip ended both the same way (it kept the pending entry).

The end (`SpanEnd`): **done** - the recording is marked deleted (the tombstone) and `pending` removed, only now;
**refused** (nothing of it was removed, on any run: a lock at the first step, a check of step 2, the marks not
writable) - it stays as it was, `pending` removed, the reason in a person's words (`db_words`: locked, "the disk is
full - free some room, then Delete", an I/O error, read-only with what to do, damaged); **failed** part way - the
recording is marked **partly deleted** (`"part":"<why>"` in the marks, `pending` removed) and **holds nothing up**
(round 5, N1: before, a stopped delete was the only pending one and refused every other delete and its own Save until it
finished): the other recordings are shown, saved, renamed and deleted as usual, New
recording works. Its row says "**Partly deleted**: <why>. What is shown or saved of it is what is left; Delete goes
on with it (and the receiver tries again at each start)." - Show, Save and Rename stay on (its Save writes what is
left); Delete (and once each start, when no other delete runs or waits and the recording is not being saved) go on
with it; a run that goes on from the start can no longer be refused; **stopped** (the program stops) - `pending`
stays and the next start goes on. A start goes on by itself: brec's tick thread (every second until `brec::stop`)
reads the marks as soon as the store is open and begins a pending delete - no page needed (V3); a stop mid-delete
returns at the next step (on_worker polls the stop every 200 ms; the directory's read ends through SQLite's progress
handler). The page shows "Deleting... N %" (the status' `del.pct`) in the row meanwhile; a question about the
recording's time between steps may see it partly deleted - never anything outside it.

**Old data at new positions** (round 5, N3): the clock check takes data stored after a mark for data written after
it, so every writer that puts OLD time at a NEW position must say so. Audited: `recover()` (a damaged store's rows
copied into a new one) bumps `k_renum`; `ids_stranded` (the ID pieces an older program left, moved into new chunks
at a start) now bumps `k_renum` too, in the same transaction (before: a recording's delete was refused as "the clock
was set back"); the store's format conversion runs once before any mark has positions; the worker's joined pieces
and late rewrites stay within `SETTLE_S` of their time (not counted); the audio store's cuts - the part of an older
chunk a newer one overlaps, the tail a recording's delete leaves of a chunk across its end - are inserted under new
ids with `FLAG_MOVED` (2), which `span_newer` leaves out (the flag never reaches the wire: the readers set the run
start themselves); there is no import into either store.

Measured (x86, load 14-17, `v1_measure.py` - from the reviewer's e3_stall / e6_audio_loss: a timeline question every
0.2 s, live audio on the fake heimdall's continuous carrier): 1 day seeded (3,000 IDs, a 12 h recording, 720 pieces,
1,397 IDs in it): 31.3 s without an answer before -> 0.8 s for the whole delete, the longest gap 0.34 s; 7 days (21,000
IDs, a 72 h recording, 4,323 pieces): 89 s without an answer, 26 audio chunks dropped (a 25.5 s gap on the carrier)
before -> 5.4-6.1 s for the whole delete, the longest gap 0.32-0.44 s, 0 dropped, 0 bearing seconds missing; the
user's store copy (a 9 h recording, 32 k audio chunks): 0.94 s, the longest worker step 154 ms, the audio's 187 ms.
The longest worker step over these runs 155-162 ms (the rows' step); over every delete of the kill runs below 191 ms
(one resumed right at a start, before the time was looked at after each row, took 758 ms).

Tested (round 5, x86, load 1.2-2.0; each with the round-4 tip fc23f8eb first - `r5/t/`):
- (N1) Wedged before: a pending delete whose resumed run met the clock check; an archive file read-only (chmod 444) -
  each stopped part way, then refused every other Delete ("deleting another recording stopped part way - delete that
  one first") and its own Save, and a read-only archive half-removed another file's blocks first (13 -> 7 blocks).
  Now: refused with nothing removed (the span's bytes hashed equal), the other recordings deleted and saved. A real
  half delete (a TEST hook ending the program after the second archive file, the next file made read-only, a restart):
  partly deleted, its row says which file and what to do; meanwhile 3 other recordings deleted (0.5 s each), 2 saved,
  it renamed and saved, New recording; a restart tries it again (still partly deleted); the file made writable, Delete
  finishes it and the IDs' directory equals the rebuilt one (0 differences; the round-4 tip: 1,442).
- (N2) Deleting an archived recording (AZ: 1 day of ADS-B, 3,000 IDs, the recording wholly in 2 of 3 archive
  files): the directory against one rebuilt from nothing over what is kept - 1,442 differences before (1,253 IDs
  listed with nothing left, 189 counts, 93 first, 96 last; 249 IDs heard only in the recording still answered), 0
  after; the delete 0.34 -> 0.39 s. The stage-2 property test on AZ (`t_spandel.py`, 300 questions, IDQ's
  directory, every form across the archives' edges compared with before): 0 fails (before: 3 - answers at the
  archived edges, an accepted block-wise keep, reclassified as `edge_arch`).
- (N3) 100 ID pieces stranded in recording 4 for the next start, then Delete 4: refused ("the clock was set back")
  before, done after (`k_renum` 1).
- (N4) The program ended right after the rows step of a recording that empties a track, then a restart: the track
  stayed in the earlier frequencies' list before; now gone, the list equal to a fresh start's.
- (N5 a) A recording beginning 55 s into a minute the rotation split (51 of its seconds archived, 9 in the store):
  that minute kept 4 seconds before (its archived 51 lost from the per-minute overview), 55 now; the seconds' answer
  55 of 55 both.
- Stops at random points (`k5_kill.py`, SIGTERM / SIGKILL by turns, every other run a restart with no page, the
  directory rebuilt from nothing and compared after each restart): 30 runs (15 on AZ 0.05 - 0.6 s after Delete, 15 on
  the 7-day store 0.05 - 6 s) - 0 bad: 18 deleted before the stop, 12 stopped with the delete pending, none partly
  deleted; all 16 restarts finished it, the directory 0 differences each time; a SIGTERM stop 2.5 - 3.3 s. Then the
  property test on AZ and on the user's copy (300 questions each) 0 fails, and the journey from nothing (the
  dialog, Show, Save, the zip opened again, the saved file deleted, Delete) passes.

Tested (round 4, x86, load 7-17): a stop at a random point of the delete (`v3_kill.py`, SIGTERM / SIGKILL by turns, 0.05 -
6 s after Delete, every other run one restart with no page connected): 72 runs on the 7-day store and the user's copy -
never marked deleted with data left, never data gone while still listed, every restarted one finished from the start
(one run counted bad: the test's restart had not started a receiver - its port still taken -, the delete itself was
whole); a stop returned in 2.4 - 3.4 s. Another program holding either store's lock (`e1_lock_delete.py`): the bearing
store - refused, listed, Delete again deletes it; the audio store - stopped part way, pending kept, listed, Delete
again finishes it. The stage-2 property test after a stepped delete (`t_spandel.py`, 300 questions): 0 fails.

**Save as one file** (`BRG_REC_SAVE:<id>` - a job like the export's: one at a time with it, both refuse the other):
`doa_recordings/recording_<id>_<start UTC yyyymmdd-hhmmss>.zip` (the export's name rules; never a name or path from
the page; `_2`.. when taken). Written as `<name>.brec.tmp`, fsync, `fs_replace`; a stale `.brec.tmp` / `bhr-*.tmp` is
removed at the start (and the `-wal` / `-shm` / `-journal` of a `bhx-*.tmp` whose file is gone); the files' list
hides `.tmp` - never a half file listed. Contents:
- `bearings.sqlite` - the DoA log of the span (the export's stream job, `Span::whole`: no replay cap), deflate level 1
  (raw deflate, zlib - already linked). An empty span: an empty DoA log of the same schema.
- `audio/track<T>_<MHz>MHz[_D<v>[+<v>]]_<UTC of its first packet>Z.opus` (round 4, V4: unique by construction - the
  track and its first second - and true: the track's own frequency, the decimators the lanes put it on; the writer
  refuses a second entry of one name) - one Ogg Opus per track and at most `OGG_PART_MS` = 6 h of the span each (the
  windows that hold its audio found through the store's `chunks_track` index - `baud::held_windows`, V7: never a walk
  of the calendar from a stray old row), built by the Ogg builder (`ogg_open` / `ogg_next`, `Fetch::by_start`: each packet goes with the
  recording its start is in - a chunk across an end is cut at a packet, as the delete cuts it -, so two files or two
  recordings never share a packet and the manifest's runs match `BRG_AUD_Q` of the span within a packet), stored.
- (round 4, V7) The first recording (its mark the implicit "oldest held"): a time stamp before 2020-01-01 is a clock
  that was not set - its shown start (the list, the status), its zip's name and `held_from` come from the first data at
  or after it (`bhist::first_s_from`, `baud::first_ms_from`: indexed MIN reads; the list's read again at most once a
  minute and only when the oldest held is such a stamp). The stray rows stay in it (the bearings' file holds them).
- (round 4, V8) `BRG_REC_SAVE` after `brec::stop` is refused (no thread nobody joins); the Ogg builder's busy retry
  (300 x 100 ms) ends at a cancel or a stop.
- `manifest.json` - format, name, id, t0 / t1, held_from, saved, `present` (the present recording: t1 is the moment
  saved, and the audio's last seconds still being written are not in it), the bearings' rows, the decimators (vfo, freq), and
  per Ogg its track, frequency, decimators (round 4), audio_ms, bytes and its runs `[utc ms of a run's first packet, its granule at 48 kHz]`
  (a run starts after a pause). No token, no settings, nothing secret. (round 6, F3) Saved from a partly deleted
  recording: `"partly_deleted":true,"partly_deleted_why":"<the reason it stopped>"` (additive - a reader that does
  not know them ignores them); the page's note on opening such a zip says "<file> was saved from a partly deleted
  recording (<why>): it holds what was left of it." (the manifest is now read with or without audio).
- zip64 where a size or offset needs it (an entry from ~4 GiB - 64 MiB, an offset past 4 GiB, the directory);
  `KRAKEN_REC_ZIP64=1` (a test switch, read at each save) writes every zip64 field at any size.
Each Ogg is planned once for its size and runs (the free-space check, the manifest) and let go, then planned again
when its turn comes - that plan is the file's (the present recording's last file has the seconds stored since; a
file the size limit took meanwhile is left out of the zip and the manifest): one plan in memory at a time (~40 bytes a stored second; all of them at once held ~100 MB more for 700 h of audio). Measured 2026-12-18 (x86
dev machine, load 13-20, recording on): the user's store copy (40 MB + 167 MB) 5.6 s, a 119 MB zip; a synthetic
468 MB + 503 MB store 18 s, 428 MB; a synthetic 40 MB + 7 GB store 65 s, a 4.7 GB zip (zip64 for real) - RSS +18 MB,
the temp space about the zip's size (the bearings' temporary file is there too only while it is copied in).
The thread is niced (Linux: `setpriority` on its own thread id, nice 10; the archive thread is NOT niced - the order
assumed it was; elsewhere it runs at normal priority). Progress, Cancel and the result in `rec.save`. Free space:
the audio's planned bytes + the reserve (100 MB) before the bearings are read, then + the bearings' file, else
"not enough free disk space: N MB missing" (the command itself refuses only when even the reserve is missing - the
sizes are known after planning, a second or two into the job). The present recording can be saved: up to the
second the command arrives.

A saved file deleted from the receiver's files (`LOG_DELETE`) or by hand (seen at the next `LOG_LIST`): its
recording stops naming it (`brec::files_changed` clears `saved`, persists, moves `ver`). Large files (round 3):
`bearing_recs.cpp` defines `_FILE_OFFSET_BITS 64` before its first include on Linux and static_asserts a 64-bit
`off_t` - a 32-bit Linux build writes and copies past 2 GiB (fopen / fseeko become the 64-bit forms) without a
Makefile flag change; Windows uses `_fseeki64`. Not compiled for 32-bit here (no multilib on the dev machine). The IQ
recorder's files and the HTTP file serving are outside this file (not changed).

**Open again**: the page's *Open a recording file* (and a drop) takes a `.zip`: its central directory (zip64 too) read
with `File.slice`, `bearings.sqlite` inflated with `DecompressionStream('deflate-raw')` and opened as a `.sqlite` is
(silent); one line under the timeline (30 s) says how much audio the zip holds and where (`audio/`). Playing it in
step with the file's clock is stage 3. **A zip from a person's computer is untrusted** (round 3, `brcZipRead`): every
size and offset of the directory is checked against the file's length before a read (a read outside it is refused,
never a short read taken as data); the directory is read up to 16 MB, at most as many entries as it can hold; names
are only compared with `bearings.sqlite` / `manifest.json` / `audio/*.opus`, never used as a path; zip64 numbers past
`Number.MAX_SAFE_INTEGER`, an encrypted entry (flag bit 0, in the directory or the local header), a multi-disk zip
and a method other than stored / deflate are refused; an entry's local header must be where the directory says, with
the same method, and its data before the directory. `bearings.sqlite` is taken up to the page's limit for a log
(1 GB): its first 100 bytes are inflated and checked (the SQLite magic; page size x page count = the declared size
when the header vouches for its count) before a buffer of the declared size is taken, the inflate is stopped the
moment it would pass that size, a short one is refused, then its CRC-32 is checked. Round 5 (N6): a declared size
deflate cannot reach from its compressed size (more than 1032:1 + 1 kB) is refused before a byte is inflated, and
the buffer grows with what really comes out (1 MiB, doubling, at most the declared size) - never the declared size
up front: a 1 kB zip declaring 1 GB made the page ask for a 1,000 MB buffer before, 0.1 MB now (refused at once); a
1 MB zip declaring 1 GB that inflates to 1,000 bytes 1,000 MB before, 1 MB now (`t_zipheap.py`, the largest typed
array the page asked for; resident growth 2-5 MB in all four - Linux maps a fresh buffer lazily). The manifest is read up to 1 MB.
Every failure ends in the page's error line ("Could not read <file>: <why>"), the timeline usable. Tested with 23
malformed zips made by `mkbad.py` (lying sizes, an offset past the end, a 1 GB-of-zeros bomb honest and lying, a
truncated file, a directory entry without its local header, zip64 past a safe integer, encrypted, bzip2, multi-disk,
no bearings, path-like names): each ended within 0.2 s, no exception - except the worst case the limit lets in (1 GB
declared, an SQLite header vouching for 1 GB, zeros): inflated in full, 5.7 s, the JS heap ~2.2 GB until collected,
then "damaged (its checksum does not match)".

**The page** (round 3): the Recording popover (the gear) keeps the present recording - its name, and its start when
it has a name (unnamed, its name is its start) -, **New recording** and **Recordings (n)**. The list is the
**Recordings dialog** (`#brc-dlg`, the page's own dialog kind; also the window's "..." menu → *Recordings...*): New
recording and the count at its head, then one row per recording, the present one first and marked *recording now*,
then the newest: its name; from - to and how long (one way of writing times everywhere: the day and seconds -
`brcSpanText`); what it holds (about N of bearings and M of audio; "bearings kept from ..., audio from ..." when the
limits took part of it); its saved file; its actions in one line - *Show* (closes the list; the timeline on its span
in PAST, the playhead at its start; the present one: its start to now), *Save as one file* (its progress bar and
*Cancel saving* in its row while it runs), *Download* (round 5, N7: only while its saved file is in the receiver's
files - the list's `saved`; its title names the file and its size; the zip fetched in the page and saved from a
blob, as the files list's Download - `recFetchSave`, the self-signed certificate's reason; "Downloading..." while it
runs, one at a time, a failure said in the note - "Could not download <file>: it is no longer in the receiver's files
(HTTP 404)" - and the list asked again), *Rename*, *Delete*. The note that says a save ended ("Saved as <file> - in
the receiver's files") offers the same Download for 60 s (taken away when a newer list no longer names the file).
Tested by clicks (`t_n7.py`, headless Chromium downloading into a scratch folder): Save as one file, the row's
Download and the note's - the bytes equal the file on the receiver's disk; the row's actions on one line at 1600 and
1366 px, on two lines under the row's text at 390 px; the zip deleted by hand - the Download clicked before the list
knew said the 404 in the note, then no Download offered; saved again and deleted by the files list's Delete - no
Download offered. A disabled action says why in its title: Delete of the
present one ("it is still being recorded - begin a new recording first"), of one that ended less than 230 s ago (the
receiver is still writing its last minute of bearings, the IDs' pieces and its audio - the seconds left, counted
down each second), Save while another is saved. The list is the dialog's one scroller (its head stays); at phone
width the dialog fills the screen and a row's actions wrap under it. Esc or the x closes it (Esc of a prompt over it
is the prompt's). Words: "recording", never store / span / mark.

### A Delete taken at any time (W7, 2026-12-18)

**What the user met** (live, 19:23): New recording twice, then Recordings to delete the earlier ones - "I cannot
delete any previous recordings, it's all greyed out. Why?" Both were inside the 230 s after their end in which the page
disabled Delete and the receiver refused it; the present one's Delete is always disabled; the reason was only in the
disabled button's tooltip. The wait is right (the stores write late, above); making the user wait and come back was not.

**The receiver** (`bearing_recs.cpp`). `BRG_REC_DELETE:<id>` of an ended recording is taken at any time. When it cannot
begin now - not settled (`SETTLE_S`), its save runs, another delete runs or waits to go on, or an earlier marked one
is due first - the recording is marked **to be deleted**: `"delw":<ms asked>` on its mark, written durably before the
answer (a stop or a kill finds it). brec's tick (each second) begins a marked one once it is **due** (settled, not
being saved; no delete running or waiting, no playback): one at a time, the oldest first, with no page open, also
after a restart. It begins through the door a Delete pressed then takes - `begin_now_locked`, cmd_delete's former
body unchanged (the pending entry written first, in the same write that takes the mark off; a partly deleted one goes
on without it), then `begin_delete_locked(false)`; nothing in `begin_delete_locked` or behind it changed. The one
addition in the delete's callback: a refused delete (the begin's checks) leaves its reason in the row (`del_why`,
memory only, until the next Delete / Keep it of that recording or the program's end). A marks file that cannot be
written at the due moment: nothing deleted, the mark off (the file written again each second), `del_why` says so.
`BRG_REC_DELETE_CANCEL:<id>` takes the mark back ("Keep it"); refused once the delete has begun ("It is already being deleted."); on a full disk the mark is off in memory at once
(this run never deletes it; the file is written again each second) and the answer says so ("Kept, but the recordings
file could not be written - is the disk full?"). The present recording stays refused; a debug playback still refuses
Delete. A partly deleted recording that is marked is begun by the marked path (the start's retry skips it).
Reading the file: `delw` is taken on an ended, not deleted mark; as the pending entry, every mark is taken off when
the file's marks do not all make sense (a mark left out widens its neighbour's span), and on the present recording or
the one a pending entry names.

**The wire** (additive): the status' `rec` and the list carry `"dw":n` (how many wait; its presence: this receiver
takes a Delete at any time - the page offers the new behaviour only then); a waiting row `"del_wait":<ms asked>`,
`"del_after":<id>` (behind that recording's delete - running or waiting to go on), `"del_hold":"save" | "playback"`
(what else it waits for), and `del_at` as before (when it can begin); a refused one `"del_why"`. `ver` moves with
every mark and Keep it. An older page ignores them (and keeps its own wait); an **older program** (59a8edfc) reading a
file with `delw` ignores the member - not set aside, every recording listed, nothing deleted (test h).

**The page.** Delete on every ended recording. The confirm (the existing preview, `BRG_REC_DELQ` - answered at any
time) adds, when it will not begin at once, "Deletes itself in about 4 min." (", after <name>" behind a running
delete or "its save"); the acknowledgement says the same in the message line ("C: Deletes itself in about 3 min.";
Keep it: "Kept."). A waiting row: "Deletes in 3:42" (counting each second, written into its span after the rows so the
row's HTML - and a focused or hovered button - stays put; ", after <name>" / "Deletes after its save" / "Deletes in a
moment") and **Keep it** (tooltip "Cancel the delete.") in Delete's place. A refused one: "Not deleted: <why>" (the
receiver's reason). **No dead grey buttons in the dialog**: a row's button that cannot act (the present recording's
Delete - "Being recorded now. Start a new recording to delete it."; Save while another save runs; Show / Save / Rename
of a row being deleted; Download while another file downloads) is `aria-disabled="true"` with the disabled look and
takes the pointer: its tooltip on hover, and a click or Enter says the reason in the dialog's message line (`brcNo` ->
`brcSay`) and sends nothing. A focused row button keeps the focus when the rows are written again (the present row's
length changes each second in its first minute - before, a focused button was replaced and Enter did nothing). On an
older receiver (no `dw`) the settle wait stays as before, shown the same aria-disabled way. The words follow the
user's rule of 2026-12-18 (UI text short: a tooltip one sentence, a row note a few words with the number first, no
mechanism in UI text); the dialog's older strings are left to their own rewrite. The receiver's two new answers:
"It is already being deleted." (Keep it after the delete began) and "Kept, but the recordings file could not be
written - is the disk full?".

**Tests** (va's scratch `t/`, `e2e/`, `i/`; a - f on a clean build of the tip; ports 29600-29604; the fake heimdall's
programme scene for a - c and g, copies of the user's store `um/ustore` and round 6's `AZ` snapshot for d - f, h, i):
before (59a8edfc) -> after.
- a (`t_abc.py`): Delete 5 s after New recording - before refused ("it ended less than 230 s ago ... 225 s from now"),
  the page's button disabled; now accepted (`ack.err` ""), the row `del_wait` with `del_at` = end + 230 s, `dw` 2, the
  marks file holding `delw` when the answer came; the socket closed, the stores read read-only: deleted 230.9 s and
  230.6 s after each end with no page or socket, their seconds / ID rows / audio chunks 0, the first recording's
  seconds, ID rows and wholly-inside audio chunks equal (count + hash; the one chunk across its end is cut by the
  next recording's delete - `delete_span_step`, by design), every second and chunk the present recording held before
  still there and equal (564 seconds, 339 chunks). Raw: 18 of 19 - the one "fail" is the present recording's first
  30 s holding 3 audio chunks MORE after than at the snapshot (47 -> 50: audio written late, up to 215 s, after it was
  taken; nothing of it missing). (My first version hashed the edge chunk and snapped too early: 3 "fails", the test's.)
- b: two waiting at once (the user's case), both deleted, the older first (its log line 30 s before the other's).
- c: Keep it while waiting -> the mark off the file, the row as before, nothing deleted (hashes equal); Delete again
  waits again; Keep it again. Keep it of one not waiting: "" (nothing to do).
- d (`t_d.py`, the user store's copy, X = 44,017 seconds / 42,012 chunks; raw 6 of 7 each, the 7th the R edge chunk): SIGTERM while waiting -> after the start
  with no page, deleted 68-73 s later (231-232 s after its end); SIGKILL while waiting -> the same (232 s); R before it
  equal but for the one chunk across its end, which the delete cuts (9,963 others: equal hash with the untouched
  source store). kill -9 just after the delete began (`um/e2e/t_kill_del.py`, 10 runs): 10 done, 9 of them resumed
  from the pending entry, 0 half, both stores `integrity_check` ok - as before.
- e (`t_e.py`, round 6's F1 setup: `AZ`, 2026-12-17_2.bha chmod 000 while R4 waits): at its due moment refused
  ("an archive file holding the minute across its edge ... could not be read - make the archive folder's files
  readable, then Delete"), the row `del_why`, the mark off, no pending entry, the stores and every archive file's
  blocks equal; readable again, Delete -> begun at once (settled), done in 0.6 s, R4's rows and audio gone.
- f (`t_f.py`): Delete and Save of R (the user store, a 104 MB zip in ~1.5 s) 0.7 s before its due moment -> the row
  said `del_hold: save` while the save ran past it, the delete began 0.35 s after the save ended, done; the zip whole
  (CRCs, 51,917 bearing rows = the manifest's, 15 audio files).
- g (`t_g.py`, headless Chromium from nothing, 19 of 19): New recording twice, Delete on both earlier ones confirmed
  2.7 s after opening the list ("Deletes itself in about 4 min." / "3 min."), the rows "Deletes in 3:44" -> 3:42
  (counting), Keep it in Delete's place, every row button inside the screen at 390 px; the present row's Delete
  `aria-disabled`, clicked and by Enter: "Being recorded now. Start a new recording to delete it." in the message line,
  0 sends; Save while another save runs: its reason, 0 sends; reloaded: both still wait; both gone after the settle
  time with no BRG_REC_DELETE from the page; no page error. Before: every Delete of the two greyed out (`disabled`).
- h (`t_h.py`): the new program on the user's kind of file (first recording `t0` 0 with a `saved` name, two more) - all
  listed, nothing set aside, a Delete waits and the file keeps the saved name; the older program (59a8edfc built with
  the test ports) on that file: no `.bad`, no "set aside" / "did not make sense" line, all three listed, past the due
  time nothing deleted, the file left as it was; the new program again: deleted 1 s after its start.
- i: round 6's `f1.sh` ("check") and `f2.sh` unchanged but for the run folder and the port: refused with nothing
  removed (the IDs' directory equal to before, the minute answer and the seconds unchanged), then deleted (the directory
  equal to the reference and to one rebuilt from nothing; the split minute keeps its 55 seconds) - as round 6 had it.
  Not run: `f1.sh step` (it needs the round-6 TEST hook build).
- The orchestrator's journeys on the programme / FM scenes (fresh stacks, real clicks): `t_journey_m1` 41 of 41,
  `t_acc_fm` 46 of 46, `t_wavegap` longest 0.01 s (the reference 0.32 s; one earlier run of the tip 2.61 s once, at
  "close D2" - not again in the next run, nothing of it near the Recordings code); `t_rec` 44 of 44 on 59a8edfc -> 38
  of 44 on the tip, 41 of 44 with its delete-end wait raised from 60 s to 300 s: the 3 left are its old expectations
  (the present row's and the just-ended row's Delete `disabled`, Delete "becomes available by itself" 150-300 s after
  the end) - now the Delete is taken at once (the present row's `aria-disabled` with its reason, test g); its delete
  ended 210.8 s after the confirm (20 s after the end: at the settle), the row gone, the stores without it.

## One recording at a time (2026-12-18, page only; work order W7-SCOPE)

**What.** Carl: "When I start a new recording, it should clear the displayed bearing history." The Bearings window
shows ONE recording: the present one from its start (after *New recording* an empty timeline that fills from the
start), an earlier one picked by *Recordings → Show* (its start to its end), or - the dialog's **Show all** - every
recording held as one timeline, as before recordings. Nothing is deleted; the receiver, the stores, the wire, the Map
(heat map, data points), the DoA windows and a file's replay are unchanged. The first recording (`t0` 0: from the
oldest data) and an older receiver (no status `rec`) show everything - every caller's old formula.

**One function.** `bhScope()` → `[a, b]` s (`-Infinity` / `Infinity` where open): `bhUi.sc === 'all'` (persisted with
`scId`, the present recording's id when chosen) or no `rec` → open; `bhScp.rec` (Show, not persisted) → its span;
else `[cur.t0, ∞)` when `cur.t0 > 0`. `bhScopeKey()` is `''` for the open span, so caches and questions keyed by it
stay as before there. Consumers: the view (`bhViewSet` via `bhScopeEnd`: never wholly before the start or after the
end; an earlier recording's view never follows the present), the clock (`bhClockSet` floors at the start;
`bhClkEnd` ends at an earlier recording's end - "End of this recording"), the subject's bounds (`bhNavBounds` →
`bhScopeBounds`: All, playing's end, Go), the grid (`bhGrid`: rows from the start / to the end - the histogram, its
side strip, the IDs' list and traces), Hide silence (`bhAxOf` lays out only the scope's part of the view - cache key
`sk`), the lanes (`bhLnHull` clipped, `bhLnBuild` blocks cut by `bhScopeBlocks`, its signature keyed; a closed
decimator's row only while it recorded something in the scope - `bhLnClosedHas`; an older receiver's earlier
frequencies likewise), the overview (`bhActKey` keyed, `bhActSync` asks `BRG_HIST_ACT` with the scope's `t0:t1` -
the receiver's explicit-span form; its left label the start's time), previous / next heard (`bhScopeNavOut`, a run
found across the edge clipped in `bhNavLand`), Go to a time (before / after: said, the playhead to the edge), the
pointer (`bhPos` clamps `p.t`, `p.out`: no moment asked, a press puts the playhead at the edge), ranges
(`bhSelAddMs` cut; `bhScopeSel` cuts Live's ranges on a change), the view's heat map / Replay / Export "Bearings
graph" / the audio download (`bhViewSpan()`), the IDs search (`find` results heard outside dropped), the audio
tooltip (`baWaveTip`), the caption and side text (from the start), and the draw (`bhScopeMask`: the plot, the rows
and their waveforms cleared - plain, not hatched - outside the scope after everything data-like is drawn and before
the pointer / pin / playhead; the start, and an earlier recording's end, a dashed line named once: "Recording began
19:23:38").

**Switching.** `bhScopeOnStatus` (from `bhOnStatus`) and `bhScopeOnList` (from `brcOnList`: a list after an
acknowledgement can name the new present recording before the next status): a new present id → the present
recording, LIVE, Show all off ("New recording began 19:23:38."); a reload after a new recording ends a kept Show all;
a recording shown no longer in a full list → the present one ("Recording X deleted: showing the present one.").
`bhScopeChanged` drops what belonged to the other span (histogram, IDs' list / traces, lanes' signature, Hide
silence's axis, a pin outside it), puts the view and clock inside, cuts the ranges and lets go a subject heard only
outside (a picked ID by its first / last, the filter or an earlier frequency, a closed decimator's selection - each
said in a few words), then asks again. The sign (`#bh-scp`, over the overview) shows while an earlier recording or
Show all is shown: "Showing: Test A · 18 Dec 19:22:00 - 19:23:38" with LIVE, "Showing: all recordings" with "Present
only". LIVE (`bhGoLive`) from an earlier recording returns to the present one.

**Limits.** A per-minute history (wide zooms read the minute table) can hold up to one minute that straddles the
start in its first row; the ruler keeps its labels in the empty part before the start; the view may hold empty time
before the start at a wide zoom (the playhead, a pointed moment and a selection cannot go there).

**Tests** (scratch, test ports 29700-29704, headless Chromium, the FM programme scene; before = 59a8edfc's page on the
same clean receiver build): New recording from a filled history (D2 closed 20 s before) - ink left of the start in
the graph + rows 89,176 px of 90,432 (still at 2.98 s) → 0 within 0.24 s; the closed row stays → gone; overview's left
label "18 Dec" → the start; at 30 s / 2 min / 1 h / 1 day zoom 68,870 / 78,242 / 55,019 / 53,592 px → 0 each docked
(maximised: 0 each), at 390 px 49,288 / 64,660 / 14,344 / 10,790 → 0; Hide silence on: 68,190 → 0 (the axis begins
at the start), the range, the filter of a frequency heard only before kept → let go, said; the walk (a click left of the start, arrows, previous heard, Home, wheel, Shift + wheel, a ruler drag, the
overview's left edge, Go to 10 min before): the playhead before the start → never; the view's heat map and Export
"Bearings graph" from 1 h before → from the start. Show (the earliest recording): only its span, its start and end
named, Play stops at its end, the walk stays in it; LIVE: cleared in < 0.01 s; Show all: kept over a reload; a new
recording from Show all, from a second page in PAST, from a plain WebSocket client: LIVE and cleared in 0.3 - 1.1 s;
the recording shown deleted by another client: back to the present one, said. Pixel-equal to 59a8edfc's graph (0 px
differ, 2 min and 1 h stopped views, the clock offset pinned): a store that never had New recording, Show all
(the sign kept out of the layout for the capture), an older receiver (6caff33d, no `rec`). Cost (a recording begun a
minute before, three decimators, load 7-8, three rounds alternating): `bhDrawHist` median per draw 59a8edfc → this
0.85 → 0.71 ms at LIVE 30 s, 0.62 → 0.83 ms at 2 min, 0.69 → 0.71 ms at 1 h, a zoom / pan step 1.17 → 1.13 ms - the
spread between rounds (0.49 - 0.98 ms) is larger than any difference; `bhScopeMask` 0.0045 ms, `bhScope` + key +
`bhGrid` 0.002 - 0.004 ms; frames in LIVE and during a wheel series all at 16.7 ms (p99 16.8), no long task either
page. `t_scope.py`,
`t_show.py`, `t_pix.py`, `perf_scope.py` in the job's scratch.

## The status after a command (2026-12-19; work order W9-NOW)

**What.** The Recording controls draw what the `brg_hist` status says, and the status went out only from `bh_timer`'s
1 Hz turn (a 200 ms tick, the status on every 5th when it changed): after a click a control showed the old state for
up to a second - the Audio switches, the Record switch, IDs, the size limits, the interval, the archives' limits,
Audio quality, New recording on a second page. Now the receiver sends the status right after a command that changes
it, and the page shows a setting on its way until that status comes.

**The receiver.** `ControlHandler::apply_command`, after a command is taken (not refused) and echoed (`sync_cmd`),
asks `bh_status_effect(command)`: 2 - its new state is true when the command returns; 1 - another thread makes it
true a moment later; 0 - nothing the status says. Both call `WebSocketServer::bh_status_after_command(now)`
(thread safe: an atomic and one `loop->defer` per loop turn, `bhn_run` on the loop). For 2 the status is published at
once (deferred after the echo: a page reads the echo, then what the command did), at most one every 100 ms
(`BHN_GAP_MS`): a burst sends the first at once and one more 100 ms after it, built when it goes (what the last
command left); `bh_timer` leaves a turn to that one-shot timer. For both, `bh_timer` looks every 200 ms instead of
every second for 3 s after the command (`BHN_FAST_MS`) and, as before, sends only what changed - what another thread
does goes out within 200 ms of being true. With no command nothing changes: the same 1 Hz turn, the same 5 s
keep-alive.

| Command | Its new state in the status | Sent |
|---|---|---|
| `BRG_HIST:`, `BRG_HIST_IDS:` | `on`, `ids.on`: set in the handler | at once |
| `BRG_HIST_MB:`, `BRG_ARCH_MB:`, `BRG_ARCH_DAYS:` | `mb`, `arch.mb` / `days` / `grace`: in the handler; what a lower limit deletes is the worker's, later (and after the grace) | at once; the deletion's bytes by the 200 ms look / 1 Hz |
| `BRG_AUD:` | `audio.on`: in the handler; `audio.rec` / `armed` when the audio thread next feeds | at once; the VFO lists by the 200 ms look |
| `BRG_AUD_MB:`, `BRG_AUD_KBPS:` | `audio.mb`, `audio.kbps`: in the handler (a lower limit's deletion: the writer's, later) | at once |
| `BRG_REC_NEW` / `_NAME:` / `_DELETE:` / `_DELETE_CANCEL:` / `_SAVE:` | `rec`: in the handler (its file written there; a delete marked or begun, a save `running`) | at once |
| `BRG_HIST_EXPORT:` | `export` `running` (or the refusal's `error`): in the handler | at once; its progress as before |
| `LOG_INTERVAL:`, `LOG_GATE:`, `LOG_GATE_M:` | `interval_ms`, `gate`: in the handler | at once |
| `LOG_START`, `LOG_STOP` | `log`: in the handler (`finishing` ends on the logger's thread) | at once |
| `LOCATION_SOURCE:`, `STATIC_LOCATION:`, `GPS_HEADING:` | `gate.why`, `hdg`: in the handler | at once |
| `BRG_AUD_DELETE` | `audio.bytes` / `oldest`: the audio writer's job | the 200 ms look: 97 - 131 ms after the command (3 runs) |
| `BRG_HIST_DELETE:` | `bytes`, `oldest`, `vfos`: the archive thread and the worker | the 200 ms look (178 ms, 1 run) |
| `BRG_ARCH_DELETE:`, `BRG_ARCH_EXPORT:` | `arch.last`, `arch.busy`: the archive thread | the 200 ms look |
| `BRG_HIST_EXPORT_CANCEL`, `BRG_REC_SAVE_CANCEL` | `export.state` / `rec.save`: the job's thread ends | the 200 ms look |

Not covered: the commands that change the VFOs (a retune, a new or deleted VFO: the status' `vfos`) - the 1 Hz turn,
as before.

**The page.** `drPend` (in the DoA Recording block): a setting made here (`drPendSet(key, value)` - the Record switch,
IDs, both Audio switches (one key, `BRG_AUD`), the size limits, the interval / data-point field and mode, the
archives' limits) is drawn instead of the status' value until the first `brg_hist` status after the receiver's echo
of this page's last such command (`drPendEcho` from `applySyncCmd` counts the echoes due; `drPendStatus` at the top
of `bhOnStatus` lets the setting go), or 3 s at most (a refused command is not echoed: the status' value again). A
status that left before the command was taken - an older receiver's 1 Hz one, or another page's - cannot flick the
control back, and quick repeated input counts every step. `baSetRec` / `baSetMb` no longer put the old value back on
a click. The Audio quality select keeps its own (`sel._want`, the value compared, 2026-12-18). New recording needed
nothing: the clicking page draws it from its own list's acknowledgement.

**Tests** (scratch, ports 30200-30204, the FM programme scene - three WBFM decimators, audio on, an empty store -,
two headless Chromium pages at 1600 x 1000: A clicks, B watches; from the input event to the control showing the new
value for good, 20 sets each, median / worst ms; before = da426c50's receiver and page; load average 4 - 6 on 16
cores):

| Control | before: A | before: B | after: A | after: B | flicks back on A |
|---|---|---|---|---|---|
| Audio switch, top line | 518 / 964 | 520 / 964 | 13 / 16 | 7 / 13 | 0 → 0 |
| Audio switch, popover | 546 / 985 | 545 / 985 | 15 / 16 | 9 / 13 | 0 → 0 |
| Record switch | 12 / 15 | 430 / 928 | 13 / 16 | 6 / 11 | 0 → 0 |
| Record's word (Recording / Off: the status) | 545 / 918 | 546 / 916 | 25 / 28 | 7 / 12 | 0 → 0 |
| IDs | 14 / 16 | 459 / 991 | 15 / 16 | 6 / 7 | 0 → 0 |
| Size limit (typed, Enter) | 12 / 14 | 518 / 898 | 13 / 14 | 6 / 11 | 0 → 0 |
| Data point every (typed) | 13 / 14 | 501 / 990 | 12 / 14 | 6 / 9 | 0 → 0 |
| Audio size limit (typed) | 555 / 998 | 555 / 998 | 13 / 14 | 7 / 11 | 0 → 0 |
| Archive limit (typed) | 12 / 14 | 548 / 995 | 13 / 14 | 5 / 8 | 0 → 0 |
| Archive days (typed) | 12 / 14 | 455 / 974 | 13 / 14 | 5 / 6 | 0 → 0 |
| Audio quality (arrow key) | 8 / 17 | 546 / 971 | 9 / 16 | 6 / 10 | 0 → 0 |
| New recording (name shown) | 29 / 37 | 489 / 1002 | 30 / 42 | 31 / 42 | 0 → 0 |

The status itself reached A 20 - 28 ms (median) after the input, at worst 56 ms. The same run with the dev PC loaded
by other jobs (load 15 - 35): after, A at worst 45 ms but the Record word (122 ms) and New recording (202 ms; 123
before), B at worst 188 ms; before, flicks back on A 1 (Record), 1 (Size limit), 1 (Data point), 3 (Audio size
limit) in 20 sets each.

On the receiver alone (a plain WSS client, no page): the status 0.4 - 0.6 ms after `BRG_AUD:0|1`. What another thread
makes true: `BRG_AUD_DELETE`'s smaller `audio.bytes` 254 - 931 ms → 97 - 131 ms after the command (3 each),
`BRG_HIST_DELETE:-1`'s 377 → 178 ms (1 each), `BRG_AUD:1`'s `armed` VFOs 211 ms after (its first status at 0 ms
says `on` with no VFO armed yet - true then). Idle (a WSS client, nothing sent, 2 x 60 s): recording 23, 22 → 22, 21
statuses a minute (they follow the store's changes); recording and audio off 11, 10 → 11, 11 (the 5 s keep-alive). A
burst of 20 `BRG_AUD_MB` in about 105 ms: 2 - 3 statuses in the following 3 s before (1.6 KB each) → 3 - 5 after, of
which the burst's own are the first at 1 ms, one at 101 ms and, when the last commands came after it, one at 201 ms
(about 4.8 KB instead of 20 x 1.6 KB).

Quick input (`t_quick.py`: five clicks 100 ms apart on each switch, five values typed with an Enter 100 ms apart in
each field): this page on this receiver 10 of 10 - one change a click on A, none after the last, A, B and the receiver
on the last value. The page before lost clicks on both Audio switches in every run (1 - 2 of 5 shown; its `baSetRec`
put the old state back) - with this receiver it showed 5 of 5 in 7 of 8 runs (3 of 5 once), a little after each
click (it waits for the status). Its Record and IDs switches took every click with the receiver before (4 runs);
with this one Record lost one in 1 of 4 runs, where the harness's clicks came 36 ms apart under load 18 - a status
made before a click can reach the page after it, and that page draws every status. An older receiver with this
page: 10 of 10 (da426c50's and 804a3c4a's, the one before `gate`: the old "Rows every" field) - A at once, B and the
status within a second as before.

The Bearings journeys at load 3 - 10 on this work: `t_audq` 11 of 11, `t_rec2` 52 of 52, `t_journey_m1` 41 of 41
(maximised 38 of 39, the same check fails before), `t_wavegap` longest 0.32 s. At load 20 - 50 they lose waveforms
and audio chunks on both builds: `t_wavegap` over 10 s in 7 of 7 runs with this page (5 with this receiver, 2 with
the one before), in 3 of 5 with the page before (2 of 3 with its receiver) - too few at a load that moved between 14
and 50 to tell the pages apart; open. Both receivers side by side
(two fake heimdalls, the same load), 120 s with a burst of 14 Bearings commands every 10 s: no audio chunk dropped
on either, the same chunks stored. Scripts `t_now.py`, `t_quick.py`, `idle.py`, `idle_off.py`, `burst.py`,
`delayed.py`, `dbg4.py`, `dbg5.py`, `twin.py` in the job's scratch (`w9n/e2e`).

## The lobe per ID (2026-12-20)

**What.** Since 2026-12-05 the store kept per ID and second a bearing, a confidence and a count - no lobe: an ID's
moment was drawn as its bearing line. Now it also keeps the ID's own DoA lobe of every second it has a point: the
mean of that second's results' spectra (the spectra of the ID's own packets, as `id_frame` gets them), in the form
of a VFO second's lobe (360 bins of 1 deg, u8, linear min..max, in the frame recorded). An ID's moment
(`BRG_HIST_AT` of an `I` / `X` handle, each `I` / `X` entry of `BRG_HIST_ATS`) answers it as `lobe` (base64, as a
VFO moment's); the page draws it where an ID is the moment's subject, as the frequency's lobe is drawn.

**Why.** The user (2026-12-20): "I think we want the full lobes per ID. 500 MB a day should be fine." The line
showed where the peak was, not how sure, how wide or whether an echo stood beside it; the VFO's lobe of a busy
second is every aircraft's lobes summed. The budget: <= 500 MB a day on the realistic ADS-B day (100 aircraft at
once, 3,000 a day, 7.4 M points: `seed_ids.py adsb`, the BHIST_TEST day).

**The encoding (decided by measurement, 8 bits and all 360 bins kept - nothing lost against a VFO's lobe).**
- Per row (track, minute, the chunk's row of `idp`), a new nullable column `lb`: u8 version 1, varint count, per ID
  its text and a section. A section = an ID's lobes of that minute: a varint 60-bit mask of its seconds, a varint
  weight a lobe (its results' n), a u8 codec, then N x 360 bytes; deflated (level 6) when smaller (varint
  size << 1 | raw flag). Codec 1 (neighbour difference, mod 256) is written; the reader also takes 0 (raw) and 2
  (previous second's difference). The archives' ID blocks carry the same blob in `idblk.lb` (ALTER when missing).
- A lobe's second: the results' float spectra summed by weight while results of it may come (`LB_HOT_S` 8 s), then
  quantized (the VFO's rule) - its sum's min and max kept beside it in memory (8 B): a result later still joins the
  sum it came from, within 1 of 255 of the exact mean. A lobe read back from a row (a restart in its minute) joins
  by weight (q / 255 x w): the stored form has no scale.
- Written once a minute is over (`LB_SETTLE_S` 10 s after its end) or at a stop / a playback's start / the history
  off (`flush_all_lobes`): the open minute's rows are rewritten every 5 s, their lobes would be ~6x the store's
  growth in writes. Until then an ID's moment takes them from memory. A kill loses at most the open minute's lobes
  (the points stay).
- Bounds: lobes held in memory <= `ID_LB_MAX_BYTES` 96 MiB (100 aircraft: ~2.5 MB), beyond a result keeps its point
  and its lobe is counted lost; the queue <= `IQUEUE_MAX_BYTES` 32 MiB besides its 50,000 results (a result now
  carries 1.4 kB), drops counted in `ids.dropped`. A row of a chunk the rotation may be taking, whose lobes were not
  written yet, never gets them (counted lost). A piece leaves memory only with its lobes written: at the points'
  bound (`ID_PTS_MAX`, the open points counted once) the minutes that are over are written early first, the open
  minute's pieces stay; past the bound a result is given up whole (point and lobe, `ids.dropped`) - in proportion to
  the overload. A playback's start, a `recover()` and the open pieces' bound write the lobes first too; a track's
  delete drops them uncounted (on purpose). The status: `brg_hist.ids.lobe` = 1, `ids.lobes_lost` (true losses only).

**The candidates** (`w11/bin/study.py`; the receiver's own lobes: ADS-B scenes synthesized for 5 channels - strong,
weak 4-14 dB, multipath, pairs 4-8 deg apart, mixed 3-24 dB with echoes on half and an array error of 0.7 dB /
6 deg, harsh: all echoes and 1 dB / 10 deg - 75 s each through the fake heimdall and the real adsb plugin; B a lobe,
then MB a day at 7.4 M lobes):

| Scene | each lobe alone (the VFO's form) | raw section | **n1, deflate 6** | n1, deflate 9 | previous second | 6-bit n1 | 4-bit n1 |
|---|---|---|---|---|---|---|---|
| strong | 21.3 | 4.1 | 4.4 | 3.7 | 3.8 | 3.5 | 3.1 |
| weak | 29.4 | 9.7 | 11.1 | 10.4 | - | 7.1 | 4.8 |
| multipath | 55.6 (412 MB) | 27.7 | 27.5 (204 MB) | 26.1 | 36.8 | 15.8 | 8.9 |
| close pairs | 24.7 | 6.5 | 7.2 | 6.8 | - | - | - |
| mixed | 95.1 (704 MB) | 39.7 | 35.3 (261 MB) | 33.3 | 41.9 | 16.8 | 7.9 |
| harsh | 121.3 (898 MB) | 55.2 | 48.5 (359 MB) | 45.0 | 63.7 | 23.0 | 10.2 |
| all six | 58.0 | 24.0 | 22.5 (166 MB) | 21.0 | 27.7 | 11.9 | 6.5 |

Half-max widths: strong ~1 deg, mixed p50 6.8, harsh p50 10.4. The lobes of one ID in one minute are alike: a
section deflated together is 2.5-5x smaller than each lobe alone. 8 bits fit the budget in every scene (harsh 359 MB);
6 bits would halve it (peak moved p99 0.10-0.18 deg), 4 bits move peaks up to 1 deg - not needed, so not taken.
Deflate levels on all six (n1): 1 33.5, 3 27.0, 6 22.5, 9 21.0 B a lobe; level 9 costs 2-5x the time of 6 for 7 %
(0.24 / 1.3 ms a mixed section). The best of raw / n1 / previous per section saves <= 2 %: one codec.

**Measured** (`tools/bhist_scale.sh`, the receiver's own code and MUSIC: a new spectrum every result - 8 levels
3-24 dB x 5 echo states, 1-6 packets, the same array error, at each aircraft's bearing; x86, the same harness both
sides, 3b147024 -> this; redone in the review's fix round with a new spectrum per result, before it a pool of 48 a
class had given 248 MB a day, 29.8 B a lobe):

| | 3b147024 | this |
|---|---|---|
| the store a day (ADS-B day, 7.4 M points) | 27.1 MB (`idp` 14.6) | 303.0 MB (`idp` 291.0, of it lobes 276.7: 37.4 B a lobe) |
| written an hour (`/proc/self/io` `write_bytes`: the WAL, its checkpoints) | 136.9 MB | 160.6 MB |
| RSS | 19 MB | 26 MB (90 with the harness's 64 MB noise table) |
| the 5-s flush in the day, mean / max | 1.72 / 21.6 ms | 4.73 / 56.2 ms |
| the sampler (`id_frame`) a result, 100 / 500 talkers | 0.88 / 0.94 us | 2.95 / 3.05 us |
| the worker's take of a second, 100 / 500 | 0.057 / 0.314 ms | 0.173 / 1.195 ms |
| the 5-s flush, 100 talkers: mean / median / max | 1.37 / 0.91 / 22.7 ms | 4.11 / 1.85 / 51.7 ms |
| the 5-s flush, 500 talkers: mean / median / max | 5.70 / 4.84 / 26.3 ms | 19.57 / 9.25 / 164.8 ms |
| the queue, 200,000 results nobody takes | 50,000 results | <= 30.2 MB (bound 33.6 MB), 150,000 dropped and counted |
| restart (`begin()`, a day's store) | 27.3 ms | 29.5 ms |
| `BRG_HIST_IDQ` a day / `BRG_HIST_IDT` a day, 1000 rows x 64 IDs | 51.5 / 61.7 ms | 48.4 / 58.2 ms (the same bytes) |
| `BRG_HIST_AT` of an ID (an hour), its bytes | 5.6 ms, 406 B | 5.5 ms, 898 B (with the lobe) |
| `BRG_HIST_ATS` of an ID, 120 s (its limit) | 0.9 ms, 40 kB | 1.4 ms, 98 kB (113 lobes) |

The worker's time, not a round trip (the 2026-12-05 limits: <= 150 ms, <= 300 kB - an ATS answer of an ID at
most ~120 x 870 B = ~105 kB). The flush's maximum at 500 talkers is the minute's lobes written at once (one row per track
and minute: ~500 sections deflated, ~0.25 ms each); the sampler's extra ~2 us a result is the spectrum's 360 bins
turned into the queued lobe. The 2026-12-05 figures (1.4 us a result, flush 1.8 / 6.3 ms) were another harness;
both sides here are this one. On a Pi: `cd kraken_doa_v2 && tools/bhist_scale.sh` (builds the receiver with
`-j3`, then the harness in `obj/bhist_scale/`; `cost`, then a simulated day, ~30 min on a desktop; `day 1` or
`cost` alone; no Python).

**Every path of `idp` carries them.** The flush (rows joined from an earlier chunk keep their lobes, merged by
weight); the rotation into an archive (`archive_ids`: `add_id_block` with the row's `lb`) and the answers back from
it (`id_block_lobe`: only the lobe asked is inflated); the archives' limits and deletes drop blocks whole; a span's
delete (`del_pieces_step`) re-encodes the lobes of the points it keeps; `del_ids`, a track's / a recording's delete,
the store's limit delete rows whole; the stranded rows' repair (`ids_stranded`) and the chunks' sizes count
`LENGTH(lb)` (the page's MB and MB-a-day figures follow the chunks' bytes). `BRG_HIST_EXPORT` and a recording's
files hold the legacy rows only - no ID points, so no ID lobes (as before). Trace answers (`BRG_HIST_Q`,
`BRG_HIST_IDT`, the sub-lanes) never carry lobes.

**Older programs and pages.** The receiver names its columns: 3b147024 on a store with `lb` reads, records, rotates
(its archive blocks without lobes: those minutes' lobes are lost - the moments draw the line) and deletes spans (it
rewrites a row without re-encoding `lb`: the deleted seconds' lobes stay in the blob, never answered - a lobe is
answered only with its point). This receiver on a 3b147024 store adds the column, answers the old seconds without a
lobe. An older page ignores `lobe` (draws the line); this page on an older receiver gets no `lobe` and draws the
line (the status has no `ids.lobe`).

**The page** (`kraken_doa.html`, the ID moment only): `bhAtParse` (an I / X answer's `lobe`, turned with its frame
by `bhTurnLobe`), `bhMomentMarks` (`noLobe` only when there is none; the ID's line 1.6 px over its lobe, as a
frequency moment's marks - 2.4 without), `bhMapPast` (the lobe at the station on the map), `bhDoaPastDraw` (the DoA
window's past lobe through `bhMomentMarks`). Those were the places an ID moment drew a line; every way to an ID's
moment goes through them: a chip pressed under the moment, a pick in the IDs list, an ID's sub-lane selected,
playing (`BRG_HIST_ATS`). The chips and the sub-lanes stay marks.

**Tests** (outputs in the job's scratch `w11/out/`; each new test fails on 3b147024 first):
- `t_lobe` (BHIST_TEST against the worker's code; the scene: a minute of three aircraft - two results a second with
  an echo, a second whose results cancel, one heard 10 s - then late results): store (each second's lobe = the
  weighted mean within 1 of 255; no lobe without a point; written once the minute is over; restart; AT / ATS;
  trace answers without lobes), join (a row joined from an earlier chunk keeps its lobes), arch (rotation into an
  archive and the answers back, a second archive file and the archives' limit), del (a span's delete keeps the
  others' lobes, a track's delete), strand (rows renumbered after an older rotation), size (the chunks' bytes count
  `lb`; the memory bound; the queue's byte bound): 60 of 60; on 3b147024 28 of 38 fail (`t_lobe_new.txt`,
  `t_lobe_old.txt`).
- L4 (`t_lobe` l4make / l4old / l4back / l4new; `t_lobe_l4.txt`, `t_lobe_l4_oldstore.txt`): this code makes a store
  with lobes, 3b147024's code on it reads, records 22 min, rotates into an archive and deletes a span (6 of 6), this
  code again finds every point (the minutes 3b147024 archived without lobes, its cut row without), records,
  writes lobes, archives beside 3b147024's file (8 of 8); a 3b147024 store opened by this code (8 of 8).
- The click journey (`t_idlobe.py`, a fresh receiver and fake heimdall with the six-aircraft ADS-B scene, ~170 s
  recorded, headless Chromium, real clicks): the graph clicked 100 s back, an aircraft's chip pressed - the DoA
  window draws its own lobe, peaking at its bearing, the page's 360 bins = the AT answer = the store's `lb`
  decoded; another aircraft's chip at the same second - its own lobe; 1920x1080 and 390 px: 19 of 19 (also with
  the second in the open minute, from memory: 17 of 17; the mixed scene - echoes, weak, array error: 19 of 19).
  On 3b147024 (its receiver and page) 5 of 10 fail. `t_idlobe_compat.py`: this page on 3b147024's receiver, and
  3b147024's page on this receiver - the ID moment drawn as its line, no page error: 9 of 9 each.
- Unchanged: `t_fix` (every round-3 mode), `seed_ids.py` stores compared (`seedcmp`), `t_inv`, `t_ids` 40 seeds x
  200 steps - the same results on both builds (`t_fix cut` fails the same 3 checks on 3b147024 and this: the read
  limit of 1 byte); the e2e `t_adsb` 10 of 10, `t_r4` 3 of 3.
- Not run: a Raspberry Pi (no access here; the command above); MinGW / zig syntax checks (neither installed).

**Review fixes (round 1, 2026-12-20).** An independent review of 3b147024..1e645b7c found seven things; each has a
test (`w11/t/t_fix1.cpp`, BHIST_TEST: `f1` .. `f6`; outputs `w11/out/fix1/`) that fails on 1e645b7c and passes now:
- Archiving memory (F1). `archive_ids` held up to 60 pieces with their lobes, sorted them with their blobs (`ORDER
  BY` over a temp B-tree), copied them into the block and SQLite copied the row again; a unit's transaction (cache
  spill off) held up to `UNIT_MAX` 64 MB of lobes. Now: the unit's rows sorted by their keys alone and read one by
  one (the lobes through `sqlite3_blob_read` straight into the piece), a block cut at `ID_BLOCK_BYTES` 1 MB, its
  lobes written into a zeroblob (no record copy), a unit's ID rows <= `UNIT_ID_MAX` 2 MB (+ one chunk). The step's
  added peak (VmHWM, the heap trimmed before): 100 talkers 58 -> 6 MB, 500: 270 -> 6 MB, 1,600: 45 (its lobes
  already lost, F2) -> 14 MB. A unit is ~2 minutes of lobes at 500 talkers: more, smaller archive segments.
- The lobe cliff (F2). At the points' bound the shed dropped written pieces whose lobes were not written yet: at
  1,600 talkers no lobe was stored. Each result was also counted twice (in the piece and its delta: not intended -
  the delta holds copies) - so the bound was half what it says. Now counted once; the minutes that are over are
  written early before a shed, a piece with unwritten lobes never leaves, and the open minute's pieces stay (one
  shed would read its row back in past the bound: `t_fix wfail 10 2500` held 145,000 with the count fixed alone). Sweep 1,000 - 3,000 talkers (200 s):
  every point's lobe stored up to 2,000 (120,000 points a minute, the bound); past it a result is given up whole,
  `ids.dropped` = the overload (2,500: 30,000 a minute; 3,000: 60,000), `lobes_lost` 0. 1e645b7c: 0 lobes stored
  from 1,600 on.
- Damaged data (F3). `lobes_index` trusted a block's lengths and `id_block_lobe`'s check overflowed: a length of
  2^64-1 -> `resize` -> `std::length_error` -> `std::terminate`. Now every length is checked against what is left
  (no sum that can overflow; also the minutes block's head), a damaged lobe is no lobe - the line is drawn -,
  counted and said once in 10 min; every job of the worker, archive and copy threads runs in `run_job` (an
  exception is said, throttled, the thread goes on; `on_worker`'s caller is answered). The other decoders (`unpack`,
  `Rd`, `dec_pts`, `dec_section`, the archive's `part` / `unseal`) already checked sizes before allocating.
- `chunks.bytes` (F4). A row joined from an earlier chunk was counted without its lobes, a span's delete never gave
  bytes back, a minute row replaced across a restart was counted twice: chunk 1 kept 10 kB with no rows. Now the
  chunk's bytes = its rows' through the stop, the merge into the new chunk (its old row joined), the lobes'
  write, a span's delete, later minutes (`f4`, 5 checks).
- Late results (F5). A result after `LB_HOT_S` rebuilt the sum from the stretched 0..255 mean: 35 bins > 1 off,
  up to 16 levels. Now exact to 1 level (the scale kept, above; 8 B a settled lobe in memory, nothing stored).
- `lobes_lost` (F6). A track's delete counted its unwritten lobes lost (0 -> 35); `drop_open` (a playback's start)
  and `recover()` gave up a minute's lobes unwritten (120 counted). Now a delete is not a loss, `drop_open` and
  `recover()` write them first (`f6`: 120 of 120 stored, 0 counted; `recover()` by reading, no test). `t_fix v3`
  (b) expected `drop_open` to give up 10 waiting results: they are written now, its check fails on purpose.
- The harness (F7). `bhist_scale`'s pool of 48 spectra a class let deflate find repeats (the reviewer: 28.8 B a
  lobe with it, 38.2 with a new spectrum per result). It now makes a new MUSIC spectrum every result (a new
  covariance: power, packets, echo strength and noise drawn each time); the table above is measured with it.

## An ID's heat map (2026-12-20)

**What.** A click on an ID - its chip under the moment, its sub-lane, its row in the IDs list (every way to
`bhIdPick`) - shows THAT ID's heat map on the map at once: made from the ID's own seconds only (no other ID's
bearings), over the view's span or the selected ranges if any, in the range heat map's look (blue, the map's line
with Remove). Its line names the ID and the span: "Heat map · ANZ123 (C81A2B) · 20 Dec 03:39 – 04:39". Another ID
replaces it; letting the pick go (pressing its chip again, the picked chip's x, an answer saying it is gone) brings
back what the map showed before the first ID: nothing, or the range's heat map (fetched again). The PAST badge and the
"not live" rules are unchanged.

**Why.** The user (2026-12-20): "When I click on an ID, I don't see any heatmap generated for that particular ID";
asked whether a click should change a heat map already open or show one at once: "Clicking an ID should show its
heat map straight away". Before, the export route kept no single ID: "Heat map of the view" with an ID picked held
every ID on its frequency ("all IDs - not only X").

**The route** (`GET /bearing_history/export ... &id=<handle>`; `NATIVE_APP_API.md`): `I<track>.<hex>` (the ID on
one frequency) or `X<plugin>.<hex>` (on every frequency - `x_tracks`, at most its cap: past it the answer is partial,
`X-Kraken-Partial`). The answer names the handle in `X-Kraken-Id`; `track=` is not read; `&spans=` and `&max=` as
before; with `&arch=` refused (400, as a bad handle). The status says it: `brg_hist.ids.heat` = 1.
- The worker reads the ID's points of the span (`id_heat_rows`: `each_piece_x`, the open pieces flushed first; a
  second in the span when its middle is in a range), at most `STREAM_MAX_READ` (2,000,000; more: 413) and the span at
  most `ID_SPAN_MAX_S` (7 days; 413), thins them as the route thins rows (`max`, else `STREAM_MAX_ROWS`: of each k
  consecutive points the most confident, a group ends at a gap over `THIN_GAP_MIN_MS`), then reads their lobes
  (`id_lobes_mins`: a prepared statement a minute, the archives listed once). The export thread waits for that answer
  (the worker's `post`, no lost wake-up: `g_e_kick`) and writes `EXPORT_CHUNK` rows a step.
- Each second becomes a **data point** row (`id_record`; the page's replay feeds a data point to the heat map as it
  is - no gate): its lobe, blurred by the bearing sigma of its second's heading - the store's rule ("The bearing
  sigma as the heat map's"): hypot(2, a static location / a typed heading 1 | a compass 4 | a GPS course 1.5 + 8 / 2;
  an ID's second keeps no speed: the slowest usable, 2 m/s) - written as the recorder writes a point
  (`rdf::lobe_to_row` at its heading, the parabolic peak as `bearing_deg`). `row_flags`: a data point, on the map with
  a position, a heading from north and `FL_HDG_OK`; its frames its `n`. A second without a position (an ID piece of
  head 1) is not on the map, as the ID's moment has none.
- **A second without a lobe** (a store before "The lobe per ID", a lobe counted lost) is its point: a lobe of one
  bin at its bearing (split linearly over two bins), blurred by the same sigma - a static station: a 2.2 deg Gaussian
  at the point. Its line is the same; nothing tells such seconds apart on the map.
- **One frequency.** The page's replay draws one signal's heat map (a signal = frequency and VFO): every row has the
  frequency of most of the rows (an X handle's ID is one transmitter on every frequency) and VFO 0.

**The page** (`kraken_doa.html`):
- `bhIdPick` ends with `bhIdHeatOnPick`, `bhIdUnpick` with `bhIdHeatOnUnpick`. `bhRangeSubj(heat)` gives the picked
  ID's subject (`bhIdHeatSubj`: its handle, its name) on a receiver with `ids.heat`; `bhRangeHeat` and `bhReplay` add
  `&id=`; the answer counts only when its `X-Kraken-Id` is the handle (otherwise "needs a newer receiver" and nothing
  drawn). An export file stays the frequency's (`BRG_HIST_EXPORT` has no ID filter).
- `bhIdHt` = {h: the ID shown, prev: the range heat map it replaced}. The first ID's heat map remembers a range's heat
  map shown or being fetched (`bhIdHeatPrev`); letting the pick go fetches it again, or removes the ID's (`lrClose`) -
  only while the map still shows the ID's (a range's heat map asked meanwhile is kept).
- A click with the right pane on the DoA display alone opens the map beside it (`rpShow('both')`: the ID's own lobe
  stays in the DoA display); a map already shown is left as it is. A file open in the window: the click changes
  nothing on the map (the file's heat map).
- An older receiver (no `ids.heat`): a click shows no heat map - never the frequency's as the ID's - and says once
  "An ID's heat map needs a newer receiver"; "Heat map of the view" keeps its words ("all IDs - not only X").
- A range heat map (an ID's or a lane's) from a station that stood still (its track's box under a quarter of the
  grid) is framed to its grid, +-the range (`lrFit`), not zoomed onto the one point: before, a fixed station's heat
  map opened at the map's closest zoom with the ID's wedge mostly off the map.
- A range heat map (`lrRng`, an ID's or a lane's) is shown at its end: its heat job (`m.last`) takes a snapshot after
  its first record and then one every 300 ms of work instead of one per second of the span (~400 at most) - the
  final map is the same, it is on the map at once and fills in.

**Measured** (dev machine, x86; `w12/out/`):
- The six-aircraft scene (~100 s recorded, one frequency, a fixed station): the route 40-45 ms for ~90 rows; a click
  -> the ID's heat map first drawn 180-250 ms, complete 1.6-2.6 s (80-130 records).
- The 24 h ADS-B day (`seed_ids.py adsb`, 7.4 M points, no lobes - every second its point): the route over 24 h for
  the busiest aircraft (4,092 points, 1.9 MB) 0.32 s, I and X handles alike; a click on its row in the IDs list ->
  first drawn 595-646 ms (the answer ~390 ms), complete 129-135 s: the replay engine took each of the ~4,100
  points as a record at ~32 ms each - see "Filling in fast" below.

**Filling in fast** (fix round 1, 2026-12-20). Where the ~32 ms a record went (`w12/prof/prof.py`: the worker's
`lrWorkerMain` in headless Chromium on the saved exports, its engine methods timed): on the 24 h ID (4,117 rows,
3,117 records after the engine's thinning at 4,000) 123 of 129 s in `RdfSolver.add` - the coarse grid's per-cell add
(`addRect`, 71 s with the fine grid's and the rebuilds), the estimate's marginal (9 exps a cell, 47 s) and its
weights / flood fill / sort (5 s), the 4,000-record rebuild 24 s; snapshots 0.9 s (raster + offset), parsing 0.1 s,
messages and map redraws not measurable. Every record needs its estimate (it decides the fine grid's place and size
and the coarse window's pull), so batching records would change the windows. Instead the replay's engine has a fast
path for records from one position (a fixed station - every ID's and lane's range heat map from the receiver):
*log-replay.md* "THE FAST PATH". The result is the engine's to float32 rounding (`w12/prof/cmp.py`, the tip's page vs
this one on the same exports: the same coarse and fine windows; L within 0.055 of up to 4,669 (the per-record float32
sums' own rounding); the last snapshot's rasters 0 cells different on the 24 h ID, at most 1 level in 4-8 of 65,536
cells on the scene's IDs and in 2 on the recorded hour's lane (3,533 records); the final estimate 0 m / 0.6-4 mm apart; every whole record estimate within 0.8 mm, the
partial ones all at the edge in the engine too). Measured in the page (dev machine, headless Chromium, real clicks,
the tip's page then this one on the same receiver; click -> first drawn / complete):
- the 24 h ID (`t_idday.py`, 4,117 rows): 595 ms / 133.8 s -> 598 ms / 3.4 s;
- a lane's range heat map over a real hour ("Heat map of the view", `t_lanehm.py`: the six-aircraft scene recorded
  for an hour, ~3,500 data points): 365 ms / 122 s -> 315 ms / 1.6 s;
- the six-aircraft scene's IDs (`t_idheat.py`, ~100 rows): 180-250 ms / 2.2-2.8 s -> 190-260 ms / 0.2-0.3 s (the
  whole job in its first 80 ms step).
The export's caps and thinning are unchanged. A moving receiver's records take the engine's way as before (~30 ms
each).

**Tests** (outputs in the job's scratch `w12/out/`):
- `t_idheat.py` (a fresh receiver and fake heimdall with the six-aircraft ADS-B scene, headless Chromium, real
  clicks): an aircraft's chip -> its heat map on the map, its line naming it, every row and record at its own bearing,
  the heat raster's hot cells along it and none along another's; the second aircraft's chip -> its own; that chip
  again -> none; "Heat map of the view", then an ID over it, its x -> the lane's back; an IDs list row and a
  sub-lane -> theirs; 1920 x 1080 and 390 px. On the base (1e645b7c, its receiver and page) it fails; the new page
  on the base receiver: no heat map, no `&id=` asked, the notice.
- `t_idwire.py`: the status' `ids.heat`, I and X answers (named, only the ID's rows, each at its truth), a bad handle
  400, an ID not heard 404, with `arch` 400.
- `t_idday.py`: the seeded day above; each row of a second without a lobe peaks at its point (`BRG_HIST_AT`).
- Unchanged: `t_hm.py`, `t_png.py`, W11's `t_idlobe.py`.
- Filling in fast: `t_lanehm.py` (a copy of a recorded hour, "Heat map of the view" -> complete, its estimate whole
  at the end); `w12/prof/prof.py` + `cmp.py` (the engine's result before / after on saved exports);
  `tools/replay_validate.mjs` 3b (the fast path vs the engine record by record, committed).

## Storage: what a row costs, what compression gives (the study, 2026-11-25)

The user (2026-11-25): "Investigate if it's possible to compress our sqlite
logs so that we can log for longer without blowing up disk space. What
happens now in live mode if the log file gets too large? Does it
automatically rotate?" Measured before anything was built (R7 of round 3).

**What happened at the limit until round 3 (b31c652): it did NOT rotate - it
deleted.** Every 60 s the store compared its used bytes (pages in use, not
the file's size) with `BRG_HIST_MB` (default 500 MB). Over it, it deleted,
until under it: rows stamped more than 10 min in the clock's future first;
then seconds and legacy rows more than 2 h older than the newest second,
oldest first, an hour at a time; then minutes older than the oldest second
left (the long-span graph reached further back than the per-second detail);
then everything, oldest first. Never the last 600 seconds recorded. SQLite
reused the freed pages: the file stayed at about the limit. What was
deleted was gone - no archive, no file. The page showed "Stored X of
500 MB"; an export of a deleted span answered 410 "no longer stored: the
size limit deleted the history before <time>" (`trimmed`).

**Data**: stores recorded through the real pipeline by the receiver of
b31c652 (TEST build, the fake heimdall, every MUSIC frame, 7 min each -
`t/rec_scenes.sh`, the job's scratch): a clean signal (static, one source),
MUSIC on noise (no signal: the hardest case), squelch-gated bursts (15 s of
every 60, the FFT squelch on), a drive (GPS course), a drive with a compass,
and a REAL off-air recording: heimdall's 8091 packets of a 5-channel
KrakenSDR capture of the 522 MHz DVB-T multiplex (300 s, the IQ library's
`dvbt/external__krakensdr_pr_s8_20261030_1230`), replayed into the receiver
at the real rate - real MUSIC spectra of a real transmitter. Rows at 0.1 s
and 1 s were taken from the every-frame rows by the store's pacing rule.
The fake heimdall's scenes were first recorded with its 48 cached noise
buffers, which repeat exactly every 48 packets - a compressor finds that
(2.7 bytes a spectrum): it was changed to roll every buffer by a random
offset per packet (a fresh realisation each time). Real spectra also from
real logs (two drives of 2021 / 2023: `redoubt16sept.csv`, `280723-gsm.csv`)
and the user's own store (FM broadcast, 1290 seconds).
Scripts: `t/measure.py` (the store by part, dbstat + the record format; the
candidate encodings), `t/arch_bench.cpp` (the archive format, the real code:
a store rotated out wholesale and read back), `t/measure_codecs.py` (zlib /
lzma / bzip2), `t/measure_csv.py` (real logs). Outputs `meas/` of the
job's scratch.

**What a row costs today (the store, b31c652)** - the real DVB-T recording,
per legacy row (`recs`; dbstat + the record format; the others alike):

| part | bytes | why |
|---|---|---|
| the spectrum (`spec`) | 184 (real) / 100 (clean) / 120 (noise) | 360 u8 (the SQLite format's blob), neighbour differences deflated ALONE (one row: no context for deflate) |
| 8 REALs (brg, conf, pw, lp, lat, lon, hdg, smax) | 64 | SQLite stores every REAL in 8 bytes; four of them are float32 values, lat / lon / hdg repeat at a static station |
| t, track, vfo, dt, freq, ant, sid, hs | ~11 | varints |
| the record header | 19 | a byte per column + the blob's length |
| B-tree cell + pages (WITHOUT ROWID, (t, track) key) | x1.14 | cell pointers, the unused tail of pages filled in key order |
| **a row in the file** | **~315 (real) / ~220 (clean)** | |

The per-second row (`secs`): the mean lobe 132 B (real; 19 B clean - a
steady signal; noise-like seconds were kept in 16 levels from round 1 to
2026-11-28: 117 B - at 8 bits since, ~358 B: "The 8-bit lobes" below)
+ 19 B of fields + overhead = 184 B (real), 68 B (clean). The minutes: ~512 B
a minute (its histogram deflated) = 0.74 MB per VFO and day. The index: none
besides the keys.

**Per VFO and day** (MB; rows at the interval; the squelch scene has rows
26 % of the time; "days" = days of one VFO in 500 MB):

| scene | interval | the store today | days / 500 MB | archive (built) | days / 500 MB | ratio |
|---|---|---|---|---|---|---|
| real (DVB-T) | 1 s | 41.9 | 12 | 12.7 | 39 | 3.3x |
| real | 0.1 s | 255 | 2.0 | 75.5 | 6.6 | 3.4x |
| real | every frame | 1735 | 0.29 | 464 | 1.1 | 3.7x |
| noise | 1 s | 35.3 | 14 | 12.9 | 39 | 2.7x |
| noise | every frame | 1388 | 0.36 | 627 | 0.8 | 2.2x |
| drive + compass | 1 s | 33.6 | 15 | 11.0 | 45 | 3.1x |
| clean (synthetic, steady) | 1 s | 21.8 | 23 | 3.4 | 147 | 6.4x |
| squelch bursts | 1 s | 9.9 | 50 | 1.8 | 285 | 5.6x |

(The user's own store: 1290 FM-broadcast seconds: 130 B a second in the
store, 11 B in the archive.) The default 500 MB store + the default 1000 MB
archive hold, for one VFO at 1 s: ~12 days in the store + ~78 days archived
(real), ~23 + ~290 (a clean steady signal). (These are the 2026-11-25
figures, with the weak seconds' lobes in 16 levels; at 8 bits: "The 8-bit
lobes" below.)

**The 8-bit lobes (2026-11-28).** The user, after trying the build (the
history graph looked quantized): "Store the weak seconds at 8-bits". Every
second's lobe is now stored at the full 8 bits; before, a second whose mean
confidence was under 0.5 had its lobe cut to the top 4 bits (`b & 0xF0`, 16
levels) before the deflate. The same blob (a lobe deflate does not shrink
is stored as it is), so older builds read the new rows and the rows written
before stay cut. Nothing else leaned on the cut: the unit sizing reads the
rows' stored bytes (`SUM(length(lobe))`), the chunks' bytes are what was
written, the archive's block codec picks its predictor per block. Measured
again (2026-11-28, the study's scenes recorded through the real pipeline by
the TEST build of f0164cc, 420 s each, every frame - 1 s derived by the
store's pacing; the "before" is 2575dc1's write path applied to the same
frames - Python's zlib gives the receiver's bytes for every lobe; checked
against the noise scene recorded by 2575dc1 itself: 43.5 MB / 13.15 MB per
VFO and day against 43.6 / 13.1 emulated), per VFO and day at 1 s:

| scene (seconds under 0.5) | the store before -> after | archive before -> after | a weak second's lobe (store) | 500 MB store + 1000 MB archive hold |
|---|---|---|---|---|
| real DVB-T (all) | 51.0 -> 71.1 MB (+39 %) | 13.0 -> 16.2 MB (+24 %) | 133 -> 360 B | 9.8 + 77 -> 7.0 + 62 days |
| noise (all) | 43.6 -> 65.4 MB (+50 %) | 13.1 -> 19.9 MB (+51 %) | 118 -> 358 B | 11.5 + 76 -> 7.6 + 50 days |
| drive + compass (none) | 43.0 -> 43.0 MB | 11.6 -> 11.6 MB | - | 11.6 + 86 days, unchanged |
| clean (none) | 29.4 -> 29.4 MB | 3.55 -> 3.55 MB | - | 17.0 + 282 days, unchanged |
| squelch bursts (4 of 112 with frames) | 17.6 -> 17.6 MB | 1.86 -> 1.95 MB | 119 -> 336 B | 28.5 + 538 -> 28.5 + 513 days |

The archive's seconds per row: noise 46 -> 124 B, real 46 -> 83 B; archiving a
day of the noise scene (one VFO at 1 s: 86,400 DoA rows and seconds) takes
~5.5 s of CPU on this x86 instead of ~4.6 s (31.7 against 26.6 us a row; a
Pi 4 ~4-6x). A cheap lossless step was not built: neighbour-bin differences
before the store's deflate (the legacy rows' `pack_spec`) take a full-depth
noise lobe from 358 to ~169 B (real 360 -> 181) - it would win back ~70 %
of the noise scene's growth in the store (65.4 -> ~49 MB a day) but changes
the lobe blob's format (a flag byte: older builds could not read the new
rows); the archive's codec already predicts from the neighbour bin.

The standard-size randomized run on f0164cc (the larger rows make other
chunks and units, so other paths) found an older defect: the start's
recovery read the store's `k_next` with no error check - a failed read was
taken for 1 - and wrote `max(k_next, the archives' newest chunk + 1)` back,
below the store's own chunks (seed 9522: the store held chunks 88..109,
`k_next` became 88); the next chunks took numbers the store held, and rows
left out of order, were read twice, archived twice (P1, P2, P3, P7, R1).
Now the recovery, its "incomplete" path and the worker's start never set
`k_next` below the store's newest chunk + 1, and a failed read is a failed
recovery (nothing written). The same run found two more, both in the
recovery: (1) chunk numbers of two stores colliding (files of the lineage
back while a fresh store had begun at chunk 1) renumbered the store's chunks
from the colliding segment's first chunk on - a store chunk below it stayed
where it was and was archived later into a newer part than the collided
range (the archives out of order, P7; seed 9524 rare): the store's chunks are
now renumbered from its lowest chunk that has not left; (2) a legacy step
held only by unrecorded files (a part and its spare, neither adopted - A1
of round 9) was skipped while a recorded later step moved `leg_step` past
it - the store kept that step's rows and the readers read them twice
(seed 9525 full, after an older store copy was put back): a legacy step
below a recorded one is settled from the files that hold it, recorded or
not (the program archived it; nothing is adopted).

**The candidates, measured on the same data** (bytes per row; real / noise
/ clean; `t/measure.py`, `t/measure_codecs.py`, `t/arch_bench.cpp`):

| candidate | spectrum | scalars | what is lost | CPU (x86) |
|---|---|---|---|---|
| today: a row alone, neighbour differences deflated | 184 / 120 / 100 | 93 | - | - |
| **block of a track's rows (<= 4096), columnar, deflate 6 - BUILT** | 78 / 99 / 35 | 14-16 | nothing (every value to the bit, checked: 0 mismatches over 120,000 rows) | write 8-30 us a row, read 0.7-1.8 us |
| the same, deflate 9 | 75 / 92 / 31 | | | write 16-325 us a row (13x on real spectra for 4-7 %) |
| temporal prediction (the same bin of the row before: PNG "up", "average", "Paeth"-like) | 96-210 | | | worse than the neighbour bin at every interval: the spectra are smooth in bearing, not steady in time (at 1 s of real data "up" 38 B for the lobes vs 23 "sub") |
| an adaptive entropy coder (order-1 context on the residuals; an estimate of what an arithmetic coder of our own would reach) | 70 / 103 / 34 | | | 7 % better than deflate on real spectra, worse on the others: deflate's matches across rows win - not worth a codec of our own |
| bzip2 -9 on the same blocks | 45 / 57 / 9 | | | write 18 us, but READ 9.4 us a row (12x zlib) |
| xz / lzma -9e | 48 / 63 / 12 | | | write 180-230 us, read 2.6 us |
| coarser spectrum: 6 / 5 / 4 bits (1 s) | 70 / 56 / 43 (real), 17 / 15 / 7 (clean) | | per bin up to half a step: 0.03 / 0.07 / 0.15 dB (real: a small smax), 0.8 / 1.8 / 3.9 dB (clean); the peak bin unmoved for a clean lobe (median 0.5 deg real; up to 93 deg only where the spectrum is flat and its maximum anywhere) | - |
| coarser rows for old data: the minutes only | 0.06-0.3 MB per VFO and day (40-100 B a minute) | | every row and every second (no replay, no lobe at a time, no export) | - |

**Decisions.**
- Built: the archive's block format with zlib at level 6 (rows of a track
  in blocks, columnar: integers as varint differences, the REALs bit-exact
  as float32 where every value of the block is one, a value that repeats
  stored once, byte planes; the 360-value matrices with the predictor that
  packs a sample best - the neighbour bin almost always). 2.7-6.4x smaller
  than the store, nothing lost: every legacy export of archived rows is the
  same file as before the rotation (checked byte for byte).
- Not built: a second codec. bzip2 would make the archives 1.3-1.7x smaller
  again and costs: a new library linked everywhere (libbz2: Debian's
  libbz2-dev at build - its runtime is essential, always installed;
  Windows: MSYS2's static libbz2.a; macOS: the system's libbz2; the licence
  - bzip2's BSD-style - into THIRD_PARTY_NOTICES and
  `scripts/collect-licenses.sh`; Docker's build stage) - and 12x slower
  reads, which the Live graph pays at every question into an archive (a
  33 h per-second span on a Pi: ~6 s instead of ~0.5 s). xz is smaller
  than zlib but slower both ways than bzip2. The block's codec byte
  (`CODEC` 1) leaves room for one later (an archive of codec 1 stays
  readable); a "recompress archives older than N days with bzip2" tier is
  the natural place if more history is wanted.
- Not built: a tighter row in the live store (float32 REALs as integers,
  repeats dropped): ~15 % of the store for a format change of every table;
  the store's job is the recent days, the archives keep the rest.
- Not built: coarser quantisation (6 bits: 70 B against 75 for the real
  spectra at 1 s - ~7 % - for a stated 0.03 dB there, 0.8 dB on a clean
  lobe) - the exports would no longer be the logger's files.
- Offered for later, not built: the minutes-only tier ("then keep only
  per-minute summaries for N more days"): ~50-100x smaller than an archive,
  the graph's long spans keep working, nothing else does.
- CPU on a Pi 4 (estimate: deflate ~4-6x slower than this x86 per core):
  archiving a day of one VFO at 1 s (172,800 rows and seconds) ~5 s x86 /
  ~25 s Pi; at every frame (6.4 M rows) ~3 min x86 / ~15 min Pi - on the
  archive thread, once a day; reading: 1.5 us a row x86 / ~8 us Pi.


## Cost

- Storage since round 3: the study above ("Storage: what a row costs") - the
  store at 1 s ~22-42 MB per VFO and day, its archives ~2-13 MB; the
  numbers below are round 2's, measured on the fake heimdall's repeating
  buffers (optimistic for the lobes).
- Storage per VFO and day (measured row sizes, x86 build): the per-second
  history - a clean signal every second ~7.5 MB (lobe ~35 bytes deflated,
  ~135 bytes a row with the key and the minute rows); MUSIC on noise (squelch
  off, nothing there) ~150 bytes a row, ~13 MB (such seconds - conf < 0.5 -
  were kept in 16 levels until 2026-11-28: 121 instead of 365 bytes a lobe;
  at 8 bits since - "The 8-bit lobes"); squelch closed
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

2026-11-25, round 3 (the store: rotation, archives, the bearing frames,
protocol 3; branch bt3-store; TEST builds `bt3s_srv*`, ports 2978x / 2979x,
the fake heimdall with fresh noise per packet, a fake gpsd with a compass;
scripts and outputs in the job's scratch `store3/`):

- The study's stores: six scenes recorded at every frame through the real
  pipeline (clean, noise, squelch bursts, a drive with a compass, the real
  DVB-T capture replayed from heimdall's packets) + real logs + the user's
  store: see "Storage" above. Every store rotated out wholesale by the real
  code and read back: 0 mismatches over ~140,000 legacy rows and ~2,500
  seconds (`t/arch_bench.cpp`, every interval); `tools/bh_archive.py`'s
  legacy SQLite = the store's rows, all fields (30,521 + 30,672 + 7,646 rows
  identical, `t/t_tool.py`).
- The block codec (`t/codec_rt.cpp`, 2000 random blocks x 3 tables, 538,736
  rows each: noise, jumping lobes, NULLs, NaN / inf / -0.0, int64
  extremes): every row read back equal; damaged blocks (a byte flipped, cut
  short, garbage appended): 3,999 of 6,000 refused, the rest read with the
  right rows (garbage after a complete stream; a flip in deflate's padding
  bits).
- The rule (`t/rot_fuzz.cpp`, seed 20261125): 3000 histories on 589de4a - 270,310 passes (64,174
  units archived, 12,477 deleted, 38,282 archive files deleted, 6,595 held
  by the grace, 142,197 ending with only the protected chunks), 7,245
  crashes at every named point (a block written 4,644, before / after the
  archive's commit 512 / 541, a new file before its rename 318, before /
  after the store's delete 631 / 599; 1,088 segments recovered), 2,974,986
  checks, 0 failures; the same on b214af4 (the recovery's change): 0 failures. Its mutants, each
  caught: no recovery (P1, P7), no protection (P3, P4, P6), the
  newest chunk first (P1, P2b - it looped without progress until a unit that
  takes no chunk stopped the pass with an error), the retention taking the
  newest files (P2b, P4), the grace ignored by the rotation (P8) and by the
  retention (P8), the legacy rows last (P3, P4), an append to the oldest
  file (P2b, P7), a full disk deleting the store's unit before the old
  archives (P9 - missed until P9 was checked directly: P2 was off in most
  histories, which turned archives off now and then), a failed archive
  write deleting the unit (P2, P8), k_done never moved (P2 "lost in a
  crash" - missed until losses after a recovery were checked), a unit past
  its day and the protection (P3, P4, P6) - all 12 caught again on b214af4. The trim rule's own test (`t/trim_fuzz.cpp`) is
  superseded with the rule; its properties carry over: bounded (P4),
  progress (P5), the last 600 s kept (P6), oldest first (P2 / P3 - by
  recording order, so absurd stamps no longer matter at all: the fuzz's
  clocks jump by years and before 1970), trimmed and the newest span read
  in full (the receiver tests below).
- Protocol 3 against the TEST receiver (`t/contract3.py`, `t/run_c3.sh`): a
  generated 30 h x 2 VFO store of format 2 (89 MB) converted at the start,
  then rotated to 40 MB (1 archive file of 21.5 - 23.8 MB, 169,642 rows +
  seconds):
  every status field, BRG_ARCH_MB / _DAYS with the refusals and the grace,
  BRG_ARCH_LIST, the histogram trailer in frames 0-2 over the store, a span
  reaching into the archives and spans wholly archived (per second and per
  minute; flags 1 / 4 / 5 as they should be), BRG_HIST_AT with arch + hdgs,
  the live frames of 440 bytes, `GET /bearing_archive/<name>` (the file, 404
  for an unknown name and for a path outside), `arch=` (84,822 rows thinned
  by 2), `spans=` (only the rows inside, archived and in the store; a bad
  one 400), BRG_ARCH_EXPORT (169,642 rows = the list's), BRG_ARCH_DELETE (the
  list's ver moves, trimmed set): all pass.
- Seamless (`t/t_seamless.py`): the same questions before and after the
  rotation - 8 histograms (per second, per minute, frames 0 and 1), 8 lobes
  at a time, 3 exports (CSV byte for byte, SQLite row for row): identical,
  but for the lobe at a time over the WHOLE 30 h (a cap of 50,000 seconds
  looked at met a different 50,000: fixed - the archives first, in time
  order) - on 589de4a every one of the 19 answers
  identical.
- The bearing frames (`t/t_frames.py`): a static station with a fixed
  heading of 30: hf kept, relative = as recorded - 30 (median over 90 rows
  exactly 30.0), fixed = as recorded (identical cells), GPS / compass:
  coverage 0 + flag 4, hdgs and the live frame's fixed heading. A drive
  with a compass reading the course + 7 deg: both headings kept per second
  (median difference 7.00 deg, p95 0.01), every minute with hraw / hgps /
  hcmp, the compass frame identical to as recorded (the compass was used),
  the GPS-course frame turned by 7.0 deg (median over 90 rows), the fixed
  frame empty with coverage 0, hdgs and the live frame (gps / compass,
  hflags 7): all pass.
- The user's store (a copy, `t/t_mig3.sh`): the old receiver's answers
  (3 histograms, 3 lobes, a CSV export) = the new receiver's after the
  conversion; every old row kept (hashes of every old column); the OLD
  receiver on the converted store: "cannot open" (the trigger), every
  table unchanged; the new receiver again: fine.
- The running receiver (`t/t_rot_live.sh`; every fsync 50 ms through the
  shim): the uWS loop while 89 MB rotate to 40 MB: 1,330 probes, median
  2.4 ms, 99 % 2.9 ms, max 3.2 ms; while another page asks per-second
  histograms of 33 h deep in the archives: 157 answers in 254 ms median (305
  max), the loop at most 3.1 ms; 6 h: 51 ms median. CPU: the threads idle
  0.017 % (store), 0 (export, archive); during the rotation the archive
  thread 10-12 % of a core over 70 s (~7-8.4 s for ~49 MB), the store's
  0.7-0.8 % (its deletes). kill -9 in the middle of a rotation, three
  times (an archive being made, a segment's transaction open): after the
  restart every row of the 342,112 archived + ~93,500 in the store is in
  exactly one of them - 0 in both, 0 missing, 0 twice. On 589de4a the third
  trial's check could not read the archive: a crash inside an APPEND leaves
  a hot journal, and a read-only open can't roll it back - the file listed
  as damaged until a write came (fixed in b214af4: the start opens every
  archive for writing first, the listing falls back to a writer); b214af4:
  3 / 3 trials pass. Questions into an archive WHILE a rotation appends to
  it (b214af4, `t/t_append.sh`, every fsync 50 ms): 1,164 per-second
  histograms of 6 h, 51 ms median, 761 ms at most (one waited for the
  commit - the append keeps its transaction in memory, cache_spill off, so
  readers wait for the commit, not the whole append), none missed a row;
  the loop at most 3.3 ms.
- Older pages (`t/run_pages3.sh`): b31c652's page on a store rotated at its
  start - the live waterfall (678 frames of 440 bytes drawn), pointing /
  clicking in the graph, 7 days back (the archived day drawn), Earlier,
  Replay, its DoA Recording box: no exception, no console error; main's
  b705bd5 page: none.
- The earlier receiver suites (round 3 of the store's `t_all3.sh`, ported to
  this scratch: `t_old/t_all_old.sh`, on 3754d16): the reference logger
  beside the store (every frame, a 1-lap drive): 24,053 rows matched by
  stamp, 0 missed, the CSV fields as before (field 3's dBFS read at its own
  moment: 0.2 dB median; lat / lon in 58 rows: the fix moved between the two
  captures), SQLite 24,055 matched, the page's replay of every source within
  0.1 m of the reference's estimate; the legacy session sequence (22
  checks: one fails as in round 3's run - a closed SQLite file shows an
  empty -wal made by the test's own read-only reader); the noise source (0
  rows inside), a retune, a debug playback (no row stored during it), the
  power sequence, a restart (76 rows across, no gap); round 3's contract;
  8081 (377 fields) and the web mapper; main's page (all pass; "btpage2"
  failed its Start click - the test drives the Start / Stop box that
  b31c652's page shows only to a receiver WITHOUT the history: a test of
  round 2's page, superseded by `t_oldpages3.py` above); the real copy's
  migration (its rebuilt rows: 0 bearings off by > 1 deg; its histogram
  check looked for the message type 10 of before b31c652 - "no histogram
  answer" - the histograms are compared in `t_mig3.sh` instead); the old
  build's files (downloads identical); the size limit at 1 s x 12 VFOs, 0.1 s
  x 4, every frame x 6 VFOs and live every frame x 3 VFOs + a session: every
  check ok (the store rotates into the archive: e.g. 21.5 MB -> 2.0 MB at a
  20 MB limit - a converted store's whole day moved at once: bounded since
  589de4a); every frame x 6 VFOs keeps the protected last 600 s, 48.5 MB
  over a 20 MB limit (the stated overshoot); a 560 MB store with a saved
  2000 MB limit untouched at three starts; the sessions (every fsync
  500 ms: the loop at most 6 ms; rotation, a clock jump, LOG_INTERVAL:60,
  BRG_HIST:0, a store that can't open): all pass; 6 starts: no 100 MHz
  track; the clock (back 10 min / 3 h / 2 days, forward 2 days, every frame
  after a jump back, a start 1 day behind): the newest stored 10 min kept,
  the store under the limit (589de4a, with the converted days' units bounded: 17.6 - 18.9 MB of 20
  after every jump, the newest stored 10 min kept in all seven cases -
  startbehind's 7,212 rows too; on 3754d16 the first unit of a converted
  day took the whole day: 2.0 MB left, everything archived); dropped streams free their places (a
  small stream in 0.09-0.10 s after 10 dropped, no temp file left, the log
  throttled); a stalled session file: 8,756 rows dropped and counted, RSS
  +38 MB at the peak, file + dropped = the store's rows; damaged intervals
  as before; the pacing against the old logger: 1 s +0.0 %, 0.5 s +0.3 %,
  0.1 s +1.8 %, 10 s / 60 s +0.0 % (the store's grid, as in round 3).
  (`t_interval_noh`'s "no heimdall" premise did not hold in the port - the
  runner's fake heimdall was up -, its values are as before.)
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here),
  a Pi (the Pi figures are estimates), `tools/replay_validate.mjs` (node 18
  needed; the engine is unchanged).

2026-11-26, round 4 - the review of round 3 (b31c652..b8bc842: 16 findings, and
"the randomized test modelled what it should have driven"); branch bt3-store,
code 8a9d0eb, then 556c512 (read errors' messages) and f140763 (the archive
list rescans the folder); scripts and outputs in the job's scratch (`store3/t/fz/`,
`store3/out/<commit>/`):

- **The test first.** `t/fz/bh_fuzz.cpp` (described in "Properties, round
  4") drives the receiver's own code - the writer's take / flush / chunks,
  arch_pass, the drops through the worker, each_sec / each_min, the export
  job - interleaved at every named point, with returned errors (a VFS that
  fails store / archive writes, reads, syncs) and crashes, stores of format
  1 / 2 with rows stamped years ahead or before 1970, restarts, a store moved
  away, an archive of another store in the folder, starts with failing
  reads. On the code before the fixes (afff521: round 3 + the seams only)
  4 seeds x 10 histories found 1,976 failures in 18 properties (sums, `out/afff521/prefix_summary.txt`):
  R2 made-up rows 663 (finding 1), R2 rows left out 269 (7), R2 rows twice
  38 and R1 seconds twice 85 / minutes more often 44 (2's "between the
  commit and the delete"), R1 seconds / minutes missing 263 / 261 (the
  published list), P1 in both / twice 32 / 21 and P7 21 (2), P5 no progress
  335 (8), P13 18 + 17 (3), P11 1 and P12 1 (4), P14 3 (5), P16 1 (9), P17
  10 (16), P18 385 (10), P2 / P2b / P4 / P8 1-7 each - every finding the review confirmed by
  a run, and more (the readers' list of files published only after a
  rotation: rows of a file made in it missing; read errors taken for
  "nothing there" in the unit's choice). On 8a9d0eb: 12 seeds x 10 histories: 5,976 passes (2,816 units
  archived, 1,047 deleted, 3,013 archive files deleted), 761 crashes at every
  named point, 200 restarts (52 with the store moved away), 15,556 failures
  injected in 1,471 passes and 44 starts, 12,809 exports checked (42 M rows),
  37,864 reader checks, 46 restarts in a grace, 46 stores of format 1 / 2:
  766,186 checks, 0 failures (`out/8a9d0eb/bh_fuzz_total.txt`); on the
  final f140763, 12 other seeds x 10 histories: 5,535 passes (2,602 units
  archived, 869 deleted, 2,658 files deleted), 699 crashes, 181 restarts,
  10,331 failures injected, 10,877 exports checked (30 M rows), 34,737
  reader checks: 699,116 checks, 0 failures (`out/f140763/bh_fuzz_total.txt`).
- What the extended test found beyond the review, each fixed in this round
  (and each now a property): rows of a file a rotation made missing from
  the readers (the published list); a failed listing cached for good (a
  file "not readable" until its size changed - its rows missing, the limits
  not counting it); a listing that read seq 0 on a read error (cached; the
  export then took the file for another and left its rows out); exports
  that ignored a failed block or file listing (rows left out silently); a
  hot journal after a failed write: every read-only open failed until the
  next append; legacy units sized by a count x a typical row (a converted
  170 MB store rotated to 1.1 MB at a 40 MB limit; now 37.3 MB); a file of
  rows before 1970 listed t0 = 0 (an export's count skipped it); a new
  store taking the old store's chunk number of its conversion (its own new
  rows then rebuilt as old-format rows); a rotation's read error said "not
  an error" (SQLite's message read after the statement was finalized) and a
  failed state read said "the store has no id"; a repair whose count of
  uncommitted segments could not be read went on as "none" (556c512).
- **Mutants** of the fixed code (`t/fz/mutants.py`), each must make the test
  fail: 22 mutants. Caught by
  the property they test with the default scenarios (3 histories x up to 3
  seeds, `out/8a9d0eb/mutants.txt`): the readers without the commit filter
  (R1 / R2 twice), the readers on the published list (R1 missing), the
  export without adoption (R2 left out), the export's rebuild of every row
  (R2 made up), a failed delete keeping the archive's copy (P1), progress
  counted on every chunk (P5), no fallback (P14), no grace at a start (P17),
  another store's files taken for ours (P18), a stop removing the copy (P2),
  a download copied off the archive thread (`bh_unit snapshot`), questions
  not replaced (`bh_unit queue`). The rare scenarios made frequent
  (`BHF_RARE=1`: another store's archive in every history, restarts 5x as
  often, half of them with the store moved away or failing archive reads, a
  short disk in 40 % of the passes, archives off in 80 % of histories, day-sized
  clock jumps 7x as often; the fixed code under it: 0 failures in 3 x 8
  histories, `out/8a9d0eb/rare_baseline.txt`, `out/556c512_rare2_base.txt`):
  archives deleted for a disk they can't free (P13), the age limit only with
  archives on (P16), an unreadable file not said (R2 left out), the lineage
  by seq (P1 twice, P18, R1, R2: caught, not by P19's own check), the
  listing keeping failures (R2 export failed, P3, P6). The targeted tests
  (`t/fz/unit_mutants.sh`, `out/8a9d0eb/unit_mutants.txt`): the start's
  recovery taking a read error for "no segments" (`bh_unit recover`, one
  archive read failing at each of 61 positions: 3 positions lose a whole
  file - 19,482 archived rows -> 12,988; the fixed code: 61 of 61 keep
  every row), the legacy rows' read errors ignored (`bh_unit order`: 5 of 15
  failure positions archive chunks while legacy rows stay), a read error
  taken for "empty" in Delete (`bh_unit delete`: 3,220 of 4,830 rows left
  at skip >= 6), the archives' vote taken out of the north flag
  (`bh_unit north`: north 1 for relative bearings). Not caught: the store's
  chunk list's read error ignored (`read_error_is_none`) - an equivalent
  mutant: a list cut short is still the oldest chunks in order, its last
  ones are then "protected", so the unit is a prefix of the oldest chunks
  and the truly protected ones are never in it (the check stays: it makes
  the error said); and the file cap of 4 % (`no_file_cap`) in the randomized histories
  (quick and full; their limits change every pass and the files of one day
  rarely meet a deletion) - so a targeted test was added: `bh_unit filecap`
  (30,000 s x 3 tracks rotated at a 20 MB archive limit: 54 units into 14
  files, the largest 1.34 MB, every file <= 10 % + 32 KB; the mutant: whole
  days in one file, all of them deleted by the limits - 0 files left;
  `out/f140763/bh_unit_filecap.txt`).
- **The findings' own tests** (beside bh_fuzz):
  - 6: `t/fz/zoom_bench.cpp`, 400 days of one track's minutes (noise-like
    histograms): every frame 4.79 s, the frame asked 1.15 s (x86 test
    machine under load; ~4-6 s on a Pi 4 estimated); `bh_unit queue`: 200
    questions of one page while the worker was busy - 2 jobs queued, 1
    answer, for the newest (mutant: 147 queued, 200 answered);
  - 11: `bh_unit delete <skip>`: Delete one frequency with the archives'
    reads failing after 0-60 reads: the other frequency's 4,830 archived
    rows kept every time (mutant - a read error taken for "empty": 3,220
    left at skip >= 6);
  - 12: `t/fz/codec_bomb.cpp`: the reviewer's block (260 KB, "1e6 rows, 256
    MB"): refused at 4.3 MB peak (round 3's decoder: 509 MB, 1e6 partial
    rows); the largest blocks the checks accept: 10-22 MB; `codec_rt` 2000
    random blocks x 3 tables round trip, 0 failures; the reviewer's
    `rv_codec` (200k mutated blocks, 100k re-sealed hostile bodies) under
    ASan / UBSan: no error;
  - 14: `bh_unit snapshot`: 94 copies of the file being appended to during
    a rotation 200 -> 20 MB, every one a consistent archive (integrity_check,
    every block's segment there, each segment's rows = its blocks'); waits
    0.20 s median, 0.23 s max; the rotation 18.9 s with downloads, 19.4 s
    without (noise; machine loaded) (mutant - the copy made off the archive
    thread: torn copies, "integrity ''");
  - 15: a 256.8 MB archive (884,736 rows): `bh_archive.py sqlite` 34 s, 40
    MB peak, every value read back identical; `csv` 2:20, 35 MB (round 3's
    tool: ~8 kB of memory per kB of file - ~2 GB for that file).
- **The archive list followed the folder only at a start** (the page's
  reviewer, against afff521: a file restored into `bearing_archive/` while
  the receiver ran was not listed, even after `BRG_ARCH_LIST`; `arch.ver`
  never moved). `t/t_rescan.sh` on a TEST receiver: another receiver's
  archive copied in, a file that is not a database, a replacement of
  another size, a replacement of the same size AND modification time with
  other content (its day label), a truncated file, files removed by hand,
  the store's own archive moved away and restored, 200 files at once, and a
  file added without asking (the next pass must send the list). On 556c512
  (before): 12 of 14 checks fail (`out/556c512/t_rescan_before.txt`); on
  f140763: all pass - 200 new files read and listed in 84 ms, asked again
  ~200 ms (the timer's period; a stat per file), `ver` the same when
  nothing changed, the list sent unasked 47 s later by the pass. Mutants
  (`t/rescan_mutants.sh`): the identity not compared (the same-size, same-
  time replacement listed with its old day), the pass not publishing (the
  unasked file never sent), the request not rescanning (10 checks fail):
  each caught.
- **The receiver** (TEST build of 8a9d0eb; every test again on f140763 -
  `out/f140763/`: the same results - contract ALL OK, SEAMLESS, FRAMES OK,
  the migration "same" in every answer, kill -9 x 3: 0 both / 0 twice / 0
  missing, the older pages 0 errors; its timings ran with the machine at a
  load of 16-22 on 16 cores (other jobs): the loop at most 10.8-16.9 ms,
  histograms 33 h deep 558 ms median, the first rotation of the converted
  170 MB store 14.8 s - the figures below are 8a9d0eb's, on a quieter
  machine; f140763 changes no code those paths run on the uWS loop): 
  - protocol 3 (`t/contract3.py` on a converted 170 MB store of format 2,
    rotated to a 40 MB limit: 11 s, the store 37.3 MB, 3 archive files 95.3
    MB - round 3's code left 1.1 MB): ALL OK; the same questions before and
    after the rotation (8 histograms, 8 lobes, 3 exports): identical; the
    bearing frames (static, compass + GPS course): OK;
  - the user's store (a copy, 228 kB of format 2): the old and the new
    receiver answer alike after the conversion; the old one on the
    converted store: "cannot open", every table unchanged. Its FIRST rotation
    is far off (the default 500 MB); the first rotation of a converted 170
    MB store with a 40 MB limit (`t/t_first_rot.sh`): done 10.7 s after the
    start, the page's socket answering 1.2 s after it; meanwhile the uWS
    loop at most 3.4 ms and 774 per-second histograms of the span being
    archived answered in 51 ms median, 254 ms at most, none missing a row;
  - the running receiver (`t/t_rot_live.sh`, every fsync 50 ms): the
    threads idle 0.017 % (store), 0 (export, archive); the loop during the
    rotation at most 3.6 ms (the archive thread 11 % of a core over 70 s);
    per-second histograms 33 h deep in the archives 406 ms median (458 max),
    6 h 51 ms (303 max); 6 h questions while a rotation appends: 1,178, 51
    ms median, 152 ms max, none missing a row, the loop at most 4.9 ms;
    kill -9 in the middle of a rotation x 3: 0 rows in both, 0 twice, 0
    missing (363,364 archived + ~72,290 in the store);
  - older pages: b31c652's (the live waterfall drawn) and main's b705bd5's:
    no exception, no console error;
  - the earlier suites (`t_old/t_all_old.sh`: regressions, limits,
    sessions, starts, clock jumps, intervals, pacing), on 8a9d0eb and on
    f140763: 69 checks ok, and the three failures round 3 had on 3754d16
    unchanged - `leg2.sqlite` "no -wal left" (the known artefact: the test's
    own read-only Python connection makes the empty -wal / -shm) and the old page test's
    click on a recordings list b31c652's page no longer has (its own
    selector: "no element #rec-list > div:nth-child(0)").
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here;
  the Linux TEST builds (g++) of every commit: no error or warning; the
  POSIX-only stat of the rescan is under `#ifndef _WIN32` with an
  `__APPLE__` branch for the nanoseconds - not compiled here), a Pi, the
  page side.

2026-11-26, round 5 - the second review of the rotation (FINDINGS2: 3 serious
defects - an unreadable file stopped the retention for good and made every
reader fail, an older copy of the store put back lost the rows archived
since, the grace ran on the wall clock and let the store and the archives
grow without bound meanwhile -, 4 lower ones and gaps in the test). Code:
7b93e92 (the decisions), 5af55f4, 55954d2, 8f37687, 98d6a18, dabc019,
ac620b0 (what the test then found), this commit (the test history). Tests
in the job's scratch (`t/fz5/`, `t/`), outputs per commit (`out/<commit>/`):
- The randomized test (`bh_fuzz`, round 4's, extended): readers checked
  against an independent model of the feed order (epoch, legacy, the pass a
  row left in) and excused only while a failure that can touch them is
  armed - a reader that met an injected failure itself (a hot journal's
  rollback is a write) counts as touched; unreadable files of every kind put
  in and taken out (empty, text, a copy cut short, a header garbled; this
  store's files cut short or with a page overwritten, put back later); an
  earlier store copy put back; the store moved away (a fresh one archives
  meanwhile) and back; short trips (a restart after every 1-3 passes for a
  whole history) with page limit changes; limits below the newest file's
  size; failing chunk-list reads; failures of non-VFS calls (`unlink`,
  `remove`, `rename`, `statvfs`, `stat`, `lstat`, `readdir`, `fopen`, `open`
  interposed: the `.store` file, an export's output, a copy) besides the
  VFS's (writes, reads, syncs, xDelete / xAccess / xTruncate, a lock BUSY).
  New properties: U1-U4, B1-B4, G1-G2 (the grace counted in RUNNING time,
  also across restarts), P22, P4b, the age limit's newest N days (P16) and
  every chunk number naming one set of rows (B3); `HISTFAILS` lists every
  property failed in each history (the FAIL lines stop at 4 a property).
  BHF_RARE makes the rare scenarios frequent (clock jumps in 3 % of the
  seconds instead of 0.4 %, archives off 35 %, short trips 30 %, junk,
  damage, copies put back, moves and restarts 2-5 x as often, the age limit
  in 80 % of the passes, the disk short in 30 %, failures in 50 %); what it
  switches off is what those switch off: a pass with failures armed skips
  P2 / P4 / U2 / P13 for that pass, a damaged file of this store excuses
  the readers of its span (while it is damaged, and its put-back rows until
  the next pass; a row a damaged file still holds is excused from the day
  rule as from the others; a day's part is of its chunk's day, whatever its
  rows' stamps), the 10 s around a grace's end the limit checks
  (either set may be in force), a row whose (t, track) was written again
  during an export (below). "quick" = 20-80 steps a history instead of
  40-400 (nothing else differs).
- Shown failing on 4ee5876 (the final test built against it): one seed of
  10 rare histories, 33,548 checks, 1,002 failures: U1 (readers not ok /
  exports failing with junk in the folder: 331 / 266), U3 (unreadable files
  not named, not listed with what to do: 24 / 24), U4 (exports not naming
  the damaged file: 261; "try again" missing: 10; damage said to pass: 20),
  P4 / P16 (archives over their limits while a file could not be read: 30 /
  26), G1 / G2 (1 / 4), B1 (1: rows lost with a copy put back), B4 (4); a
  normal seed: the same kinds (stopped after 2 h). The reviewer's rv_junk
  (empty and text junk) and rv_restore: on 4ee5876 the disk rule deletes
  12 units unarchived and the restore loses all 1,980 seconds recorded after
  the backup; on 55954d2 the retention goes on (30 files deleted, the junk
  kept) and nothing is lost.
- Mutants (a change of the fixed code a property must catch; the histories
  it was caught in, all runs summed - `out/ac620b0/mutants_all.txt`; for
  99.9 %: ln(0.001) / ln(1 - p) histories): in every history k_reuse,
  u3_not_named, reader_never_ok, u1_junk_counts (6 / 6, rare); b4_no_notice,
  b2_no_extra 5 / 6; u4_passing_as_damage 3 / 6; u2_unreadable_stops_retention,
  g1_grace_restarts, listing_incomplete_ignored, leg_seen_off_by_one,
  g2_page_limits_at_once 2 / 6 (18 histories for 99.9 %); overshoot_off,
  passing_not_waiting, u3_damaged_deleted 1 / 6 (38); unit_spans_gap
  1 / 14; age_counts_files 1 / 18; no_recover_on_return 1 / 25;
  p22_newest_deleted 1 / 30 (204). On the histories that found their
  defects: unknown_file_not_older, sec_older_by_superset_off (B4) 1 / 2,
  decode_once_is_damage (U4) 1 / 4. By the unit tests: copy_507_off,
  copy_cap_off, copy_counts_as_used, q_any_vfo, u4_count_forgotten,
  remove_failure_skipped (P2b: `rmfail`), sec_truncates (`sec1969`). Not
  caught in the random histories run (6-35 each): newest_span_known,
  b1_numbers_trusted, b3_no_k_next, b3_unreadable_numbers_forgotten,
  unknown_passing_skipped, p4b_read_error_is_none, u4_damage_as_passing,
  rebuild_chunk_mixed, name_taken_on_error - four of them guard defects the
  test itself found while it was being written (on a test since changed;
  replayed today the same seeds take other paths), the others are guards no
  history of these runs reached - each of them, and the rare ones above
  (unit_spans_gap, age_counts_files, no_recover_on_return,
  p22_newest_deleted), is caught every time by a directed test (below).
- Unit tests with the real threads (`bh_unit`, each its own process): a
  frequency's delete with the archives' reads failing; 2,545 downloads of
  the newest file while a rotation of 200 -> 20 MB appends to it - every
  copy a consistent archive, the rotation 23.5 s against 18.9 s without
  downloads (a download running all the time; the machine shared), never
  waiting for a copy (a copy waited 0.23 s at most); a page's questions
  bounded (one per kind and VFO, VFO numbers 0..15 - 1,000 numbers asked:
  <= 32 queued); the copies (a held copy is never a reason for the disk
  rule: a pass with 50 MB held on a disk 48 MB over the reserve archives
  and deletes nothing; 507 one byte below the room, 200 at it; the cap
  refuses a copy over 1 GB held, takes one at it; the bytes given back when
  sent); a passing error lasting 4 passes with a restart after each: damage
  from the 4th (the count kept in `arch_known`); the archive limit halved
  with every removal failing (`unlink` / `remove` interposed): nothing
  deleted, the status names the oldest file - and without the failure 7 of
  14 files deleted, oldest first (`rmfail`, `rmok`); frames at -1500, -500,
  1500 ms in the seconds -2, -1, 1 (`sec1969`). Under ThreadSanitizer
  (clang 14, the three bearing files and the test instrumented, ASLR off):
  3 reports, all in the test's own fault-injection globals (`fz::plan`,
  `fz::armed`, `fz::methods`), none in the code.
- The receiver (TEST build, real threads): `t/t_restore.sh` - an older copy
  of format 2 put back after its first rotation: the status says once that
  an older copy was found, 0 rows lost, 0 in both, 0 twice (on 7b93e92:
  every row archived a second time under a new store id - the defect above);
  the store moved away and back: 0 lost, 0 twice; `t/t_stress.sh` - 12 min
  of a 20 MB store and 20 MB of archives rotating all the time, a page
  asking histograms and the list (~2,150), exports (~700) and downloads
  (~1,250) in loops, junk put in and taken out, kill -9 every 40-120 s (8-10
  kills): 0 rows in both, 0 twice, every archive passes `quick_check`, the
  store under its limit; `t/t_days.sh` (junk named for a day is no part of
  it, listed in no day with what to do, the status names it, Delete works;
  a part of the day damaged: the day's open and delete refused naming it);
  `t/t_rescan.sh` (a file added by hand reaches every page by the next
  pass); the contract (`run_c3`), the frames, the migration, the first
  rotation, the rotation under load (`t_rot_live`, `t_append` - now with
  `KRAKEN_LOGRET_GRACE_S=2`: with the full grace a page's limit applies
  after 10 min of RUNNING and nothing rotates in the test's minutes, as
  decided), kill -9 in a rotation x 3 (0 lost, 0 both, 0 twice), the pages
  (b31c652's, main's: no error); the old suites: 69 ok and the three known
  failures as on f140763. On ac620b0 again: t_restore, t_days, t_stress,
  t_rot_live (the loop at most 3.5 ms while rotating).
- The long run, sized by time (fresh seeds, 5-6 at a time, normal : rare
  4 : 1, every 10th normal seed full-size): 3 h on 5af55f4 - 473 histories
  (25,201 passes, 3.06 M checks, 21.9 M failures injected, 2,549 crashes,
  3,623 restarts, 433 stores moved away, 462 copies put back) - it found the
  defects fixed in 55954d2 / 8f37687 and 3 gaps of the test; 3 h more on the
  code that followed: 168 histories on 8f37687 with the test as frozen (4
  failing - all gaps of the test, replayed clean with it fixed), 104 on
  8f37687 with the test fixed (3 failing: a damaged file put back after a
  fresh store began - fixed in 98d6a18 -, two gaps), 371 on 98d6a18 (16
  full, 275 quick, 80 rare; 20,948 passes, 2.64 M checks, 20.9 M failures
  injected, 2,323 crashes, 2,801 restarts, 308 stores moved away; 7 failing:
  the two defects fixed in ac620b0 - the store moved back after a fresh
  store archived, a block read once wrong -, a row whose key was written
  again during an export (accepted, above), two gaps of the test, two
  replayed clean with the test's later fixes); the mutants' runs found one
  more on 98d6a18 (an older copy in one segment with newer rows: dabc019).
  Then on ac620b0: 1 h (the time left; 4 at a time beside the mutants): 161
  histories (6 full, 120 quick, 35 rare; 8,970 passes, 0.99 M checks, 10.4 M failures injected, 860
  crashes, 1,114 restarts, 136 stores moved away), 2 failing - both gaps of
  the test, replayed clean with it fixed: the age limit's newest N days
  counted without a file damaged by a page inside that the code still lists
  (its day is one of them), a day's part labelled by its chunk's day while a
  row in it is stamped a day earlier (the clock went back within the chunk).
  What the size means: for a defect that shows in one history of N, a run
  of H histories sees it with 1 - (1 - 1/N)^H; 161 histories (the final
  code alone): N = 30: 1.00, 100: 0.80, 300: 0.42, 1,000: 0.15; 532 (98d6a18 and ac620b0 - the same but for two narrow rules):
  100: 1.00, 300: 0.83, 1,000: 0.41; 1,277 (all five runs - the code changed
  between them): 300: 0.99, 1,000: 0.72, 3,000: 0.35
  - and the mutants above give the scale of N: most defects of this round
  showed in 1 of 2-30 histories, the rarest (P22's, B4's in one segment, the
  damaged file put back after a fresh store) in about 1 of 30-400.
- Directed tests (after the review of the mutant table: a guard the random
  test sees once in 14 histories or rarer is not protected by a run of a
  few hundred): each guard's scenario scripted in `bh_unit`
  (`t/fz5/bh_directed.inc`) - the real code, the fault at the exact call (a
  failing `stat` of ONE file; a file held by another connection's exclusive
  lock - SQLite's BUSY, a passing error; the store's reads failing from the
  n-th on), the state checked at the end; each fails every time with its
  mutant (run twice) and passes without:
  `ol_age` (the age limit keeps 2 DAYS of 3, the middle day in 2 files:
  age_counts_files deletes one of them), `ol_p22` (a 0.5 MB limit, the
  newest file 1 MB: p22_newest_deleted deletes it), `nu_rbk` (chunks 1-5,
  rebuild_k 2: the unit 1-2; rebuild_chunk_mixed 1-5), `nu_gap` (chunks
  1-3, 5, 6: the unit 1-3; unit_spans_gap 1-6), `nu_p4b` (decision 8: 3,000
  chunks, the store's reads failing from each of 220 points on - every
  answer the same unit or an error; p4b_read_error_is_none: "nothing to
  move" with no error at the 4th, the store would grow without one),
  `sf_newest` (this store's newest file held at a start: missing for every
  span; newest_span_known: only its known span), `sf_unknown` (a file whose
  state the start lost, held: missing for every span, the limits wait;
  unknown_passing_skipped: not missing - junk), `u4_dmg` (an archive without
  its segment table: damage; u4_damage_as_passing: "try again"),
  `name_err` (a new part of a day whose first part's `stat` fails: that part
  kept, the new one named after it; name_taken_on_error: it is REPLACED - a
  new inode, seq 1 -> 6), `rc_collide` (the store moved away, a fresh store
  of the lineage archives chunks 14-26, the store - chunks 14-15 - moved
  back: its chunks move to 27-28, 6,327 rows kept, the notice;
  b1_numbers_trusted: 2 numbers in the store and an archive), `rc_knext`
  (an older copy, k_next 16, put back after the store archived up to chunk
  28: k_next 29; b3_no_k_next: 16), `rc_unread` (the same with the newest
  archive held while the recovery runs - the listing knew it: 29;
  b3_unreadable_numbers_forgotten: 27), `rc_return` (the same copy put back
  while the newest archive is held at the START - the receiver's own start
  and pass: after the pass k_next 29 and the notice; round 6: held for 4
  passes first - the recovery waits, then completes without it - , the
  store under its limit; no_recover_on_return /
  foreign_file_no_recover: 27). `rc_return` failed on ac620b0 - the defect
  above, fixed in 30070e0. All 27 `bh_unit` tests (14 + 13) on 30070e0:
  ALL OK; under ThreadSanitizer: 3 reports, all in the test's fault-injection globals. Then 30 min of fresh seeds on 30070e0 (5 at a time): 146
  histories (8,277 passes, 0.96 M checks, 8.4 M failures injected), no failure.
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here;
  the code added is standard C++ and SQLite - the POSIX-only stat of the
  listing is under `#ifndef _WIN32` as before), a Pi, the page side.

2026-11-27, round 6 - the third review (FINDINGS3: 2 serious - a rotation cut
by a crash archived a second time when the cut file could not be read at the
next start, a loosened limit deleting for 10 min -, 5 lower, and the excuses
of the randomized test). Code 6d8706f; tests in the job's scratch
(`t/fz5/bh_directed.inc`, `bh_directed2.inc`, `t/`), outputs per commit:
- Every finding as a scripted `bh_unit` scenario on the real code, failing on
  ac620b0 and passing on 6d8706f (`out/ac620b0/directed_r6.txt`,
  `out/6d8706f/directed.txt`), each with a mutant of the fix caught
  (`out/6d8706f/mutants_topup_E*.txt`): `rec_lock` (the reviewer's sequence: a
  cut between the archive's commit and the store's delete, the cut file held
  at the next start, then readable: ac620b0 7,110 rows twice; 6d8706f nothing
  archived while held - "the recovery is incomplete ... the rotation waits" -,
  then every row once; recover_skips_unreadable), `rec_bound` (held 5 passes:
  the rotation waits 3, works from the 4th, every row once after;
  wait_unbounded: waits all 5), `rec_damaged` (cut short for 5 passes, then
  its good copy put back: the unit archived again meanwhile, the overlap
  settled - every row once; no_archive_dedupe: 7,110 twice), `rec_fail` (the
  start's recovery fails - the folder can't be listed -, the next unit goes
  into a new file: every row once; start_ignores_incomplete: 7,110 twice),
  `gr_on` / `gr_mb` / `gr_amb` / `gr_days` (archives switched on, the store's
  and the archives' limit raised, the age limit removed - nothing archived,
  deleted for the old limit: ac620b0 deleted a unit / 6 files / 1 file;
  grace_old_in_force), `gr_tight` (a tightening still waits - passes on both;
  grace_new_in_force), `junk_lasting` (the reviewer's chmod 000 copy: after 4
  passes no reader needs it, the limits don't wait, listed with its text;
  lasting_unknown_needed), `copies_disk` (the disk short only by a held copy:
  the copy taken back, archived, nothing deleted; copies_count_free),
  `copy_stop` (a copy waiting for a lock another program holds: the stop takes
  0.6 s, the download 503; ac620b0: the stop waited for the lock and the
  download was a whole file; copy_ignores_stop), `day_inuse` (Delete of a day
  while a part is copied: refused, nothing deleted; ac620b0 deleted all 9;
  day_delete_in_use), `newer` (an archive of version 2: "written by a newer
  version ...: kept, not read"; newer_as_damage).
- The reviewer's two mutants: `rc_fewer` (a store moved back with fewer rows
  than the colliding segment - compare_by_count deletes all 3,188 of its rows)
  and `p22_pass` (the size limit below the newest file's size, without and
  with a newer file made in the pass - newest_deleted). The excuses:
  `exp_clean` (an export of the store's last minutes while every archive read
  fails - it FAILED on ac620b0, reading every archive of the store: fixed, an
  export reads only the archives its span touches; export_reads_all),
  `rd_clean` (a reader over a span without a damaged and a held file: ok,
  complete - on both); the rest in the doc above ("What the randomized test
  excuses").
- The 13 directed tests of the step before (nine guards the random runs did
  not reach, four rare): their mutants again on 6d8706f, every one caught
  (`out/6d8706f/mutants_topup_F*.txt`). All 45 `bh_unit` tests on 6d8706f: ALL
  OK; under ThreadSanitizer 4 reports, all in the test's own fault-injection
  globals (one new: a held file's release, `fz::Off`, in `day_inuse`)
- The randomized test: G2 rewritten (within a grace, per limit the looser of
  the applied and the page's limits in force; a change that deletes less
  applies at once - the test follows the code; new: "the store moved rows the
  looser limits keep" - nothing leaves a store under them), the grace's
  mutants in both directions against it: grace_old_in_force_fz (the applied
  limits in force, no loosening at once) caught in 4 of 18 histories (P4 / P2
  / P16: the old limit deleting what the new one keeps), grace_new_in_force_fz
  (the page's limits at once) in 4 of 18 (P2 "lost with archives on", G2) - 28
  histories each for 99.9 %; the directed tests catch both every time. To
  reach them, half of the test's page changes are now relative to what is
  there (a limit raised over the store / the archives or lowered under them,
  archives on / off, the age limit off / 1 day), and the new check P4c says
  outside a grace what G2' says within it. The standard-size run on 6d8706f: 3
  normal seeds x 10 histories, 1 rare x 10, 1 full x 3 - with the test as it
  was then (G2 rewritten, P4c): 302,129 checks, no failure; with the final
  test (the relative changes, the fix below): 77,584 + 59,333 + 34,888 +
  32,155 + 62,393 checks, no failure. One hour of fresh seeds: 196 histories
  (6 full, 150 quick, 40 rare; 10,455 passes, 1.22 M checks, 5.4 M failures
  injected, 1,041 crashes, 1,355 restarts, 174 stores moved away), 1 failing -
  a gap of the test: it kept its record of a damaged file the code had deleted
  (a page inside: the code could not know) and skipped the new archive that
  took its name - 65 rows "lost in a crash"; replayed clean with the record
  dropped when the name's inode changes.
- The receiver (TEST build of 6d8706f): `t_restore` 3 OK; `t_stress` (12 min,
  9 kill -9: 0 rows in both, 0 twice, every archive passes `quick_check`) OK;
  `t_rot_live` (the loop at most 4.7 ms while rotating; 0 in both, 0 missing);
  `t_days` OK (its sources made again - 14 parts a day, the precondition now
  10 or more); the contract (`run_c3`) ALL OK, its grace check changed with
  decision 2 (a raised `BRG_ARCH_MB` applies at once - `arch.grace` 0 -, a
  lowered one has the grace, back to the applied ends it).
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here; the
  code added is standard C++ and SQLite; uWS's `res->close()` as used before
  in the same file), a Pi, the page side.

2026-11-27, round 7 - the fourth review (FINDINGS4: a spare copy of an archive
took the original's rows; a recovery that could not complete stopped the
rotation for good; archives switched on deleted the files there at once; a
finished download could be closed; two lows). Code 25a25b9; tests in the job's
scratch (`t/fz5/bh_directed3.inc`), outputs per commit:
- Every finding as a scripted `bh_unit` scenario, failing on 6d8706f and
  passing on 25a25b9 (`out/6d8706f/directed_r7.txt`,
  `out/25a25b9/directed.txt`), each with its mutant caught
  (`out/25a25b9/mutants_topup_K*.txt`): `dup_before` (the reviewer's
  rv_dupcopy: spare copies named `<day>-bak.bha`, `0copy.bha`; 6d8706f emptied
  the original - deleting the copies left 0 of its rows; now the copies are
  listed "a copy of <file>: not counted", no reader reads them, the original
  keeps every row; same_seq_rewritten, copy_read), `dup_after` (names sorting
  after: 6d8706f kept the original but read the copies too), `dup_three`,
  `dup_overlap` (a copy of the cut file that also has a true overlap with the
  file the unit was archived into again: the cut file and its copy keep every
  row, the later file's duplicates of it go; keep_later), `dup_during` (a copy
  taken while a rotation appends to the file - mid-transaction), `dup_trunc`
  (a copy cut short: listed as damaged, the original intact), `mins_later`
  (the later file's minute rows of the overlap made more complete: they stay -
  a row leaves only when an earlier file holds the same row; key_only),
  `rec_badblock` (the reviewer's rv_damagedcut: one block of the cut segment
  does not decode - 6d8706f waited for ever; now the file is damage after its
  second failed read, the recovery completes without it, the rotation runs
  from the 2nd pass; decode_never_noted - one of the two notes alone is
  covered by the other, decode_not_noted is not caught), `rec_wfail` /
  `rec_full` (an overlap to settle, every archive write failing / the disk
  full - from the start on: the rotation runs from the 4th pass, the store
  bounded; when the faults are over the recovery completes, every row once;
  recover_waits_forever), `rec_sread` (the store's reads failing in every
  recovery: the same; recover_waits_forever_sread - state_read_is_none, a
  failed read of the store's state taken for "nothing to recover", is not
  caught: the next pass's recovery runs anyway), `gr_on_small` (archives
  switched on with a limit half of what is there: within the grace nothing
  deleted, the store archives at once - 6d8706f deleted files; on_is_looser,
  retain_new), `gr_on_big` (a limit larger than what is there: a grace that
  deletes nothing - passes on both).
- The download's flag (finding 4): no test on the HTTP side - `bh_unit` has no
  uWS loop; the receiver's `t_stress` (~1,250 downloads, the disk never short)
  does not reach the race.
- All 58 `bh_unit` tests on 25a25b9: ALL OK; under ThreadSanitizer 5 reports,
  all in the test's own fault-injection globals.
- The randomized test: W1 checked around every pass (and the start a crash in
  it brings) - every file by name, copies too: a row it held and holds no more
  must be in a file of an earlier seq of its store or in the store, or
  replaced by the user's doing; spare copies made (names sorting before and
  after the file's), renamed, cut short, deleted at random steps (a copy of a
  file the limits deleted is deleted with it: the test's model of rows does
  not follow a resurrected file); G3 in the grace check (within a grace after
  archives were switched on no file deleted by the limits, no size bound
  checked on them). Mutants: same_seq_rewritten_fz (copies taken for files of
  the store, the same-seq overlap allowed) caught in 5 of 6 rare histories -
  by the readers (R1 seconds twice, R2 rows twice: the copies read), not by
  W1: a row still leaves only for an EARLIER seq; keep_later_fz,
  on_is_looser_fz, retain_new_fz not caught in 6-12 histories each (an overlap
  needs a cut rotation, a damaged file and its return; archives switched on
  needs a history with archives off and files there) - each is caught every
  time by its directed test. The standard-size run: 3 normal seeds x 10
  histories, 1 rare x 10, 1 full x 3 on 25a25b9: 36,258 + 96,761 + 79,342 +
  37,128 + 50,321 checks, 1 failure - a gap of the test (P11 judged a damaged
  file the test put back by the limit in force, not the one it grew under: its
  record of that limit went with the damage; kept now). One hour of fresh
  seeds: 220 histories (10 full, 160 quick, 50 rare; 12,623 passes, 1.56 M
  checks, 8.4 M failures injected, 1,237 crashes, 1,780 restarts, 200 stores
  moved away, 255 spare copies made, 32 renamed, 46 cut short, 31 deleted; 450
  page limit changes, 214 relative to what is there), 1 failing - a gap of the
  test: the status named a file that was readable again in the last pass's
  error ("the recovery is incomplete (the archive <name> ...)" stays until the
  next pass tries again - one pass stale at most); replayed clean with that
  excused.
- The receiver (TEST build of 25a25b9): `t_restore` 3 OK; `t_stress` OK (12
  min, kill -9: 0 rows in both, 0 twice); `t_days` OK; `t_rot_live` (the loop
  at most 6.9 ms while rotating; 0 in both, 0 missing); the contract
  (`run_c3`) ALL OK (65).
- Not run: the Windows / macOS / glibc syntax checks, a Pi, the page side.

2026-11-27, round 8 - the fifth review (FINDINGS5) and the design rule (ID):
every piece of evidence from a CLEAN export of f4d20dc (`git archive`, built in
scratch; the harness sources saved next to the outputs, `out/f4d20dc/harness`).
- Directed tests, each failing on 25a25b9's clean export and passing on
  f4d20dc's: the reviewer's A (`cp <day>_3.bha <day>_10.bha`: the original stays
  the file, the unit is appended there, the spare is a copy - never written;
  deleting it loses nothing: 4200 of 4200 recorded seconds read once, before
  and after) and B (a spare `x.bha` of the newest part, the original locked
  by another program while a rotation runs: the unit goes into a new part, the
  spare is never written; with the lock gone and the spare deleted 3000 of
  3000 once); a spare with more segments than the recorded part (an older
  copy of the part put back under its name: the part listed "replaced", the
  segment it lacks read from the spare - "holds recordings the recording's
  own files lack" -, the spare never deleted by a tiny limit); the newest part
  moved over by an older copy of itself while a unit is written into it (the
  check after the commit: "the unit stays in the store", none of the store's
  1860 seconds lost, what the older copy lacks flagged); a spare of the newest
  part named as the next day's first part (`<day+1>.bha`: never written or
  deleted; the limits delete its file - its rows read from it); the
  reviewer's `rv_damagedcut` (one block of a cut segment garbled: the recovery
  completes at once, the rotation runs, the file is "partly damaged", 600 of
  600 seconds of its other unit read, every recorded second once); finding 4
  (the cut unit archived again with no recovery: a new part, no file with two
  segments of the same chunks); finding 2 (`rec_restart`: the store's reads
  failing in every recovery, a new PROCESS after every pass: the rotation runs
  from pass 4 - on 25a25b9 never); `hand_kept` (a renamed part and a spare
  whose file went: never deleted by the size, age or disk rule; the totals
  add up), `hand_overlap` (a later part renamed by hand, overlapping the cut
  file put back: it keeps every row, no row read twice). The earlier directed
  tests pass on both.
- All unit tests on f4d20dc: 61 tests, 81 checks, all ok. `all_keys` counts what readers read
  now (the plan's segments that left the store): a cut segment's leftover
  and a file the user keeps may hold rows twice on disk - no reader reads
  them twice.
- The fifth review's `rec_sread` on a clean 55975f0: passes 3 of 3 with the
  saved harness built as the round-7 runs were (`-DHAS_R7`); the reviewer's
  build left out `-DHAS_R7` (its `mk_mut.py`: `-DHAS_CHUNK_CAP -DHAS_RUN_GRACE
  -DHAS_R6`), so `g_test_after_recover` - the hook that disarms the store-read
  faults after the recovery - was not compiled in, the faults stayed armed
  through the pass and the store's size read failed from pass 4: the test's
  build, not the code.
- The randomized test: the model's archive rows are the rows the readers'
  plan reads (a row it hides or reads twice shows as lost / twice); V1 (a row
  a readable file of this store holds in a segment that left the store is
  read, or the user removed it); N1 (no file the record does not name is
  written or removed by a pass - its contents hashed around every pass); N2
  (the status' totals add up); P7 over the recording's own segments; user
  actions at any step: spare copies under names sorting before and after,
  program-style names of the day (`<day>_<10+n>.bha`, `_<1000+n>`) and of the
  next day, renamed, cut short, deleted (the rows only they held: the user's
  doing), a part renamed by hand, an older version of a part put back under
  its name (copied over: the same inode; moved over: another), damaged files
  put back, stores moved away and back. Found and fixed on the way: exports
  skipped a part being made (a reader's plan skipped segments not yet left -
  never for a recorded part or one being made now); a name used again after
  its part was deleted kept the record's entry (flagged every span); a part
  adopted after a crash newer than the record's newest - the next unit went
  into the older part (P7: no file older than the newest of the store is
  appended to); an unrecorded damaged copy failed exports and readers (it
  stops nothing now); without a record (not loaded yet) an unreadable file of
  the store now counts as before (`sf_newest` on 37e7070); the check after the
  commit failing on a stat error left the unit's segment in a new part with
  the store holding its rows (seed 302 rare, on 95650b9); the recovery left a
  renamed part's chunk numbers out of the store's numbering - with an older
  store put back its new chunks could take them (and the kept file's rows be
  hidden once those were archived) - fixed in f4d20dc (902cf5a's hour, seed
  12042). Gaps of the test fixed on the way: B3 judged by the rows readers
  read, not by what a file holds; P13's bytes without a file damaged with a
  page inside that the code still reads; P1 strict while the recovery is due;
  an export across a user's rename or move counts as a file gone. The standard-size
  run on f4d20dc: 3 normal seeds x 10 histories, 1 rare x 10, 1 full x 3 - 55,061 + 106,846 + 73,482 + 50,509 + 74,341 checks, 1 failure, a gap of the test (an export across the user's rename of a part: a name holding another file now - "try again" is right; the harness counts a user's move during an export as a file gone now); the seed replayed with that: 0 failures. One hour of fresh seeds: 246 histories (13,268 passes in the finished seeds, 1.81 M checks; 304 spare copies made, 46 renamed, 49 cut short, 48 deleted, 87 kept after their file went, 134 parts renamed by hand, 10 older versions put back under their names), 2 failing - the same gap of the test as the standard run's; both seeds replayed with it fixed: 0 failures.
- Mutants on f4d20dc's clean tree: the directed tests' - 8 of 8 caught (K1 segments ignored, K1 no check after the commit, K3 limits on unrecorded files x2, K4 the plan ignored, the newest by the listing, D1 bad block as damage, D1 verdict guessed); bh_unit's -
  3 of 3 (K3 limits on unrecorded: hand_kept; the failure count in memory: rec_restart; D1: rec_badblock), and K2 (the settlement on unrecorded segments): hand_overlap; the randomized test's (seeds 301, 302, 10 histories each, the
  rare scenarios frequent) - K3 limits on unrecorded files caught in 11 of 20 histories (N1), the readers' plan ignored in 1 of 20 (R1 twice - every time by the directed test more), a reused name's record entry kept in 1 of 20 (R1 / R2); K2 (the settlement on unrecorded segments) in 0 of 20 - it needs a true overlap, caught every time by hand_overlap.
- The receiver (TEST build of f4d20dc's clean export): t_restore 3 OK; t_stress OK (12 min, 10 kills: 0 rows in both, 0 twice, every archive readable, the store under its limit); the contract (run_c3) ALL OK (63).
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here), a
  Pi, the page side.

2026-11-28, round 9 - the sixth review (a recorded file missing from one listing was forgotten for good), D2 (a
skipped block was never listed when the folder was rescanned first - the PAGE worker), the conservative migration:
every piece of evidence from a CLEAN export of cfc4df8 (`git archive`, built in scratch; the harness sources saved
next to the outputs, `out/cfc4df8/harness`, `harness_long2`).
- Directed tests (`t/id/id_tests.cpp`), each failing on f4d20dc's clean export and passing on cfc4df8's (36 checks, 0
  FAIL; on f4d20dc 20 FAIL in exactly these): `forget` - the reviewer's sequence: 15 recorded parts, the folder away
  for one complete listing and back: 15 recorded again (0 on f4d20dc), the 2 MB limit deletes the OLDEST, a disk short
  by 3 MB deletes files, not units; `unmounted` - a start with the folder empty (a drive not mounted yet): the parts
  listed missing meanwhile, recorded again when it is back, the limit takes the old parts first; `away_long` - one part
  away for many passes while the limits run past it: forgotten in its place, back it is kept by hand, never deleted;
  `fewer` - a part back with fewer segments: the recorded part, replaced (K5), the next unit a new part, what it lacks
  said; `migrate` - a spare of a part and the part unreadable at that moment: neither recorded, the status says so
  once; `migrate2` - two readable files of one part: the one the store knew recorded, the spare not, also when a run
  that stopped before the record was made listed the spare; `a1spare` - an older store copy put back, a part made since
  with a spare sorting before it: neither adopted (f4d20dc adopted the spare); `badkept` - a bad block listed from its
  second failure, still after a start, not after the file changed. The older directed tests (a, b, more, replaced_mid,
  otherday, damagedcut, twice) pass too.
- D2 on the TEST receiver (`t/t_d2.sh`): a rows block of an archived day damaged; (A) BRG_ARCH_LIST before any read,
  then the day streamed 3 times; (B) the reads first. On cfc4df8 22 ok, 0 FAIL: every stream 200 with 430 of 860
  lines and `X-Kraken-Partial: some of the archive 2026-11-25.bha could not be read (a block that does not decode)`,
  the list pushed unasked with `bad_blocks` 1 after read 2, and 5 further listings keep it, in both orders. On
  b583bb1: 13 FAIL - no header, and in order A no listing ever shows the block (the PAGE worker's finding).
- All unit tests (61 tests, 81 checks, 0 FAIL); contract 3 (65 ok); t_restore 3 OK; t_stress OK (12 min).
- The randomized test with the user action "a file / the whole folder away for some passes and back" (F1: a recorded
  part back after a listing that lacked it is recorded again - unless the limits reached it, a crash or another store
  generation came meanwhile; "a listing that lacks a file never changes what the limits may delete once it is back"):
  the standard size (3 normal seeds x 10 histories, 1 rare x 10, 1 full x 3: 44,915 + 103,801 + 69,061 + 41,179 +
  72,292 checks) 0 failures; the seeds that failed on the way, replayed: 9524, 9525, 9531, 13008, 13009, 13019, 14009,
  14020 - 0 failures. Mutants: the directed tests' 13 of 13 caught (the round-9 ones: absent forgets - forget,
  unmounted; missing not in the limits - away_long; the migration takes any - migrate2; an unsure seq ignored -
  migrate), the randomized test's "a listing forgets" mutant caught in 4 of 20 histories (F1).
- 30 minutes of fresh seeds, twice: seeds 15001+ (111 histories, 802,861 checks): 1 failing history, a gap of the
  test (a part the user replaced by an older version - the readers are told what it lacks, K5 - not excused; fixed in
  the harness, the seed then 0 failures); seeds 16001+ with the harness fixed (119 histories, 828,865 checks): 1
  failing history, OPEN - P5 "the rotation made no progress" in the first pass of a format-1/2 store (seed 16025 rare,
  history 5): one legacy step left (leg_step 0 -> 1), the next legacy unit made no progress; the pass says so, nothing
  is lost (no P2), the next pass goes on. It fails the same on b583bb1 and 0ad8d5b - older than this round's later
  fixes; not diagnosed further.
- Found and fixed on the way (each with its seed above): a reader skipped the rows of a file of the store's lineage
  back in the folder while that pass's listing failed (k_next rule, 9524); A1 adopted a spare by the name's order
  (13008); the journal unwritten when its open failed (13019); a minute row moved to a later chunk made an older store
  copy's chunk "other rows" (13009); an export kept its start plan for the files it had (9531); a part renamed by the
  user and removed under that name by another store copy (14009); an unrecorded file with a passing error left an
  export 200 without its rows (14020). Gaps of the test fixed: F1 across another store generation, R2 for rows put
  back (back_wseq), P22 with a newer recorded part missing, B4 counting one segment of two files twice, K5's readers.
- Not run: the Windows / macOS / glibc syntax checks (no MinGW / zig here), a Pi, the page side.

### Earlier frequencies (2026-12-04)

- Cost, x86 (the dev machine), a store made by the real worker to the default 500 MB (498 MB: 2.26 M seconds' rows,
  37,684 minutes' rows, 411 tracks - 4 VFOs retuned every 20 min among 400 frequencies): the store scan (`SELECT
  DISTINCT track FROM mins`, on the archive thread's own connection) 11.9 ms median, 12.5 max, page cache warm - it
  reads only the minutes' table, 13 MB = 2.6 % of the file (cold on a Pi's SD card: estimated ~0.3 s, not
  measured); the list rebuilt under the shared lock with 300 archive files x 60 tracks listed 0.47 ms; the
  `BRG_HIST_TRACKS` answer (411 entries, 31.6 kB) 0.9 ms and the whole status 0.5 ms on the uWS loop; the worker's
  5-s write 1.51 ms median alone, 1.91 ms while scans ran back to back (WAL: the reader never blocks the writer).
- The list against a plain model (bearing_history.cpp with BHIST_TEST): random retunes within / past RETUNE_HZ and
  CLAIM_HZ, ties, VFOs added / gone (GONE_MS), talker tracks, deletes by VFO / track / unknown track / all,
  rotation into archives with varying limits (archives on and off), scans with writes and deletes made during them
  (1-150 s), failed scans, restarts; checked after every step: the list = the model's, by (frequency, id),
  `ready`, not ready -> empty, the version moves exactly when the list does, the answer's format, the status'
  `tracks_ver`. Seeds 1-12 x 300 steps: 0 failing. 19 mutants (archives ignored, store ignored, sorted by id, the
  tie order, the version's three rules, the scan's three replays, flush not noting, delete keeping the set, ready
  early, talkers listed, archive minutes not counted, the claim tie, a list while not ready, a failed scan as
  ready, the set forgotten before the delete's own flush): 19 caught (seeds 1-8 x 200 steps). "Tracks written
  during a scan" was caught only once the mid-scan writes spanned a minute; "archive minutes not counted" needs a
  file holding only a track's minutes (seed 5); "readiness not compared" by a directed first scan of an empty
  store (the list empty before and after).
- Found by the page test, then by the harness once half its deletes came with closed rows not yet written: a
  delete flushes those rows first, and that flush noted their tracks as holding data again after the delete had
  forgotten them - a frequency deleted within a minute of its VFO leaving stayed listed, empty, until the next
  scan. Fixed (the tracks forgotten after the flush and the rows' deletion).
- Wire (a TEST receiver + fake heimdall): the T forms answered with vfo -1 and the track; `T0` / `T-3` / `T 2` /
  `T5x` / `t5` / `16` / `-1` dropped (`T 2` was read as track 2 until stoll's leading space and sign were
  refused); bursts of 60 / 40 questions by track answered 1-4 times with the newest among them; unknown /
  malformed deletes refused; a delete by track removing only that track.
- Page (headless Chromium): the group after the VFOs, pick, the view's end, End, scrub / click with the lobe in the
  live plot's place (not the DoA display), zoom, frame, Replay, Export holding only that frequency's rows, Delete by
  track, the pick remembered across a reload, a VFO tuned onto it taking the selection, a deleted pick falling
  back to the VFO. Compatibility both ways with main's receiver and main's page, as in "Earlier frequencies".
- Not run: a Pi, the Windows / macOS / glibc syntax checks, a real KrakenSDR.
- Fix round (an independent review, same day), each finding a test first, run on the page before and after
  (headless Chromium, the receiver's messages injected through the page's own entry points):
  - the moment's lobe in a REPLAY was drawn mirrored and turned by the heading (the log's spectrum is
    counter-clockwise from the front): a table of 6 replay rows (frames recorded / relative / GPS / compass, with
    and without a heading) and 10 stored moments (5 frames x heading or none), an asymmetric lobe at 63 deg
    relative: lobe maximum = peak line = graph bin in all 16; the old drawing put into the new page fails 6;
  - the side panel per status with 0 / 100 / 400 earlier frequencies, the window closed: before 0.14 / 8.5 /
    45 ms (`bhRenderSide`), 0.46 / 14 / 47 ms (`bhOnStatus`); after 0.19 / 0.16 / 0.17 ms and 0.65 / 0.62 /
    0.70 ms (3 runs: 400 within 0.5 ms of none every time); the group built again at every call fails it;
  - the list's version moving twice a second for 20 s: window closed 0 fetches (before: 3-5), window open at most 8
    (at most one per 3 s) and the newest version held in the end; fetching at every move fails both;
  - a removed VFO's last frequency listed; a reconnect asks the pick's histogram once the list is known; the
    takeover at End (live, Now lit) and moved back (stays, Now unlit); a track with the picked id but another
    frequency falls back, within 1 Hz kept; a list never ready: after 15 s the VFO choice with its histogram, the
    pick remembered, a ready list brings it back; the empty state's texts; the select 115 px for "1296.0125 MHz"
    at 1600 px, the VFO's line one line at 390 px (the select there 65 px, as main's);
  - outside coherent mode and before the first status, with a pick remembered: the select, its entries, the
    store line with Delete, Now, the captions, the moment box and the live plot's texts equal main's page,
    element by element (24 of 24); the 53c2406c page differed in 9;
  - the receiver (the harness): a stop while a scan waits says nothing, no read connection is said once and not
    again within 10 min; a mutant saying the stop as a fault is caught. The wire: `BRG_HIST_DELETE:T` + 20 digits refused as
    the form (before: "Ignoring malformed", stoll's out-of-range).
- Fix round 2 (the second review, same day):
  - the caption of a picked frequency ended "– now" (it read the VFO view's `bhUi.live`): fixed, checked on the page
    test and in t_fix1; no reader of `bhUi.live` / `t1` is left outside the VFO view's setters and `bhLive()` /
    `bhRange()`;
  - a VFO added with a removed VFO's number took the pick away (the receiver's stale status entry): ownership now
    needs the page's own VFO within 10 kHz. The reviewer's sequence, a genuine takeover at 2 kHz, a VFO with DoA
    off, a remove + add of the same number at another frequency within one status, calibration (every `live`
    false): all as the invariant says; randomized, 40 runs x 30 steps of add / remove / retune / status / list
    against a plain receiver model, 2,459 checks (431 exact group comparisons) - 0 wrong; 916f1d01's
    `bhTkOwner` put back fails it;
  - the takeover after a reload: the pick's End remembered with it (`tk.last`); at End -> live, moved back ->
    stays, both after a reload (916f1d01 stayed 86,699 s back);
  - per status with the window open and no pick: 2 renders + 2 draws, as main's (916f1d01: 3 + 3); the same list
    answered again leaves the select's option nodes alone; the live plot caption's help is not written back over
    the page's tooltip;
  - the page tests' fake socket could be replaced by the page's own reconnect (a timer of the first, failed
    `file://` socket, `setTimeout(connect, 2000)`, holds the real `connect`): 9 of 37 under load. The tests now
    replace `WebSocket` before the page's scripts run, so every socket the page makes is the test's.

### IDs in the history (2026-12-05)

Measured on the dev machine (x86, 16 cores, shared: load 24-29 during every measurement), the -O3 build unless
said.
- Storage (decision 5: <= ~40 MB a day at 100 packet IDs): the worker itself (BHIST_TEST, 5 simulated days of 100
  aircraft at once, 3,000 a day, a point in 88 % of their seconds = 7.6 M points a day): 1.57 B a point, ~12 MB a
  day of `idp` + indexes, + the directory ~60 B an ID. `seed_ids.py adsb` (bearings with 1.5 deg noise, random
  confidence and packet counts - closer to the air): 3.69 B a point - 27.4 MB a day of `idp` + indexes for 7.43 M points (+ 0.2 MB directory). The archives: ~11.5 MB a day for the IDs and the
  VFO's seconds together (the 5-day run, archives 23 MB after day 5).
- Bounds: open pieces <= ID_OPEN_MAX 4,000 (1 in the runs: one track); the queue <= IQUEUE_MAX 50,000 results
  (dropped beyond, counted in the status' `ids.dropped`); the directory = the IDs of what the store and archives
  hold - 3,000 entries a day of ADS-B kept until their points leave the archives (5 days, archives 100 MB: 14,991
  entries, none pruned - all points still held); with small limits (store 25 MB, archives 12 MB: ~2.2 days held) it levels off at ~6,650 entries from day 3 (`ids_prune` as the archives drop days); RSS of the worker's test 15-19 MB; startup (`begin()` of
  the 60 MB store with 15k entries, the 5-day run) 83-151 ms.
- CPU (decision 5): the sampler's added time (`id_frame`: the peak, the queue) 1.4 us a result - 0.14 ms a second
  at 100 talkers, 0.55 ms at 500; the worker's take of a second's results 0.09 / 0.34 ms; the 5-s flush 1.8 ms mean
  (2.9 max) at 100 talkers, 6.3 ms (30.5 max) at 500.
- Answers (decision 8: <= 150 ms, <= 300 kB on a 24 h ADS-B scale), the seeded 24 h ADS-B track (3,000 aircraft,
  7.43 M points), round trip over WSS, median of 7: `BRG_HIST_IDQ` 24 h max 500 90 ms (101 kB), max 50 89 ms (10 kB), with a filter 81 ms; 1 h 4.5 ms; the
  directory (0:0) 7 ms (101 kB); `BRG_HIST_IDT` 24 h x 64 IDs: 2000 rows 113 ms (283 kB), 1000 rows 82 ms (194 kB),
  300 rows 85 ms (59 kB); an ID's `BRG_HIST_Q` 24 h: 500 rows 66 ms (184 kB), 2000 rows 227 ms (730 kB) - as the
  track's own 2000 rows (223 ms, the 86,400 seconds read; 1000 rows 35 ms from the minutes); `BRG_HIST_AT` of an ID
  0.5 ms, `:1` with the row's 83 IDs 2.3 ms (12 kB). Over 150 ms only the 2000-row histogram, whose cost is the
  VFO graph's own (a page asking <= 1000 rows for a day stays from the minutes).
- Found by the end-to-end tests: `BRG_HIST_IDT` without handles listed IDs whose minute only overlapped the span's
  edge (a playback's span gave three IDs with no point) - fixed, the randomized test now checks the set (the old
  code failed 8 of 12 seeds); a day of traces took 290 ms, 3/4 of it inflating the points (noisy points deflate
  by only ~15 %) - blobs are now deflated only when that saves a quarter (`pack`; +16 % for the seeded ADS-B
  day: 27.4 MB instead of 23.6), the fine rows sum bearings from a table, and the answer reads the span's pieces once (kept
  with their blobs up to 96 MB, else read twice): ~100-113 ms.
- Tests (scratch, uncommitted; outputs with the commit in line 1):
  - randomized (`t_ids`: the worker against a plain model of every point - IDs coming and going, late points, the
    clock back, retunes / claims, VFOs moved, rotation into archives and their deletion, deletes by VFO / track /
    all, restarts, IDS on / off; after every step the directory, the pieces' chunks, and every answer (list,
    traces incl. which IDs, an ID's histogram and point, the moment) against the model): 40 seeds x 200 steps, 10,265 checks, 0 failing;
  - mutants (16: a second's arithmetic mean, a late point in the second it arrived, the heading of the second
    before, the directory pruned early / forgetting archived units not yet listed, an older chunk's piece
    rewritten, results from before a VFO move kept, a track delete leaving its pieces, a row overwritten not
    merged, the traces' arithmetic mean, a frame turned the wrong way, the list's order, the moment's first point,
    IDS:0 ignored, a piece retired while dirty): 15 caught (seeds 1-8, the final code); the survivor (a
    merge keeping the stored headings flags instead of ANDing the new ones) is equivalent in the harness, whose
    flags are the same for every result of a second;
  - the decision-1 invariant (`t_inv`: 5 scenes x 5 frames, a heading turning 12 deg/s): ID bearing vs the VFO
    second's stored lobe peak <= 0.21 deg;
  - end to end through the real plugins and a fake heimdall streaming generated scenes: P25 (three units at
    compass 300 / 160 / 60) 25 / 25 (also on the final build; every point within 2 deg - 0.00 off -, runs <= 6 s inside the calls, the VFO lobe peak under the unit in 30 of 30 seconds, a retune away and back, a restart, IDS:0 / 1); ADS-B (six aircraft, `scene_six.json`) 10 / 10 (six IDs, label the callsign, 450 points within 2 deg); a debug playback stores
    nothing (p25-three-units for 45 s: no point; live points again after it);
  - compatibility: main 9d6f2523's page on this receiver while it records IDs (t_compat oldpage_newrx 9 / 9 - Bearings, scrub, delete button, replay, no new form sent, no console error - and the IDs recorded meanwhile); the downgrade (this
    store with IDs opened by main's receiver, which records and rotates it into archives, then this receiver
    again) 22 / 22 (main with BRG_HIST_MB:20 archived all but its last 600 s of seconds - 115,406 -> 634 rows, 38 -> 6
    chunks - and left 1,915 of the 1,925 ID rows on chunks it had moved, none deleted, integrity ok; this receiver
    then: every ID's directory entry, points and per-second bearings (8 IDs x up to 2,000 s per track, 4 tracks)
    as before main, no ID row outside a chunk, recording on).
- The page (scratch, uncommitted; outputs with the commit in line 1):
  - probes (the page with a fake receiver in headless Chromium, virtual time): `t_ids` 70 / 70 (closed window, the
    probe, list / traces on the graph's grid, escaping, scrubbing without a question, a kept moment with `:1`,
    Every, a pick, the order under the pointer, caps "N of M", per status nothing rebuilt or touched, span_max,
    one in flight, a lost answer, the search, the switch, another frequency, modes, a reconnect); a state table
    (`t_state`: subject VFO / earlier frequency x no IDs / whole / every / picked x live / scrolled back x the five
    frames = 630 checks: the questions' subject, grid and frame, the parts shown, the view's end); the remembered
    pick (`t_pick` ok / gone / never had IDs / no capability / its history never answered: 5 / 5 runs); a page that
    never had IDs against the base page 6b8e7f30 (`t_noid`, a receiver with and without the capability: the same
    commands - only the probe more -, the same kinds of DOM mutations and canvas calls per draw within 4 % (the base
    page against itself: up to 3.1 % under load), 9 / 9 each);
  - page mutants (17, each rule broken once - one in flight, asked while closed, unescaped label, a trace across
    north, the order under the pointer, a question per pointer move, ID questions over span_max, the pick kept on
    another frequency, a kept moment without `:1`, two pending mechanisms, a pick waiting forever, the pick kept
    without the capability / when gone, the switch on any receiver, the list rebuilt per status, the probe per
    status, the list asked in the wrong frame): 17 caught;
  - end to end on seeded stores (receiver `testb` = 6b8e7f30, its `seed_ids.py`-like store: ADS-B 1090 MHz, P25
    154.43 MHz as an earlier frequency, ISM 433.92 MHz) with real mouse / keys: 18 / 18 incl. the budgets on a
    3 h ADS-B span (300 of ~420 IDs listed, 64 traces of 91 rows): a draw with the traces +0.0 ms (the traces'
    image, once per answer, 8-10 ms), a pointer move 0.02-0.03 ms, a list rebuild 11-16 ms (22-34 ms with its
    layout; was 79 ms before the rows' dates were cached, and with layout 66-78 ms without `content-visibility`) -
    load 20-32 on 16 cores during these runs; screenshots at 1600 x 1000 and 390 px (no horizontal scroll);
  - live P25 (the real decoder, a fake heimdall looping the three-unit scene, a fresh store): the three units
    listed 2-13 s after the page was up with bearings 0.0 off, 16-21 trace points within 0.0 deg of their unit and
    on the VFO's ridge, a unit picked at Now followed the present: 9 / 9;
  - compatibility: this page on worktree-bearing-freq-picker 24db7dbf and main 9d6f2523 (a remembered pick in the
    settings): nothing of the IDs sent or shown, the pick forgotten, no exception, no rejected command: 9 / 9 each.

### IDs in the history: the page's fix round 1 (2026-12-05)

An independent review of the page (69d2cc1a) proved 2 serious and ~18 smaller findings with probes on the real page
(P1-P20); each became a rule with a test, written before the fix, and the review's probes were kept as regression
tests (copies; `t_v2b` = `t_v2` with the answer fields `q` / `ck` the page now reads). Results (scratch, outputs
with the commit in line 1; load 17-25 on 16 cores):
- The review's probes on the fixed page: `t_v1` 13 / 13, `t_v5` (a pick remembered while following, last heard
  yesterday) 3 / 3, `t_v6` 4 / 4, `t_v7` 3 / 4 at 1600 and 390 (V4 asks for `role=list` + `listitem`; the list is
  now a `listbox` of `option`s - it picks: also true roles), `t_v8` 4 / 4, `t_v9` 4 / 4, `t_v10` 2 / 2 at 1600,
  1920, 2560 and 390 px; `t_v3` 11 / 17 - its six "G rec / rel / fix" checks fail on the review's own run too (the
  trace's box found at x -59: an artefact of that probe; the geometry is `t_v4`'s); `t_v4` 18 / 24 - its six "0
  deg at the left edge" checks compare with a heat box that spans the whole height at x 0 on the review's run too
  (a column-0 feature, not the bin-0 cell); the trace at north is there (rows 43-58, the 5 min the ID was heard) -
  `t_fix` P17 checks it at both edges against the rows the ID was heard in.
- `t_fix` (the rules the probes don't cover): P2 a table of 4 views (VFO, VFO + pick, earlier frequency, earlier
  frequency + pick) x 2 starts (at the end, scrolled back) x 9 writers (wheel in / out, Shift+wheel, drag back /
  forward, pan back / forward, Now, the span) = 72 cases, each checking the equivalence and that no other view's
  end was written, plus a pick let go after Now and the wheel; P1 a filter's traces still out (none drawn) and then
  its own; P5 a retune and Every saved with its frequency; P7 a moment of only untraced IDs; P10 a delete; P12;
  P13 roles, roving Tab stop, arrows, Enter, focus through a rebuild; P15 100 marks / a long name; P16 three
  headers and a last heard day; P17 north at both edges; P18; P19 unsubscribed / subscribed again; P20 (also
  `t_head` at 1600 / 1920 / 2560): 33 / 33; on 69d2cc1a 4 / 24 of its checks passed.
- Budgets (P8). The review's `t_v2` setup (`t_v2b`, real time, 64 traces, dpr 1, the same minute: old / new):
  build per answer 460x270 / 91 rows 20.7 / 15.9 ms, 258 rows 33.7 / 13.6, 600x400 / 400 rows 62.1 / 39.9, 900x700
  / 700 rows 103.6 / 55.8; a hovered row 20.8-70 / 0.3-1.8 ms; the image after zooming 16x into an old answer
  460x4320 - 600x6400 px / at most the graph (460x270, 600x400, 900x700; at dpr 2 1800x1400 = 10 MB, was up to
  81 MB). On the page (`t_p8`, real time over CDP, 300 IDs, Every, 64 traced, the rows the page asks = the graph's
  height: 172-173 at 1600 x 1000 and 2560 x 1440): a pointer move over the list with the graph's draw 0.4 ms median
  (0.6-0.8 p90), a wheel step's draw 1.2-2.3 ms (p90 2.2-5.1), a drag step 0.4-0.5 ms, at dpr 1 and 2; the image
  made again for a new answer 15.6-22 ms; no image rebuilt by a hover.
- Page mutants (the old code back, one rule at a time; the 17 earlier ones adapted where the code moved, `m_freq`
  now removing both places that forget a pick): P1 (another filter's traces taken as current; the old asking
  rule), P2 (the wheel writing the VFO's end itself), P3 (the check's answer taken for any pick; the check cut at
  50 and a cut answer taken as complete), P5 (Every without its frequency), P6 (the old connection's status taken
  as this one's), P7 (a pointed moment of the traced IDs only): 25 / 25 caught.
- End to end (real mouse / keys, the TEST receiver `testb`, the seeded store): `t_fixe2e` - P1 a filter typed and
  cleared in a view dragged back (it stays at rest): the filter's traces only, then the span's 64 again, the counts
  "found" / the span's; P13 Tab from the filter into the list, arrows, Enter picks, the focus kept, Space: the whole
  signal; both selects open (focused) while answers arrive: their options not rebuilt; P9 a row's four columns at
  1600; over 30 days the header; a crowded moment; P10 the frequency deleted from the Recording popover with the IDs
  tab open: the window without IDs within one probe period. `t_swap` - P6 the page open with a pick while the
  receiver is replaced on the same port by fpb (24db7dbf), then mainb (9d6f2523), then testb again. `t_live` - P2
  a real wheel near the top and the bottom under a pick following the present (the P25 scene through the real
  decoder): the equivalence after each step, the VFO view untouched, Whole signal gives it back.
- The receiver's fix round 1 on the page (its wire at dba4767f; the TEST receiver rebuilt from it, the store seeded
  by its `seed_ids.py`): `t_wire` (a fake receiver speaking that wire - strict grammar, no answer to a malformed
  question, the 3600 s moment bound with `brg_hist_ids_err`, `lat` / `lon` / `cut`, `ids_cut`, IDQ `cut` and dir
  mode, IDT flag 16 and 0xFFFF rows with a count, the RHT3 trailer's flag 16, null bearings, `dropped`): W1 a
  picked ID's kept moment on the map (the bearing line from the position, the label; no position: "Not on the map:
  no position", nothing drawn; the relative frame: "... no heading"), W2 an ID's moment on a 6-day graph of 20 rows
  (25,920 s a row) and the moment's IDs on a 40-day view asked over 3600 s exactly, answered, said as a part; a
  refused moment leaves nothing waiting; W3-W6 the read limit said wherever its flag comes; W7 null bearings ("—",
  no mark, no NaN, "no bearing", the position alone on the map - and no exception: such a moment threw in
  `bhApplyPolar` before); W8 every question strictly formed; W9 dropped: 25 / 25; 9 / 25 on the page before.
  Mutants: the bound removed, the position dropped, the list's cut ignored - caught. End to end `t_mape2e` (real
  mouse, the map tab): the geometry on the new receiver (the page's traces and the ID's own histogram asked on the
  same grid: the same 162 rows heard, each trace point on its histogram's brightest cell within 1.5 deg), a picked
  ID's kept moment with the station's position (47.5, 8.5) and its line on the map, the moment's IDs on a 40-day
  view over 3600 s, every question of the session strictly formed, nothing refused in the receiver's log.

### IDs in the history: the page's fix round 2 (2026-12-05)

The second review (00ccee33, the real receiver dba4767f and real mouse input) left eight items (Q1-Q8); each got a
test first (`t_fix2`, a fake receiver that refuses an ID's history / traces over `span_max` and answers `IDQ` over
7 days with the directory, as the receiver does) and a mutant of the old code. Results on the tip (scratch, outputs
with the commit in line 1; load 4-7 on 16 cores):
- Q1 "7 days": the grid asked 171 x 3540 s = 605,340 s - the list was the whole recording's (an ID heard nine days
  ago listed), the last span's traces stayed drawn with their cap, a pick was refused and silently "lost". Now
  `bhGrid` cuts the rows past `span_max` (601,800 s asked on the real receiver: 170 rows of 3540 s); `t_fix2` every
  option of the span select (10 min - 90 days): up to 7 days no ID question over `span_max`, the span's list,
  traces of this span; over it said, no traces drawn, counted or asked; a pick at 7 days is the graph; a refusal
  said. The reviewer's `t_r1` on the real receiver (adapted copy `t_r1b`): R3a / R3b pass (the span's list of
  3,000, 64 traces of 601,800 s, a clicked ID's history at 7 days, nothing refused).
- Q2 the reconnect: ID questions went out 404 ms after the open, before that connection's status; the +910 ms step
  asked everything twice and emptied a picked ID's graph and its kept moment. Now the reset is in `onopen`; `t_fix2`
  (the page's own `connect()` / `onopen`, judged by the new socket's own traffic): nothing of the IDs before its
  status, the pick's graph never empty (sampled every 20 ms), the kept moment kept, nothing asked twice, no
  `LIVE:0` then `:-1`; the reviewer's `t_w1` 8 / 8; `t_swap` now judges "before its status" by each socket's own
  received status (a wrapper marks it per socket - never `bhIdCapKnown`): 19 / 19; `t_r1b` R1 (the receiver
  restarted, Every and a pick): nothing early, the subject unchanged and never empty.
- Q3 a click on a row longer than an hour: `t_fix2` (30 days, 4.2 h rows) - the click keeps the moment pointing
  shows, two questions at most, the IDs of the hour around it joined and said as a part; a picked ID's long row
  (a 108 px graph, 2.45 h rows): pointing far from its seconds finds it, a click keeps it. The reviewer's `t_w3`
  6 / 6 (S7a-c, P30a-c).
- Q4 `t_fix2`: a clicked row and the pointer gone - no freeze; keys freeze, 7 s after the last key free again.
  `t_r1b` R2 (a real click, the pointer away 12 s): not frozen.
- Q5 / Q6: the reviewer's `t_w2` 8 / 9 (F1, C1, C2, M1-M4 pass; L0 is its own precondition - the graph's rows here
  are 3540 s, not longer than an hour - `t_fix2` Q3b covers that case with a shorter graph).
- Q7 `t_v2c` at 900 x 700, ratio 2: a wheel step over the placed image 2.6 ms, 2.8 hovered (00ccee33 at the same
  load: 7.2 / 7.6); `t_p8` on the page: a wheel step 0.8-1.0 ms median (p90 1.2-1.5), a pointer move 0.2.
- Mutants: the 28 earlier (two patterns moved) and 11 new - Q1 the grid / the traces' span / the refusal unsaid,
  Q2 the +910 ms step / the pick's check forgotten / the capability unknown = not shown, Q3 the click's hour / a
  pick's hour not moved, Q4 a click's focus freezing, Q5, Q6: 39 / 39 caught.
- Unchanged and passing: `t_ids` 70 / 70, `t_state`, `t_pick` (5 modes), `t_noid` 9 / 9 x 2, `t_fix` 33 / 33,
  `t_wire` 25 / 25, `t_head` x 3, `t_p8` 6 / 6 x 3, `t_v2b`, `t_store` 18 / 18, `t_fixe2e` 22 / 22, `t_live`
  14 / 14, `t_compat` 9 / 9 x 2, `theme_palette.py --check`; the review's first-pass probes as before (`t_v3` 11 /
  17, `t_v4` 18 / 24 - once 17: a grid that moved by a row between two answers while following -, `t_v7` 3 / 4; the
  reviewer's corrected `t_v4b` 30 / 30 at ratio 1 and 2, `t_v7b` 4 / 4). `t_mape2e` 9 / 10 in two of three runs:
  its geometry check (the receiver's traces against the ID's own histogram, both from the receiver) found a row's
  trace 1.6-1.7 deg from the brightest cell (the check allows 1.5) - the rows heard identical; not the page's.
- Not done: the first load still asks the histogram twice (a question waiting while the first is out - as at
  00ccee33, not a reconnect).

### IDs in the history: the receiver's fix round 1 (2026-12-05)

An independent review of 6b8e7f30 found no wrong answer or crash but bounds that were not bounds and smaller
gaps; each was made a rule (R1-R16), tested first, then fixed. The test `t_fix` (scratch, one mode per rule, the
worker itself under BHIST_TEST) and its mutants (`mutants_fix.py`: the code before each fix, or a rule's core
removed) - 21 mutants, 21 caught:
- R1 an unwritable store (`PRAGMA query_only`): 6,000 minutes x 100 IDs - every result counted in `dropped`,
  RSS +5 MB, a flush <= 7.4 ms all the way, recording on afterwards without a restart, nothing twice, nothing of
  the failing time; at the caps (2,500 IDs every second; reached at ~650) <= 120,000 points / 100,000 results held, every result
  given up counted. Mutants: a failed write keeping its pieces (the code before: 8 % of the results neither
  written nor counted), no caps.
- R2 the worst cases (the table under "Wire"); the moment forms over 3600 s refused (mutant: no cap).
- R3 a missing bearing is never 0: a second of 10 + 190 deg, an ID of only such a second, a piece's mean, two rows
  of one second, a fine and a coarse trace row, the list's latest, the moment (mutants: the code before - the
  cancelled second stored as 0 deg -, any non-zero vector a bearing, two rows that cancel a point).
- R5 coarse rows over the five frames, bin 60 / 120 / 180 s, a static station and one turning 30 deg a minute
  with GPS course, compass and fixed headings: <= 0.055 deg from the mean of the row's points each turned by its
  own second (the code before: up to 14.75 deg off - caught).
- R6 every second split over two chunks vs the same results unsplit: 4 seeds x 120 random questions of every
  form, every point's bearing / confidence / n / flags - equal (mutants: the store's rows of a key apart - the
  code before -, an archive block's two pieces of a key apart (t_ids), results not weighted by n).
- R9 IDT's minutes per row = BRG_HIST_Q's watched share, t1 walked across minute middles -1 / 0 / +1, bins 90 /
  150 s: 1,200 rows equal (the code before - a middle at t1 left out - caught).
- R10 the flags of a second over a write, over the row added to (a piece come again in its chunk), over a chunk
  change and a restart, off first or on first: F_POS / F_HDG_OK only when every result had them (the review's
  surviving mutant m15 - merge_into not ANDing - now caught; also two rows' flags not ANDed).
- R11 `chunks.bytes` = the rows' blobs + 60 exactly (30 chunks; the code before counted a chunk ~10 x).
- R8 a file holding only ID blocks (a day of IDs with no VFO second): its IDs' entries kept (the code before
  pruned them).
- R12 / R13 the reviewer's cases 24 (` 0`) and 44 (`180abc:0junk`) and 11 more malformed forms: no answer; "AB"
  and "AB<00>X" two directory entries, two handles in both list modes, each moment its own (mutants: the old
  parsing of the subject and of rows / frame, a C-string bind of the ID text in the reader and in the directory
  write, the directory read back as a C string - the last found by this test, fixed in this round).
- R16 the ID's moment's position: static, moving (every second its own), none - each answered as stored (mutant:
  no position kept).
- answer 3 (the 96 MB keep limit): the fallback (limit 4 kB: the pieces read again) answers byte for byte as the
  one pass - 27 questions (spans 600-3600 s, 50-2000 rows, frames 0 / 1 / 4) on a store with chunk changes.
- End to end (fake heimdall, the real plugins): R14 P25 with 8 retunes away (5 s) and back at every phase of the
  calls: the away frequency's track got no ID, the old track no point while the VFO was away (the points of the
  move's own second are the samples before it, the move back's the samples after); R16 the ID's moment and the
  track's moment of the same second: the same lat / lon (8 of 8 seconds, the static location); R4 ADS-B six
  aircraft, pulse_doa on / off: the coded packets' lag 11 / 14 ms median / max, the ring's the same (the code
  before: none - caught by this test, also the fix's first try).
- The earlier suites on the new code: `t_ids` 40 seeds x 200 steps (now also: results with n 1-3, F_POS varying,
  the directory's `recorded` = the model's seconds, the coarse rows = the points' mean within 0.25 deg), its
  mutants, `t_inv`, `t_p25`, `t_adsb`, `t_play`, `t_compat` (both), `t_down`; the 24 h answers table on a store
  seeded with head version 2 (`seed_ids.py`; final run on 14ab5f86, the machine under load ~20): IDQ 24 h max
  500 / 50 75 / 75 ms (before 90 / 89), 1 h 5.3 ms, the directory 7.5 ms, IDT 24 h 2000 / 1000 / 300 rows 123 /
  84 / 88 ms (before 113 / 82 / 85), an ID's Q 2000 / 500 rows 227 / 52 ms (before 227 / 66), AT 0.5 ms, AT :1
  2.1 ms (before 2.3) - the same within the machine's noise; `idp` 27.48 MB a day (+0.4 %). All passed: t_ids
  40 x 200 (10,211 checks), its 16 mutants 15 caught - the survivor (a merge keeping the stored row's headings)
  is caught by `t_fix flags` -, the 21 mutants of this round 21 caught, t_inv, t_p25 25 / 25, t_play 5 / 5,
  t_adsb 10 / 10, t_r4 3 / 3, t_rxfix 7 / 7, t_compat_ids 3 / 3 (main's page on this receiver), t_down 16 / 16
  (main's receiver on a store with IDs, then this one; 2 tracks this time).
- `seed_ids.py` fixed meanwhile (scratch tool): it rounded halves to even (a piece's mean 0.1 deg off the
  receiver's in ~0.02 % of the ID-minutes) and, when two ISM devices drew the same ID and sent in the same
  second, wrote a piece the receiver rightly refuses as damaged (1 of 361 ISM pieces) - `t_fix verify` now
  checks every seeded head against its points.
- Not changed: the histogram (the page asks <= 1000 rows for an ID question), per-packet bearings (decision: no).

### IDs in the history: the receiver's fix round 2 (2026-12-05)

The second review found round 1's 13 findings fixed, two regressions of those fixes and three small items
(S1-S5); each a rule, tested first (`t_fix`'s new modes failed on dba4767f's code, `t_fix_old`), then fixed.
No wire field changed.
- S1 (regression of R2): a trace answer past ID_KEEP_MAX read its first pass on the read budget and its second
  on what was left - cut, it answered IDs with no point (the doc's own worst case: 47 IDs, zero points). Now the
  second pass reads the part the first one answered (each_piece tells where it stopped), on a budget of its
  own: the same answer as the one pass under the same limit, at most twice the limit read. `t_fix keep`: 45
  answers compared, 18 of them cut (spans on and off the minutes, 30 / 300 rows, frames 0 / 1), every listed ID
  with points; `t_fix cut`: a sweep of 79 limits, the two forms byte for byte equal. Mutants: dba4767f's
  second pass (caught by keep), the second pass over the whole span on a fresh budget (caught by keep's span
  off the minutes - on the sweep's store, whose minutes are mostly in two rows, both passes read the same).
- S2 (regression of R8): every ID question opened every older archive file with ID blocks (0.2 ms a file). Now
  only the files whose ID blocks' minutes meet the span (`id_t0` / `id_t1` from the blocks), each once. `t_fix
  files 20` counts the archive files each question opens through a VFS: the last minute and the last 10 minutes
  0 (dba4767f: 20), day 1's and day 10's quarter hour 1 (dba4767f: 3 and 12), 900 points each; `t_fix prune`
  now also asks about the ID-only file's own 10 minutes (200 points). Mutants: dba4767f's condition (caught by
  files), 6b8e7f30's (the files' seconds span: caught by prune's new question).
- S3: a cut answered the oldest part (archives first, then the store `ORDER BY t`). Now newest first, the newest
  part whole. `t_fix cut 0 / 1` (the reviewer's hour: 3 IDs every second, minutes in two rows; 1: the older 50
  minutes archived): at limits 1 byte, 1/8, 1/3, 1/2, 3/4 and 3/2 of the hour's bytes, every form against the
  uncut answer - IDQ's `l` / `brg` the latest, IDT (600 and 30 rows) and the ID's history rows 0..R as uncut
  then empty, an ID's moment nearest the middle either the uncut one or newer than the middle, nearest its
  newest minute's bearing the uncut one, the moment's IDs each one's latest; the bytes read <= the limit (one
  pass) / twice it (two); plus the 79-limit sweep (IDT 600 rows, the history at 600 rows). Mutants: the store
  read oldest first, the blocks oldest first, a cut answer with the minutes an unread source may add to, the
  limit checked after the read (dba4767f's: past it by one row) - all caught.
- S4: (a) a row of the open chunk that does not decode (a version-3 head) was overwritten by the writer's
  `INSERT OR REPLACE`: now kept, the piece written beside it in a new chunk (`t_fix v3`: the row byte for byte,
  the 20 points since read back, nothing dropped); (b) `drop_open` gave up open pieces uncounted: now counted
  (10 of 10); (c) the stale comment fixed. Mutants: both back - caught.
- S5: the caps measured in the worker's loop order (`t_fix caps`, the doc's numbers above: nothing lost up to
  ~1,700 IDs heard every second, the loss from ~1,800, the round-1 doc's "~650" was a model); the worst-case
  table measured again after S1-S3; the 7-day head forms' cost traced to the version-2 head (`t_fix headcost`);
  the sentences about cut answers rewritten to what the code now does.
- The reviewer's probes on this code: `p_cut` - at a third of the hour's bytes IDQ's A1 `l` +3599 s brg 59
  (dba4767f: +1919 s, 31), IDT 600 rows: rows 0..189 (dba4767f: 390..599), 30 rows 0..14, the ID's history rows
  0..18, the ID's moment nearest 58 deg +3480 s (dba4767f: +1259 s), the moment's IDs +3599 s; the two-pass
  forms at 1.5 x the hour not cut (dba4767f: cut), at 3/4 rows 0..439 (dba4767f: none); `p_files 200` - the
  last minute's four questions 1.3-1.5 ms (dba4767f 39.5-41.7 ms, 6b8e7f30 2.2-2.8 ms), the first day's file
  still found (900 points). The dense 2 d x 600 store's 33 h IDT (two passes, cut): 47 of 47 IDs with points,
  rows 0..1811 all there (fix round 1: 47 IDs with none).
- The final run (4c4e8d8a, one suite at a time, x86 under load ~15): `t_fix` every mode passed (cut 0 / 1: 873
  / 874 checks, keep 69, files 9, v3 5, caps 8, the three hostile stores 11 each); the round-2 modes on
  dba4767f's code all fail (`t_fix_old`: keep, cut 0, cut 1, files 20, v3); the fix rounds' mutants 31 of 31
  caught (R6's two now on the new reader; S1 2, S2 2, S3 4, S4 2); `t_ids` 40 seeds x 200 steps 0 failing
  (10,211 checks), its 16 mutants 15 caught (m15 caught by `t_fix flags`, as before); t_inv; t_p25 25 / 25,
  t_play 5 / 5, t_adsb 10 / 10, t_r4 3 / 3, t_rxfix 7 / 7, t_compat_ids 3 / 3, t_down 16 / 16 (main's receiver
  on a store with IDs, then this one; run again on its own - the run script had deleted the P25 scene it streams
  before it, and its first try stopped without a heimdall stream); the 24 h answers table no slower than round 1's (IDQ 24 h 52 ms,
  1 h 3.6 ms, the directory 3.4 ms, IDT 24 h 2000 / 1000 / 300 rows 69 / 58 / 54 ms, an ID's Q 2000 / 500 rows
  125 / 40 ms, AT 0.5 ms, AT :1 1.2 ms - round 1: 75, 5.3, 7.5, 123 / 84 / 88, 227 / 52, 0.5, 2.1 ms, the
  machine less loaded now).

### IDs in the history: the receiver's fix round 3 (2026-12-05)

The third review passed round 2 (S1-S4) and found one cost every seeded test store had hidden, plus three small
items (T1-T4); each a rule, tested first (the new modes fail on fbf6ba81's code: `t_fix_old`), then fixed. No
wire field changed; `ok` false / flag 2 now also say a store row did not decode (T4).
- T1: on a store the worker itself writes, the chunk changes every 60 s of writing, wherever that falls in the
  minute (writes every 5.0-5.2 s), so nearly every minute's piece was split over two rows - and a key in two rows
  made every form decode every point of every ID of that minute (the review: IDQ 7 d x 100 IDs 2271 ms and cut,
  the "heads only" IDT 7 d 4417 ms, IDT 24 h 746 ms). Every earlier store was seeded one row a minute. Now a
  minute's piece is one row: the row of an earlier chunk joins the open chunk's at the write (the Store bullet:
  only while the rotation can't take that chunk - the store holds it and < 600 s are recorded after it). Tests:
  `t_fix layout 3 40` / `6 40` - the real writer in the loop's order (the reviewer's recipe: writes drifting
  through the minute, a chunk every 60 s of writing, a VFO frame every second) against the same results with one
  chunk: rows a minute, every form's answer byte for byte, the ID sections decoded (a counter around `dec_pts`:
  the per-minute forms decode none, a question with handles only theirs, an ID's moment only its minute's), the
  bytes read and the time (<= 1.3 x + 2 ms); fbf6ba81: 172 of 180 minutes in two rows, 42 failures (IDQ whole
  13,760 ID sections vs 0, 20.1 vs 2.0 ms). `t_fix joinsafe 0 / 1`: a late result (its piece retired / still
  open) for a minute whose chunk the rotation takes in the same pass goes beside the row, never joins it - the
  archive copy and the store agree, every second's n right. `t_fix rejoin`: a retired piece's late result within
  the protected window joins its row (one row, its chunk's bytes 0). `seed_ids.py` writes the worker's layout by
  default (`--layout split` round 2's split minutes, `--layout minute` one row a minute in hour chunks); `t_fix
  seedcmp`: the 24 h ADS-B day seeded in all three answers every form the same (split vs the others: one
  IDT bearing 0.1 deg apart, the sum in another order), the split one at round 2's cost (IDQ 24 h 405 vs 55 ms,
  IDT 24 h 716 vs 58 ms, 271,755 vs 0 ID sections decoded) - a store written before this round stays on the slow
  path for those minutes, in the store and in its archives, until they are deleted (the last review; the Store
  bullet under "IDs in the history" has the numbers). The round-2 split tests run on the writer before
  (`old:` = ID_JOIN_S 0): `t_fix old:split 1-4`, `old:flags`, `old:keep`, `old:cut 0 / 1`; `t_ids` runs a third
  of its seeds on each of: the writer before, joins at PROTECT_S, joins only within a few seconds. Mutants (6):
  the own row never joined, a fresh piece's rows never joined, a row joined whatever the rotation may take (own /
  fresh), the joined rows left in their chunk, their bytes left in its count - all caught.
- T2: round 2's caps sentence held at one phase only. `t_fix capsw N step` walks the 60 phases (stored + given up
  = taken, the directory's counts = the store's, no minute in two rows). fbf6ba81: 1,300 IDs 0 at every phase,
  1,400 up to 0.14 % (phases 5-9), 1,700 up to 8.9 % (phases 5-14; round 2 measured phase 0). With T1 alone the cap was reached at 1,400 IDs at every phase (4.3 %: no chunk
  change frees memory any more); now written pieces are let go at the cap (once a write): 1,600 / 1,700 IDs 0 at
  all 60 phases, 1,800 0.89-1.12 %, 2,000 4.36-5.31 %. Mutant: no letting go - caught (1,600 IDs: 12.3 % at
  phase 52).
- T3: a piece that met a foreign row waited for the next flush's new chunk; at the stop (one last write) it was
  neither written nor counted. Now the flush writes again at once in the new chunk. `t_fix stop3`: 10 of 10
  stored after the stop's write (fbf6ba81: 0, none counted). Mutant: caught.
- T4: a store row whose head or points do not decode was skipped with `ok` true / no flag 2 (an archive's
  failure set them). Now the same: `t_fix stop3` asks IDQ, IDT, an ID's Q and the moment's IDs over a version-3
  head and over damaged points: `ok` false, flag 2, `ids_ok` false. Mutants (head, points): caught.
- Doc only: an IDQ entry's `plugin` under one ID text heard by two plugins is the newest piece's since round 2;
  rows longer than a minute of an ID's `BRG_HIST_Q` may differ from dba4767f's in the last float bit.
- The worst-case table measured again on the worker's layout and one row a minute (the table under "Wire"); the
  reviewer's recipe on this code (`p_ans make2 ... drift`, copied from the review): IDQ 7 d 333 ms whole (fbf6ba81
  3355 ms cut), IDT 7 d 661 ms whole (6917 cut), IDT 24 h 65 ms (1062).

### Bigger graph, jumping to activity, an ID on every frequency: the page (2026-12-06)

The page half (P1 9c7392c3, P2 b4422109, P3 526d7f3a, P4 7534cc8a) against a STRICT fake of the wire contract
(NAV_WIRE.md: `fake_nav.js` on top of the IDs job's `fake_rx2.js` - malformed forms unanswered, refusals as
`brg_hist_ids_err`, answers held and released in either order, `I` / `X` subjects, an ID's overview covering only
its newest hour, the X world of one ID on four tracks plus the same text under another plugin); the real receiver
not yet (its half was not ready when this was written). Headless Chromium from file://, input as DOM events
(pointer, wheel, keys) - except the budgets, in real time (below).
- `t_max` 18 (P1, at 1366 / 1600 / 1920 / 2560), `t_go` 16 (P2: every kind of subject, the edges, the future, Esc,
  File mode, independent mode), `t_nav` 33 (P3), `t_x` 34 (P4); the IDs job's suites unchanged and passing:
  `t_fix` 33, `t_fix2` 23, `t_fix2b` 21, `t_wire` 25 - also on the fake WITH the new keys (`t_fix2b` there found
  the strip's height changing through a reconnect: the IDs' list and traces asked twice; fixed - shown by the last
  status). Mutants: P3 10 / 10 killed (R-shown, R-cap, R-old, one question out, the far edge, R-part, once a minute,
  the overview's order, next to Now, R-end), P4 10 / 10 (R-shown of IDW, R-cap of IDW, R-old, once per pick, the
  plugin's identity, the X histogram's track 0, R-end, the moment's MHz, the X refusal, a frequency pressed).
- `t_head` P20 ("the Recording chip whole at 1600 and 1920") fails since P1: the maximise button takes ~36 px of
  the top line (said under "Bigger graph"); the page before passes it.
- Budgets (R-budget; a step = the input event's handler + the graph's draw, the receiver's answers held back during
  the steps; real time over the DevTools pipe, `runrt.py`, the machine's load 20-23 from other jobs, so maxima are
  noise; medians ms hover / wheel / drag):
  | layout | Every ID (64 traces) | the X view (7 traces) |
  |---|---|---|
  | 1600 small (graph 194 x 152) | 1.0 / 4.3 / 1.7 | 0.9 / 3.7 / 2.8 |
  | 1600 big (340 x 739) | 1.3 / 14.7 / 8.1 | 1.9 / 6.0 / 3.7 |
  | 2560 x 1440 big, ratio 1 (849 x 1237) | 3.1 / 20.2 / 8.4 | 1.6 / 5.8 / 4.3 |
  | 2560 x 1440 big, ratio 2 | 1.5 / 21.7 / 6.4 | 2.1 / 6.5 / 2.9 |
  Again at load 9 (the final run, `final/budgets.txt`): 1600 small 0.7 / 2.1 / 1.2 and 0.7 / 2.4 / 1.4; 1600 big
  0.7 / 6.0 / 3.3 and 0.9 / 2.5 / 1.7; 2560 big ratio 1 1.2 / 8.8 / 5.4 and 1.6 / 3.6 / 2.2; ratio 2 0.9 / 7.5 / 4.9
  and 1.3 / 3.6 / 1.9 (Every ID and the X view).
  The new parts alone: the strip's draw 0.02-0.07 ms (its image made once per answer and width), the X traces'
  0.02-0.05 ms from their image; an answer's image 3-34 ms (X) / 12-90 ms (Every ID, 64 traces at the big graph's
  size) - once per answer, not per step. A/B against the page before (9756f5a6, the small layout, alternated three
  times): the same within the noise (Every ID wheel 4.3-5.2 before, 3.9-6.0 after). NOT met: a wheel step of Every
  ID in the big layout, 6-9 ms at load 9 (15-22 at load 20) - the whole signal's heat and the traces' image drawn scaled at a graph of up to
  1 M pixels in software raster plus the forced layout the step's side panel writes cost (`bhDrawHist` 4.6-9 ms,
  the first layout read 2.7-3 ms); the strip only moves that layout read, it adds none (measured with the strip's
  draw before / after the graph's / left out). A GPU canvas (any real browser) scales images for nearly nothing;
  to be measured on the Pi.
- Screenshots looked at (scratch `ub/shots/`): 1600 small and big with the go-to open, the jump's mark, the strip;
  1366 small (the nav row fits, the strip over the graph), 2560 big, 1920 big in the X view, 390 x 844 touch (the
  X list legible; the IDs list starts below the side column's empty height - P1's phone layout).
- Not tested: the real receiver (NAV_WIRE's half not ready), real mouse input over the DevTools protocol for P2-P4
  (DOM events only), the Pi's budgets, an IDW answer with more than 64 frequencies on the real wire (the fake's cap
  knob only for the traces).

### Bigger graph, jumping to activity, an ID on every frequency: the page's fix round 1 (2026-12-06)

The independent review of c046dd28 (P1 / P2 sound under real mouse and keys; one serious and seven reachable
problems in P3 / P4, F1-F12) fixed in bba06fb3 and 641e5c39, test first, on the same strict fake (`fake_nav.js`
now sends the real track in the ACT header and a whole-second `now`, as the receiver does). The real receiver not
yet (its half had not handed back).
- Suites, all passing on 641e5c39 (one at a time, the commit on each output's first line): `t_fix` 33, `t_fix2` 23,
  `t_fix2b` 21 (also with the new keys), `t_wire` 25, `t_max` 18, `t_go` 16, `t_nav` 33, `t_x` 34, the new
  `t_fix3` 29 (F1, F2, F4, F7, F8, F9, F10), `t_head2` 18 at 1280 / 1600 / 1920 / 2560 (F11; replaces `t_head` P20,
  whose expectation the maximise button changed), `t_f12` 5 at 390 x 844 (F12), `px_f3.py` 7 (F3, real mouse over
  the DevTools protocol: press, hold across statuses, release), `lay.py` 18 at 1600 maximised and 2560 ratio 1 / 2
  (F6: no layout / style read after a DOM write in any step), `theme_palette` OK.
- Mutants (c046dd28's code for the item): F1 killed (6 checks), F2 (3), F3 (3, real mouse), F4 (1), F5 (the
  reviewer's `p_xload`: 2 of 3), F7 (3); the page of c046dd28: F6 9 of 18 steps read layout after a write, F11 8
  checks, F12 1, `t_fix3` 21 of 29. The P3 / P4 mutants again 10 / 10 each.
- The reviewer's probes: `p_xload` 3 / 3, `px_click` 0 of 6 statuses rebuild the rows; `p_act` and `p_x` read the
  page's internals by the old key / caught the page's own pin mark as an unescaped tag - adapted copies `p_act_k`
  9 / 9 and `p_x_k` 12 / 12 (`p_x` also found that an X moment could not be kept: fixed). `p_nav2` 7 / 10: its
  "GO mid" (off by a second - the clock offset has a fraction since `now` is whole seconds; the go-to now rounds
  up) fixed; three expectations the brief did not ask for remain as on c046dd28 (five previous presses,
  empty fields, a go-to before an ID's first heard).
- Budgets (`pb.py`, real time, the receiver's answers held, medians ms hover / wheel / drag / overview drag; load
  8-14, rising to 21 in the last run):
  | layout | whole signal | Every ID (64 traces) | the X view |
  |---|---|---|---|
  | 1600 big (340 x 739) | 1.1 / 2.8 / 1.5 / 0.8 | 0.8 / 2.6 / 1.5 / 0.8 | 1.2 / 3.0 / 1.8 / 0.9 |
  | 2560 big, ratio 1 (849 x 1237) | 1.7 / 4.8 / 2.9 / 1.1 | 1.4 / 3.4 / 2.0 / 1.2 | 2.3 / 6.2 / 2.8 / 1.2 |
  | 2560 big, ratio 2 | 1.9 / 9.7 / 2.8 / 6.0 | 1.6 / 10.2 / 2.4 / 7.3 | 2.1 / 5.9 / 2.2 / 1.5 |
  Before (c046dd28, load 9, Every ID): 0.7 / 6.0 / 3.3 at 1600, 1.2 / 8.8 / 5.4 at ratio 1, 0.9 / 7.5 / 4.9 at
  ratio 2. The profile counts two graph draws a wheel step (also before); cancelling a pending frame in `bhDraw`
  did not change that count, so it was left as it was - not explained. At ratio 2 a step still costs the scaled
  draw (`bhDrawHist` 4-6 ms) - a GPU canvas to be measured on the Pi.
- Not tested: the real receiver (owed), the Pi's budgets, F5 across a reconnect beyond the view staying where it
  was. The ResizeObserver "loop completed with undelivered notifications" message appears on c046dd28 too.

### Bigger graph, jumping to activity, an ID on every frequency: the page on the real receiver (2026-12-06)

The page against the receiver half as built (`worktree-bearing-nav` 690139e1 merged; the wire's eleven differences
to the contract, the section above), on the strict fake first (`fake_nav.js` now follows the doc: the queue's
replacement, empty answers for unknown subjects, VFO >= 16 refused, ACT `0:0` rounded out, closed minutes, flags 8 /
64, the X trailer's flag 64, `cut_cap`), then end to end on a clean build of the merged tree (TEST ports, real
mouse and keys over the DevTools protocol, the fake heimdall, stores seeded by `seed_ids.py` right before each
session). Pages 1332af49, 1b8261d2 and the top line's fix after it.
- The fake: `t_r2` (28 checks, every one of the eleven points, the queue, the empty overview, the titles); the
  earlier suites unchanged in number (`t_fix3` 30: an added track entry does not ask the overviews again). Seven
  mutants of round 2 (the replaced overview not asked again, no time-out for an overview or the X traces, flag 4
  read for the X cap, fixed titles, an empty answer as unusable, the epoch on `tracks_ver`): each killed - the X
  traces' time-out only once its check used a view in the past (a view following the present asks its traces again
  every 5 s with a new end anyway: that mutant is equivalent there, and under a load of 40 it survived).
- Trunk (radio 1220 on 6 voice tracks; `t_trunk.py`, 38 checks): picked on VFO 0's list by a click, "every
  frequency (6)" offered; the X view - six rows newest first with the receiver's MHz, last heard and latest bearing
  (= its IDT for the same question), six traces in six colours; a pointed and a kept moment = `BRG_HIST_AT` asked
  by the test (frequency and bearing; plugin echoed, `cut_cap` false), the kept one on the DoA display; a row press
  opens that frequency with 1220 picked and the control leads back; Previous x8 = the receiver's runs across
  frequencies, Next back over them, past the newest Now, Home on the strip then Previous to the first heard; the
  strip = the receiver's ACT, a click on a tick lands in that call; a reload and a reconnect (receiver stopped and
  started) keep the view with one question each (counted on the socket); a voice track's whole signal and Every ID
  (traces = the receiver's answer).
- Sparse (30 days of 156.8 MHz, a few minutes a day; `t_sparse.py`, 21 checks): Previous over every stretch (103
  runs) and Next back (102, then "Nothing later") for the whole signal, 17 / 17 for one ID - each answer = the
  receiver's walk from the page's own first question; the 30 days' overview = the receiver's (flag 8); the ID's
  part before `c0` (21.9 days after t0) hatched and said; VFO 0's recorded minutes: flag 32, paler; go to day 12,
  before the first day (the recording's start, said), in the future (an earlier frequency: its end, said; VFO 0:
  Now) - typed into the fields as a user does (the date ddmmyyyy, a click on the hour, hhmmss, Enter).
- Older receiver (9756f5a6, built back into the same tree; `t_old.py`, 11 checks): the new controls hidden,
  maximise and go-to work, an ID picked as before, none of the new forms sent, no error; `kraken_bh` of this page
  read by the page of 18415180 and the reverse (the frequency, span and end).
- The IDs rounds' suites on the real receiver (`t_store` 18, `t_rcb` 17, `t_live` 14 - the P25 scene live), in the
  small layout and the big (maximised). In the big layout `t_rcb`'s reconnect case on D0 failed twice: a view
  following the present asks a fresh histogram every 5 s (since c90cac8f, with its IDs) and the slower 721-row answer
  put that refresh inside the test's 6 s window; the copy leaves questions from the first refresh on out, said.
- Found on the real receiver and fixed: (1) a reconnect asked every overview twice - the receiver moves `tracks_ver`
  when its VFOs claim their tracks after a start, and the page took that as a moved store; the store's epoch is now
  the archives' `ver` and the track list (an entry lost, or its first second / MHz changed). (2) A reconnect in the X
  view asked no traces (the question had died with the socket; its key still said asked). (3) At 1366 x 768 the X
  list's MHz was cut: the narrow columns drop. (4) At 1366 the top line's Recording / Export buttons lay under the
  maximise and close buttons (since the maximise button, c046dd28; 1280 too): the IDs' control on a second line
  (`t_hx` 12 checks at 1280 / 1366 / 1600; the page before it 6 of 12 at 1366, its first form - the chip fitted
  again - 8 of 12: four rows).
- Budgets (`pb.py`, real time, medians ms hover / wheel / drag / overview drag, load 5-6):
  | layout | whole signal | Every ID (64 traces) | the X view |
  |---|---|---|---|
  | 1600 big | 0.8 / 1.7 / 1.2 / 0.7 | 0.6 / 1.4 / 1.2 / 0.7 | 0.7 / 2.0 / 1.2 / 0.6 |
  | 2560 big, ratio 1 | 0.8 / 1.7 / 1.3 / 0.8 | 0.7 / 1.5 / 2.0 / 0.9 | 1.4 / 3.8 / 2.5 / 1.1 |
  | 2560 big, ratio 2 | 2.2 / 4.2 / 2.4 / 3.7 | 1.4 / 4.1 / 2.1 / 3.8 | 1.9 / 4.3 / 2.5 / 1.6 |
  One graph draw a wheel step now (the profile: `bhDrawHist` x1.0, was x2.0): the second was the frame's draw after
  the handler's own. At ratio 2 the scaled draw is 1.7-1.8 ms a step at this load (wheel p90 8 ms) - within a
  frame, so no cheaper picture during the gesture. The side panel is still written twice a step (the step's own and
  the moment under the pointer's, `bhHistScrub` -> `bhSetView`; 0.6-1.7 ms together).
- Not tested: a Pi; a VFO with its squelch on end to end (the titles' words from the doc and the code); trunk
  following itself; the Windows / macOS builds (no platform code).
- Fix round 3 (the re-review of 2ac413b1: all fourteen fixed, seven small ones, N1-N7), on the fake only (no build:
  the disk was full). `t_n` (25 checks) and `t_n6` (3, with a remembered pick and with a remembered X view): 8 of
  23 and 2 of 3 on 2ac413b1. N1 the X end rule armed on a view (`bhXArm`) - go-to, the span, the wheel, Now and
  previous while the where-heard answer is 2.5 s late each leave the view (the rule still applies with no move);
  N2 a press after a subject change asks for the subject shown (the old answer then moves nothing); N3 "No answer
  from the receiver" after 20 s; N4 "Under a minute recorded" for an empty answer about a recorded VFO (a track
  recorded for days stays "Nothing recorded"), no stale `aria-valuenow`; N5 the placeholder 22 px (the list 184 of
  228 px at 1600 x 1000), 140 px again on a click, not on a hover; N6 no overview asked before the pick is checked;
  N7 the number whole at 130 px. The receiver's coming values: a cut run with `found` said "A long stretch: searched
  as far as ..." and the next press from its far end (the fake's `cutNext = 'found'`); `"mhz":null` in an X moment
  that found nothing (the reviewer's `p2_c`). Mutants (`mut_n.sh`) for N1, N2, N3, N4 and N6 (with both loads):
  each killed. The reviewer's `p2_a` keeps 3 failures that are its own: the ID it picks (heard N-70000..N-69000) is
  not in the list of IDs in the live hour's span, so nothing is picked.
- Round 4 (2026-12-07, the walk on a cut search), on the fake only: the strict fake answers with `to` (and without,
  `nextTo`), a bounded search (`nextReach` seconds a question: cut + not found with `to` its window's edge, a run
  beyond it cut + found) and a faulty `to` = t. `t_walk` (19 checks; 3 of 19 on dd1751cc): cut three times then
  found (each question from the last `to`, "Searching… back to" while busy), the 12-question limit and its words,
  the same button going on from that `to` and finding the next stretch, the 2 s limit (answers 400 ms apart: 5
  questions), the other button and a moved view starting from the view, a long run in part continued from its `to`,
  no `to` and `to` = t (one question, the old words), a subject change, a move and a new press mid-walk, an answer
  lost mid-walk (20 s, "No answer from the receiver"), no question from a hover or the wheel. Mutants (`mut_w.sh`:
  the limit removed, the walk going on after a subject change, the second press from the view): each killed. The
  strip-title checks of `t_n` / `t_r2` moved with dd1751cc's words.

### An ID on every frequency, jumping to activity: the receiver (2026-12-06)

The receiver half (branch `nav-rx`, the section "An ID on every frequency, jumping to activity" above). Tests in
the job's scratch (`ua/`), built against the TEST tree's objects (`t/build_t.sh`); every store laid out by the
real writer in the worker's loop order (a write every 5.0-5.2 s, a chunk every 60 s of writing, the rotation's
archives) or by `seed_ids.py`'s worker layout.

- `t_nav model <seed> [hours]` - the plain model: 3 VFOs over 4 h (30 h for the long seeds) through a midnight,
  hourly archives (the model snapshotted from the tables before each archive pass), calls of 3 s - 30 min with
  four kinds of dropouts, the talkers "1201".."1205" of p25, "1203" also of dmr (VFO 2 before it moves - its own
  track), "77 x" of dmr; VFO 1 hears VFO 0's calls at the same seconds in some 15-minute blocks (a second on two
  tracks); VFO 2 retunes at the half (a new track). Checks: the store's own consistency (a minute's `non` = its
  seconds with frames); IDW = the directory (exact JSON); NEXT at random times (heard seconds, their neighbours,
  minute edges, both ways, gaps 1-300) and walks over every run both ways against the model's heard seconds;
  ACT spans incl. `0:0` against the model's counts (per second, per minute; coarse rows within the rounding);
  X: Q's marginals and heard rows = the per-track sum (one track: the I answer itself), IDT entries = the
  per-track I traces (equal bytes), AT = the best per-track point; cuts walked over 10 read limits: NEXT never
  further than the uncut nearest, `cut` only where unread data could join; ACT rows inside `c0..c1` = the uncut
  answer, older rows 0; X Q a prefix of the uncut rows (the `on` bytes), older rows empty. 25,000-42,000 checks a
  seed; seeds 1-8 (4 h) and 9-10 (30 h): 0 failures.
- `t_nav parse` (71 checks): every form's right / malformed / refused cases, the status keys, the queue (a newer
  NEXT of a page replaces its waiting one; other kinds do not). `t_nav open` (9): the worker's open minute - ACT
  counts closed minutes only, NEXT reaches its stored seconds. `t_nav xcap` (6): one ID on 70 tracks - every X form
  takes the 64 newest and says it. `t_nav idw` / `files 200` / `host 7 100 [x]`: the costs (the table above) with
  their budgets as checks, and that a search opens only the archive files it reaches.
- Found and fixed on the way: (1) NEXT's `n` one short in seeds 4-6 - a minute's seconds can lie in two chunks
  (one archived, one in the store) while the per-second reading took the archives only for a minute whose ROW came
  from an archive: `sec_mask` now reads every archive file that meets the minute and holds seconds of the track;
  (2) under a cut a block was marked read before the read limit allowed it, and the retry got an empty mask (a
  short run without `cut`); (3) NEXT opened every archive file up front - 52 ms from the end of a 200-file VFO,
  3.8 ms with the files opened as the reading reaches them; (4) parse: an `I` handle in uppercase hex and `Xp25.`
  (no hex) were answered; (5) ACT `0:0` lost the edge minutes' counts (now whole minutes); ACT without any X
  track in the span had no flags.
- Mutants (`r3/mutants_nav.py`, 23; each built and run on parse, open, xcap, files 60 - its timing checks not
  counted - and model seeds 1-3; `r3/run_mutants_nav.sh`): every one caught but one equivalent - "a minute taken
  whole by its count with gap >= 60 - non" (instead of 61 - non): a minute is taken whole only when its far edge is
  within the gap of the run (worst <= gap), and that alone makes gap >= 60 >= 61 - non for any heard minute, so the
  count rule never decides (kept as written: it states the reason). The first round's survivors and what caught
  them: the worker's open minute counted by ACT (the `open` mode was written for it), the archive files opened in
  the wrong order (equivalent in its answers - archives are older than the store - but it opened every file: the
  files a search opens are now checked).
- End to end (`e2e/t_nav_e2e.py`, the real p25 plugin, `mk_nav.sh`: units 1201 / 1202 each calling on two channels
  50 kHz apart, two VFOs at 460.075 / 460.125 MHz, 130 s): IDW two tracks, newest first, I handles, mhz, vfo; X IDT
  two entries (I handle + Hz text), every point within 2 deg, each = that VFO's own IDT trace; X Q heard rows = the
  union of the two I histories; X AT names the point's track and frequency; NEXT X walked back 8 runs = the runs of
  the IDT points, each one call, forward again; ACT X per second = the points' seconds, `0:0` whole minutes; a VFO
  16 refused; malformed forms unanswered. The first run's one failure was the test's ("forward from a run's START"
  finds the rest of that run - right by the contract; the test now goes forward from its end).
- Compatibility: the page of 18415180 on this receiver (`e2e/t_compat_nav.py`, headless Chromium, the nav scene):
  the status' new keys beside `ids.v`, its ID session as before - the IDs tab with both units, a pick drawn as the
  unit's own history (its I handle), picked again the whole signal -, none of the new forms sent, no console error.
  The suite of the IDs rounds (`t_fix` modes, `t_ids` seeds, `t_inv`, their mutants, `t_p25`) on this code: the
  final run's files.
- `seed_ids.py` `trunk` / `sparse` into a store the TEST receiver made, then `nav_demo.py` and `sparse_check.py`
  against the receiver on it, from `env -i`: the trunk store's radio 1220 on 6 voice tracks - IDW 6, the X history,
  IDT 6 entries, NEXT walked back in 1-2 ms a step, ACT `0:0` 11 ms; the sparse track (30 days, 4 h a day watched,
  2-5 sessions a day) walked back over all 103 runs (<= 1 ms each), ACT `0:0` 0.5 ms; its IDs' ACT the newest 7 days.
- Not tested: a Pi (all times on the x86 dev machine); a VFO with its squelch on end to end (what "heard" is for a
  VFO is from the code and the store's definition; the e2e VFOs ran without squelch, every second heard); trunk
  following itself (its voice VFOs from the code and `trunk-following.md` only); 6.25 kHz channels (code only);
  the Windows / macOS builds (no platform code changed; not compiled with MinGW / zig here).

### An ID on every frequency, jumping to activity: the receiver's fix round 1 (2026-12-06)

The independent review of 8827081a (its probes `p_nav` / `p_base.inc`, job c76725df `ur/`) found no crash or
data loss and NEXT right on 701,280 questions against its own model, and five reachable problems plus smaller
ones (F1-F11). Each rule was first written as checks in `t_nav` (`r3/t_nav_f1.inc`: the review's worlds, copied,
turned into checks) and run on 8827081a, where they failed; then fixed.

- The checks on 8827081a: `plug` 7 of 13 failed (Xp25 found the dmr era), `open40` 31 of 72 (a VFO heard 40 s:
  ACT `0:0` nothing), `coarse 10 30` 15 of 24 (flag 32: a minute heard 10 s was 0 in every row), `dmg` 4 of 36
  (`ok` false with the run found in the newest file; `0:0` without the damaged day), `idxfail` (the store did not
  open: "there is already a table named ids_tp"), `xcap70` 3 of 3 (the 64 lowest track numbers taken, the span's
  tracks left out), `hostile` (191 forms with a time beyond 2^53 taken), `small 1 20 open` (cut answers: 21 ends
  not heard seconds, 87 `n` wrong), `beacon 10 7 30 1 30` (770 ms at load 24, 50.6 MB, 260 file opens - each file
  26 times), `idfiles 200` (I / X: 200 files opened for the newest call, 55 ms).
- F1: `NAV_READ_MAX` 2 MiB for NEXT (twice that for ACT's rows under a minute of a VFO / track), an archive block
  of seconds counted at least 32 bytes a row; `NavFiles`, each archive file opened once a question. Checked: the
  beacons' NEXT <= 150 ms best of 3 (17-21 ms at load 8-11), read <= the bound, file opens <= the day files the answer meets
  + 1, walked from the far end both ways to the whole run (201,600 / 604,800 heard seconds, nothing twice);
  week-long runs in `host` <= 150 ms. The first fix counted blocks by their bytes only: the final run's steady
  30-day beacon (rows of under a byte) took 1.4 s in one answer - hence the rows.
- F2: `each_piece_x` opens its files lazily in reading order (as `each_heard_min` did). `idfiles 200`: the newest
  / oldest call of VFO / I / X: 1 file, <= 30 ms; from the middle 1-2 files.
- F3: the run as last known to the second (`Run::keep_exact` / `back_to_exact`) under a cut; a dropped counted
  minute keeps the answer cut (`dropcut`: minutes taken by their count, the limit swept every 250 bytes - 4,806
  answers, 0 wrong; without the rule 98 answered complete and wrong). `small`: every cut + found answer's ends are
  heard seconds, `n` theirs, and the
  answer from its far end continues it (seed 1, 12 min: 1,439 cut + found answers, 0 wrong); the model mode's cuts
  the same.
- F4: rows under a minute of a VFO / track from the seconds, bounded; flag 32 no longer sent. `coarse 10/29/30 30`:
  every row = the seconds; `small` / `model`: ACT against the model row for row (the model counts the seconds).
- F5: the open minute counted (ACT) and in `0:0`'s span. `open40` at 40 / 100 / 130 / 399 s: ACT = NEXT's `n`.
- F6: an X reads only its plugin's points (`XPlugin`); the directory's limit stated. `plug`: Xp25 NEXT / ACT / AT /
  Q / IDT the p25 era only; IDW / Xdmr empty (the limit); the I handle both eras (600).
- F7: the two indexes built one by one after the schema. `idxfail`: tables named like them in the way - the store
  opens, one stderr line, records 100 heard seconds; IDW, NEXT, ACT, NEXT X answer.
- F8: an unreadable file is a queue entry in the reading (`each_heard_min`, `each_piece_x`, `sec_mask`); `0:0`'s
  span holds a not readable file. `dmg` / `idfiles`: `ok` / flag 2 exactly where the damaged day is needed.
- F9: `std::clamp<int64_t>(llround(..))`; |t| <= 2^53 in every time-taking form. `hostile`: no odd answer, no form
  with a time beyond 2^53 taken, 2^53 itself taken.
- F10: `x_tracks` among those alike by `npts`. `xcap70`: the span's 6 tracks among the 64 - Q, NEXT, ACT right.
- Found on the way (by the review's worlds, not in its list): ACT of an X over a span not on minutes left out a
  track heard in the first / last minute only outside `t0..t1` (its tracks are now chosen over the whole minutes);
  a second exactly on a row's edge went to either row by the compiler's rounding (`-ffast-math`) - ACT's rows are
  now integer arithmetic.
- Mutants (`r3/mutants_f1.py`, built one at a time): 19 of 19 caught (F1 3 - no bound of its own, files opened per
  reader, seconds blocks by their bytes only; F2 1; F3 3; F4 2; F5 2; F6 2; F7 1; F8 4; F10 1). This work's earlier
  23 (`mutants_nav.py`): 22 caught; m5 (a minute taken whole by its count with gap >= 60 - non) is equivalent - it
  acts only with `worst <= gap`, and worst >= 60 makes gap >= 61 - non for any heard minute (a probe of holes of
  1-40 s at three places, gap h and h + 1, both ways: 72 answers alike).
- The final run on 72c304c8, one suite at a time: `t_nav` (7 modes), the fix round's 17 modes, the model seeds
  1-10 (4 h / 30 h), `t_fix` 33 modes + seedcmp, `mutants_fix` 41 of 41, `t_ids` 40 seeds x 200, `mutants_ids`
  14 of 15 (m15 survives as in every run since the IDs rounds), `t_inv`, e2e: P25 25 / 25, compat_ids 3 / 3,
  nav 23 / 23, compat with 18415180's page 9 / 9.

### An ID on every frequency, jumping to activity: the receiver's fix round 2 (2026-12-07)

The re-review of cd13d162 (its probe `p_nav` modes `beacon2`, `busyid`, `plug2`, `noidx`, `year`; job c76725df
`ur/out2_*.txt`) found nine of fix round 1's twelve findings fixed and the old forms identical, and three reachable
problems that came with the new bound (G1, G2) plus smaller ones (G3-G5, four false doc sentences). The checks
were written first (`r3/t_nav_f2.inc`, the review's worlds turned into checks) and failed on cd13d162 - `walk`: no
`to`; `busy 500 720`: I / X NEXT `found` false, `cut` true; `year 30 1`: `ok` true, 252-269 ms a step; `beacon3`:
a walk stuck inside the run - then the receiver was fixed.

- G1 (a step always gets past its first unit; `to`): `rd_take(n, force)` - the first key of `each_heard_min` /
  `each_piece_x` (its minute rows, archive minute blocks, ID heads and blocks), the first minute `each_piece_x`
  gives (its points) and the first heard minute's seconds (`sec_mask`'s store query and blocks) are read whatever
  they cost. `to` in every NEXT answer (the run's far end; the first unread second's neighbour under a cut; the
  recording's edge - `subj_span`, ACT `0:0`'s span, now shared). Checked by walks against the model: `walk`
  (the small worlds of `small`, every subject - VFO, track, I, X -, 40 starts, the limit swept 0, 1, 16, 100, 400,
  1,000, 3,000, 10,000, 30,000, 100,000, 300,000 and the real one, both directions: 3,840-4,800 walks a world,
  every step checked - `to` there, on the right side, progress under a cut, nothing heard in the searched part,
  the far end, the recording's edge -, and the walk's result the model's), `busy` (500 IDs a minute for 12 h, 300
  for 2 days: "Z" in the first and last 20 s, from both ends and from past a run), `beacon3` (the review's beacon2
  worlds: walks for gaps 30 / 1 / 86400 on the track and the VFO).
- G2 (charges by measured cost): `t_nav cost` measures each kind of read where it is nearly all a question reads
  (per-kind counters `rd_n_`); the charges in the unit of a byte of heads (the table under **Costs**);
  `NAV_READ_MAX` 6 MiB (8 MiB, the first choice, took 163-166 ms a step of `host 7 100 x`'s X in the final run:
  heads of 100 IDs a minute cost ~20 ns a unit, the busy track's 15), `ACT_READ_MAX` 10 MiB (a VFO's / track's rows under a minute; an ID's ACT keeps
  `ID_READ_MAX`). Every whole ACT in `beacon3` equals the model row for row; a cut one is exact from c0 on.
- G3: said in **Indexes** (not charged: one SQLite step).
- G4: `ok` false / flag 2 for a heard minute whose seconds are nowhere; an empty store query charged 520.
- G5: the per-minute plugin said in the limit paragraph (no code change).
- Doc: ACT's "30 h whole" sentence replaced by the layouts measured; the walk with `to` and what a page does on
  `cut` + `found` false; "row for row" qualified at a row edge; the X track choice in NATIVE_APP_API.md; the
  re-review's gap-86400 row.
- Mutants (`r3/mutants_f2.py`, built one at a time): 12 of 12 caught - G1 (a) 2 (`sec_mask`'s first minute, `each_heard_min`'s
  first key not forced), G1 (b) 2 (`each_piece_x`'s first key / first minute's points not forced), G1 2 (`to` = `t` under a
  cut; `to` = `t` where nothing is found - the second caught only after the walk check was given the model's
  watched seconds as the recording's edge), G2 3 (a store row of seconds 400; ACT's 4 MiB; an archived seconds block
  by its bytes only - a 698 ms step of the steady 30-day beacon), G4 3 (`ok` true; the empty query free - 464 ms a
  step; ACT without flag 2). The four G1 (a) / (b) mutants fail their walks at once ("cut without progress"); the
  mode then runs into its time limit (every walk at limit 0 creeps a minute a step).
- The final run on 7693fd86 (load 3.1-3.5), one suite at a time: `t_nav` 7 modes (`host 7 100 x` failed on e412b0d1
  with 8 MiB - an X step of 163-166 ms; hence 6 MiB), fix round 1's 17 modes, fix round 2's 17 (`walk` seeds 1-5:
  21,120 walks, 0 unlike the uncut search; `busy`, `year`, `beacon3` x 7 worlds, `cost`), the model seeds 1-10
  (their old "read <= the limit" check replaced by "a cut answer's `to` is past `t`": the first unit is read past
  the limit by design), e2e nav 24 / 24 (one check new: `to` = the far end; the `0:0` check now against the ID's
  first / last point, not the recording's start - its first point can fall in the next minute), compat 9 / 9. The
  review's probe on the tip: `busyid` found (300 IDs: `cut` with `to` 41 h on - the probe does not walk on
  `to`); `beacon2` with random lobes walks the whole run in 7 steps, 29-36 ms each, its remaining mismatch the
  probe's own: its model holds the writer's last 2 seconds, not yet closed when it asks (`beacon3` closes them and
  matches exactly).

### An ID on every frequency, jumping to activity: the third review and the walk on the real receiver (2026-12-07)

- The third review of the receiver (fix round 2, 7693fd86): accepted - no A, no B. A walk on `to` equals the uncut
  search in every world of the reviewer (`small` seeds 1-4 at limits 0 .. the real one, every subject kind, both
  directions; `beacon2` x 10 layouts; `busyid`; an X over 32 / 64 tracks), the old forms identical (1,109 of 1,109
  answers against 9756f5a6), the hostile sweep clean under ASan + UBSan. Three C findings, said in this file where
  they belong and NOT fixed: an X handle's forced first unit over many busy archived tracks (214-286 ms a step at
  64 tracks x 300 IDs a minute), ACT under a minute cut from ~55 % duty for a noisy archived signal (not only
  "nearly every second"), the damaged year's steps (6 for the whole year, not 3).
- The page's walk on the REAL receiver (the fake only until here): the ADS-B store (24 h, 3,000 aircraft, ~100 a
  minute) on a test build whose `NAV_READ_MAX` is 60,000 (1 % of the real 6 MiB; the scratch copy only), real
  mouse. An aircraft last heard 21 h before the view: 12 questions a press, "Nothing back to <time> - press again
  to search further" twice, the third press finds it - every further question from the answer's `to`, the next
  press from where the last stopped; "Searching… back to" while it walks; the stretch then in pieces ("A long
  stretch: searched as far as"), 53 questions in all = the receiver's own walk on the wire from the page's first
  question, and = what the real limit finds in ONE question (28 ms). An aircraft 5 h before the view: 7 questions
  in the first press. 21 of 21.
- On the tip with main merged (clean TEST build, the orchestrator's sessions, real receiver + headless Chromium):
  the every-frequency view on a seeded trunked store 38 / 38, jumps / overview / go-to on a 30-day sparse store
  21 / 21, the IDs session 53 / 53, reconnects 13 / 13, the frequency picker 40 / 40, live P25 through the real
  decoder 25 / 25 + its page 12 / 12, live P25 on two frequencies 24 / 24 + the every-frequency view on it 18 / 18.
- Not tested: a Pi, real hardware or a real store, a VFO with its squelch on end to end, trunk following itself,
  the MinGW / zig syntax checks (tools absent here), more than 64 frequencies of one ID on the real wire.

### Merged with the bearing audio and main's withdrawn packets (2026-12-14)

- The bearing audio (`bearing-audio.md`, its last section): a delete is `delete_store_part` then
  `delete_audio_part`; the audio lane of an earlier frequency asks for that frequency's track; the graph's
  geometry is the measured size plus the lane.
- main's per-talker DoA now takes a committed packet out of its talker's sum again when a late packet of another
  talker overlapped it (`TalkerDoa::withdraw_locked`), and computes that talker's bearing again. The IDs in the
  history keep what was recorded: the point of the overlapped packet stays (its bearing and its packet count),
  and the bearing computed again is a further point at the same air time, counted as one packet. A talker with
  nothing left has no further point. Not corrected here; known, not measured.

### The window as a timeline, stage 1: the page (2026-12-15)

Built on `tl-page` (P1 the graph turned and one view owner, P2 the clock and the transport, P3 scrubbing and
playing; P4 - the audio driven by the clock - not built, see "The window as a timeline"). Tests in headless Chromium
with real mouse, wheel, touch and key input (CDP `Input.*`), first on a STRICT fake receiver (the earlier jobs'
`fake_rx2` + `fake_nav`, plus `fake_ats`: the frequency's stored seconds - gaps on request -, BRG_HIST_ATS per
TL_WIRE 3 with its 120 s limit and refusal, moment answers delayed / held and released in reverse / dropped /
refused), then the real TEST receiver (CLEAN builds, ports 295xx, exe `kdtl_b`; the fake heimdall live; the store
seeded with `seed_ids.py p25`: 2 h of a P25 frequency ending a minute before, an earlier frequency):

- `t_p1` (14 checks): the maximised graph wide; the wheel zooms around the pointer (the time under it kept); Shift +
  wheel earlier, a sideways wheel later; a ruler drag of 100 px = 100 px of time; the edge mark of the present; the
  presets menu (focus, 10 min, All = ~30 days following); LIVE re-attaches; touch: a pinch halves the span around the
  middle, a two-finger drag pans.
- `t_p2` (19): every transition of the clock - LIVE at the start; Play in LIVE = PAST at the view's start, playing,
  the rail marked; 1x ~1 s a second, 8x ~8; Space on the graph pauses; Right / Left one column; Home; L back to LIVE;
  a pan in LIVE keeps LIVE (the view not following), LIVE re-attaches with the zoom kept; playing into the present
  becomes LIVE; the time readout opens go-to (focus in its date), Go = PAST at the moment, the view centred; previous
  heard = the playhead at the run's start; an earlier frequency = PAST at its last second, playing ends there
  paused ("End of this recording"); LIVE from there.
- `t_p3` (26): a click = PAST at the pointer, the lobe plot "Past ·" and the moment text, the DoA display not fed
  (a stand-in plot counts its updates); a drag follows the pointer at <= 10 questions a second; held answers
  released in reverse: the last click's shown; a dropped answer: "waiting" after 300 ms, said after 1.5 s, asked
  again, shown, the words gone; a refusal said in words and asked again after 5 s; a ruler drag pans and leaves the
  playhead; playing 1x without `play`: ~1 BRG_HIST_AT a second, the lobe at the playhead's second; across a gap:
  "nothing heard then" inside it; with `play`: ATS windows (<= 120 s, strict form), ~no AT, the lobe follows at 8x;
  an ATS refusal falls back to AT; the "..." menu holds the heat map; touch: a tap and a one-finger drag scrub.
- `t_tl_rx` on the real receiver (15 checks, twice): the receiver of 804a3c4a (R-old: no `play` - one AT a second)
  and `tl-rx` (`play` on - ATS windows): the capability, LIVE with D0's live lobe, the earlier frequency = PAST at
  its last second with a real moment, a click, playing 1x and 8x (the lobe at the playhead's second; <= 10 questions
  a second), previous heard (the receiver's walk), playing to the end of the recording, LIVE, Space / L.
- Budgets (`t_budget_tl`, TL_SPEC 6: the page's work per input event incl. the draws until the next event), 1600 x 1000
  and 2560 x 1440 maximised, pixel ratio 1 and 2, 60 IDs' traces: a pointer move while scrubbing median 1.0-1.4 ms,
  p95 1.7-6.3 ms (two runs: in the second one event of 20 took 5.6 ms at 1600 ratio 1 and 6.3 ms at 2560 ratio 1 -
  over the 5 ms budget; the first run's p95 3.8-4.7); a wheel step median 1.3-1.5, p95 1.8-2.8; a ruler drag step median 0.7-1.0, p95 0.9-2.3. An event in
  whose interval an answer arrived (a histogram while dragging - at most one per 300 ms - or a moment) costs that
  answer's work too: p95 8-19 ms, the graph's image built anew for the new histogram (measured apart, not the
  event's; the most at 2560 x 1440). Moment questions: <= 10 a second (`BH_AT_GAP` 100 ms, one out at a time).
- Mutants (`run_mut`, one per rule, each killed by the test that guards it): any answer pinned
  (R-shown), a lost moment never asked again (R-wait), a recording's moment fed to the DoA display (R-live: killed
  once `t_p3` fed a stand-in plot - the fake has no DoA display, the first check could not see it), playing past an
  earlier frequency's end (R-clock), the pump unthrottled (R-budget), Space not playing (R-key), no ATS with `play`.

Not tested: the audio (not driven by the clock yet); seed profiles other than `p25` on the real receiver; a
reconnect while PAST on the real receiver (the fake's `bhReconnect` path only; the close's pause by code).

### Lanes by decimator, a moments window (2026-12-15)

The receiver side (`tl-rx`: 8e1573fa, a508b6ea). The tests sit in the job's scratch and are not committed.

- **Truth harness** (`t_lanes.cpp`, BHIST_TEST against the worker's own code, simulated clock).
  - The scenario runs 4 h:
    - one decimator over 5 frequencies and back to the first, with a +5 kHz retune within `RETUNE_HZ`;
    - two decimators swapping frequencies every 15 min;
    - one removed for 10 min and re-added on another frequency;
    - a trunk follower hopping every 2-5 s (gaps of 1-3 s) for an hour;
    - the recording off for 5 min;
    - a restart mid-run;
    - the archive pass every hour;
    - IDs on two decimators.
  - The truth is taken apart from the new code: after every `watch`, which decimator is on which track
    (`SH().vfo_track`, existing code) and which seconds were given a frame.
  - Checks:
    - every watched second lies in its decimator's runs, and no run second belongs to another decimator;
    - one run across the restart;
    - LANES (1 h at 2000 columns, twice): no block second of another decimator, every watched second inside
      its decimator's block, `act` exact per column;
    - ATS of L (12 windows of 120 s per decimator): exactly the heard seconds, each on the right track;
    - ACT of L (2 h, 2000 rows): exact;
    - NEXT of L (25 random t / direction / gap per decimator): against a model over the heard seconds;
    - Q of L (1 s rows): watched rows exactly;
    - IDQ of L: the points against the store's own pieces (read from `idp` before each archive pass)
      inside the decimator's seconds.

    All of these were run again after more rotation. Then the deletes: a track (its runs gone, LANES no longer
    names it) and everything (no runs).
  - Result: 29 / 29 checks for seeds 1 and 2, with 59,070 watched seconds, 0 misplaced.
  - Two of the first run's findings were test bugs: the ACT header's flags offset, and an IDQ expectation
    built from the points given rather than the points stored.
- **Rebuild of an old store.**
  - The store was written by 804a3c4a's own source (`git archive` into scratch), compiled into the same
    harness: the 6 h scenario (5 decimators, legacy rows with their decimator, hourly archives).
  - The new code opened it and rebuilt in 8 steps / 47 ms.
  - Of the 89,192 watched seconds: 88,472 fell in their own decimator's rebuilt run, 720 in "earlier" (minutes
    with two decimators, or a stretch edge without frames), 0 in another decimator's, 0 in none. LANES had
    the earlier lane.
- **A mixed store.** Old program (3 h), then the new one opens it (a rebuild of everything: 82 runs, 19 ms), then
  2 h written by the new code (live runs), then 2 h by the old program, then the new code again. The second
  rebuild covered only the old program's span (chunks above `lanes_k`, 128 runs, 37 ms) beside 452 live runs.
  Of the 104,315 watched seconds, 1,086 were "earlier", 0 in another decimator's run, 0 in none.
- **Live run** (`t_live.py`, TEST build kdtl_a on 293xx with the fake heimdall). Recording 30 s per stage:
  - stages: VFO 0 +100 kHz, then +300, then +303, then back to +100; VFO 1 added at -200, removed,
    re-added; recording off and on;
  - LANES: lane 0 has blocks on the first track, the second (the +303 retune in the same block), the first
    again, and a break at the recording off; lane 1 has a gap while removed, then the same track;
  - `act` marks the heard columns; `aud` is present with audio on;
  - AT L0 during +300 has mhz 100.3 and `pos`; ATS L0 across the retune back shows both frequencies, one entry
    a second;
  - Q L0 has `vfo` -1 / `track` 0 and watched rows; ACT L1 and NEXT L0 answer, and IDQ L0 answers;
  - the export of L0 + L1 equals the export of everything, and L9 gives 404 "no DoA rows";
  - status `lanes` / `play`.

  All checks passed with 40 s stages. With 30 s stages the recording off lasted exactly `RUN_GAP_S`, so the run
  went on across it as designed; the test now uses 40 s.

  The first run's one failure was the test's: a decimator just added writes a second or two at its default
  frequency before SET_DECIMATOR_FREQ arrives. That is real, and it shows as a 1-2 s block.
- **Old forms** (`regress.py` / `regress_cmp.py`, copied from the earlier review): every old question form the
  page asks, on identical copies of a seeded store (trunk + sparse profiles), base 804a3c4a (kdtl_base) against
  the tip. The moment answers' new `pos` is checked equal to `lat` / `lon`, then left out. Result: 1,110 questions, all answered by both. 1,109 answers were byte-identical; the one difference was
  `BRG_HIST_TRACKS`' `ver`, which is random per start. Then the tip opened the old store: `lanes` appeared after
  its rebuild, and LANES over 30 days gave the earlier lane (the seeded store has no legacy rows) in 3 ms.
- **Costs**: the table in "Lanes by decimator, a moments window" (`t_lanes cost 7 50`).

### The window as a timeline, round 2: lanes, the filter, the lane's menu - the page (2026-12-15)

Built on `tl-lanes` (L2-L4 of the work order; the receiver's `tl-rx` 80c2655e merged in). Tests in headless Chromium
with real mouse, key and touch input; first a STRICT fake receiver of the lanes' wire (`fake_ln.js` on the stage-1
fakes: status `lanes`, `BRG_HIST_LANES` - columns, blocks clipped, neighbours narrower than a column merged with `k`,
`--` columns and `ok` false, a cut `from`, the Earlier lane, answers held and released in reverse - and the `L<vfo>`
forms of Q / AT / ATS / NEXT / ACT / IDQ; malformed questions recorded, none sent), then the real TEST receiver
(CLEAN build of the merged tree, ports 295xx, the fake heimdall live, a store recorded there with live retunes).
- `t_ln` (33 checks; the world: D0 retuned three times, D1 steady, D2 closed an hour ago, D3 a trunk follower hopping
  every 3-6 s, an Earlier lane): the lanes and their order; the subject L0 and its histogram; pointer moves ask no
  lanes; a view change asks once after the calm; a lost question's late answer does not replace the newer one;
  `--` columns transparent over the hatch (never dark); a cut said; not read yet (the Earlier lane without blocks)
  said; a press on a name selects its lane, Up back; closed D2 selectable with its moment's frequency and
  `bhLaneTrackAt`; the Earlier lane's block = `T<track>`; a press on a block's frequency = the filter (chip, `T<track>`
  histogram, its blocks lit, the rest dim), a run found under it selects its lane, the chip removes it; Frequencies
  listed, searched, the trunk's short stretches said; the lane's menu (lanes, Export D0 / its frequency, Filter,
  Delete), Export prefilled `L0` and `BRG_HIST_EXPORT:...:L0:...`; a reconnect keeps a closed lane selected and asks
  again; fallback without the lanes' wire (lanes from the VFOs and the earlier frequencies, subject `<vfo>`, nothing of
  the lanes asked; `lanes: 1` seen later: asked, L0); the phone: one lane row, its menu picks another.
- Mutants (`mut_ln`, each killed by `t_ln`): an answer of another question kept (R-shown - killed by the filter's
  check that follows: the kept-answer check alone did not see it, the 5-s re-ask mends the view's answer), `--` as
  silence, the selected lane lost on a reconnect (the test stops with an error), a lanes question per pointer move.
- `t_ln_rx` on the real receiver (9 checks): `lanes 1`; D0's lane three blocks across the live retunes (+100 kHz,
  +300, back to +100 - the first frequency's track again) and D1 closed; the subject L0 (Q `L0`); PAST in the +300
  stretch: the moment's frequency and `bhLaneTrackAt` that block's track; D1 closed selected (histogram `L1`); the
  filter (`T<track>` histogram, the chip); the lane's export `L0` done by the receiver (215 rows); no page error.
- The stage-1 suites unchanged and passing (`t_p1` 14, `t_p2` 19, `t_p3` 31); `t_tl_rx2` = `t_tl_rx` with the select
  replaced (the earlier frequency through the filter).
- Budgets (`t_budget_ln`: `t_budget_tl` with the lanes' world - 5 lanes shown maximised, 4 small - and each slow
  event's parts): every pointer move while scrubbing, wheel step and ruler drag step without an answer in its interval
  within 5 ms at 1600 x 1000 and 2560 x 1440, ratio 1 and 2 (scrub p95 1.3-2.5 ms).
- Stage 1's two scrub moves over 5 ms (6.3 / 5.6 ms): found with `t_budget_tl2` (each slow move's parts and the answer
  before it). Each came 6-14 ms after a moment's answer (`bhOnAt`): the answer re-renders the moment text, the IDs'
  marks and the caption, and the next move's first layout read paid the browser's style and layout of it - 2.4-4.3 ms
  in `bhPos`'s `getBoundingClientRect`. Flushing the layout right after each answer (a test-only probe) took 2-4.7 ms
  there and left every move under 1.8 ms. The page now keeps the canvas' place from the press while scrubbing (read
  again when the layout changed, `bhSizeGen`); the style part is then paid by the next canvas font set (the draw) when
  a move follows an answer within its frame - the answer's work, not the move's; where it comes from (the moment's
  DOM with 60 IDs) is open. The selected lane's rows are one image per histogram (`bhLnRowsImg`), not a rectangle a row.

Not tested: a real receiver WITHOUT the lanes' wire (804a3c4a; the fallback on the fake only); a real trunk follower
(the fake's hops only); the audio author's `bhLaneTrackAt` / `bhLaneAud` in use; Delete from the lane's menu on the
real receiver (the dialog's code is today's); a real cut / not-read-yet lane answer (the fake's only).

### The window as a timeline, stage 4: the map, ranges, files - the page (2026-12-15)

Headless Chromium (map tiles blocked: the plain grid), real mouse / key / touch input; a fake receiver (the lanes'
fakes + `fake_map.js`: AT / ATS answers carry `pos` from a station that MOVES, a held / refused / lost moment, the
live DF status) and the real TEST receiver (CLEAN build of tl-map's tree with tl-rx d9ae4a36 merged, the fake
heimdall live, `STATIC_LOCATION` stepped through 9 places 12 s apart while recording, the bearing audio on).
- `t_map` (23): LIVE draws the live DF and no badge; PAST: the moment drawn from where the station was THEN (two
  seconds, two places), "position: now" without `pos`, the badge "Past · <time> · LIVE" following the clock, the live
  DoA not drawn, waiting / refused / lost / not heard put in words and no line; the rail's PAST; the window closed:
  the map follows; the window closed and the map hidden: no AT / ATS asked while scrubbing and playing, asked when the
  map shows again; the badge's LIVE by a real press held 1.2 s while the clock plays (the badge's time changes under
  it): LIVE, the live DoA at once, no past line.
- `t_rng` (23): Shift + drag on the plot and on a lane add ranges, the clock not changed at all; drawn across the
  lanes; `[` / `]`; a right click removes one; the bar's Zoom to it (5 % either side, the clock kept), Export...
  (span "Selected 2 ranges", L0, `BRG_HIST_EXPORT` of the outer span), Heat map on the map (`track=L0`, `spans=`),
  Clear; the touch toggle; the bar never over the transport at 1600 / 1366 / the phone.
- `t_file` (19): no switch; "..." -> Open a recording file shows the lists, their x closes them; Layers -> Replay with
  nothing loaded: the lists; a file (the real receiver's export of the moving drive, `rx_drive.sqlite`) dropped on the
  MAP: the timeline is the file's, "File: drive_L0.sqlite" over it, the strip's own transport hidden, the window's
  transport with "Back to live"; the map's badge "File · <time> · Back to live", the live DoA not drawn; the window's
  Play / Pause play the file, its speed select sets the file's speed, the recording's clock untouched; a range in a
  file is the file's (no heat map / export / zoom of the recording); Back to live (a real click): the file closed,
  LIVE; at 1600, 1366 and the phone. A `kraken_bh` and a `kraken_bh_mode` "file" written by the page before stage 4
  (00a14c61): read without an error, the recording shown, the span and the selected lane kept.
- `t_map_rx` on the real receiver (24): PAST at places 2 and 6 drawn from the receiver's `pos` of then (two places);
  the badge; the window closed: the map follows (place 4); Shift + drag: one range over the drive, the clock not
  moved; Heat map on the map: the receiver's export of L0 with `spans=` (84 rows, positions of the moving station),
  the clock and the graph unchanged, the map's line "Heat map · D0 ... · Remove" beside the PAST badge with the
  playhead's bearing still drawn, the strip a line with no transport (also compact, at 1366); Remove: the heat map
  gone, the ranges and the playhead's bearing stay; "Heat map of the view" with the bearing audio on: loaded, no fetch
  failure (`t_rp_aud.py`'s "failed to fetch", ported); the badge's LIVE; "Open a recording file..." by real clicks;
  the receiver's export of the drive dropped on the window: the file in the timeline, its line over it, the badge;
  Play / Pause and a click on the graph move the file's playhead, not the recording's clock; a DoA log offers no audio
  (BEARING AUDIO's `baOffered` is for a span of the recording) and nothing is heard; Back to live; no page exception.
  Found there: a press on the badge's LIVE lost when the badge's words were rebuilt between the press and the release
  (the fix: words only, `data-k`); the heat map's strip showing its own transport in the compact form (1366).
- Mutants (`mut_map`, each killed): the live DoA drawn in PAST; the badge's LIVE not returning; a moment asked for a
  map nobody sees; a stale past line left in LIVE; a range moving the clock; a range drawn over the plot only; Shift +
  drag not selecting; Back to live leaving the file open; the window's Play playing the recording's clock in a file;
  the badge rebuilt under a held press.
- The earlier suites, unchanged and passing: `t_p1` 14, `t_p2` 19, `t_p3` 31 (two checks ported: the menu's heat map
  of the view is `bhRangeHeat(true)`, the range toggle is in the transport), `t_ln` 33 (its "blocks lit, others dim"
  check samples two times relative to now and failed twice in about ten runs, on this page and passing on reruns of
  the same page - a time-of-run dependence of the test, not looked into further), `t_tl_rx2` 15. `t_ln_rx` 8 of 9 on
  the receiver with tl-rx d9ae4a36 merged: the lanes answer gave D0's three 40-s retunes as ONE merged block (track 0,
  mhz null, k 4) over a view of ~0.4 s a column - a receiver fault of d9ae4a36 (a retune's short overlap chained into
  one block), fixed in tl-rx a97ff952: with tl-rx 0f9ef4e0 merged (8357a520, a clean TEST build) `t_ln_rx` 9 of 9
  (D0's blocks 100.1 / 100.3 / 100.1 with their tracks) and `t_map_rx` 24 of 24. `mut_ln`: 6 killed, "R-shown: an answer for another view kept" survived in the final run - it
  was killed only by the time-dependent "blocks lit, others dim" check above.
- The old suites: `t_rp_aud.py` ported into `t_map_rx` (the view's heat map with the audio on; its playing of a
  history replay's audio is gone - the audio in PAST is the clock's); `t_session.py` retired (it walked the VFO select,
  Now / End and a history replay in the graph - replaced by the lanes, the clock and stage 4; its surviving subjects,
  the Earlier lane and a deleted frequency, are `t_ln` / `t_ln_rx`'s); `t_aud_merge.py` retired for the page (its
  part 3 checked the audio lane's geometry beside the graph before the lanes, `bh-prevh` / `bh-ov`); its receiver
  parts are the receiver author's.
- Budgets with the map shown (`t_budget_map`: `t_budget_ln` with the map beside the maximised window, PAST, the
  playhead's bearing drawn): every scrub move, wheel step and ruler drag step without an answer in its interval within
  5 ms at 1600 x 1000 and 2560 x 1440, ratio 1 and 2 (scrub p95 1.2-1.8 ms, wheel p95 2.0-2.3, drag p95 1.0-1.3);
  the map's own draw (`mapDrawNow`, the past bearing included) median 0.5-0.7 ms, max 1.1 ms; it is drawn when the
  moment changes, not per pointer move.

Not tested: a real touch screen (the toggle by emulated touch only); a real drag-and-drop from the desktop (a
`DragEvent` with a `DataTransfer` built in the page); an Android app's DoA log in the new flow (the replay engine's
reading of it is unchanged); a pick's heat map on a frequency several IDs share (the export has no ID filter: the line
says it is the frequency's); a range's heat map on an archived day.

### Lanes by decimator, a moments window: the receiver's fix round 1 (2026-12-15)

The review (tl-rev-rx) found nine things, each with its own reproduction; the reviewer's probe is kept as
`t_rev` (modes `hop`, `rbcollide`, `rbdamage`, `damage`). Outputs in the job's `ta/out_fix1_*.txt`, the
commit on line 1.
- **A1, rebuilt lanes lost in the same session** (`rb_write`): the rebuild wrote its runs with SQLite's ids,
  and the live writer's `INSERT OR REPLACE` with its own counter replaced them. `t_rev rbcollide`: before,
  after an hour more of recording 0 rebuilt runs were left and 20,637 watched seconds of the old part were in
  no run; now 283 of 283 are left, 0 seconds in no run, LANES of the old part ok with its blocks.
- **A2, a lane's Q / AT read an archive once per run** (`lane_histogram`, `lane_at`, `lane_rows_secs` /
  `_mins`): each track is read once per slab, within `LANE_READ_MAX`. The reviewer's hop store: Q L0 24 h /
  2000 rows 34.2 s -> 230 ms (cut at 12.6 MB), AT L0 whole span 30-33 s -> 208-217 ms; the 72 h and 168 h
  stores in the costs table. `t_lanes model`: Q rows and AT moments equal the model's (an AT tie now goes to
  the older second, as a track's: 4 ties differed before that).
- **A3, a rebuild over an unreadable archive** (`rb_step`, `rb_gap_add`, `rb_plan_gaps`, `lane_unknown`):
  `t_rev rbdamage` - the archive unreadable at the upgrade: "rebuilt (0 runs; a part not readable: tried again
  later)", and while unreadable LANES `ok` false with 120 of 120 act columns `--`, Q L0 flag 2, AT / NEXT /
  ATS L0 `ok` false (before: ok true, empty lanes drawn as silence, never retried). After a restart with the
  file readable: "rebuilding the part not readable before", 369 runs, 13,730 of 13,730 watched seconds in a
  run, LANES ok. The retry while running is by code only.
- **B4, I / X over an unreadable archive** (`id_at_x` `ok_out`): `t_rev damage` - ATS I / X and AT I / X
  `ok` false while the archive is unreadable, true when readable (before: ATS true).
- **B5, LANES `track` / `mhz` while recording is off** (`lanes_q`): `t_live` - 10 s after BRG_HIST:0 no lane
  has `track` / `mhz`; with the recording on again both lanes have them (0 -> track 3 100.1 MHz, 1 -> track 4
  99.8 MHz).
- **C6, overlapping blocks** (`lanes_q`'s block merge): `t_rev rbcollide` (a rebuilt trunk follower) -
  LANES at 180 / 2000 / 200 columns: 0 blocks overlapping another of their lane, the overlap one block with
  track 0. The first version merged every overlap, and `t_live` caught it: a live retune overlaps by a few
  seconds, so lane 0's three blocks (+100 / +300 / +100) became one block with track 0 (a 1 s clip still
  merged the +300 / +100 pair). An overlap under 10 s now ends the older block instead: `t_live` lane 0 three
  blocks, lane 1 its blocks with the re-added decimator's 1 s default-frequency block apart.
- **C7, a lane's NEXT read each run on its own** (`lane_next`): the hop store's NEXT L0 from the start 1,058
  ms / 6.3 MB -> 137 ms / 2.2 MB; `t_lanes model` asks NEXT 10 more times per lane under a 2 KB limit, asking
  again from `to` while cut: the model's run each time (16-21 cut answers on the way, never stuck).
- **C8, the lane audio queue** (`baud::lane_audio`, `read_main`): `t_laud` - with the reader held by one long
  lane question, 50 LANES of page 1, 50 of page 2, a BRG_AUD_Q and a GET queued: answered in the order GET,
  BRG_AUD_Q, page 1's newest, page 2's newest - 5 answers, not 102.
- **C9, `aud` over unreadable audio** (`lane_audio`'s `rc`): `t_laud` - the store locked by another
  connection past the reader's 2 s: the run's columns `--` (before: `00`, silence).
- **Also, the lane export with an unreadable archive**: `t_rev damage` - L0 over the archived span, L9 (no
  such decimator) and L0 an hour before the recording: 404 "no DoA rows" while readable (that scene has no
  DoA rows), 500 "read error: the archive ... could not be read now" while not, never 404.
- **Also, BRG_HIST_IDT of L against the truth** (`t_lanes model`): per ID and 30 s row the circular mean of
  the bearings given on the lane's seconds and their count - 960 rows over 2 lanes x 4 IDs, 0 off (rows newest
  first).
- **Also, a busy ADS-B scene after R5's packet fix** (`t_adsb_busy`): the real TalkerDoa gives a packet
  talker's history frame once a second whatever its packet rate (`PACKET_RECOMPUTE_MS`): 300 aircraft x 4
  packets/s and 500 x 6 -> 1.00 frame a talker a second, `update()` 3-5 ms a second. `MAX_TALKERS` (500)
  bounds the IDs a second. The history at 500 IDs with a point every second, 10 min: 30,000 points a minute,
  idp 44 kB a minute (91 B an ID-minute, bearings moving with 1-2 deg of noise), the worker 1.3 ms a second
  (take, retire, writes every 5 s), the worst second 28 ms, 0 dropped. That is under the IDs section's caps
  (nothing given up below ~1,700 IDs every second; points held ~67 x N = 33,500 of 120,000): they hold. The
  directory grows by the distinct aircraft, as in that section's 3,000-a-day table.
- **Regression**: `t_lanes model 2 4` 35 / 35 (all forms off 0, IDT and the NEXT re-ask included);
  the old forms (`run_rg.sh`, base 804a3c4a against the tip on copies of a seeded store): 1,110 of 1,110
  answered by both, 1,109 byte-identical once the I AT's added `"ok":true` is left out (checked true), the
  other `BRG_HIST_TRACKS`' random `ver`; then `lanes` on the old store and LANES over 30 days in 2 ms. The live
  end to end (`t_live`, 40 s stages, with the B5 checks): 21 / 21 on the final build.

### Lanes by decimator, a moments window: the receiver's fix round 2 (2026-12-15)

A second reviewer (tl-rev-rx2) tested round 1 against its own truth on a simulated clock (`t_w`, kept in the
job's `ta/t/` as a regression): the nine fixes held (interleaved upgrade 0 misplaced, lane Q rows 0 off, AT 200
of 200, NEXT 60 of 60). It found eight more; outputs in `ta/out_fix2_*.txt`, the commit on line 1.
- **B1, an open stretch answered as known and silent** (`rb_unknown_lo`): `t_w rbopen`, now asked after every
  step of the first rebuild and of the gap retry - steps 1-6: LANES `ok` false, Q L1 flag 2, AT L1 `ok` false
  (before, from step 4: `ok` true, lane 1 absent, Q no flag 2); after step 7 the block over the whole 2 h.
- **B2, the merge chained** (`lanes_q`): `t_w c6chain` - after the upgrade rebuild lane 0 is 5 blocks at 16,
  180 and 2000 columns: 461.5 / a minute of track 0 k 2 / 462.5 / a minute / 463.5 (before: one track-0 block
  over 90 min). `t_live` has the page author's live case (ADD_DECIMATOR, SET_DECIMATOR_FREQ within a second,
  then 40 s): lane 2's 2 s at the default frequency, then its +500 block with its track.
- **C1, NEXT's ok over a far gap** (`lane_next`): `t_w nextok` - NEXT L0 / L1 both ways with a gap hours away:
  `ok` true (before false). That a search through the gap still says false is by code only.
- **C2, the forced first slab of minute rows**: at most a day; the minutes before t0 are read with their slab
  (`t_w qcut 24 6`: "whole / 500 minutes (2 MiB)" now whole, not cut with a partial oldest row).
- **C3, `from` of a lane Q**: "RLF1" + from after the trailer; `t_w qcut`: present on every lane answer, the
  24 h cut at T0 + 43,200 with rows 0-999 whole and 1000-1999 empty. Older parsers read from the start and test
  the trailer with `>=` (both pages' `bhOnBinary`); the old forms carry no new bytes (regression below).
- **C4, `aud` with the audio store not opening**: `t_laud` - recording on, store not opened: all `--`; no
  audio store: absent.
- **C5, LANES starved by fetches**: `t_laud` - 8 GET fetches kept queued (each answer queues another): the
  LANES audio answered after 5 more fetches (4 + the one being read). Chosen over "answer with `aud` unknown
  after a wait": no timer, every answer complete, a lane read is cheap.
- **C6, doc and code**: the doc now says the newer block starts where the older ends (the divider at the old
  frequency's last second); a retry cut short by a stop resumes with `lanes: 1` (`t_w retryrun`: "restarted
  halfway through the retry: rb_on 1, lanes ready 1, retry 1", then done, gaps 0).
- **The gap retry WHILE running** (`rb_retry_tick`, `t_w retryrun`): files readable again - no retry at once
  (within RB_RETRY_MS of the last try), after RB_RETRY_MS the retry runs with `lanes: 1` and its part unknown
  at every step; then the stop and resume above.
- **Regressions at 0f9ef4e0**: `t_lanes model 2 4` 35 / 35; `t_rev` rbcollide (283 of 283 rebuilt runs kept,
  0 seconds in no run, 0 overlapping blocks), rbdamage, damage, hop 24 (Q / AT / NEXT costs as round 1);
  `t_w` rbinter (0 misplaced), attruth (200 of 200), gapgone (as the reviewer's); `t_live` 22 / 22 (with the
  B2 live case); the old forms (`run_rg.sh`, base 804a3c4a against the tip): 1,110 of 1,110 answered, 1,109
  byte-identical with I-AT's `"ok":true` left out, the other `BRG_HIST_TRACKS`' random `ver`.

### The window as a timeline, round 2: IDs as sub-lanes - the page (2026-12-15)

Built on `tl-lanes-s2` (L5 of the work order), with the receiver's `tl-rx` merged in twice: at d9ae4a36 and at its final tip 953947c3. Tests in headless Chromium with real mouse, key and touch input. Outputs are in the job's `te/`.

| Suite | Where it ran | Result |
|---|---|---|
| `t_ids.py` (new) | strict fake of the lanes' IDs (`fake_lnid.js` on the lanes' fakes) | 34 / 34 |
| `t_ln` | fake | 33 / 33 on the last page |
| `t_p1` / `t_p2` / `t_p3` | fake | 14 / 14, 19 / 19, 31 / 31 (page of 3af8990c) |
| `t_ids_rx.py` (new; real TEST receiver) | receiver built from d9ae4a36 | 12 / 14; one more run on the 953947c3 build |

What `t_ids.py` covers:
- the L subject's span forms (no 0:0 probe, nothing over `span_max`);
- the busiest first;
- R-shown across lanes;
- no ID question per pointer move;
- "N more" and the list (search, rows, keyboard focus);
- the pick by its X handle: window-wide, IDW, "Heard on", the follow on next heard, the chip's x;
- a pick restored from `kraken_bh`, and one let go when IDW says it is gone;
- AT / ATS `ok:false` said as not known;
- the fallback without the lanes' wire (I handle).

How `t_ids_rx.py` runs: the fake heimdall plays the two-channel P25 nav scene with the real p25 plugin (1201 / 1202 on 460.075 = D0 and 460.125 = D1) for 110 s. The store is then seeded with `seed_ids.py` (trunk on 461.0125 MHz, adsb, ism, sparse, p25 on 100.3) and the receiver is restarted.

On the d9ae4a36 build these passed:
- the sub-lanes and chips in LIVE;
- the pick by a real press;
- IDW on 2 live and 6 trunk channels;
- "Heard on";
- its bearing within 4 deg of the truth at each found moment and while playing;
- previous heard into a seeded frequency (the Earlier lane);
- the restore after a reload;
- the x;
- sparse, 2 days back.

The two failures:
- **The lane follow.** That build's LANES merged a whole run into one track-0 block after a sub-second retune at its start: D0 (-5, 112) track 0, k 2. The receiver's a97ff952 changed this. On 953947c3 the same scenario answers, over T0-10..T0+100: D0 [(-8,-5) 100 MHz, (-5,-3) 459.8, (-3,100) track 3 460.075]; D1 [(-3,-1) 459.8, (-1,100) track 4 460.125]. Where no block names a picked ID's track, the page says so and selects no lane (no lane is guessed).
- **The adsb check.** It was the test's own bug; the page said "300 of 463 listed".

Screenshots were looked at for:
- the sub-lanes, chips, a pick (PAST), "N more" and the fallback;
- at 1366 x 768, 1600 x 1000 and 2560 x 1440, small and maximised, and on the phone (390 x 844);
- on the real receiver.

They showed one fault, now fixed: after a press or a tap, the focused row's tooltip covered the list's head and search. The list now focuses a row only when opened from the keyboard.

Not run here (left to the merge of the page branches): the budgets with 4 lanes and 6 sub-lanes (`t_budget_ids.py`), the IDs' mutants (`mut_ids.py`, 10), the final one-at-a-time runs, and ports of the old `idb/` suites. The old e2e suites `t_ids_session` / `t_live_page` / `t_live_x` were written for the select, tab and every-frequency view that are gone; their subjects are in `t_ids_rx.py`. Also not tested: a real receiver without the lanes' wire (fake only).

### Lanes by decimator, a moments window: the receiver's fix round 3 (2026-12-15)

A third review (`tx/t_x_add.cpp`, kept in the job's `ta/t/` as a regression) found round 2's merge exact. It
found seven edge points. Outputs are in `ta/out_fix3_*.txt`, with the commit on line 1.
- **B1, NEXT `ok` true for a run reaching a span whose lanes are not known** (`lane_next`). `t_x nextedge`
  is a 4 h store with gap [T0-17, T0+7183) and VFO 1 recording throughout. NEXT L1 backwards from T0+7213,
  from T0+7188 and from T0+7183, and forwards from T0+10770 and from T0+10799 with lanes unknown from
  T0+3 h, all now say `ok` false. Before, the first four said `ok` true: the run found starts at T0+7178,
  inside the gap, not at T0+7184.
- **B2, known and silent right after a rebuild's last data step** (`lane_unknown*`). `RETRY_STEPS=1 t_x
  nextedge` is the reviewer's b1last, asked after every step of the retry:
  - step 1: unknown;
  - step 2 (rb_at = rb_hi, 9 stretches still open): unknown, LANES `ok` false, Q L1 flag 2, AT L1 `ok`
    false. Before: `ok` true, lane 1 absent, flags 0;
  - step 3 (closed): the lanes, Q flags 1, 120 rows.
- **C3, a cut minute-row Q's `from` half a minute early** (`lane_rows_mins`). `t_x from` covers 27 cases:
  second and minute rows, at seconds 0 / 13 / 29 / 41 of a minute, with 7 to 1999 rows. In every case the
  rows wholly newer than `from` equal the uncut answer's. Before, row 399 of 500 had 190 against 255, and
  row 799 of 1000 had 120 against 255. Uncut answers and the second rows are unchanged.
- **C4, a retry's hull over live hours** (`rb_gaps_load`, `rb_plan_gaps`). `t_x hull` has 6 h live, with
  gaps [T0, T0+30 min) and [T0+5 h, T0+5.5 h) lying over live runs:
  - no retry is planned (both gaps end at their first live run, so nothing is left of them);
  - LANES over a live half hour: `ok` true, lane 0 at 15 blocks (8 of them track 0) before and after;
  - 0 src-1 runs, 0 overlapping.
  Before: 180 of 180 `--` during the retry, then 515 src-1 runs over the src-0 runs, and lane 0 at 12
  blocks, all track 0.
- **C5, a retry that never succeeds** (`rb_retry_tick`). `t_x never` shows 2 h running: 3 retries (at 10,
  30 and 70 min), 9 steps, and 2 stdout lines (the first failure). Before: 12 retries and 24 lines.
- **C6**: `NATIVE_APP_API.md` 5.5 documents the RLF1 + `from` bytes and trailer flag 16.
- **C7, `aud` with the recording off and a store that could not be opened**. `t_laud` now gives all `--`
  (before: absent). With the recording on it was already `--`; with no audio store at all, `aud` stays
  absent.
- **Regressions at b31b10e8**:
  - `t_lanes model 2 4`: 35 / 35;
  - `t_rev` rbcollide: 283 rebuilt runs, 0 seconds in no run, 0 overlapping blocks;
  - `t_rev` rbdamage and damage: as round 2;
  - `t_rev` hop 24: Q 230 ms, AT 205-210 ms, NEXT 132 ms;
  - `t_w`: rbopen (steps 1-6 unknown in the rebuild and in the retry), c6chain (5 blocks), nextok
    (`ok` true), rbinter (0 misplaced), attruth (200 of 200), gapgone, retryrun, qcut 24;
  - `t_laud`: C8, C9, C5, C4;
  - `t_live`: the same 21 checks pass as in round 2;
  - the old forms (`run_rg.sh`, base 804a3c4a against the tip): 1,110 of 1,110 answered, and 1,109
    byte-identical with I-AT's `"ok":true` left out; the other is `BRG_HIST_TRACKS`' random `ver`.
- By code only:
  - the back-off's reset when the archive files change (names, readable / missing, sizes);
  - a gap only partly over live runs, which keeps its part before the first live run;
  - the next gap starting at the next turn after one succeeds.

### The window as a timeline, round 2: the merge of the IDs and the map (2026-12-15)

`tl-merge`: `tl-ids-s3` 250187f3 + `tl-map-s4` 7879d81d, then `tl-rx` (round 2's docs, then round 3: 60ddb574).
What was resolved how: "The parts merged" above. The authors' suites were copied and run one at a time with the
copies' paths, ports (295xx), test exe (`kdtl_g`) and commit moved; a check whose control is gone was ported, never
deleted.

Fake receiver (headless Chromium, real input), at d1df897b unless said:
- the map author's: `t_p1` 14 / 14, `t_p2` 19 / 19, `t_p3` 31 / 31, `t_ln` 33 / 33, `t_map` 23 / 23, `t_rng` 23 / 23,
  `t_file` 19 / 19 (its old-page check on 00a14c61; `rx_drive.sqlite` from `t_map_rx`);
- the IDs author's `t_ids` 34 / 34; the merge's own `t_from` 8 / 8 (wire point 21), `t_nok` 9 / 9 (NEXT `ok`
  false; the lanes of a view brought to now; no over-asking on a live 24 h view - 4 of 7 on the page before),
  `s_tr` 50 / 50 (the transport at 1366 x 768 small, 1600 x 1000 small and maximised, 2560 x 1440 maximised and the
  phone, with a pick, a range and the filter on: one line where it was one, nothing cut, nothing overlapping),
  `s_lay` 15 / 15 (low, phone and maximised with sub-lanes, a range and the map in PAST);
- mutants at 7a6f8187: `mut_map` + `mut_map_more` 10 / 10 killed; `mut_ln` 4 / 4 (after the port below);
  `mut_ids` 6 / 10 - the four that survive (a lane probed with the 0:0 form, a lane asked over span_max, an ID
  question per pointer move, the pick not its X handle) survive on the IDs author's own page 250187f3 as well:
  gaps of `t_ids`, not of the merge (the first is an equivalent mutant: no caller wants a lane's probe);
- budgets at 7a6f8187 (`t_budget_ln`, `t_budget_map`, `t_budget_ids` with 4 lanes, up to 9 sub-lanes and a pick):
  every scrub / wheel / ruler-drag p95 under 5 ms (at most 3.5 ms).

Ports: `t_p3`'s R-live check (`bhHolds` is gone: no tag, nothing held, no moment marks, the plot not fed);
`t_budget_ln` / `t_budget_map` (the IDs select `bhIdSetMode` is gone: guarded); the IDs suites' setup (`bhFilesSet`
for the removed `bhSetMode`); `t_ln`'s lit / dim check (the brightest column over 4 min around each time - one
column could fall in the fake's silent 40 s of each 120: failed by the time of the run), its closed-D2 playhead (a
heard second; `.get` - a key left undefined is a FAIL, not a KeyError) and its R-shown check (read in the same task
as the release: 0.3 s later the page had asked again and mended a wrong answer, so the R-shown mutant survived);
`t_ids_rx`'s adsb check (polled until the list's head and the sub-lanes' note say the list's own "N of M listed",
and failed rather than skipped when 1090 is missing). `t_ln` passed 5 runs of 5 after the ports.

The real TEST receiver (`kdtl_g` of the tip's C++, fake heimdall): `t_map_rx` 24 / 24, `t_ln_rx` 9 / 9,
`t_tl_rx2 ats` 15 / 15 (each at 7a6f8187 and again at d1df897b with 60ddb574's receiver); `t_ids_rx` 14 / 15 -
first its next heard (the lane follow at a moment near now: the `bhLnStale` fix above), with the fix its playing
with the pick (left open above).

Not run: the older suites (`idb/`, `t_rc`, `t_walk*`, `t_sparse`, `t_trunk`, `t_compat*`), a receiver of 804a3c4a,
the bearing audio's suites (its branch is not merged here).


### The window as a timeline: the audio merged, the transport's fit, the open defects (2026-12-15)

`tl-fin`: `tl-audio-s5` ab8319a2 merged into `tl-merge-s6` 6397ec08, then the one fit, the range bar's place and the
defects F1-F7 ("The audio merged; the transport's fit" above). The suites were copied and run one at a time with the
copies' paths, ports (295xx), test exe (`kdtl_h`, a clean test build of the tip's C++ - it holds 60ddb574; no C++
changed) and commit moved; a check whose control is gone was ported, never deleted.

Fake receiver (headless Chromium, real input), at 276b567d: `t_p1` 14 / 14, `t_p2` 19 / 19, `t_p3` 31 / 31, `t_ln`
33 / 33 (two fallback checks ported to the earlier frequencies' own lanes), `t_map` 23 / 23, `t_rng` 23 / 23, `t_file`
19 / 19, `t_ids` 34 / 34, `t_from` 8 / 8, `t_nok` 9 / 9, `s_tr` 50 / 50, `s_lay` 15 / 15; the new ones: `s_fit` 90 /
90 (the transport and the range bar with the pick, the filter, two ranges, the range toggle and the audio on - 1024 x
700, 1280 x 720, 1366 x 768 small and maximised, 1600 x 1000 and 2560 x 1440 small and maximised, the phone: no
overlap, nothing cut, at most two lines, Tab reaches all 15 controls, the bar off the caption and the strip),
`t_play_pick` 5 / 5 (F1; 3 / 5 before: the moment stayed at the follow's second), `t_follow_fb` 9 / 9 (F2 on the
fallback and the wire's overlapping Earlier blocks; 1 / 9 before), `t_ids_s3` 6 / 6 (F3), `t_flt_ids` 3 / 3 (F4),
`t_pinch_fb` 6 / 6 (F5; 2 / 6 before), `t_retune_fb` 6 / 6 (F6; 1 / 6 before), the merge's smoke 5 / 5. Budgets:
`t_budget_ln` 24, `t_budget_map` 24, `t_budget_ids` 42 PASS (p95 <= 5 ms; the events with an answer in them are
the answer's own work, said). Mutants: `mut_map` (with `mut_map_more`) 10 / 10, `mut_ln` 4 / 4, `mut_ids` 4 / 4 (the
three survivors and the 0:0 form, which is not equivalent - F3).

Real TEST receiver (`kdtl_h`, fake heimdall), at 276b567d: `t_map_rx` 24 / 24 (the file's audio check ported: the
clock's recorded audio is off while a file is shown), `t_ln_rx` 9 / 9, `t_tl_rx2` 15 / 15, `t_ids_rx` 15 / 15 (after
`mk_nav.sh`; "playing with the pick" passes), `t_h3_rx` 5 / 5 - the wire's Earlier lane over 24 h of the seeded store:
1309 blocks, 4075 overlapping pairs of different tracks (so it does overlap: F2 holds there too), a follow selects by
track and the menu names it, the lobe's caption not "Live" in PAST, the filter's sub-lanes from `T<track>` IDQ. The
audio's: `c1` 45 / 45, `c2` (earlier, lanert, ids, replay - ported to one sound -, fault, lane, fit - ported to the one
fit -, budget) 33 / 35: its `ids` case stood in for the pick with `bhXOn` / `bhXW` alone, and `bhAudTrackAt` asks
`bhPickSubj` now - ported (the stand-in stands in for it too): `ids` 4 / 4 on its own run; `c2big` 5 / 5, `g1` 6 / 6, the delete 5 / 5, the unreadable store 3 / 3; its mutants 15 of 17 killed
(`pause`, `subj`, `a4` - now "a range's heat map plays its replay" -, `words` and `fit` - now `bhTrFit`'s steps -
ported to the merged code): `finnow` survived as in the author's own run and was killed on a second run (it fails
only part of the time); `wake` survived two runs - probably equivalent here: the page-wide `handleUserInteraction`
(FM audio on) makes the AudioContext in the same click, not proven.

### The window as a timeline: the page's fix round after its reviews (2026-12-15)

The fix order's F1-F5 (review B) and G1-G6 (the user's review), on `tl-fix` from `tl-fin-s7` (9ba074e1). Each fix has a
fake-receiver test that FAILS on 9ba074e1 and PASSES at the fix (headless Chromium, real input, the strict fake;
scripts in the job's scratch `tj/fx/`, results `tj/out/{before,after}_<test>.txt`):
- F1 the question storm over a span answered `ok:false` (`t_f1_nok.py`): before 3 / 9 (~40 ATS questions a second,
  "waiting" for good), after 9 / 9 (at most 2 moment questions in any second; "Not known" said; asked again after
  5-10 s).
- F2 / G3 previous / next from the playhead (`t_f2_nav.py`): before 2 / 13, after 13 / 13 (a VFO's runs with holes from
  LIVE and from PAST, N previous then N next in reverse, a pick of 1203 in a 1 h view).
- F3 Mark on the clock (`t_f3_mark.py`): before 0 (no `#bh-mark`: the script stops), after 17 / 17 (the target as the
  rule says while playing and paused, add / take out, a hand-made range untouched, a run without a row refused and
  said, M with the focus in the window, audio on and off, LIVE disabled, at most 12 run questions in the session).
- G1 the playhead's moment across a reconnect (`t_g1_stale.py`): before 3 / 7, after 7 / 7.
- G2 a file's speeds, no audio controls, row keys (`t_g2_file.py`): before 4 / 9, after 9 / 9.
- G4 the page's words (`t_g4_words.py`): before 3 / 9, after 9 / 9.
- G5 (`t_g5.py`, the lanes world: before it stops at the hidden IDs button with 3 failures before it; after 8 / 8;
  `t_g5b.py`, the IDs world: before 1 / 4 - 212 chips of IDs not heard at the playhead at 24 h -, after 4 / 4).
- F4 (3), (4), (5), (7) (`t_f4.py`): before 1 / 6, after 6 / 6.
Suites run again at the fixes (the page's snapshot at each commit, `tj/out/<tag>_summary.txt`): `t_p2` 19 / 19, `t_p3`
31 / 31, `t_ln` 33 / 33, `t_ids` 34 / 34, `t_rng` 23 / 23, `t_file` 19 / 19, `s_fit` 90 / 90 (the transport's fit with
Mark: an icon of the audio group, no step changed), `s_tr` 50 / 50, `t_nok` 9 / 9, `t_from` 8 / 8, `t_play_pick` 5 / 5,
`t_follow_fb` 9 / 9. Ported (a control that moved, no check deleted): `t_nok` (next at the newest run no longer jumps to
LIVE: the words), `t_file` (the file's speeds: 5x for 4x), `t_rng` (the range toggle goes off after one range).
NOT done in this round (left for the next worker): F4 (2) the histogram's redraw during gestures; the question sent
twice after a restart / reload; F5 - every suite on clean test builds of the tip's C++ and of 804a3c4a, the real
receiver's suites, the audio suites c1 / c2 / c2big / g1 / del / unread, the tester's `ti/e2e` ports, and the real
receiver runs of F4 (`t_follow.py old`, `t_pinch.py`, `dbg_retune.py`) and of F3's principle 11 (by construction only:
the clock's moment is the playhead's own second); G6.


### The window as a timeline, the last round: the whole verified (2026-12-15)

L1 (the page; tests on the strict fake receiver): **a** one question twice after a start / reload / reconnect -
`bhReconcile` re-asked the histogram while its first question was out, and `bhIdViewMoved` re-wanted the IDs' list
and traces while out: a question out now carries its key, a want of the same key waits for its answer (`t_l1a_dup.py`
5/7 before, 7/7 after); the same question again after 5 s is the live view's refresh, by design. **b** a histogram
answer's image during a gesture: built in a task of its own at most every 300 ms, the image before drawn meanwhile, at
once after the gesture (`t_l1b_img.py` 7/29 before, 29/29 after; steps with an answer at 2560 x 1440 x 2: drag max 48.9
-> 4.4 ms). The orchestrator's acceptance on live P25 / ADS-B found two more and L2 one (each fixed with its test):
retune labels naming a frequency left a moment later (`t_m1_retlab.py` 5/14 -> 14/14), a press on the picked ID's own
sub-lane letting the pick go (`t_m2_subpick.py`, real mouse, 7/8 -> 8/8), the "Earlier" heading written across the
sub-lanes' "2 more" on the old receiver (`t_m3_grp.py` 10/13 -> 13/13; the old receiver's picture again: clear).

L2 - every suite, each output headed by its commit; fake = the strict fake receiver; tip = a clean TEST build of
the tip's C++ (kdtl_k); old = a clean build of 804a3c4a (kdtl_k804) serving the tip's page:

| Suite | Receiver | Page | Result |
|---|---|---|---|
| t_p1 / t_p2 / t_p3 / t_ln / t_rng / t_ids / t_flt_ids / t_retune_fb / t_from / t_nok | fake | 61cf6a89 | 14, 19, 31, 33, 23, 34, 3, 6, 8, 9 - all passed |
| s_tr / s_lay / s_fit / t_ids_s3 / t_play_pick / t_follow_fb / t_pinch_fb / smoke | fake | 61cf6a89 | 50, 15, 90, 6, 5, 9, 6, 5 - all passed (smoke: one check ported) |
| t_map / t_file | fake | c4cb7e8e | 23/23, 19/19 (t_map: one check's words ported; t_file: its old page restored to scratch) |
| t_ln / t_p3 / t_ids / t_retune_fb / t_flt_ids / t_ids_s3 / t_follow_fb | fake | 0e3f6f8b-c4cb7e8e | all passed |
| the fix rounds' tests (t_f1..t_g5b, 9) + t_l1a_dup, t_l1b_img, t_m1..m3 | fake | 61cf6a89 / c4cb7e8e | all passed |
| the reviewers' rb_smoke / rb_t1 / rb_t2 / rb_t3 | fake | 61cf6a89 | no error, no wrong state |
| budgets t_budget_ln / _ids / _map, rb_budget (+ L1 b's image accounting) | fake | 61cf6a89 | every step within 5 ms; steps with an answer max 4.5 ms (2560 x 1440 x 2) |
| mutants mut_map (+more) 20, mut_ids_s3 4, mut_ln 4 | fake | 61cf6a89 / c4cb7e8e | all killed (mut_ln's R-shown ported: a comment moved its text) |
| t_map_rx 24, t_ln_rx 9, t_h3_rx 5 | tip | 61cf6a89 | all passed |
| t_tl_rx2 (ats) 15 | tip | 61cf6a89, c4cb7e8e x2 | 14/15 each: previous heard inside the seed's ONE stretch says "Nothing earlier" - 03f5d483's rule; the check ported |
| t_ids_rx 15 | tip | c4cb7e8e | 13/15, then 14/15 after the sparse check's port (the cu8 fake heimdall restored to scratch); see below |
| c1 45, c2 35, c2big 5, g1 6, del 5, unread | tip | 61cf6a89 / worktree | 44/45 (recon max 23.1 ms vs 20; again twice: 5/5, 5/5), 35, 5, 6, 5, 3 |
| ti/e2e t1 (1600 / 1366 / phone), t2_rc, t2_sparse, t2_goto, t2_trunk, t_follow, t_pinch, t1_del | tip | 61cf6a89 / c4cb7e8e | t2_rc 10/10 and t2_goto 7/7 after their ports, t2_sparse 13/13, t_follow 2/2, t_pinch 3/3; the rest below |
| ti/e2e t1 clock (3 sizes), lanes, ids, map,rc, t1_bh, t_follow, t_pinch, t1_misc, t1_swap | old | 61cf6a89 / c4cb7e8e | 19x3, 14/14, 8/8, 10/10, 7/7, 3/3, 3/3, 4/5, 6/6 |
| Group 5: the voice rule (100 ms for 60 s, two keyed transmitters 1 s and 4 s apart) and Mark, real input | tip | c4cb7e8e | voice rule: 0 of 928 / 976 shown bearings the other's; Mark: 6 of 6 with 4 s gaps |

Ports (a control or rule that moved; no check deleted): t1's Earlier lane / group (an older receiver: one lane a
frequency, E<track>), t1's "position: now" (804a3c4a's AT answers carry lat / lon), t1's phone range (the range toggle:
a touch has no Shift), t1's previous heard under the filter (an earlier session's live retune makes a newer 154.63
run), t_follow's Earlier group, t2_rc's "twice" (within 4 s; the live view's 5 s refresh), t2_goto's future (LIVE, G5),
t2_trunk's reload (the pick and the view kept; the clock is not remembered: LIVE), t_tl_rx2's and t_ids_rx's previous
heard (03f5d483: from the playhead, a stretch at the playhead skipped), t_map's "could not read" words, smoke's Mark,
mut_ln's R-shown text. The receiver's PATH gets /usr/bin first (the playback generator's python).

Not passed, and why: the voice rule's raw check flagged 8 / 4 samples - each one the audio tap's tone not the
playhead's own second (a misread at a key edge: 19 / 7 such windows); with the tone equal to the playhead's second,
none. Mark with 1 s between the transmitters marks the whole 7 min (the receiver's audio run joins gaps under its hang
and 1 s - by design). t1_misc's refusal race was not reached (the page had selected D0 again). t1's ids / chips on
the tip pass only with IDVIA=filter and a fresh store (the seed ages out of "an hour back"); t1_del's Earlier at stage
b is the old receiver's premise (on the lanes wire D0's lane holds that stretch); t2_trunk's "one question each"
counts two different trace questions (the receiver's 64 before the list, the pick's own after it) - no identical
question twice. t_ids_rx: next heard landed on a moment of 460.125 newer than the lanes' answer and the lane followed
only after the next lanes answer: the follow pending over 3 s (twice, the same presses; `bhLnFollowTrack` waits for
lanes covering the moment, asked by the 5 s tick when the view's lanes are stale). Fixed in the close-out: a follow
stored for a moment the answer does not reach asks the lanes at once (`bhLnWant`, debounced 350 ms; once per follow) -
`t_m4_follow.py` 3/5 before, 5/5 after. On the tip (ec64b382): t_ids_rx 15/15 on the real build (every next-heard
press with no follow left pending); the fake's t_ln 33/33, t_ids 34/34, t_follow_fb 9/9, t_play_pick 5/5, t_file
19/19; the tester's ids (filter) at 1366 x 768 and on the phone on a fresh store 8/8 each, its lanes alone on a fresh
store 14/14 each. The ids and lanes run in one session fail the lanes' "Frequencies lists 154.6300": the
ids group leaves the frequency filter on 154.43 (its seeded p25 track), and the lanes group starts under it - the
test's order, not the page.

### A segmented time axis, heard runs, the lanes' bearings (2026-12-15)

The timeline's "hide silence": the page asks a subject's heard runs, lays segments out in pixels and asks each
columnar form ONCE with the segment list in place of `t0:t1`. Receiver only (branch `tl-axis`, from 29a372d0); the page
is a separate worker's. The page's full wire contract, with examples, special values, caps and what a page must never
assume, was handed to it as `TL_AXIS_WIRE.md`; the essentials:

- Status `"axis":1` (store ready): every form below. An older receiver drops them unanswered (its parsing fails).
- **`BRG_HIST_RUNS:<req>:<subject>:<t0>:<t1>:<gap 1..86400>:<max 1..400>`** (VFO, `T`, `L`, `I`, `X`; t0 / t1 with an
  optional fraction, floored; at most 400 days, else `brg_hist_ids_err`; kind 10, the subject's slot) ->
  `{"brg_hist_runs":{req, h, vfo, track, t0, t1, gap, gap_used, res, n, total, runs:[[a, b, n]..], unk:[[a, b]..], ok,
  cut[, cut_cap], arch, ms}}`. "Heard" as `BRG_HIST_NEXT` (VFO / T: `nf > 0`; L: such seconds inside the lane's runs;
  I / X: a point). Runs oldest first, `b` = last heard second + 1, joined at `gap`; more than `max`: joined across the
  shortest silences (`gap_used`). Reading: the heard minutes newest first within `RUNS_MIN_MAX` (2 MiB; a lane day-slab
  by day-slab, a slab not read whole dropped), then the seconds of the minutes not heard throughout within
  `RUNS_SEC_MAX` (2.5 MiB) and only if there are at most `RUNS_PART_MAX` (1500) of them - else, or cut, `res` 60
  (whole minutes; a lane: its runs' seconds of those minutes). `unk`: the unread part (`cut`, `[t0, known)`), unreadable
  archives, lanes not rebuilt.
- **The segment list**: `S<a>_<b>_<n>,..` in place of `<t0>`, `S` in place of `<t1>` - 1..256 segments `[a, b)` (12
  digits at most, integers), `n` 1-4 digits, in order, not overlapping (touching allowed), the form's rows / cols field
  = the sum of `n` (<= 2000), the question <= 64 KiB; parsed character by character, bounded before anything is kept.
  Forms: `BRG_HIST_Q:<req>:<subject>:S..:S:<rows>[:<frame>]` (VFO, T, L, I, X), `BRG_HIST_IDT:<req>:<subject>:S..:S:
  <rows>:<frame>:<max>[:<handles>]`, `BRG_HIST_LANES:<req>:S..:S:<cols>[:P<frame>[.<vfo>]]`. Same kind and slot as the
  uniform form (one replaces the other).
- Each segment is answered by the UNIFORM code of `[a, b)` with `n` rows, newest segment first, within ONE read bound
  for the question (`rd_cap_`: `rd_begin` takes the least of its limit and what is left; `rd_total_` counts every
  reading): the form's own per-question bound (ID / X `ID_READ_MAX`, a lane's Q `LANE_READ_MAX`, LANES' activity
  `ACT_READ_MAX`; a VFO / track Q none). A segment past it is not answered. A segment finer than the second
  (`n > b - a`) is answered with `b - a` rows and its rows repeated (row i shows second `floor((2i+1)(b-a)/(2n))`:
  `seg_expand` / `seg_expand_cols`), never interpolated - the uniform forms keep their one-row-a-second stripes.
- Q / IDT answer: binary type 12 **sub 5**: `u32 12, 5, req, form (1 Q | 3 IDT), segments, rows, flags (1: a segment
  not answered), 0`, then per segment `f64 a, f64 b, u32 n, u32 len` + the uniform answer's bytes (len 0: not answered).
- LANES segmented: the hull's lanes and time-based blocks (the narrow-block merge uses the column width of the
  segment a block starts in); `"seg":[[a, b, n, from]..]` (each segment's `from` as the uniform answer's), the top
  `from` the block cap's; `act` / `aud` / `pk` the segments' columns concatenated. Audio: one `baud::lane_audio` job per
  segment (key: the page's serial with the segment's index and bit 63), joined when the last is in; a per-page
  generation (`lane_gen_bump` / `lane_gen_now`, bumped by every LANES question) drops a joined answer a newer LANES
  question made stale.
- **`P<frame>[.<vfo>]`** (uniform or segmented; without it the answer is byte-identical): `"pkf"` (and `"pkl"`), per
  lane (and `earlier`; with `.<vfo>` that lane only) `"pk"`: 3 hex digits a column = the bin (whole degrees 0..359) of
  the largest value of the lane's `BRG_HIST_Q` row in that frame (column i = row n-1-i; the histogram's cells taken
  before the log scale through `capq_`; ties the lowest bin), `---` = nothing heard / not known (act `--`, before the
  histogram's `from`, the bound spent). Lane by lane, each over the segments as its own segmented Q - within ONE bound
  for the question's lanes together since the review (`PK_READ_MAX`, below; before: each lane its own
  `LANE_READ_MAX`).
- The archives, for a segmented question (and LANES with `P`): `ArchMemoOn` keeps for the question the store's file
  list (`store_files_q`), the blocks' bytes (48 MiB) and the last 8 blocks decoded (by decoder: the
  seconds with / without lobes, the minutes by the frames decoded) - every other reading as before (a file opened for
  the call only; the files opened: one bounded set a question since the review, `QFiles`, below). Two readings that
  use only a second's integer columns decode the archives' seconds without their
  lobes (`arch::decode_secs_head`: the lobes' predictor and exact length checked as `get_matrix` checks them - the same
  blocks accepted or refused): the histogram's north vote over an archived span, and `sec_mask` (NEXT, ACT, RUNS, the
  lanes' activity). Their answers are unchanged (the old forms' comparison below); they are faster.

Costs (the probe at -O2 on a 30-day store of 4 decimators - a call every 3-10 min, a coin-flip second, a call an hour, a
decimator retuned every 30 min -, archived daily; best of 3; load 4-6; `uc/out_r1_cost.txt`, `uc/out_r2_cost.txt`):

| Question | 1 h | 24 h | 30 d |
|---|---|---|---|
| RUNS (T, L, I, X; gap 1 / 30) worst | 4 ms | 55 ms | 69.6 ms |
| Q uniform 2000 rows (T / L) | 5-11 ms | 18-108 ms | 55-81 ms |
| Q 16 segments, 2000 rows | 6-12 ms | 24-87 ms | 81-99 ms |
| Q 256 segments, 1792 rows | 29-39 ms (I / X 83-91) | 50-119 ms | 97-332 ms (T 289 / 332; L 97-138) |
| LANES 4 lanes x 2000 cols | 5 ms | 42 ms | 34 ms |
| LANES + pk (all lanes) | 24 ms | 152 ms (1000 cols: 15 ms) | 256 ms |
| LANES + pk of one lane (`.1`) | 10 ms | 96 ms (1000 cols: 6 ms) | 84 ms |
| LANES 16 segments + pk / + pk.1 | 49 / 34 ms | 197 / 141 ms | 299 / 101 ms |
| LANES 256 segments, no pk / + pk / + pk.1 | 149 / 211 / 156 ms | 105 / 159 / 126 ms | 180 / 571 / 274 ms |

R3's target (4 lanes x 2000 columns under 150 ms at 1 h, 24 h, 30 d) is met at 1 h only. pk is the lanes' histograms
themselves: at 24 h in 2000 columns (43 s each) every lane's seconds with their lobes are read (per-second rows, as its
Q) - in 1000 columns (the minute level) 15 ms; at 30 days 4 x 30 days of minute histograms (~65 ms a lane). What
does: ask pk for the selected lane only (`P<frame>.<vfo>`: 10 / 96 / 84 ms), or 24 h in at most 1440 columns (the
minute level). Before the memo the 256-segment forms cost up to 1.5 s (Q) / 2.9 s (LANES + pk): the per-segment
re-listing, re-opening and re-decoding (measured with a sampling profiler: decode_secs' lobes 62 %).

Tests (the probe `t_axis` builds the worktree's bearing_history.cpp, bearing_ids.cpp, bearing_archive.cpp against the
test build's objects; outputs in `/home/carl/.claude/jobs/c76725df/tmp/uc/`, each headed by its commit):

- `t_axis runs 1 4` (`out_r1_runs.txt`): 569 checks, 0 failed - 39 subjects (L0-4, tracks, VFOs, I, X p25) on the
  t_lanes scenario against a truth model: 351 RUNS answers equal the model to the second (random spans and gaps, max
  1 / 3 / 17), NEXT's forward walk agrees run for run, res 60 (RUNS_SEC_MAX 1) equal the model's minutes, cut by
  RUNS_MIN_MAX each equal from `known` on, an archive renamed away: ok false and its span in `unk`.
- `t_axis seg 1 3`, `seg 2 3` (`out_r2_seg.txt`): 64,632 and 99,304 checks, 0 failed - through `query()` (the parse
  included), segmented Q for 27 subjects x 5 frames (3,391 / 3,189 segments) and IDT (719 / 622) byte-equal to the
  uniform question of each segment (IDT's ms zeroed; finer than the second: to the uniform's seconds repeated, 1,194 /
  1,084 such segments), LANES' act and pk per segment (1,744 / 1,694 lane-segments), pk against the lane's Q at 3 zooms
  (each pk bin holds its row's largest byte, `---` only on an empty or unknown row; 49,666 / 85,084 columns), one
  lane's pk equal to the all-lanes pk, the one bound over segments (newest equal to its own question, the unanswered
  the oldest, flags 1, LANES cut), finer-than-the-second rows checked on their own (3 rows a second = the second's row),
  the parse's edges (256 segments, 257, 2001 rows, overlap, touching, 13 digits, fraction, sign, P5, P0.16, ...) and
  43,000 garbage / mangled questions (no crash). The same suite under ASan + UBSan (`seg 3 2`,
  `out_r2_san.txt`): 100,936 checks, 0 failed, no report.
- Over the wire (`uc/rg/newforms.py` on the test build, seeded trunk + sparse store): status axis 1; 728 segments of
  Q / IDT (VFO, T, L, I, X) byte-equal to their uniform questions, 100 LANES lane-segments (act / pk / aud - the audio
  columns per segment), RUNS for every subject kind, refusals; 1,232 checks, 0 failed.
- The old forms, byte for byte: (1) `uc/rg/run_rg.sh` - clean TEST builds of 29a372d0 and b23535f5 on identical
  copies of a seeded store (trunk + sparse), 1,326 answers (the earlier rounds' 1,110 plus LANES uniform at 8 spans x
  4 offsets, ACT / NEXT / ATS / AT / IDW and the L / X forms after the lanes' rebuild): all the same (the tracks
  list's `ver` is random at each start), 3 unanswered by both; the status' keys gain only `axis` (`uc/out_rg_cmp.txt`).
  (2) `t_dump` - the base's and the head's bearing_history.cpp on copies of the 30-day store archived daily (the
  archives' paths: the north vote, `sec_mask`, the memo-less readings), 1,398 questions (Q, ACT, IDT, NEXT, AT, ATS,
  IDQ, LANES; IDT's ms zeroed, JSON's ms removed): the two outputs identical, 113 MB each (`uc/out_dump.txt`).

#### The envelope joined, its segmented form, clang 14 (2026-12-15, R4)

- **The merge** of `tl-wave-s1` (257062c0: the bearing audio's envelope, `BRG_AUD_ENV`, `lane_env`) into `tl-axis`:
  the question kinds are 0 Q, 1 AT, 2 IDQ, 3 IDT, 4 IDW, 5 NEXT, 6 ACT, 7 LANES, 8 ATS, 9 BRG_AUD_ENV of a lane,
  10 RUNS (`Q_KINDS` 11); the page file is tl-wave's, unchanged.
- **`BRG_AUD_ENV` segmented**: `BRG_AUD_ENV:<req>:<track | L<vfo>>:S<a_ms>_<b_ms>_<n>,...:S:<cols>` - the segment
  list in the envelope's own unit, MILLISECONDS (1 - 16 digits, `b` <= 2^53, each segment at most 400 days, `n`
  1 - 2000, at most 256, `cols` the sum; `parse_env`). Each segment is the uniform question of it: a lane's pieces per
  segment (`lane_env_q`'s `part`, the same code as the uniform question's), a track's one piece per segment, then one
  reader job (`envelope_seg` -> `env_answer_seg`: `env_cols` - the uniform answer's column code, split out - per
  segment, the newest first, the segments' columns joined). The 240 dirty minutes a reader may make itself
  (`ENV_LIVE_MAX`) are counted over the whole question - the one place a segment can differ from its uniform question
  (an older one `--`, `sok` false, while a store is still being indexed). Answer: the uniform answer's head with
  `"seg":[[a, b, n]..]` in place of `t0` / `t1`, `res` and `sok` per segment, `ok` all of them. Same queue as the
  uniform form (one waiting a page; for a lane kind 9, slot `Q_LANE`). Status `brg_hist.audio.env` 2 (`1` before: the
  page tests `>= 1`, so it keeps working).
- **Apple clang 14**: `lane_heard`'s lambda captured the structured bindings `[tr, iv]` of its loop (C++20 allows it;
  clang before 16 refuses it - 18 errors, present since 29a372d0); they are plain named variables now.
  `clang++` 14.0.0 (Ubuntu) `-std=c++20 -fsyntax-only` with the Makefile's include paths over every
  `kraken_doa_v2/src` / `include` file changed since 804a3c4a (bearing_archive, bearing_audio, bearing_history,
  control_handler, websocket_server, rdf_mapper, talker_doa and their headers): no error in any of them except one in
  control_handler.cpp that is not this branch's: `geo::Json` (geo_address.hpp, unchanged since it was written) holds a
  `std::vector<std::pair<std::string, Json>>` of itself, which clang 14 with libstdc++ 12 refuses (`std::pair` of an
  incomplete type, at `AI_ASK`'s `geo::Json j;` from 2026-10-18) - libstdc++'s check, not the language's; Apple's libc++
  is not this libstdc++ (not checked here: no macOS SDK). No header was missing. One warning: config.hpp:143 (an
  integer constant to float).

Tests (outputs in `uc/`, the TEST builds kdtl_x = fbde530a, kdtl_x804 = 257062c0; the keyed FM scene of the waveform
worker - ub/w's fake heimdall `fb.py`, two transmitters keyed with three known deviations - on the receiver's test
ports; 6 minutes recorded on 2 VFOs, then 20 days of audio without levels (one chunk a minute, `env` NULL: an older
store's format, 28,800 dirty minutes) put into the stopped receiver's store with its lane runs, `uc/e2e/inj.py`):

- Right after the restart, while those minutes were indexed (`out_r4_dash.txt`): the uniform question of the oldest
  day (600 columns) had 99 `01` (the 240 minutes made on the spot) and 501 `--`, `ok` false; the one-segment question
  equal to it (lvl, res, ok); with a 6 h segment after it, the newer segment equal to its own uniform question and the
  older all `--` (the bound went to the newer) - for the track and for `L0`; 21 checks, 0 failed.
- Once indexed (12 s), 100 random segmented questions (track 1, track 2, `L0`, `L1`: fine segments under a second a
  column, coarse touching ones, across the old block and the recording, 256 segments) - 5,707 segments, each one's
  `lvl` slice, `res` and `sok` equal to its uniform question; the columns compared held 61,209 `00`, 25,868 `01` and
  7,700 levels; 256-segment answers in 4 - 10 ms on the receiver (`out_r4_env.txt`, `out_r4_env2.txt`).
- The segmented `BRG_HIST_LANES`' audio columns with recorded audio (the R2 test had none): 126 lane-segments, `act`,
  `pk` and `aud` each equal to the segment's uniform question; `aud` 2,751 columns with audio, 9,777 `00`.
- The parse (`out_r4_parse.txt`, 30 cases): 256 segments answered, 257 not; touching yes, overlapping / out of order /
  a trailing comma / the sum not `cols` / `n` 0, 2001 or 5 digits / 400 days + 1 ms / `b` 2^53 + 1 / 17 digits / a
  sign / a fraction / `t1` not `S` / garbage of 70 kB: no answer; `L16`: refused with the segmented head.
- The old forms, byte for byte, on the merged tip: (1) `uc/rg/run_rg.sh` with the base a build of 257062c0: 1,326
  answers the same, 3 unanswered by both, the status keys gain only `axis`; newforms 1,232 checks, 0 failed
  (`out_rg_r4.txt`). (2) The audio's old forms (`uc/e2e/aud_rg.py`: uniform `BRG_AUD_ENV` for tracks 1 - 3 and lanes
  0, 1, 5 at 8 zooms, `BRG_AUD_Q`, uniform `BRG_HIST_LANES` with `aud`, two refusals, 10 malformed) on static copies of
  the e2e store, 257062c0 against fbde530a: 72 answers the same (`final`, the receiver's clock, and `ms` taken out), the
  10 malformed unanswered by both (`out_r4_audrg.txt`). The status' `audio.env` is 2 (was 1).

The lanes' bearings at 1000 columns (task R4.3; the probe at -O2 on a fresh 30-day store of 4 decimators archived
daily, best of 3, load ~6, `out_r4_cost.txt`): 24 h - no pk 3.2 ms, every lane's pk 17.4 ms, one lane's 6.0 ms; 30 days
- 45 ms, 271 ms, 98 ms. At 30 days the lane's own `BRG_HIST_Q` is cut by `LANE_READ_MAX` on this store (its trailer
flag 16, its `from` ~20.5 days back, at 1000 and at 2000 rows alike - the uniform form, unchanged), so the pk of the
oldest third is `---` and the answer says `cut:true`.

#### The receiver's review fixes (2026-12-15, branch `tl-rxfix-a` from cbf2ff49)

An independent review of the segmented axis, RUNS and the lanes' bearings proved five defects; each fix has a test
that fails before and passes after (the reviewer's probes `uf/p.cpp` copied to `uc/t/p.cpp`; `p_before` built from
cbf2ff49's bearing_history.cpp, `p_after` from the fix).

- **The segmented answer had no size bound** (57f490ff). `ids_traces` writes each asked handle
  that matches the track - up to 600 characters, with its ID text - into EVERY segment, so 64 handles of 600
  characters over 256 one-second segments gave a 14,833,696-byte container from a 44,573-byte question (65 ms, ~30 MB
  peak on the worker, a 14.8 MB deflate on the loop thread). Now `seg_bin` bounds the whole container at
  `SEG_BYTES_MAX` (2 MiB): newest segment first, a segment whose answer would pass it and every older one are not
  computed - `len 0`, flags 1, as past the read bound. Worst sizes, every segmented form: Q 1.13 MB (256 segments,
  2000 rows - never reaches the bound); IDT ~0.72 MB with 64 handles of 11 characters (256 segments, 2000 rows -
  `p amp`'s honest case), 2,091,296 bytes at the bound (the 600-character handles: the newest 36 of 256 segments,
  each equal to its uniform question); LANES (+pk, +aud) ~0.53 MB (the 4000-block cap ~0.28 MB, 17 lanes x 2000
  columns of act / pk / aud 0.24 MB, the segment list 12 KB; measured 393 KB on the 16-lane store with 4000 blocks and
  no audio); RUNS ~70 KB (400 runs, `unk` at most 1500 minutes plus the unreadable archives, a 600-character handle).
- **RUNS of a lane lost heard seconds at a day-slab edge** (3b4c4082). The slabs' edges `t1 - k*86400` fell inside
  minutes: the minute holding an edge went to the older slab, which reads only the tracks whose runs meet IT - a track
  whose first run starts between the edge and the minute's end was never read (`ok:true`). The edges below `t1` are
  whole minutes now (`lo = floor(hi - 86400, 60)`). `lane_heard` (fine: seconds split by slab; coarse: a minute's
  middle decides), `lane_rows_secs` / `_mins` (per second / minute start), LANES' act and the segmented forms were
  checked for the same mistake: they place each second / minute by its own time, not by a slab skip. Tests: the
  reviewer's `p slab` (lane 3 track 11, truth 32 heard seconds: two slabs 0 before, 32 after); the model test `t_axis
  slab 31 1 600` - a 31-day lane retuned among 6 frequencies at random seconds, a second decimator on the lane's
  frequencies one hour in seven, archived daily; 573 adversarial RUNS questions with slab edges on and around run starts
  and minute edges, 300 random 1-31-day spans at res 1, 150 at res 60, 150 LANES act questions (137,569 columns)
  against the model: before 1,173 checks, 5 failed (4 res-1 spans of 9-22 days, 1 res-60); after 0 failed.
- **Two handles per archive file, every file of the question held** (158a9423). The memo opened its own handle on each
  file beside NavFiles', and both kept every file to the end of the question. Now one `QFiles` set a question
  (`QFilesOn`, made by the first of `NavFiles` / `ArchMemoOn`, a thread_local `t_qf`) serves NavFiles' readers,
  `sec_mask` and the memo's `arch_each` - each file opened once - and holds at most `QFILES_MAX` (24), the one used
  longest ago let go past it; the ID and lane block readers hold a file (`shared_ptr`) only until its last pending
  block is read. Test (`p memo`, `FDMAX=32`: peak descriptors above the worker's own): a 121-archive store (120 days
  of one decimator), 400-day questions - LANES 1000 columns, + `P0`, 256 segments + `P0`, Q `L0` uniform / 256
  segments, RUNS `L0`, LANES of the last 120 days + `P0`: before 120-240 above (peaks 128-248), 6 of 8 checks failed;
  after 25 above (peak 33) in every form, 0 failed; every answer identical (hash with `ms` zeroed).
  The same on a 401-archive store (400 days of one decimator; also Q `T1` 256 segments): before 271-542 above (peaks
  279-550), 6 of 7 failed; after 25 above (peak 33) in every form, 0 failed, the answers identical. The bound: at most
  `QFILES_MAX` + the files a reader is still in (one or two with daily archives) - flat in the store's files and the
  question's forms.
- **The lanes' bearings: one bound a lane** (8dd35dd5). `P<frame>` without `.<vfo>` gave each lane its own
  `LANE_READ_MAX`: 16 decimators + `earlier` = 17 bounds. Now ONE bound, `PK_READ_MAX` (12 MiB, a lane's own Q's), shared
  in lane order (`earlier` last), each lane an equal share of what is left, a lane's first slab read whatever it costs
  (so the question reads at most the bound and one slab more), and each lane-segment counts `PK_CALL_COST` (16 KiB: a
  segment's histogram costs ~0.2 ms here whatever it reads - 16 lanes x 256 segments were 4,096 of them, 0.9 s).
  `.<vfo>`: the whole bound for that lane, as before. Test (`t_axis seg`, "the lanes' one bearing bound": 16 uniform
  questions on the R2 scenario at 4 bounds, pk read = the question's reading less the same question's without `P`):
  before 16 of 16 failed (read up to 330 % of the bound + one slab), after 0 (at most 94 %), every pk column given equal
  to the unbounded one, `cut:true` where one is missing. Costs on a 30-day store of 16 busy decimators (`t_axis genn`,
  14,400 runs; x86, load ~6, `out_fix4_*.txt`): 1000 columns every lane's pk 1,042-1,076 ms / 202 MB read before,
  206-234 ms / 12.9 MB after (cut); `P0.5` 197-225 ms; 24 h in 1440 columns (minute level) 69-86 ms, not cut; 2 h in
  2000 columns (per second) 143-155 ms, cut (was 158 ms, 16.2 MB, not cut); 256 segments of 600 s + every lane's pk
  1,740 ms before, 585-590 ms after (no pk: 316-341 ms). The page's rule (TL_AXIS_WIRE 2e) is now: over 2 h ask every
  lane's pk with columns at least 60 s wide (`cols <= min(1000, span / 60)` - the old "at most 1000 columns = the
  minute level" was wrong: the minute level needs a column of 60 s), the selected lane at full resolution with
  `.<vfo>`; `---` with `cut:true` is expected with many busy lanes.
- **Documents**: TL_AXIS_WIRE 2a said a segmented Q over 400 days was "refused, as uniform" - a VFO / track / lane Q
  over 400 days and `L16`.. get NO answer (as the uniform form); only I / X over 7 days are refused. NATIVE_APP_API's
  `P<frame>[.<vfo>]` row read as if `earlier` carried `pk` with `.<vfo>` - it does not (`pkl < 0 || v == pkl`).

Wire-visible (TL_AXIS_WIRE "Changed after the review"): the 2 MiB bound (a segment `len 0` / flags 1 - a state a page
already handles) and the shared bearing bound (more `---` / `cut:true`); nothing else - no key, type or field changed.

The whole set on the fixed code (8dd35dd5; outputs `uc/out_fx_*.txt`):

- `t_axis runs 1 4`: 569 checks, 0 failed. `t_axis seg 1 3` / `seg 2 3`: 106,568 / 141,372 checks, 0 failed (the
  segments' semantics with the lanes' bound lifted; the bound on its own: at most 94 % of the bound and one slab).
  `t_axis slab 31 1 600`: 1,173 checks, 0 failed. ASan + UBSan `seg 3 2`: 152,620 checks, 0 failed, no
  report. `clang++` 14 `-fsyntax-only` of bearing_history.cpp: no error (the known config.hpp warning).
- The old forms, byte for byte, over the wire (`uc/rg/run_rg.sh`, clean TEST builds on identical copies of the
  seeded store): against cbf2ff49, 1,326 answers the same, 3 unanswered by both, the status' keys the same; against
  804a3c4a, every form 804a3c4a answers is the same (1,212 incl. the 3 unanswered by both) - the 114 others are the
  lane forms (`L<vfo>`, LANES) and ATS, which 804a3c4a does not answer. New forms over the wire: 1,232 checks, 0 failed.
- `t_dump` (1,398 old-form questions through `query()`, cbf2ff49's bearing_history.cpp against the fix on copies of
  the same store): the 121-archive store (QFiles evicting) 77.5 MB of answers identical; the 16-decimator 30-day store
  69.9 MB identical.
- Not run: a Pi (no hardware in this job: the costs above are x86), the page against the fixed receiver (page
  workers' part), MinGW / zig cross-checks (not installed here).


### The window as a timeline: LIVE smooth (2026-12-15; work order TL_LIVE, from 29a372d0)

The user: LIVE "laggy ... updates seem to come in bursts instead of smoothly". Measured first (L1), from outside the
page (CDP: every WebSocket message and question with its arrival, every draw of each part with what it showed, long
tasks; no change to the page), 90 s per run, on clean TEST builds of the tip (`kdtl_v`) and of 804a3c4a
(`kdtl_v804`), the fake heimdall's FM scene (three NBFM VFOs, D1 always keyed, audio recorded) and the P25 scene
(three units), zooms 10 min / 1 h / 6 h, 1600 x 1000, 2560 x 1440 dpr 2 maximised and the phone (390 x 844 dpr 3).

Causes, with numbers (29a372d0, tip receiver; the 804a3c4a receiver alike):
- The receiver sends evenly - the live rows every 0.2 s while keyed, the statuses every 1-6 s (median 2 s) - but the
  page drew the timeline only on a status or an answer: the present 0.9-1.2 s behind on median, up to 5.3 s; gaps
  between draws up to 5.5 s (6.9 s at 6 h).
- The graph's data from the histogram answer asked every 5 s (a 500 ms interval checking 5 s): 3.3-4 s old on median,
  up to 7.8 s, advancing in jumps of 5-6 s (4.7 device px at 1600, 19.3 maximised).
- The ID ticks from the traces answer (every 5 s): up to 9.3 s old, jumps of 6-8 s.
- The audio line from the lanes' `aud` columns (asked once a minute): up to 60 s old, jumps of ~60 s (108 s seen).
- The clock text from a 1 s interval not on the second: 0.26-0.41 s off it (p95), gaps to 1.5 s.
- The receiver's clock: the status' `now` is whole seconds; the offset moved with each status' phase (up to 1 s).
- Costs were not a cause: a redraw 0.6-0.9 ms median, p95 1.1-2.1 ms (2560 x 1440 dpr 2), no long task; 0.38
  questions/s (0.56 with IDs).

Changed (page only; no C++, no wire change): `bhLiveTick` / `bhLiveKick` (one cadence), `bhLtGet` and its image /
peak / lane uses (the graph's tail from the live frames), `bhLtIdSample` / `bhLtIdFor` (the ID ticks from the talkers),
`baLineOf` + `BA_LANE_LIVE` 1 s (the audio line past the lanes' columns), `bhClkBound` (the receiver's clock), the
clock text on this computer's second. See "LIVE: one cadence, the newest seconds from the live frames" above.

After (70b9e679 / 1255b090 / 4779e81c for the parts each changed; the same runs):

Runs: `<scene>_<layout>_<zoom s>` on lane D0 (d1: the keyed D1; old: the 804a3c4a receiver); "ID tick age" the
sub-lanes' newest tick; "audio known" where the audio line's known part ends.

| run | present lag max s | graph gap max s | graph data age p95/max s | graph data jump max s (devpx) | ID tick age p95/max s | audio known age med/max s | audio heard age med/max s | clock text off the second p95 s | draws/s | bhDraw p95 ms | questions/s | long tasks |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 29a372d0 fm_small_600 | 4.92 | 5.25 | 6.42/7.22 | 6.00 (4.7) | -/- | 24.82/58.92 | 533.3/577.4 | 0.26 | 1.39 | 1.30 | 0.38 | 0.00 |
| 70b9e679 fm_small_600 | 1.43 | 1.50 | 0.97/1.43 | 1.50 (1.2) | -/- | 4.27/6.33 | 11.8/35.9 | 0.00 | 3.47 | 1.40 | 0.92 | 0.00 |
| 29a372d0 fm_max_600 | 5.25 | 5.31 | 6.75/7.25 | 6.00 (19.3) | -/- | 25.35/59.95 | 41.2/66.8 | 0.30 | 1.34 | 2.00 | 0.38 | 0.00 |
| 70b9e679 fm_max_600 | 0.22 | 0.27 | 0.18/0.22 | 0.27 (0.9) | -/- | 4.13/5.58 | 9.5/43.7 | 0.00 | 6.21 | 1.40 | 1.04 | 0.00 |
| 29a372d0 fm_small_3600 | 4.91 | 5.50 | 5.01/6.81 | 6.86 (0.9) | -/- | -/- | 34.9/59.9 | 0.34 | 1.32 | 1.10 | 0.38 | 0.00 |
| 70b9e679 fm_small_3600 | 3.97 | 4.00 | 2.46/3.97 | 4.00 (0.5) | -/- | 4.54/8.37 | 10.2/38.2 | 0.00 | 2.57 | 1.10 | 0.82 | 0.00 |
| 29a372d0 oldfm_small_600 | 4.71 | 4.73 | 6.91/7.71 | 6.00 (4.7) | -/- | 5.33/9.58 | 11.3/34.3 | 0.28 | 1.59 | 1.10 | 0.56 | 0.00 |
| 70b9e679 oldfm_small_600 | 1.44 | 1.50 | 0.92/1.44 | 1.50 (1.2) | -/- | 4.13/5.80 | 10.7/34.1 | 0.00 | 3.47 | 1.10 | 0.85 | 0.00 |
| 29a372d0 fm_max_3600 | 4.60 | 5.50 | 5.41/6.61 | 6.69 (3.6) | -/- | -/- | 39.1/71.8 | 0.32 | 1.41 | 2.00 | 0.38 | 0.00 |
| 1255b090 fm_max_3600 | 1.86 | 1.87 | 1.17/1.86 | 1.87 (1.0) | -/- | 4.25/6.32 | 5.0/17.6 | 0.33 | 4.22 | 1.40 | 0.99 | 0.00 |
| 29a372d0 fm_phone_600 | 4.90 | 5.00 | 6.30/7.10 | 6.00 (9.0) | -/- | 25.35/60.00 | 604.9/649.0 | 0.37 | 1.37 | 1.10 | 0.38 | 0.00 |
| 1255b090 fm_phone_600 | 0.47 | 0.50 | 0.46/0.47 | 0.50 (0.8) | -/- | 4.12/5.65 | 12.4/28.7 | 0.28 | 4.66 | 1.20 | 1.05 | 0.00 |
| 29a372d0 d1fm_max_600 | 5.36 | 5.51 | 6.87/7.37 | 6.00 (19.3) | -/- | 25.36/59.97 | 29.1/63.1 | 0.41 | 1.37 | 2.10 | 0.38 | 0.00 |
| 1255b090 d1fm_max_600 | 0.22 | 0.27 | 0.22/0.22 | 0.27 (0.9) | -/- | 4.26/5.67 | 4.3/8.5 | 0.09 | 6.02 | 1.40 | 1.04 | 0.00 |
| 29a372d0 p25_small_600 | 5.32 | 5.50 | 6.02/6.82 | 6.00 (4.7) | 7.22/9.32 | 25.42/59.92 | 28.6/62.5 | 0.37 | 1.12 | 1.10 | 0.56 | 0.00 |
| 1255b090 p25_small_600 | 0.48 | 0.52 | 0.28/0.50 | 0.52 (0.4) | 2.00/3.00 | 4.44/5.64 | 4.4/7.7 | 0.12 | 5.51 | 1.60 | 1.22 | 0.00 |
| 29a372d0 p25_max_600 | 5.31 | 5.33 | 6.31/6.81 | 6.00 (19.3) | 7.61/8.81 | 25.16/59.31 | 28.9/63.0 | 0.32 | 1.14 | 1.80 | 0.56 | 0.00 |
| 1255b090 p25_max_600 | 0.20 | 0.26 | 0.20/0.46 | 0.51 (1.6) | 1.86/2.46 | 4.61/5.61 | 4.7/7.5 | 0.12 | 5.73 | 2.10 | 1.22 | 0.00 |
| 29a372d0 oldfm_max_600 | 4.78 | 4.79 | 7.28/7.78 | 6.00 (19.3) | -/- | 5.65/9.60 | 10.5/42.5 | 0.29 | 1.58 | 1.50 | 0.54 | 0.00 |
| 1255b090 oldfm_max_600 | 0.23 | 0.27 | 0.17/0.23 | 0.27 (0.9) | -/- | 4.23/5.76 | 9.2/43.5 | 0.35 | 5.93 | 1.20 | 0.95 | 0.00 |
| 29a372d0 fm_small_21600 | 4.94 | 6.88 | 4.34/6.85 | 6.88 (0.1) | -/- | -/- | 25.3/59.9 | 0.37 | 1.32 | 1.30 | 0.38 | 0.00 |
| 4779e81c fm_small_21600 | 5.50 | 4.97 | 3.58/5.50 | 4.97 (0.1) | -/- | 4.57/8.86 | 9.3/35.2 | 0.01 | 2.47 | 1.30 | 0.80 | 0.00 |

Tests (fail before, pass after):
- `ua/L/t_live.py` (the contract's checks on a measured run: the present at most a step behind, all parts with the
  graph's present, <= 10 draws/s, a heard bearing within 1.5 s, an ID tick within 2 s, the clock text on its second,
  no jump over max(2 device px, 1.5 s), the receiver clock steady, <= 2 questions/s, a redraw < 4 ms p95): 29a372d0
  84 of 173 failed (every run fails the present / jump / clock checks); after: 70b9e679 2 of 48 failed, 1255b090 19 of 136 (9 the clock text - fixed in 70b9e679 -, 10 the audio line's known end), every failure after is the audio line's known end (below).
- `ua/L/t_lt_true.py` (TRUE: the tail's rows against the receiver's own rows for the same rows when they come):
  tip receiver 30 of 30 rows, 804a3c4a 26 of 26: the peak the same, heard / not heard the same, the cells identical
  (max change 0 of 255: no flicker). Before: no tail (0 rows - by construction, not run).
- `ua/i/v/t_live_fb.py` (fake receiver: the timeline moves with no status and no frame, <= 10 draws/s, every draw
  with the present, the clock text on its second - also with the receiver's clock 1000 s ahead in whole seconds -,
  the receiver's clock settled from whole-second statuses, nothing drawn hidden or closed, drawn within a frame when
  shown): 29a372d0 10-12 of 18, 1255b090 16 of 18, 70b9e679 18 of 18.

Not met: the audio line's KNOWN end still moves in the receiver's commit steps (median 1.5 s, up to 4.4 s; it was
up to 60 s): the receiver's `final` advances by chunks (HOLD 2 s, COMMIT 1 s) and the line asks every 1 s; drawing
audio ahead of the store would claim what the store has not said. The 6 h view draws a pixel's worth (46 s) at a
time, by design. Questions rose from 0.38 to 0.8-1.2 a second (the audio line's `BRG_AUD_Q` every 1 s in LIVE).

L3 (nothing else broke):

| suite | receiver | page | result | path (ua/) |
|---|---|---|---|---|
| fake group 1: t_p1 14, t_p2 19, t_p3 31, t_ln 33, t_map 23, t_rng 23, t_ids 34, t_flt_ids 3, t_retune_fb 6, t_from 8, t_nok 9, s_tr 50, s_lay 15, s_fit 90, t_ids_s3 6, t_play_pick 5, t_follow_fb 9, t_pinch_fb 6, smoke 5 | fake | 4779e81c | all passed | out/g1_*.txt |
| t_file (19) | fake | 70b9e679 | 19/19 (in g1 its old-page copy was missing, then a port clash with a budget: run again alone) | out/w4_t_file.txt |
| fx: t_f1_nok 9, t_f2_nav 13, t_f3_mark 17, t_f4 6, t_g1_stale 7, t_g2_file 9, t_g4_words 9, t_g5 8, t_g5b 4, t_l1a_dup 7 | fake | 4779e81c | all passed | out/g1_fx_*.txt |
| fx t_l1b_img (29), alone | fake | 29a372d0 / 70b9e679 | 28/29 / 29/29 (the failing one a drag step with an answer 5.2 ms vs 5 on the base page; loaded in g1: both pages 27/29) | out/b3_*_t_l1b_img.txt |
| rb_smoke, rb_t1, rb_t2, rb_t3 | fake | 4779e81c | passed (moment questions 3 / 3 / 1 a second at most) | out/g1_rb_*.txt |
| budgets t_budget_ln, t_budget_map, t_budget_ids, rb_budget_l1b, alone | fake | 29a372d0 / 70b9e679 | no event over budget on either; drag with an answer p95 3.4 / 3.3 ms, scrub p95 1.2 / 1.2 ms, moment questions 18-20 / 19-20 a session | out/b3_*.txt |
| mutants mut_ln, mut_map (+more), mut_ids_s3 | fake | 4779e81c | every mutant killed | out/g2_mut_*.txt |
| t_live_fb (new) | fake | 29a372d0 / 1255b090 / 70b9e679 | 12/18 (10/18 under load) / 16/18 / 18/18 | out/b3_*_t_live_fb.txt |
| ti/e2e t1 clock (1600, 1366, phone), lanes, ids (IDVIA=filter) | tip kdtl_v | 70b9e679 | 19, 19, 19, 14, 8: all passed | out/t1_new_*.txt |
| ti/e2e t1 clock (1600, 1366, phone), lanes, ids | 804a3c4a kdtl_v804 | 70b9e679 | 19, 19, 19, 14, 8: all passed | out/t1_old_*.txt |
| L/t_live.py (the contract, 90 s runs) | tip + 804a3c4a | 29a372d0 / 1255b090 / 70b9e679 | 84 of 173 failed / 19 of 136 / 2 of 48 (the audio line's known end) | L/before_t_live.txt, L/after_a2_t_live.txt, L/after_a3_t_live.txt |
| L/t_lt_true.py (TRUE) | tip, 804a3c4a | 4779e81c / 1255b090 | 30/30, 26/26, 31/31 rows identical | L/out/tt_*.txt |

Ports of checks: none needed - the histogram's 5 s refresh, the lanes' minute and every question kind are
unchanged; the checks that assumed the 5 s refresh (t2_rc's "twice", the budgets' question counts) still hold. The
copied suites' Chromium / receiver ports outside 29500-29549 were moved into it (sequential runs only).

### The window as a timeline: Bearing colours (2026-12-15; work order TL_COLOR, from 904fb038, merged tl-base3-s1)

The user: colour the timeline "like we have with 'bearing colors'" to spot transmissions that stand out. The page only
(the receiver's `"axis"` / `:P<frame>` / `"pk"` wire was already in 904fb038). Design: "Bearing colours" in the
timeline section above. Tests (scratch `ud/`, ports 29700-29749; outputs carry the commit on line 1):

| test | receiver | page | result | path (ud/) |
|---|---|---|---|---|
| t_bc (new): lanes at 1366 / 1600 / 2560 dpr 2 max in LIVE and PAST and under the filter, the strip, the graph (table, `bhImage`, canvas, the bearing strip), a frame change (P1, an answer in a stale frame not drawn), an answer in the wrong frame, no `"axis"` (no P; the selected lane and the strip from the graph's peaks, the other lanes' pixels unchanged by the switch), 804a3c4a's wire (no lanes), the switch (real press, Space, remembered, old / damaged records, the base page reading ours), questions per view change on = off, the live tail (the lanes' answer 5 min short), contrast, the legend | fake (`fake_bc.js`: `axis`, `pk` from the tracks) | 8fcc6eec | 90/90 - every coloured pixel read from the canvas against a truth written from the contract (`__bcTruth`) | fk/t_bc.py, out/t_bc.txt |
| t_off (new): colours off = the base, pixel for pixel (`#bh-hist`, `#bh-wf`, `#bh-ov`), the same questions; on differs and asks P0; off again identical | fake, frozen clock | 8fcc6eec vs 904fb038; 3afa01c4 vs 69cdb5bb | 16/16, 16/16 | fk/t_off.py, out/t_off.txt, out/t_off_m.txt |
| t_real (new): two FM transmitters (fb.py keyed scene, az 60 at +50 kHz on D0, az 210 at -250 kHz on D1): the spectrum's MUSIC az (BIN_DOA on, median of 90-108 keyed frames) and the trace's pixel; the page's lanes question asked again on a second socket = the truth string, every lane column's pixel against it; one transmitter one colour; the graph's lit pixels | 904fb038's C++ (`kdtl_c`) | 8fcc6eec | 1600 x 1000 and 2560 x 1440 dpr 2: all passed. D0: spectrum 60.0 deg -> hue 300, timeline 300 deg -> hue 300, pixels' hues 300.0 / 300.0; D1: 210.0 -> 150, 150 -> 150, pixels 149.9 / 149.5 | e2e/t_real.py, out/t_real_new.txt |
| t_real old | 804a3c4a (`kdtl_c804`) | 8fcc6eec | no `"axis"`, no P question, the selected lane = the graph's peaks (19/19, 98/98 rows), the title's sentence | out/t_real_old.txt |
| budgets (reviewer B's rb_budget + `bhLnDraw` / `bhImage` / `baWaveDraw` timed alone), 5 layouts up to 2560 x 1440 dpr 2 max | fake | 8fcc6eec on vs 904fb038 | no step over 5 ms (scrub max 4.2 / 4.2 ms, drag max 2.3 / 3.0); `bhLnDraw` max 0.6 / 0.7 ms; `bhImage` at 2560 dpr 2 median 1.8 / 1.6 ms (x20, max 2.2 / 1.8) | fk/bc_budget.py, out/budget_mine.txt, out/budget_base.txt |
| TRUE (the live worker's t_lt_true, + the colours: the tail image's pixel at each row's peak = the answer image's for the row) | 904fb038's C++ | 3afa01c4 | colours on 27/27 rows, off 34/34: cells identical, pixels identical (max channel diff 0); on: 0 of 27 in the old palette, off: 34 of 34 | L/t_lt_true.py, L/out/tt_m_fm_d1_bc*.txt |
| L/t_live (the live worker's contract, 90 s runs: small / max / phone, D1 keyed, 804a3c4a small) | 904fb038's C++, 804a3c4a | 3afa01c4 | 68 of 74; the 6 failures are C3 "audio_known", see below | L/out/t_live_m.txt |
| t_live_fb (ua's, copied) | fake | 3afa01c4 | 18/18 | out/t_live_fb.txt |
| t_wave (ub's, copied; colours on and BCOFF=1) | fake | 3afa01c4 | 89/90 on, 89/90 off | out/t_wave.txt |
| t_wave_rx (ub's, copied; the strip against the receiver's own BRG_AUD_ENV, colours on) | 904fb038's C++ / 804a3c4a | 3afa01c4 | 1600 and 2560 max PASS / PASS | out/t_wave_rx*.txt |
| t_bc and t_real again on the merge (two checks ported: the strip's pixel X on the merged base's fixed time grid, `baWaveG.fr`; the switch's "nothing sent" allows LIVE's own 1-s `BRG_AUD_ENV` tail; t_real's graph check skips the amber marks) | fake / 904fb038's C++ | 3afa01c4 | t_bc 90/90; t_real 1600, 2560 max, 1366: all passed, one colour per transmitter (hues 300 / 150 both sides, pixels within 0.6 deg) | out/t_bc_m.txt, out/t_real_new_m.txt |
| tk's fake suites (copied): t_p1 14, t_p2 19, t_p3 31, t_ln 33, t_map 23, t_rng 23, t_ids 34, t_flt_ids 3, t_retune_fb 6, t_from 8, t_nok 9, t_ids_s3 6, t_play_pick 5, t_follow_fb 9, t_pinch_fb 6, t_file 19 | fake | 3afa01c4 | all passed, no port needed | tk/out/g*_summary.txt |
| budgets again on the merge | fake | 3afa01c4 on vs 69cdb5bb | no step over 5 ms (scrub max 4.3 / 4.2 ms at 2560 dpr 2, drag max 3.0 / 2.5); `bhLnDraw` max 0.6 / 0.5 ms; `bhImage` x20 at 2560 dpr 2 median 1.6 / 1.4 ms | out/budget_m_*.txt |

Ports of checks: t_wave's "the DRAWN strip agrees with its columns" counted the strip's `--spec` purple; with the
colours on a column with a bearing is that bearing's colour - it now counts the colour of `baWaveG.hu` (within 10 deg
of hue under a range's light tint), the rest unchanged; the off run is the original check and passes. Not mine:
t_wave's "a view standing still in PAST: no question in 3 s" fails on the merged base's own page too (69cdb5bb: 1
of 3 runs passed, BA_WAVE_PAST asks the strip's tail every 5 s when the view's end is past the final). L/t_live's C3
"audio_known" measures the old audio line (`baLaneDraw`'s lanes' `aud` columns / `baLane`), which a receiver with the
envelope no longer draws (the waveform strip replaces it - `baLaneDraw` returns into `baWaveDraw`): its known end
moves once a minute on the merged base's page too (L/out/t_live_b3.txt).

Pictures looked at (ud/fk/shots): lanes_1366x768 (D0 red / yellow / green by the three tracks' bearings, D1 green,
the strip above D0 coloured the same); viewpop_1600x1000 and legend_view (the switch, its ? tip, the ring N up E
right, "Colours from north - the spectrum colours relative bearings"); strip_* (the envelope coloured by D0's
bearing, D1's strip one colour); graph_2560x1440_max (the cells in the bearing's colour, the strip beside the graph
in the bins' colours); old_axisless_* (only the selected lane coloured, D1 plain); phone_live / phone_past (D0 red
then yellow-green, the strip the same, sub-lanes keep their own colours); real_c_spectrum_on (the spectrum's trace
and waterfall magenta at 446.05 and green at 445.75, D0's lane magenta, D1's green - the same colours);
real_c_past / real_c_d1 (PAST, D1 selected: its strip green); real_o_old (804a3c4a: D0 magenta from the graph, D1
plain).

### The window as a timeline: Hide silence (2026-12-15; work order TL_SILENCE, from 69cdb5bb tl-base3-s1, merged tl-color-s1 and tl-base3-s2)

The user: a button to hide the squelched parts of the timeline, "a small squiggle inbetween bursts indicating that some
time has passed". The page only; design: "Hide silence" in the timeline section above. Tests in scratch `ue/` (ports
29850-29899), Hide silence ON unless said:

| test | receiver | result |
|---|---|---|
| prop_axis.js: the one mapping (`bhSilLay`, `bhAxMake`, `bhSilSegs`) on 1500 random run sets: no heard second hidden, not known never hidden, breaks bounded, `A.t(A.y(t))` = t, O(log n), segment lists (incl. never more columns than rows, 1 s and 3 s rows) | node | 16728 checks, 0 failed; layout of 400 runs at 2560 px 0.25 ms |
| t_core: the button, popover, key H, kraken_bh; breaks through every row, hover text, press; ruler labels; every heard second shown; unk hatched; titles (gap_used, other lanes, playing skips); wheel / ruler drag / Shift+wheel on real time, runs cached; empty state; one long stretch = without the button, pixel for pixel | fake (`fake_sil.js`, `fake_silln.js`, `fake_silaud.js`) | 27/27 |
| t_offpix: button off = the page without Hide silence (tl-color-s1 + tl-base3-s2 by `git merge-file`) pixel for pixel and question for question, small / max / 1366 / phone, 10 min / 1 h / 6 h | fake, frozen clock | 20/20 |
| t_axis11: lanes, waveform strip (envelope segmented), Earlier lane, frequency filter, ranges (real duration), env 1 receiver, ID sub-lanes, a pick - all on the axis | fake | 18/18 |
| t_bcsil: bearing colours on the axis (lanes, strip, graph's ':c' images), colours off with Hide silence on; the comb rule at 120 s and 600 s views (every pixel of a heard run in its colour, lane row and strip) | fake | 8/8 |
| t_clock: playing crosses a 5 min break in 475 ms and says so; go-to in a hidden stretch; next / previous heard; scrub across a break at the real time under the pointer | fake | 8/8 |
| t_live: LIVE heard (last stretch to the present) and quiet (trailing break, "quiet 11 min 48 s"); a fixed second's x per frame over 60 s: no jump without a change of the runs; runs / histogram every 5 s | fake | 8/8 |
| t_old: no `axis` (button disabled, title, saved ON asks nothing new; the update brings it back); a file open (button hidden, nothing segmented; back to live: on again) | fake + the real export rx_drive.sqlite | 7/7 |
| t_budget_sil: 2560 x 1440 dpr 2 and 1, 103 runs, 55 pieces, 28 breaks: scrub / wheel / ruler drag step medians 2.1-3.4 ms (off: 1.0-1.4), p95 3.8-5.6 ms - single wheel / scrub steps over 5 ms on the shared machine (load 4.5-5.5); questions per view change: runs 1, histogram / lanes <= 3 per 20 notches | fake | 9/12 (the three over 5 ms at p95) |
| ud t_bc / t_off (colours, button off) | fake | 90/90, 16/16 |
| ub t_wave_q (the strip's questions; copied, `SIL=0/1`) | fake | off 10/14, on 9/14: the older-receiver part fails 4 the same with the base page tl-base3-s2 (as in ub's own run q6); on: one BRG_AUD_ENV in 30 s with recording off |
| ub t_wave_q_rx (`SIL=0/1`, scene q_scene.json) | real kdtl_s (tl-base3-s1 C++) | off PASS; on PASS after the fix below |
| t_sil_rx: fb.py scene_sil.json (D0 bursts 3-8 s, silences 2 s - 2 min); every keyed second of D0 (from fb's key log, 1 s in) on a shown stretch, 1600 and 2560 dpr 2; LIVE right edge the present (heard and quiet); graph, lanes, envelope asked segmented | real kdtl_s | 12/12 (34 + 31 seconds of 12 + 11 bursts, 0 hidden) |
| t_sil_804: saved ON on 804a3c4a: button disabled with its title, no RUNS and no segment list in 20 s | real kdtl_s804 | 3/3 |

Found and fixed on the way: (1) the comb (found by the orchestrator on a real build): lane columns asked finer than
the store's rows - `bhLnColsOf` and `bhSilSegs` now never ask more columns than rows (`bhRowS`, the status'
`interval_ms`), Hide silence off and on; (2) real receiver, recording off, subject heard: the segmented envelope was
asked every second (the receiver's final follows the present) - `baWaveSCovers` takes cover only up to what was
answered; (3) ID traces asked again after each list answer in LIVE (the segmented traces' view a moment later than
the list's) - compared within a row now. Not done: `ue/tk` / `wfk` suites other than the ones above were not rerun.

### The page review's findings (2026-12-15; work order TL_PAGEFIX, from a4d5c6a5 tl-silence-s1)

An independent review of the four features (LIVE on one cadence, the waveform strip, bearing colours, Hide silence)
found ten defects; each fixed in its own commit on `tl-pagefix` with a test that fails on a4d5c6a5 (fake receiver,
headless Chromium; scripts in the job's scratch `uh/t/`). Before -> after:
1. `baWaveFeed`: the uniform envelope asked 2001 columns (any plot over ~1333 device px) and over 400 days (a view over
   ~266 days); a 400-day view's lanes' hull was 400 days + 1 s (`BH_MAX_SPAN` now 400 days less 2 s); a lost envelope
   question - and the one waiting behind it - was never asked again. `t_caps.py` (every question the timeline sends over
   random views x 1600 / 3400 max / 2400 dpr 2, Hide silence on and off, LIVE and PAST, against the receiver's parsers):
   7 -> 12 of 12.
2. `bhAxOf`: another subject's / connection's runs laid out the axis (the old lane's breaks over the new one, the
   segmented questions on its list, an untrue title). `bhSilAns`. `t_subj.py` 5 -> 10 of 10.
3. `bhLnColsOf`: the uniform lanes' question under 16 columns with "Rows every" >= 7.5 s (no answer, on every
   receiver); no comb (`bhLnImg`). `t_lncols.py` 2 of 7 -> 12 of 12.
4. `bhLtIdSample`: the sub-lanes' live ticks grew without bound (6 simulated hours: 2,160 IDs, 258,540 s -> 24, 1,571).
   `t_ltid.py` 2 -> 4 of 4. The other stores the LIVE tick feeds are bounded (the commit says by what).
5. `bhClockKey`: Left / Right with Hide silence stepped the uniform bin (8 s, 42 px, into a break). `bhSilColStep`.
   `t_arrow.py` 2 -> 7 of 7.
6. `bhOnBinary`: every live frame redrew the whole timeline (30 days: 44 draws in 10 s with frames, 4 without -> 4 and
   4). `bhLtCan`. `t_tick.py` 2 -> 3 of 3; ua's `t_live_fb.py` 18 of 18.
7. Reconnect: the envelope asked on the previous connection's status. `baEnvCap` / `baEnvShown`, the segmented Q / IDT
   with `bhSilCap`. `t_recon.py` 4 -> 9 of 9.
8. The two envelope forms' in-flight flags: a toggle with one out cost 5 s. `t_toggle.py` 5 -> 7 of 7 (0.36-0.41 s).
9. `bhSilLiveRuns` cached without the join gap. `t_gap.py` 3 -> 4 of 4.
10. Dead code: `bhYOfF` removed (found mechanically; `bhLtNewest` / `bhLtIdNewest` are the LIVE measures' hooks).
    `t_dead.py` 0 -> 1 of 1.
The suites on the tip: ue's t_core 27/27, t_axis11 18/18, t_bcsil 8/8, t_clock 8/8, t_live 8/8, t_old 7/7, t_offpix
20/20; ud's t_bc 90/90, t_off 13/16 - its three misses are finding 1's fix itself: at 2560 x 1440 ratio 2 the base page
asked the envelope with 2001 columns (the real receiver does not answer that; the fake did), the fixed page 2000 - other
columns, so the strip's pixels (only those, rows 1912-1979) differ; a4d5c6a5 16/16; ub's t_wave 85/90 - the five misses
("the DRAWN strip agrees with its columns") are a4d5c6a5's too (the same counts: its pixel reader expects the strip's
own purple, Bearing colours on colours it); ua's t_live_fb 18/18.
Not run: ua/L's `t_live.py` (it analyses runs measured on a real build with the fake heimdall - no build was made);
the hardware.

### Merging into tl-final (2026-12-15/16; the coordinator's merge orders)

tl-final = tl-pagefix + tl-rxfix-a-s1 (8c456cc5, the receiver's review fixes) + tl-silence-s2 (57b89004, the lanes' LIVE
tail) + tl-silence-s3 (3446f0b7, docs), and on the merged page:

- **The 2 MiB bound** (TL_AXIS_WIRE "Changed after the review" 1): a segmented Q / IDT answer cut after N of M segments
  (newest first) - the cut segments hatched on the graph and, new, on the IDs' sub-lanes (`unk`), never "not heard"; the
  missing segments alone asked again (`bhSegFillAsk` / `bhIdTrFillAsk`). `t_cut.py` (the fake answers the newest 3):
  6 -> 11 of 11.
- **The lanes' one bearing bound** (2e as revised): `bhLnPkQ` / `bhLnPcAsk`. `t_pkb.py` (`fake_pkb.js`: the shared bound;
  16 busy lanes over 31 days at 1 h / 24 h / 30 days): before, the selected lane 241 of 416 heard columns coloured at
  30 days and a false "only since" note; after 17 of 17.
- **The merge of the tail**: `bhLnImg` / `bhLnPaint` (the comb fills act / pk in `bhLnImg` before `bhLnPaint`; the
  auto-merge had left `pk` undefined there); the traces' `unk` copied when `bhIdTrTake` keeps the shown traces.
- **(a) / (b)**: the tail every `bhLnTailEvery()` (max 5 s, a column), its clock restarted by a view question.
  `t_tcad.py` 1 -> 9 of 9; ue/tk's `t_nok` 8 -> 9 of 9 ("24 h view: no lanes question within 12 s"); `t_tail` 9 of 9
  off and on.
- **(c)**: "hides" only in a hidden break. `t_navj.py` 3 -> 5 of 5.
- **The same view's re-ask** (the coordinator's decision): (b) only for a new view (`bhLnSameView`). `t_age7.py` (D1's
  newest coloured pixel sampled every second for 80 s, 600 s and 120 s views, Hide silence on) before 1 of 3, after 3
  of 3 (off 3 of 3); `t_tail` on 7 -> 9 of 9 (off 9); `t_tcad` 9 of 9 (its clock check counts only a NEW view's
  question, timed by the page's own ask time); `t_redge` 10 of 10 both.
- **The right end of the lane rows** (the coordinator's acceptance finding): `t_redge.py` (0.25 / 0.6 / 1.3 s a pixel,
  D0 selected, D1 / D3, Hide silence off and on) before 1 of 10 both, after 10 of 10 both.
- **A steady lane one colour** (the coordinator's acceptance on 73bed427: D1 keyed all the time striped 0.78 / 1.0 at
  1.29 s a column): `bhLnShare`. `t_steady.py` (1.29 / 2.6 s a column uniform, 0.77 / 1.29 s segmented, colours on and
  off, D1 unselected and selected; D0 heard every second row at 2.6 s dimmer) before 7 of 17 (max channel difference
  30-35), after 17 of 17 (0). Its first run after the change still had, with Hide silence on and just after the
  colours were switched on, a 3-8 px stretch of the row in the plain look - read as the same view's re-ask keeping a
  tail asked without the bearings: the same view's key now holds the bearings asked (`pkQ`); then 17 of 17. A column
  narrower than a row filled from the heard column it follows takes that column's strength (`t_lncols` 12 of 12). The
  fake now bins a second by its middle, as the receiver (`col_sec`), and asks a segment finer than the second a column
  a second, repeated (`src_row`); the colour oracles (`t_pkb`, `t_bcsil`, ud's `LANE_READ`) expect the new strength.
  ud `t_off`'s "#bh-hist identical to the base page" now differs by design: the plain look's beat is gone too.

### The window as a timeline: what a LIVE step costs (2026-12-16/17; work order TL2-PERF, from 06ad8efa)

The user, after "LIVE smooth": slow audio and a slow waterfall, `AudioWorklet: the feed stalled 1328 ms`, `1043 ms
of late audio dropped`. The data rate was not it (81 kB/s closed, 130-152 kB/s in LIVE, the same before and after
LIVE smooth); the receiver was not it (below). The page's main thread was: a LIVE step drew the whole graph again,
and maximised (2560 x 1440 dpr 2, the graph's canvas 2048 x 2492) that is a turned, stretched `drawImage` of the
answer's image over 5 million pixels and their copy to the compositor, 5-10 times a second.

Measured on this machine (headless Chromium, software raster - the worst case: a GPU canvas does the raster and the
copy elsewhere), TEST builds on ports 29850-29854, the user's store and settings, the fake heimdall's FM scene. The
machine was shared: the load average was 15-85 while these ran; every number is beside its load, base and new
alternated in the same minutes.

**Before: one step by phase** (06ad8efa; the draw functions wrapped with a raster flush before and after, so the ms
include the canvas' raster; `prof.py`):

| layout (graph canvas) | steps/s | bhDrawHist ms/step | of it |
|---|---|---|---|
| docked 1600 x 1000 dpr 1 (524 x 161) | 7.6 | 10.0 | lanes 1.9, peak 1.3, audio lane 1.1; lobe plot 1.1 x 12.6/s |
| docked 2560 x 1440 dpr 2 (2162 x 322) | 5.4 | 17.2 | lanes 5.6, audio lane 1.3; lobe plot 1.9 x 9.5/s |
| maximised 2560 x 1440 dpr 2 (2048 x 2492) | 7.5 | 55.9 | the image's drawImage and the clear ~45; lanes 5.1, peak 1.5; lobe plot 3.5 x 12.6/s |
| phone 412 x 915 dpr 2.625 (998 x 690) | 7.5 | 13.5 | lobe plot 1.8 x 12.5/s, lanes 1.9 |

Maximised, the renderer's main thread was 88 % busy (`LayerTreeHost::DoUpdateLayers` 29.5 %, `FinalizeFrame` 12.6 %,
`ProduceCanvasResource` 9.7 %; script 11 %) and the compositor's viz thread 60 % (`DoDrawQuad`). By CPU time
(`exp.py`, a canvas change of each kind 7.5 times a second): a 1 px change +2.5 points, an unscaled full-canvas copy
+7.5, the whole `bhDrawHist` +25.5: the image's turned, stretched draw was most of a step; the fixed cost of a change
small.

**Changed** (page only; no wire change, older receivers alike): `bhDraw` (the present on whole device pixels in
LIVE - `bhNowQ`, the pixel the present is in), `bhGlBlit` (new: the graph's image composed once at device pixels,
anchored to the image, copied unscaled - in `bhDrawHist` around the image's two `drawImage`s, which stay the fallback),
`bhDrawSoon` / `bhLiveTick` / `bhGovOk` / `bhGovSpan` / `bhGovProbe` (the governor), `bhOvDrawIf` / `bhDrawWfIf` / `bhWfSigOf`
(new: the overview and the lobe plot only when what they show changed). See "LIVE: one cadence" above for what a step
draws now. Not done: a cache of the other layers (the peak line's dash phase and the ruler's edge labels are not
shift-invariant, and the lanes are another work order's); the means' order (a) - do not repaint what did not change -
is met for the image, the overview and the lobe plot.

After, maximised: `bhDrawHist` 27.6 ms a step with the flush (55.9 before; the peak line 5.4, lanes 3.1, audio lane
1.3, the rest the clear, the copy and the tail), about 2 steps a second by the governor (cost ~40 ms of frame span);
docked 2560 x 1440: 15.4 ms (17.2), 2.7 steps/s.

**The budget** (`perf2.py`, 30 s a state, Bearings open in LIVE against closed at the same size; base and new
alternating, base 3 runs, new 2 runs, the median; "main" the renderer's main thread busy share by TaskDuration -
wall clock, inflated by the load -, "CPU" the same thread's CPU time from /proc):

| state | docked: main / CPU rise, base -> new | docked fps / long tasks | maximised: main / CPU rise, base -> new | maximised fps / long tasks, base -> new |
|---|---|---|---|---|
| 10 min | +12.1 / +6.9 -> +8.7 / +5.5 | 56.9 / 0 -> 57.5 / 0 | +24.7 / -9.0 -> +13.5 / -20.6 | 19.6 / 172 -> 30.2 / 50 |
| 1 h | +8.7 / +7.1 -> +9.4 / +5.9 | 58.1 / 0 -> 58.2 / 0 | +23.9 / -7.5 -> +14.0 / -20.5 | 21.9 / 165 -> 28.6 / 51 |
| 24 h | +6.3 / +2.6 -> +5.6 / +2.4 | 58.3 / 0 -> 58.7 / 0 | -3.1 / -29.4 -> +7.2 / -26.1 | 45.6 / 13 -> 33.2 / 15 |
| 2 min | +16.1 / +9.1 -> +10.4 / +5.9 | 56.1 / 1 -> 58.0 / 0 | +33.2 / -1.5 -> +15.7 / -21.6 | 15.7 / 242 -> 25.6 / 62 |
| 30 s (`BH_MIN_SPAN` 30) | +23.8 / +11.9 -> +9.1 / +4.8 | 53.7 / 0 -> 58.7 / 0 | +31.2 / -3.1 -> +13.5 / -20.8 | 17.2 / 215 -> 29.4 / 48 |
| Hide silence 10 min | +18.2 / +10.3 -> +11.0 / +5.2 | 55.2 / 1 -> 58.4 / 0 | +22.5 / -9.8 -> +13.4 / -19.9 | 21.0 / 170 -> 30.6 / 51 |
| Hide silence 1 h | +21.2 / +10.3 -> +9.8 / +4.8 | 54.3 / 1 -> 58.7 / 0 | +23.2 / -11.7 -> +15.2 / -19.6 | 18.2 / 167 -> 31.1 / 52 |
| Hide silence 30 s | +26.3 / +12.9 -> +14.5 / +5.9 | 51.0 / 2 -> 57.0 / 0 | +33.2 / -3.8 -> +15.7 / -20.2 | 15.3 / 220 -> 29.4 / 52 |

Loads: base 25-85, new 50-85 (the new runs had the higher loads). Maximised, closed itself ran at 19-27 fps with
these loads (the spectrum and waterfall at full size; covered by the maximised window they are not drawn - hence the
negative CPU rises). Not met: the +3 / +6 points (docked the window open with no step at all - 24 h - already costs
+5.6 by TaskDuration, +2.4 CPU: native work, the page's JS is under 1 % in a sampling profile), 57 fps maximised, and
<= 2 long tasks maximised: a step's frame there is ~40-55 ms of commit (`DoUpdateLayers`, the 2048 x 2492 canvas
copied to the compositor) at these loads - every step a long task. Only moving the image's layer with CSS (a
compositor-only transform, the graph's other layers on a canvas of their own) would avoid that copy.

**Smooth LIVE docked** (`t_smooth.py`: the graph canvas read every frame, 40 s at 10 min): new 5.4 / 5.3 / 6.0
changes a second, the gap between changes median 189 / 209 / 183 ms, max 528 / 504 / 501 ms (load 29-40); the base
page 6.7-7.0 a second, median 133-152 ms, max 314-356 ms (load 36-38 - its draws between pixel steps moved the
picture by fractions of a pixel). Rounding the present down hid up to a pixel of the newest data (3.0 a second,
max gap 1.5 s): rounded up since.

**The picture** (`t_pic.py`): in LIVE, the draw at the last step's present (A) against a draw from scratch at the
same present - the composition dropped (B) - and against the old drawing (C: `bhGlBlit` off), pixel for pixel; at
30 s / 2 min / 10 min / 1 h / 24 h with Hide silence off and on, across answers arriving, another lane selected, a
resize, Bearing colours switched and back. A = B in every check: docked 1600 39 of 39, maximised 2560 dpr 2 27 of 27
(and 21 of 21 earlier), phone 412 dpr 2.625 21 of 21 (no tolerance needed; a repeat draw identical too). Against C
(the old turned `drawImage`): differences in up to 23069 px maximised, 99 % of them a pixel taking the colour of a
neighbour - a cell edge that falls on exactly half a pixel rounds the other way - and the image's newest column's
antialiased edge (<= 26 of 255). The composition's first version, anchored to the present, failed A = B in 14 of 39
checks maximised (cell edges one pixel apart): anchored to the image since.

**One-off stalls** (`t_stall.py`, maximised 2560 x 1440 dpr 2, the longest task from the action to 6-15 s after it,
median of 3 runs, base -> new, load 55-73): opening the window 135 -> 153 ms; 30 days 91 -> 80; All 125 -> 92; Hide
silence on 132 -> 97, off 119 -> 81; another lane 137 -> 94; a drag into the past 118 -> 117; play 138 -> 127; play
with `bearing_audio` failing (a network error) 138 -> 124 - 4 requests in 15 s on both pages, no storm, the clock
plays on -; a reconnect 145 -> 115. At these loads every frame of the maximised window that changes the graph is a
long task (the commit above), on both pages; the count of long tasks after each action fell to a third. Opening
the window: its first frame (a ResizeObserver callback's draw ~59 ms and the commit ~62 ms) - with the composition
made in it, not cut.

**The receiver A/B** (TEST builds of 29a372d0 (A) and 06ad8efa (B), each with its own page, the user's settings, a
fresh copy of the store each start, the fake heimdall; A B A B A B, 2 min with no page and 2 min with a page in LIVE
maximised; CPU of the receiver's threads from /proc, the feed's inter-arrival at a raw WebSocket client):
CPU no page A 40.4 / 42.4 / 40.2 % (load 41-64), B 41.9 / 42.8 / 39.7 % (load 48-67); with a page A 41.6 / 43.0 /
41.7 %, B 42.9 / 42.7 / 43.4 % (load 46-73); the main thread ~30 %, `baud-dsp` ~11 %, `bhist-store` 0.1-0.2 %.
The feed: spectrum frames median 50.0 ms, p99 55-60, max 59-81 ms; audio median 40.0 ms, p99 45-61, max 50-73 ms;
the DoA frames 200 ms, p99 206-212 - alike on A and B (B's audio p99 55-60 ms in the rounds with load 50-73). The
receiver neither costs more nor stalls the feed: the stalls the user saw are the page's main thread.

**Not tested**: a real browser with a GPU canvas; the user's own machine; the Wideband / sweep / independent modes
in LIVE; a recording replay (File) with the composition (it draws through the same `bhGlBlit`).

### The look: the strip in one place, 30 s, the selection, the refused audio request (2026-12-16; work order TL2_LOOK)

The user: "The waveform image looks like it's always clipped, it basically looks like a solid bar. 2) Let us zoom in
further that 2 min, maybe down to 30s. 3) Keep the audio bar in the same spot always, and make the decimator selection
a little more obvious looking." The waveform's drawing (the mean on a linear scale, the receiver's `avg`) is in
bearing-audio.md (section 3 *The envelope*, section 4, section 8 *The waveform strip*).

- **30 s** (`BH_MIN_SPAN` 120 -> 30): every way a span is set reaches it - a "30 s" preset first in `#bh-zooms`, the
  wheel and the pinch (both clamp to `BH_MIN_SPAN`), `bhViewSet`, and the saved view (`kraken_bh`'s span was read
  with a 120 s floor of its own: now `BH_MIN_SPAN`). The timeline has no zoom keys (the menu, the wheel, the pinch, the
  overview's keys). `bhSpanName` says "30 s" / "90 s". A replay / a file view keeps its own limits (`bhRvSet`).
  Every question the timeline sends at 30 s is one the receiver takes (its parsers take spans from 1 s): `BRG_HIST_Q`,
  `_LANES` (uniform, at least 16 columns - `bhLnColsOf`; with `P<f>`), `_IDT`, `_RUNS`, `BRG_AUD_ENV` uniform and
  segmented - no receiver minimum moved; yesterday's receiver (06ad8efa) answers the same questions at 30 s too.
- **The lanes' columns at 30 s**: with rows of a second and fewer seconds than plot pixels the lanes are asked a column
  EXACTLY a second (`bhLnColsOf`: the seconds of [floor(t0), ceil(t1)) - 31 while following a 30 s view). They were
  asked `ceil(span)` columns over that, 31 s in 30 columns of 1.033 s: drifting against the seconds, a heard second's
  colour up to a column late at the view's right (15 px at 30 s docked). Not changed: with the store's rows every 5 or
  10 s (`LOG_INTERVAL`) the lanes' columns are not on the rows' grid (16 columns over 31 s, or 24 over 121 s) - a
  lane row's colour edge can fall inside a row, at 120 s as before (t_rows: 4 of 281 / 18 of 131 rows at 120 s, 12
  of 53 / 2 of 20 at 30 s); the graph's rows are on the grid at every interval.
- **LIVE at 30 s** (`bhTickStep`): a step a device pixel up to 10 a second as before; a faster view steps about
  `BH_TICK_PX` (3) device pixels, at most `BH_TICK_MAX` (20) a second, never under 10 a second (docked 1600 x 1000:
  15.5 px a second, 10 steps of 1.55 px). The lanes' tail every clamp(span / 40, 1 s, 5 s) (above, F-A).
- **The strip in one place** (`bhLnLay`, `bhLnRowAt`, `bhGeom`): right under the graph, above ALL the rows, whichever
  row is selected and however many rows / sub-rows there are; its label "Audio D1" (two lines or the name alone as
  the room allows; bearing-audio.md section 8). The rows keep their order; a replay / a file's well stays under its
  row. A press, a drag, a hover on the strip act on the selected row, as before.
- **The selection** (the lane names in `bhLnDraw`; `BH_LN_SELBAR`): the selected row's name bold in a filled accent tag
  (`--ac-d` behind `--t0`), a 3 px `--ac-l` bar at the row's left edge in the gutter, a 1 px `--ac-l` frame in the gaps
  around the row (the light blue `BH_LIVE_COL` outline before); the other names a step dimmer (`--t5`; a lane not
  recording `--l5` as before). The rows' data is never dimmed or recoloured. `bhLn.selMk`: what was drawn (tests).
  The page has no light theme (drive mode's "Day" look does not show the timeline); `tools/theme_palette.py --check`
  OK.
- **The audio request refused by the browser** (`baFetch`, `baNetWhy`, `baDownload`, `bhReplay`): a `bearing_audio`
  (or export) fetch failing as a network error - a `TypeError`, not our timeout or abort, not an HTTP status - while
  the page's WebSocket is open is the browser refusing a NEW secure connection to the receiver (the user's console:
  `net::ERR_CERT_AUTHORITY_INVALID` on `bearing_audio` while the page and its socket worked): the replay status says
  so and to install the receiver's certificate (Setup Settings → Certificate → Download CA certificate, then Install
  on a device) and reload, instead of "Failed to fetch". Asked again after 5 s, doubling to `BA_CERT_RE` (30 s) while
  it keeps being refused (before: 1 s doubling to 8 s); with the socket closed it is "the receiver did not answer" as
  before. The Download and the DoA log's export say the same.

How it was tested (TEST builds `kdui_new` / `kdui_old` = 06ad8efa, scratch `ui/`, the fake heimdall's FM scene with
three VFOs recording, a copy of the user's store; headless Chromium, `--mute-audio`; load 15 - 70 from other jobs):

- **The strip in one place, the selection** (`t_layout.py`, LIVE 10 min, D0 - D2, real clicks): the strip's y the
  same for every selected row without and with sub-rows (stubbed `bhIdSubIds`), the rows in list order, a click on a
  row selects it and one on the strip or the graph keeps the selection, the marks in the canvas' pixels (`--ac-l` bar
  and frame, `--ac-d` tag) on the selected row only: the base page 22 of 27 (the strip moved with the selection: y 61
  / 82 / 103; no bar, no tag), this page 27 / 27. Pictures docked, maximised and at phone width (390 x 844 ratio 3),
  with 1, 3 and 12 VFOs, sub-rows and Hide silence.
- **30 s, the rows** (`t_rows.py`, maximised, PAST over the newest 30 s, the peak line off, the store's rows every 1, 5
  and 10 s by `LOG_INTERVAL`): within each store row's pixels one colour on the graph at 7 heights and on every lane
  row - the graph 353 / 59 / 20 rows, none wrong at any interval; the lane rows at 1 s none wrong once the lanes were
  asked a second a column (above); at 5 / 10 s the lanes' columns off the rows' grid as at 120 s (above). The ruler's
  faint tick lines are at the page clock's whole seconds (the receiver's less `bhClockOff`, here -0.36 s): at 30 s a
  tick line lies ~5 px inside the second it names - by design (the labels are the page's time), more visible at 30 s.
- **Every question at 30 s answered** (`t_q30.py`, LIVE and PAST, Hide silence off and on: the page's questions and
  the socket's answers by kind; `t_rx30.py`: BRG_HIST_Q uniform / with a frame / segmented, BRG_HIST_IDT uniform and
  segmented, BRG_HIST_ACT, 30 s, on the socket): all answered, none refused, on this receiver and on 06ad8efa's.
- **LIVE at 30 s** (`t_live.py`, docked 1600 x 1000, three VFOs recording, 20 s a view, 30 s and 10 min in turn three
  times; the machine at load 33 - 52): 10 steps a second of 1.55 device px (15.5 px a second); questions 1.8 - 2.8 a
  second at 30 s (at most 3), 1.1 - 1.55 at 10 min (Hide silence 1.35 - 1.9; the base page on the same scene 1.15 -
  1.35, Hide silence 1.1 - 1.25 - the tail at 10 min is every 5 s on both; the difference is Hide silence's re-ask of
  the whole view when a new heard stretch changes the axis' shape, which follows the scene's keying, 2 in 30 s in one
  sample); an unselected row's newest data at most
  1.0 - 2.5 s behind the present at 30 s (the tail's end sampled every 250 ms, + the store's ~1 s; the bound 3 s),
  3.0 - 3.4 s at 2 min (5 s), 4.8 - 6.0 s at 10 min (7 s), 4.5 - 6.8 s at 1 h (the tail every column, 7.7 s). The
  main thread's busy share (CDP `TaskDuration`) at 30 s against 10 min: +4.0 / +2.7 points median in the last run
  (off / Hide silence), but +7 / +6 over the earlier runs, every pair between -11 and +20 - the load moves it more
  than the view does; the page's own drawing (`bhDraw` timed) 21 - 34 ms a second at 30 s against 9 - 19 at 10 min
  (+1.0 to +2.1 points: 14 draws a second against 5). Not settled on this machine.
- **The refused request** (`t_cert.py`: Chromium fails every `bearing_audio` request as a network error -
  `Fetch.failRequest`, ConnectionRefused - while the page and its socket work; PAST, playing over recorded audio, 40
  s): the base page 0 of 6 ("the receiver did not answer", 7 requests at 0, 1, 3, 7, 15, 23, 32 s); this page 6 / 6
  (the status, the transport's line and the Download say the browser refused the connection and to install the
  certificate; 4 requests at 0, 5, 15, 35 s). The status line read with the output's own fault (`baCk`: a muted
  headless output stalls, and that is said first) set aside.

### Closed lanes leave the view, each row its own waveform, the lobe in the DoA window (2026-12-17; work order TL3-ROWS, from 92694077)

The user: "If a decimator closes, once its data is outside of the current timeline zoom, that timeline should
disappear from the view. But then if we zoom out and it's in view, it should reappear"; "Just show the waveform in the
decimator timeline row. If audio is not recorded, show a solid bar"; "I think we don't need the DoA plot within the
bearings window. We can just view it in the DoA and Map window."

**1. A closed decimator's lane is listed exactly while the view holds something recorded of it.** "The view" is
`bhLnHull()`: the view's [t0, t1], with Hide silence the hull of the stretches it shows (`bhSil.lay`, null when it
shows none). `bhLnInView(v | 'E')` asks the lanes' answer's and the LIVE tail's blocks (`bhLnBlocksMeet`, the end
cached on the list); the Earlier lane also counts its columns not known yet. `bhLnBuild` lists an open decimator's lane
always, a closed one (`bhLn.seen`, or named in the answer) and the Earlier lane only while in view; its signature holds
the in-view list and `bhLive()`, so the list is built again when a lane enters or leaves - nothing else changes: the
rows under it move up, the hit tests (`bhLnRowAt`) follow the same list. Following the present a lane leaves when its
last recorded second passes the view's start (checked on each LIVE step, the tail every 1 s at 30 s); a zoom out lists
it with that view's first answer. The selected one: in LIVE it leaves as the others and the selection passes to what
a fresh page selects (`bhLnLeft`: `bhUi.vfo` null - the spectrum's active decimator -, the Earlier lane's `bhUi.tk`
cleared); in a stopped view (PAST) it stays while selected (as before: a lane picked and looked at is not taken away).
A tail's merge (`bhLnOnTail`) now ends the old tail's blocks at the new tail's start: while the receiver still held
the closed decimator's track (GONE_MS, 3 s) it drew its run on to the present; the new tails say where it really ended,
so the lane leaves by its true last second (before: 1-2 s late, never once the old tail had the run up to the
present). A receiver without the lanes' wire (before 29a372d0): as before.

**2. Each row shows its own decimator's audio.** The strip above the rows (`baWaveDraw`, `baWaveH`, `R.ay` / `R.aw`)
is gone; `bhLnDraw` asks `baRowsPrep` once a draw (the grid, the question, `baWaveG`) and, after each row's bar,
`baRowWave` draws that row's waveform over it: the mirrored linear waveform of the strip (the RMS `avg` as the body,
the peak as a tint at `BA_WAVE_PK`), in the colour that column of the row has (the bar's: the bearing's with Bearing
colours, the frequency's tint without, merged grey), on the row's ground (`baRowGround`: what the lane shows where
nothing was heard - its run's tint at 0.3, outside a run the lanes' dark), drawn as masks: where heard, the ground
put back outside the peak and at 0.55 between the body and the peak, so the bar's own colour (with its strength and
the selected lane's graph rows) stays the body; recorded where nothing was heard: the ground, the waveform in
`BA_ROW_NEU` (grey); heard but no level (recording off, trimmed, not known yet): the bar as before; nothing heard
and no audio: as before. The rows may be taller (up to `BA_ROW_BIG` 24 px, 28 maximised; the lanes up to 50 % of the
canvas where they were 40 % - the strip's room), the plot keeps `BH_LN_PLOT`. The wire: ONE question for every row
shown (`BRG_AUD_ENV ... M<lane>.<lane>...`, status `audio.env` 4; `bearing-audio.md` section 4), on the strip's cadence
except in LIVE: its tail as often as the lanes' own tail (`baRowsEvery` = `bhLnTailEvery()`, at least 1 s: 1 s at 30 s,
5 s at 10 min - a row shows audio where its lane says it was heard, so a finer cadence drew nothing sooner) and past the
present by two of those periods, at most 5 s (the columns past the present come back `--`; every row's cost bytes).
Measured with the strip's 1 s / 5 s: +20 % bytes at 10 min docked (the budget's limit 15 %); with this: below.
Older receivers: env 3 (92694077) and env 2 (06ad8efa) - the selected row asks `L<vfo>` as the strip did and shows
its waveform (env 2: drawn from the peaks), the other rows their bars; no envelope (29a372d0) - every row its bar.
Where the strip's parts went: the level tooltip (`baWaveTip`: "Audio D1 · time · audio recorded a – b · MHz · RMS ...
dBFS · peak ..." or "from the peaks", "nothing heard") is the row's under the pointer; the amber Mark frame
(`baRowsMark`) is drawn on the selected row; presses, drags and hover were the row's already; "not known yet" shows
the bar (the hatch was the strip's); the test handles: `baWaveG` (now `{.., rows: [{key, name, nm, x0, y, h, col, am,
pk, act}]}`), `R.au` (2 = rows with audio), `R.ay` = `R.la0`, `R.aw` 0. The replay / file well (`au` 1) is as before.

**3. No lobe plot in the window.** `#bh-wf`, its caption and `bhDrawWf` / `bhWfSigOf` / `bhDrawWfIf` are gone; the
readout `#bh-view` and the chips keep one line over the graph (`.bh-pane-w` 20 px: the moment's time, subject,
bearing, confidence, the waiting / gap words - `bhLiveLine` for LIVE; the full text as its title when cut), a chip
press picks as before. The graph takes the pane's width. `BRG_HIST_LIVE` is still asked: the graph's live tail
(`bhLtGet`), Hide silence's live runs and the clock's bound use its frames - only the plot's drawing went. In the past
(the window open, its clock not LIVE, not a file) the MUSIC DoA window's plot of the selected decimator
(`bhDoaPastDraw`, asked first by `PolarPlot.draw`) shows the playhead's stored lobe (`bhPin`, the graph's frame turned
back: a bearing b from north at the moment's heading h is the MUSIC azimuth h - b) in the moment's amber with its peak
line and the IDs' marks, and a badge "Past · time · bearing · LIVE" (`bhDoaBadge`, the map's style); "nothing heard
then", "waiting for the receiver…" when so. LIVE, the window closed or a file shown: the plot draws as before, pixel
for pixel (tested). The MUSIC readout under the plot stays live. The elevation plot (3-D arrays) stays live: no
elevation is stored. A 250 ms poll redraws the plot and the badge when what they show changes.

How it was tested (the TEST receiver on 29800, the kit's FM scene: three NBFM transmitters at 60 / 210 / 300 degrees,
audio recorded; the load 23 - 41 on 16 cores; the base = 92694077's page on the same receiver unless said):

| test | base | this |
|---|---|---|
| `t_close.py` 30 s LIVE: D2 closed by its card's x, leaves after its last second passed the view's start, 10 min back with its blocks, 30 s gone | never left | left 0.0 s after its last second passed, back in 0.01 - 0.46 s, gone (plain, Hide silence, selected) |
| `t_earlier.py` the Earlier lane (an Earlier run added to the page's answers - no store has one, the clock cannot be moved): leaves, back at 10 min, PAST + selected stays | never left | 0.08 - 0.23 s, back 0.4 s, stays in PAST while selected |
| `t_rows2.py` every row's waveform (middle line vs edge in the heard columns), no strip, recording off by its switch: bars after it | strip (aw 40), 0 % | aw 0, 100 % in each row; bars after the switch, waveform before |
| `t_doapast.py` no `#bh-wf`, graph = pane width, readouts LIVE / PAST / gap, DoA plot in PAST at 60 / 210 / 300 deg, badge and time, LIVE again, LIVE pixels | fails (#bh-wf, no stored lobe) | peaks 60.0 / 210.0 / 300.0, badges, hashes equal to the base's |
| `t_compat2.py` this page on 92694077 / 06ad8efa / 29a372d0 | - | env 3: the selected row's waveform; env 2: the same from the peaks; none: bars |
| `t_journey3.py` the order's three journeys, clicks and the wheel only, a fresh profile | - | 21 / 21, twice |
| `t_close.py` at 10 min, the real 10 minutes | - | left 0.11 s after its last second passed, 600.5 s after the close |
| `t_close.py` Hide silence and the closed lane selected together (`bhLnHull` read the runs through `bhSilAns`, whose subject asks `bhVfoDec`, which asks the hull: a loop - it reads `bhSil.ans` now) | - | before the fix: "Maximum call stack" at the first draw; after: PASS |

The ResizeObserver message "loop completed with undelivered notifications" comes on opening Bearings on the base page
as on this one (a window error event; the journeys set it aside).

**The budget** (`budget2.sh`, `bud.py`: 92694077's page and this one alternating on this receiver, 3 rounds of 30 s a
state, LIVE, three decimators recording audio; medians; the load average beside each pair):

| measure | 92694077 | this | load |
|---|---|---|---|
| timeline questions /s, 10 min (docked / maximised) | 1.16 / 1.13 | 0.80 / 0.76 (limit 1.5) | 13 - 35 |
| timeline questions /s, 30 s | 2.16 / 1.99 | 2.29 / 2.13 (limit 3) | 13 - 34 |
| `BRG_AUD_ENV` /s, 10 min / 30 s docked | 0.56 / 0.73 | 0.20 / 0.86 | |
| bytes /s of the history's answers, 10 min, 3 rows (docked / maximised) | 1294 / 1368 | 1021 / 1150 (-21 / -16 %; limit +15 %) | 13 - 35 |
| bytes /s, 30 s (docked / maximised; not in the budget) | 2644 / 3209 | 3856 / 5438 | |
| docked 1600 x 1000: main thread busy, 30 s / 10 min | 40.1 / 38.6 % | 40.8 / 37.6 % (limit +3 points) | 15 - 35 |
| docked: frames /s, 30 s / 10 min | 59.5 / 58.9 | 59.0 / 59.5 | |
| maximised 2560 x 1440 ratio 2: long tasks / 30 s, 30 s / 10 min | 7 / 7 | 7 / 10 (1.0 / 1.43 x; limit 1.5 x) | 12 - 31 |

Two changes came from the budget: the rows' LIVE tail on the lanes' tail cadence (above; before it +20 % bytes at 10
min docked), and `baRowGround` colouring a block once, not every pixel (it built a colour string a pixel: 1.23 ms a
row a draw, bhDraw 6.4 ms against the base's 1.7 at 30 s docked; after: 0.09 ms a row, bhDraw 2.5 ms; before it the
docked main thread was +7 / +8 points). The governor (`t_gov2.py`): all pass. The picture test (`t_pic.py`, docked
and maximised, 30 s - 1 h, Hide silence off / on, lanes, a resize, colours): a step draws exactly as a draw from
scratch in every check (AB 0); its third comparison, with the old turned drawImage (`bhGlBlit` off), differs in 1 -
3 pixels at 10 min / 1 h docked and for a third lane selected (99 docked, 1978 maximised, nearly all a neighbour's
colour - sampling across a cell's edge), where 92694077's page in its own layout has none: the graph's height
changed with the rows (no code of the graph's image changed).

**Round 2 (2026-12-18, work order TL3_ROWS_R2, on 56e789da).**

F1 - a row's audio reads as a clip on a track. The rows drew the waveform on the row's ground, the dim frequency tint
(D1: a green body, a dim green peak band, the brown tint around them - three tones in 20 px, it read as speckle; with
Bearing colours off orange on brown). `baRowWave` now puts the strip's neutral dark (`baCol.well`, the `--s0` token the
strip's ground was) around the body and, at the strip's strength (`BA_WAVE_PK`), around the peak band, in every column
that has audio - heard, or recorded where nothing was heard (the grey waveform). The dim tint stays the ground where
the decimator recorded without audio (silence, squelch closed); the solid bar where it was heard without audio, also
for the second or two after a transmission ends; a heard column whose audio is still on its way (LIVE) shows the tint.
No frame is drawn around the audio stretches; the frequency tags are drawn over the rows as before. The draw's cost
(`prof_rows.py`, docked 1600 x 1000, 3 rows of programme audio, LIVE, two rounds each, load 16 - 19): `bhDraw` 1.68 /
1.68 ms (56e789da) and 1.72 / 1.80 ms (this) at 30 s, 1.97 / 2.08 and 2.05 / 2.07 ms at 10 min; `baRowWave` 0.25 -
0.29 ms a row both. The picture test: a step = a draw from scratch (below, on the merge).

F2 - the readout on the caption's line. `bhWcapFit` puts the readout (and the IDs' chips) at the right of the caption's
line (`.bh-wcap`: the readout line out of the flow, over the caption's empty end) when the caption's words, the
readout's whole width and at least `BH_WCAP_CH` (140) px of the chips fit; else their own line above, as before.
Nothing is cut in either place (the readout's title holds its words, as before). Back onto the caption's line only
with `BH_WCAP_HY` (24) px to spare: a readout's numbers changing width do not move the graph. Measured when the
readout's or the caption's words or the chips change, and when the graph's width changes (`bhSizeSeen`). `t_wcap.py`
(the programme scene, 3 rows, 30 s, LIVE and PAST, 9 s of sampling each: no cut, no overlap, no switch back and forth):

| layout | 56e789da | this, no IDs | this, 4 IDs (stubbed) |
|---|---|---|---|
| docked 1920 x 1080 / 1600 x 1000 / 1366 x 768 (the window 890 / 704 / 568 px) | own line; plot 54 px, rows 21 px | caption's line; plot 68 px, rows 24 px | 1920: caption's line, chips 267 - 371 px; 1600: caption's line in LIVE (chips 202 px, scroll), own line in PAST (its readout is longer); 1366: own line |
| docked 1100 x 800 (414 px) | own line; plot 53, rows 12 | own line (as before) | own line |
| maximised 2560 x 1440 | own line; plot 1118 | caption's line; plot 1141 | caption's line, chips 365 - 396 px |
| phone 390 x 844 | own line | own line | own line, the chips scroll |

The ID chips stay with the readout: on the caption's line with it where it moves there (they scroll in what is left,
at least 140 px), else on its own line after it.

F3 - removed: `baLineOf`, `baLaneFeed`, `baLaneAsk` and their state (`baLane`, `baLaneW`, `baLaneWT`, the audio queue's
`lane` kind), `baHatch`, `baWavePaint`, `baWaveMs`, `bhBcSelAt` / `bhBcSelAtA` (the strip's colours), `bhLowFit` /
`BH_LOW_H` and its ResizeObserver (`.bh-low` had no CSS left), `baCol`'s strip colours, `bhGeom`'s `R.ay` / `R.aw` /
`g.aw` (the tests read `R.aw` as 0: now absent). Kept: `BA_LANE_DEB` / `BA_LANE_MAXW` (the rows' debounce), `g.ax0`
and `BA_LANE` (a replay's well). Dead before this work and left: the `tk` class of the old lobe pane, `baLaneAsked`.

F4 - "a just-closed lane's previous selection can flip" (`t_flip.py`: D2 selected at 30 s LIVE, closed by its card's
x, the selection and the graph's subject polled every 50 ms; then a zoom out to 10 min at +20 s). 92694077: at +52 ms
the selection goes to D0 and the graph to D0's history (`bhVfoDec` keeps a closed decimator only once `bhLn.seen` has
it, and `seen` is filled only by a lanes' answer that lists it closed - the answer had it open), while `bhUi.vfo`
stays 2; the next lanes' answer (here the zoom out, at +20.5 s; in LIVE any new answer - a span change, a reconnect)
lists D2 closed, `seen` takes it and the selection jumps back to D2 with no press. This work (since 7eaa8c6a:
`bhLnClosedHas` also takes a lane the answer names) keeps D2 selected through the close and the zoom out; following
the present it leaves with its lane (item 1) and hands the selection on once (`bhLnLeft`: `bhUi.vfo` null). Fixed by
item 1; nothing more changed.

Found on the merge with tl3-rec-a (2026-12-18), both on 56e789da's page too, both fixed on this branch:
- The hand-over could be lost with Hide silence on (`t_close.py silsel`: 1 run in 3 on 56e789da's page, the closed
  lane selected again by the zoom out's answer - the flip above by another way). `bhLnLeft` runs from a timeout after
  the build that dropped the lane and asked `bhLnHull` again; a new runs answer between the two builds Hide silence's
  layout again and the hull can be a moment wider, so the lane still met it, nothing was handed on and nothing
  retried. The build's hull is passed to `bhLnLeft` now (6 runs of sel / silsel / sil after it: no flip).
- In PAST, another decimator selected left the old plot's "Past" badge until the 250 ms poll (`t_doapast.py`: "a
  badge on another plot", 1 run in 4 on either page). `bhDoaPastDraw` hides the others' badges when it shows its own.
- Seen, not changed: with Hide silence a closed lane can come back for a moment without a zoom when a new runs answer
  widens the hull of the shown stretches back over its last second (the hull is the rule: item 1); 1 run in 6.

**Round 3 (2026-12-18, work order TL3_ROWS_R3, the orchestrator's acceptance on fa41e6cb).**

D1 - after a decimator was closed the other rows drew their new seconds as the ground only, for a minute. The cause
was the receiver, not the page: the closed VFO's pre-roll ring stayed in the audio thread's VFO list, and `final`
(publish_floor counts each ring's first block) stood still at the close until the entry went 60 s later. Past
`final` every lane's levels are "not known yet" (`baRowLvl`), so the rows showed the ground, and the page's tail
questions began at the answer's last column before `final` - the same t0 every time, the question growing with the
view (677 columns x 3 lanes every 2 s). Now the ring is let go once the stream is 2 s past its newest block
(`RING_STALE_MS`, bearing-audio.md section 7); the status' `final` stays 4.3 - 4.6 s behind the wall clock through a
close (it fell 1 s a second before). The same held for any way a VFO's blocks stop while its entry stays: a
decimator's DoA off, the tap's decision. `t_wavehold.py` (uk/e2e): D1's row's newest 25 s less the newest 4 s (10 s
at 10 min - the rows' tail every 5 s there) >= 90 % waveform columns from 6 s after each event, and never one t0 in
more than 3 consecutive LIVE questions, through closes (unselected while its audio arrives, selected, Hide silence
on, a squelch never open, set to Digital, a second close), the rows leaving, zoom out and in, the Audio switch off
and on.

D2 - the selected row's newest seconds showed a bright solid block: its bar there is the graph's rows (heard before
the lanes' tail says so - act -1), which baRowWave left as the bar, "heard, no audio" for audio on its way.
`bhLnDraw` passes where the rows begin and baRowWave draws the ground there too while audio arrives
(`t_selnew.py`: the solid share of D1's newest 3 s selected 0.78 -> 0.001, the clock in PAST with the view at the
present 0.77 -> 0.001).

D3 - how far the waveform trails the present in LIVE (`t_lag.py`: seconds from the view's end back to the newest
waveform column of an always-open row, 4 a second). Three things bound it: the store's `final` (the stream clock's
HOLD_MS 2 s - longer while a late episode is open -, the chunks' commit every 1 s, the decimators' delay and
FINAL_MARGIN_MS: 3.4 - 4.5 s behind the wall clock here, up to ~6 s with every core busy), the rows' tail cadence (a
question every 1 s at 30 s, every 5 s at 10 min; the answer's columns past its `final` stay unknown until the next
one) and the draw step. A fourth made the long tails: while an answer's `final` did not move the next question waited a
doubling gap (2, 4, 8 s) - and two answers a second apart can meet the same `final` (it moves in 1 s commits), so now
and then the edge trailed by a further 2 - 4 s with the store's `final` already past it. Now the status' `final` past
the answer's ends that wait (dbg_lag, maximised, after the Audio switch on: p95 5.57 -> 4.60 s, max 7.39 -> 5.00 s).
Five minutes each (programme scene, D1 selected; load 4 - 18): steady LIVE median / p95 / max docked 3.74 / 4.39 /
5.56 s (92694077's strip 4.33 / 9.50 / 16.09), maximised 3.94 / 4.92 / 8.04 (3.89 / 4.98 / 7.96); from 10 s after
the Audio switch on, a close, a zoom in at most 5.3 s (92694077 after a close: 25 s - its receiver held `final` as in
D1). The tail questions at 30 s after a close (`t_qrate.py`): 0.95/s, 1.6 kB/s, one t0 never twice (fa41e6cb: 0.50/s,
3.8 kB/s, one t0 12 times); at 10 min 0.20/s, 0.1 kB/s on both.

Also found: in PAST the DoA plot of the decimator selected before could keep its "Past" badge - a moment answered late
for it drew that plot between two polls, and the badge was hidden only when the poll's decimator changed; it stayed
on into LIVE (`t_doapast`, 1 run in the round's battery). Each past draw and each poll now hides every badge but the
drawn plot's (4 runs of 4 pass).


### Audio quality: the recorded audio's bitrate a setting (2026-12-18; work order W7-AUDQ, from 59a8edfc)

What: the bearing audio's Opus bitrate, a fixed 16 kbit/s before, is a saved setting - `BRG_AUD_KBPS:<6 - 64>`
(`brg_aud_kbps`, default 16), the status' `audio.kbps`, and "Audio quality" in the Recording popover's Audio box (8 /
12 / 16 / 24 / 32 / 64 kbit/s, each with its use and the measured MB an hour). A running encoder follows from its next
packet; recorded audio stays as it is. A WBFM run is coded fullband from 24 kbit/s and as music at 64; at 16 and below
the encoder is byte for byte the one before.

Why: the user asked what compresses the recorded audio and for the amount as a setting - less disk for long unattended
recording of speech, better sound for broadcast.

Tests (bearing-audio.md section 7, *Audio quality*, has the tables): on a clean build of the commit with the fake heimdall, one WBFM
decimator always open: the store grows 5.08 / 7.61 / 13.84 / 15.15 / 17.36 / 31.93 MB an hour at 8 / 12 / 16 / 24 / 32
/ 64 kbit/s (before: a fixed 16 kbit/s, 13.84 MB/h - a 16 kbit/s chunk fills a store page of its own, so 24 costs only
10 % more); the encoder's CPU 2.0 - 5.8 ms per s of audio at every setting (4.8 at 16 before); a change while the
squelch is open: the chunks stay contiguous to the packet, the page plays across it (one segment, no decoder reset), a
saved recording's Ogg spanning three changes decodes in ffmpeg to the millisecond; the status' rate follows within its
600 s window; restart, a missing or bad settings value (16 and one line), refusals, a debug playback (the user's value
back within 1 s), an old page on the new receiver and the reverse (no error, no control); the orchestrator's journeys
pass as on the base (t_rec 44 / 44, t_journey_m1 41 / 41 and 39 / 39, t_acc_fm 46 / 46, t_wavegap 0.32 / 0.36 s against
the base's 0.31 / 0.31 s). WBFM band and signal decided by measurement (log-spectral distance, segmental SNR, band
coherence; no listening test was possible). Not run: a Pi, a real KrakenSDR.

### The text short and succinct (2026-12-18; work order W7-TEXT, from 5dd0d04c)

What: every word a user reads in the Bearings window (head, captions, overview, graph, lanes, transport, its menus and
file lists, the replay shown in it), the Recording and Export popovers, the Recordings dialog, the Past badges, the
replayed-audio bar, their dialogs, and the receiver's refusals / errs the page shows (`bearing_recs.cpp`,
`bearing_history.cpp`, `bearing_audio.cpp`) - rewritten to `sidebar.md` *Text length*. Why: the user, "way too wordy
... short and succinct".

How: the strings were extracted as units, rewritten in a map (old exact text -> new; 1757 entries, 544 changed) and
applied by a script that finds every place first and reports a string it no longer finds, so a moved tree can be
rewritten again. Text only: with every text blanked the old and new page and the three .cpp files are identical, but
for 12 clauses dropped with their `${...}` / `+ x +` pieces (each reviewed). A second check ran every regex literal and
compared literal of the page against every old and new text: it found the archive errs' ends `: the rotation waits` /
`: the rotation goes on without it`, which `bhArchWait` / `bhArchLoss` read - kept (rule 9 there).

Figures (visible characters, per kind as extracted; before -> after): all in scope 74,080 -> 41,783 (56 %);
tooltips 208 (168 changed) 19,614 -> 8,751, median 76 -> 42; the long `?` tips 9,010 -> 1,080, median 346 -> 135;
messages 1,887 -> 1,323, median 31 -> 23; dialogs 2,964 -> 2,258; refusals / faults 11,167 -> 10,199; notes,
captions and other text 28,056 -> 17,035. The walk over every control (title || data-tip, ? tips) at 1600 and 390 px:
the longest tooltip 744 -> 201 (`#bh-rec`, the head's composed status; every other one <= 88), the longest `?` tip
1,074 -> 242; no title, aria-label or text newly empty.

Tests: a clean build of the tip; the page loads with no console error but the usual ResizeObserver note. Raised once
on the test receiver: the five span limits (lanes, runs, moments, a moment's IDs, ID traces), the current recording's
Delete, a just-ended recording's Delete. The orchestrator's journeys on the programme scene: `t_rec` 39 of 44 (base
43 of 44) - three assertions hold the old words ('present recording' in the Delete's reason, the dialog titles
'Delete the recording' / 'Rename the recording'; the rename's and Esc's checks follow the last); both runs saw audio
chunks dropped (3 / 1, load 6 - 7). `t_journey_m1` 40 of 41: the size check compares the top line's MB with MiB (3.2
against 3.04; that code is unchanged). `t_banner` 19 of 19, after its tooltip got "the spectrum stays live" back.
`t_wavegap` longest gap 0.24 s (base 0.32 s). `t_acc_fm` stops on both pages at `#bh-zooms button[data-s]` (the
zoom buttons are in the Time shown popover now).

Round 2 (on 0e6e4de9 - W7-DEL, W7-SCOPE, W7-AUDQ and the heat map's compression merged): the map applied again by
script, not merged by git - 563 places; not found 3, all strings W7-DEL had rewritten (the list's reason for the
current recording, the receiver's settle refusal, now gone), left as merged. A second, small map: "current recording"
in W7-SCOPE's strings too ("Showing the current recording.", "Current only"); one name for the list, "Files on this
receiver", and one for the way there, "… → Open a recording file"; "new recording" capitalised only as the button's
name. The checker: identical outside text but the same 12 clauses. A second commit by hand removed what the
shortening left in the code - empty literals, `(x ? '' : '')`, a trailing `+ ''`, `"" + why`, and `settle` /
`SETTLE_REC_S` that nothing read any more. Clean build of the tip; the walk at 1600 / 390 px on the merged page against
0e6e4de9's: no title or text newly empty, every tooltip <= 88 but the head's composed status (201).

