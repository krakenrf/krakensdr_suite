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
    `tid` is the talker ID ("" = the VFO's whole signal): per-talker
    histories (doa-per-talker) can be added with the same key as the heat
    maps' (VFO + talker) - not built. The legacy rows join the track of
    their VFO and frequency like the seconds.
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
  heading used (`hdg`, flags F_NORTH / F_COMPASS / F_STATIC), and what every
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
- Left column (`.bh-side`): the VFO select; the span (10 min .. 90 days;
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
- Every control has one home (2026-11-22, stage 2): the DoA Recording box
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
    each row's lobe turned to compass bearings by its heading (array angles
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
    compass bearings · 12:00 – now" (the recording) or, amber with the
    replay icon, "Replay · 433.0500 MHz · D0 · compass bearings · 24 Nov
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
  names R1 ... are its checks'):

  | Transition | After it |
  |---|---|
  | A file opened - Open, a drop on the window or the map, the box's Replay, the controls' folder, Layers -> Replay then Open (R1f) | The window opens on it (also from closed or from Decoders), its controls under the graph, the graph shows the file (caption "Replay · <signal>"), its drawings on the map; the DoA display not taken; the recording's pin / pointer cleared |
  | Replay (the window) - a span of the recording (R1h) | As a file, and it holds its VFO's DoA display |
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
  | Replay while a file replay is shown (T11) | Off (`aria-disabled`, its title: close the file first); after Close: the recording's span, held. (Until 2026-11-24: the file replaced, the replay held) |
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
- The DoA Recording box (sidebar, `data-sb` "doa-recording" as before; the
  script's "DoA Recording controls"; 2026-11-22 stage 2) for the always-on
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
