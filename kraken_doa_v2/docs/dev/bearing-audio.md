# Bearing audio: the received audio recorded with the bearing history

The bearing history (*bearing-history*) records where every signal came from.
With **Audio** switched on (off by default) the receiver also records what was
heard on each of those VFOs, stamped with the same clock, so that a replay in
the Bearings window plays the voice that belongs to the bearings shown - and
the user can pick out one speaker by ear and select just those stretches (the
selected timeframes of *bearing-history*: heat map, bearings).

This file starts as the CONTRACT between the receiver and the page (sections
1 - 6, fixed before the code was written; change it only through the
orchestrating session). The implementers add their own sections after it
(design, measurements, test history).

## 1. What is recorded

- Per VFO, never the mix: the demodulated audio of every VFO the bearing
  history is recording at that moment (same gates: `BRG_HIST` on - always
  since 2026-12-21, W20 -, coherent
  mode, DoA on, the VFO's MUSIC on, not calibrating, the settings replay
  done, no `playback::active()`), while the VFO's squelch is open - with the
  squelch switched off that is all the time. The squelch is the one that
  gates the live audio and the Recorder (`squelch_open`): the recording
  holds what a listener heard. A second with a bearing row has audio. Audio
  without a bearing row exists in the pre-roll and hang below, before a
  transmission's first row (about half a second, seconds on a weak signal)
  and where a level right at the threshold opened the squelch for a moment
  without a bearing (runs of under a second plus pre-roll and hang;
  measured on real signals: 56 of 224 runs with the threshold 1 dB over a
  neighbour channel's leakage) - the page shows no bearing as theirs.
- The same demodulators as the live audio (FM / AM / USB / LSB / CW ... and
  the decoded voice of a digital-voice plugin on a DIGITAL VFO). A VFO whose
  mode produces no audio records none.
- Independent of everything else that uses audio: nobody needs to listen
  (`AUDIO_VFO` off, no page open), the Recorder (`RECORDER_*`) and Voice to
  Text run at the same time unchanged, and the live audio is not altered.
- Pre-roll 300 ms before the squelch opened, hang 500 ms after it closed
  (constants; the squelch decision lags the signal).
- Opus, mono, 20 ms frames (960 samples at the 48 kHz decode rate, whatever
  the encoder's input rate), 16 kbit/s voice settings by default (~7 MB of
  Opus, ~8 MB of store per hour of open squelch per VFO - 14 MB before the
  store's 512-byte pages, section 7); the bitrate is a
  setting, 6 - 64 kbit/s (`BRG_AUD_KBPS`, the page's Audio quality: section
  7, *Audio quality*).
- Nothing is recorded, and nothing already recorded changes, during a
  playback (the sandbox rule of `kraken_doa_v2/CLAUDE.md`).

## 2. Time

- Every stored chunk carries `t_ms`: the receiver's wall clock (epoch ms,
  `system_clock`, the clock of the bearing rows) of its FIRST sample - the
  time the sample's IQ arrived at the receiver, not the time it was encoded
  or written.
- T1 (runs): audio is stored in runs. Inside a run the chunks are contiguous
  to the sample: `next.t_ms == t_ms + 20 * n_packets`. A run starts with the
  flag bit 0 set (the decoder must be reset there).
- T2 (order): the chunks of one track never overlap in time and are returned
  in increasing `t_ms`. A wall clock that steps (NTP, the user) starts a new
  run; where old and new audio would overlap, the newer recording wins.
- T3 (accuracy): the stamps follow the IQ stream's sample count, anchored
  to the wall clock by the packets' arrival times. A packet can arrive late
  (a stalled link, a loaded machine) but never early, so the anchor is taken
  from the EARLIEST arrivals: a stretch that arrives late and is caught up
  again neither shifts the stamps nor ends a run nor loses audio, and a run
  that starts during such a stretch is stamped as if the stream were on
  time. On an unloaded machine `t_ms` is within 100 ms of the arrival of
  that sample's IQ packet. A run ends early only when samples are lost (the
  packet sequence jumps, a reconnect), the wall clock steps, or the anchor
  itself has moved more than 20 ms for good (the sample clock's drift, a
  correction by T3b) - and then a new run starts with the next sample:
  nothing of an open squelch is dropped at a restart - except what a FAST
  sample clock has put ahead of the wall clock by then (the overlap, at most
  the correction: time cannot hold more audio than it has; at a crystal's
  few ppm that is hours apart). A stream without faults does not restart
  runs: on a loaded machine an always-open squelch is one run from one of
  heimdall's calibration checks to the next (by default every 5 minutes:
  the noise source replaces the antennas for about a second, the "not
  calibrating" gate of section 1 closes and about 1.3 s are not recorded -
  measured on a KrakenSDR: a restart at every check and nowhere else; with
  the checks off, one run for at least ten minutes). On a machine loaded
  beyond its cores a run can still be cut for one packet (measured: 2 cuts
  of 18 and 19 ms in 600 s at a load of 15 - 42 on 16 cores, the sender on
  time; none on the KrakenSDR at a load of 13).
- T3b (no offset lasts): an arrival EARLIER than the anchor predicts is
  proof that the anchor was late, whatever was judged before (a start-up
  that was caught up slowly, a lateness taken for a loss that then drained
  after all). Once the stream has arrived on time for 5 s, audio stored from
  then on is stamped within 30 ms of on-time - also in a run that began
  late, which is corrected by a restart (costing at most the correction in
  audio, once). A catch-up, however slow, is not a series of small losses:
  it makes at most 3 run starts, and one in the usual case.
- T3a (samples lost at the sender): heimdall drops whole packets for a
  client that is behind and its header has no counter, so such a loss
  arrives as lateness that is NOT caught up (a stall's backlog comes faster
  than real time; after a loss the stream goes on at its rate, late for
  good - buffers between sender and receiver cannot hold a lasting lateness).
  It is recognised before the audio of that moment is stored (inside the
  hold-back), not after a minute: the run ends where the loss was, the next
  one is stamped by the new anchor. Bounds: after any stall, loss or mix of
  both, every stored sample is stamped within 100 ms of the time it was
  sent, except samples within 1 s after a loss, which are within 500 ms; the
  gap in the store is as long as the loss within 50 ms; losses do not add
  up (ten losses of 30 ms leave the stamps as right as none).
- Limits of T3a / T3b, accepted (rare, bounded, measured in section 7; the
  root cure is a sample counter in heimdall's header): (1) when a
  connection's very first burst already overflowed the sender's buffer, the
  audio that arrived before that loss - at most the buffered span - can be
  stamped late by the loss; (2) a backlog that stands still at the nominal
  rate is taken for a loss until it drains, and the audio stored meanwhile
  is late by that backlog (never early); a backlog that builds up over
  seconds looks like a throttled sender's drops, so its start can make
  several run starts (4 - 6 a stretch were measured, against T3b's 3).
- A run of 200 ms or less (10 packets) is not stored (only stream faults make such
  islands - the shortest transmission is longer with its pre-roll and hang)
  and is counted in `dropped`. One exception, because what is below `final`
  never changes (section 4) and that rule wins: when a restart cuts an
  older run whose start was already final, the short head stays (seen once:
  140 ms, in three 600 s sessions with sender stalls).
- T4 (bearings): the audio of a transmission and its bearing rows describe
  the same moments within 0.5 s (the `secs` rows are keyed at the MUSIC
  stamp minus 300 ms, the replay's rows at about the publish time; both are
  the receiver's wall clock).
- Digital voice arrives later than its RF by the decoder's and vocoder's
  delay. Where that delay is known per plugin it is subtracted; otherwise the
  arrival time of the voice block stands (documented per plugin in the
  receiver's section).

## 3. The store

- One file, `bearing_audio.sqlite`, in the working directory (cwd-relative,
  beside `bearing_history.sqlite`; gitignored). It belongs to ONE bearing
  store: its meta holds that store's id. Audio is keyed by the bearing
  store's track id, so "the audio of a track" is exact: a chunk is stored
  under the track that the bearing rows of the same VFO and moment are
  stored under.
- If the bearing store beside it has another id (a store was replaced or
  copied in), the audio file is not used and not deleted: it is renamed to
  `bearing_audio.<its store id>.sqlite` and a new one starts. Only
  `bearing_audio.sqlite` counts toward the limit and only it is ever trimmed.
- `BRG_AUD_MB` limits its size (used bytes): past the limit the oldest audio
  (smallest `t_ms`, any track) is deleted until it is under 95 %. The newest
  60 s are never deleted by the limit. No archives.
- Disk reserve 512 MiB free (100 until 2026-12-26: bearing-history.md, "The disk is never filled"; looked at every 5 s, so up to 5 s of audio
  more): below it nothing is written and the status'
  `audio.err` says so; recording resumes by itself.
- `BRG_HIST_DELETE:<vfo|-1>` also deletes the audio of the tracks it deletes.
- A crash or power cut loses at most the last ~10 s; the file opens again.
  Writes are batched like the bearing store's (no fsync every few seconds:
  the usual drive is an SD card).
- Audio is dropped only for a moment the bearing store has no row for. A
  chunk is paired by its VFO and its moment alone; whatever is dropped for
  any other reason (a queue full, an overloaded audio thread, a moment the
  pairing could not resolve) is counted in the status' `dropped`.
- A deletion (`BRG_AUD_DELETE`, `BRG_HIST_DELETE`) removes everything
  recorded before the command, also what was still on its way to the store.
- The writer never blocks the decimation thread or the uWS loop (a bounded
  queue; what does not fit is dropped and counted in the status).

### The envelope (2026-12-15)

The store keeps the recorded audio's level too, so a page can draw its
waveform (section 8, *The waveform strip*) without fetching or decoding audio.

- **What**: per stored Opus packet (20 ms) one byte, the peak of what that
  packet decodes to - the PCM the encoder takes, aligned by its lookahead:
  packet i covers the last `lookahead` samples of input frame i - 1 and the
  first `frame - lookahead` of frame i, so a code lines up with the packet's
  own stamp (the decoded stream's), not ~6.5 ms early. Scale: 2 + 253 x
  (dBFS + 60) / 60, rounded, 2..255 (-60 .. 0 dBFS, 0.24 dB a step; quieter
  than -60 dBFS, digital silence included: 2). 0 and 1 are kept for the wire
  (below). Computed on the audio thread (`baud-dsp`, the encoder's own thread:
  a max over the frame it already holds - no lock, no write there) and carried
  with the packet to the writer.
- **The RMS beside it (2026-12-16)**: per packet also the RMS of the same
  samples (the same lookahead split: the last `lookahead` samples' squares of
  frame i - 1 plus the first `frame - lookahead` of frame i, over `frame`;
  the run's first packet takes silence for the part before its input), as a
  code on the same scale (`env_code(rms)`). The squares are summed in the
  peak's own loops - no second pass over the PCM. Why: the peak of a 20 ms
  packet of broadcast programme audio is 0.7 - 0.95 of full scale almost
  everywhere (compressed audio), so a body drawn from the mean of peaks
  filled the strip; the RMS sits 6 - 9 dB under it (crest factor) and moves
  with the programme. Kept in `chunks.rms BLOB` (n bytes, NULL = not kept),
  cut wherever `env` is cut (`env_slice`: a column of another length is not
  kept). Cost, measured (`ui/unit/t_rmsunit`: the real encoder, 91 s of
  programme audio): the envelope's loops 1.23 - 1.50 us a 20 ms frame with
  or without the squares (the difference within the timer's noise,
  -0.03 .. +0.002 us), `run_frame` whole 151 - 164 us - nothing measurable;
  50 B a second of audio more in the file (as `env`).
- **Why 20 ms, not 50 / 100**: every cut the store makes is by packet (a
  release split, a track split, the overlap rule, `drop_first_packet`, a
  deletion across a chunk, the limit), so an envelope of a code per packet is
  sliced with exactly the same indices as the audio - it can never be off by
  a slot or belong to audio that went. Its cost: 50 B a second of audio
  (below).
- **Where**: a column `env BLOB` of the chunk (n bytes for n packets; NULL =
  not kept - audio written before this change, or by an older program) and,
  2026-12-16, `rms BLOB` beside it (added at open with `ALTER TABLE ... ADD
  COLUMN`: no rewrite; NULL for every chunk before it - their mean level is
  their peaks'). An older build (06ad8efa with the envelope, 29a372d0 without
  it) opens, plays and writes such a file as before (tested: *The RMS body:
  how it was tested*): its chunks get no `rms`, a chunk it cuts keeps an
  `rms` of the old length - not kept, its peaks count. Same
  track, same retention, deleted with its chunk by every deletion
  (`BRG_AUD_DELETE`, `BRG_HIST_DELETE`, the limit), counted in the file's
  size, survives a restart.
- **The coarse level** for long views: `env_min(track, m, lv)` - per track and
  minute (m = epoch minute) a row of 180 bytes (format 2, 2026-12-16): 60
  bytes the max code of the packets starting in each second (1: a chunk there
  without an envelope, 0: none), 60 bytes how many of them have a level (0 -
  50; bit 7 set: the second's mean is a power mean - one of its packets has
  its RMS), 60 bytes their MEAN LEVEL as a code (codes -> dBFS -> linear
  amplitude; where a packet has its RMS the power mean - sqrt of the mean
  square - of the packets' RMS, a packet without one taking its peak; where
  none has, the plain mean of the peak amplitudes; back to a code with
  `env_code`'s rounding; 0 where none) - and
  `env_dirty(track, m)`, the minutes whose `env_min` row is not made yet.
  Triggers on `chunks` (insert, delete, update) put both minutes a chunk
  touches into `env_dirty` - so the cache stays right whatever writes the
  file (an older kraken_doa writing into it too: its chunks, without an
  envelope, show as "level not kept" once indexed). The store's writer
  (`baud-store`) makes dirty minutes again after its other work every pass
  (every 200 ms at most) - only minutes that have ENDED, once `final` (or
  the wall clock less 2 min, `ENV_RIPE_MS`) is past their end: newest first,
  at most 400 minutes or 15 ms a pass, in a transaction of its own. The
  minute being recorded stays dirty until then, so its row is written once,
  not after every commit (the trigger's `INSERT OR IGNORE` of a minute
  already dirty writes nothing); a reader makes such minutes from their
  chunks (a minute or two a track). The pass takes them through
  `env_dirty_m` (an index on `m`, `WHERE m < ? ORDER BY m DESC LIMIT 400`)
  and never counts the backlog, so its cost does not grow with it. A
  deletion drops the `env_min` / `env_dirty`
  rows before its cut in the same transaction; the limit drops those before
  the oldest chunk left, also in its transaction (its next size measurement
  counts no envelope of audio already gone - without that it trimmed ~10 %
  more audio than the limit asked: 39.4 -> 17.1 MB for a 20 MB limit, with it
  19.3 MB as the build before the envelope trims to, 19.5).
- **An older store**: the first start of this build adds the column and the
  tables in one transaction (`meta env = 1`; FORMAT stays 1, so an older
  program still uses the file) and marks every minute that has audio dirty:
  30 days of audio (43 200 minutes, 86 400 chunks) took 47 - 84 ms to mark;
  the writer then indexed them in the background in 28 s on the x86 dev
  machine (the log says when and how long). Meanwhile a long view's answer has those minutes as
  "not known" (`ok` false), a short one reads the chunks directly. A store
  whose envelope tables an earlier build made (cbf2ff49 and before, without
  `env_dirty_m`) gets the index at its first open by this build (one sort of
  its backlog, logged); a build without it, or without the envelope at all
  (804a3c4a, 29a372d0), keeps the index up like any other - `meta env` stays
  `1`.
- **The mean level (`meta env = 2`, 2026-12-16)**: the rows of format 1 (60
  bytes, the max only) are made again with their mean - a cache format
  change, `meta env` 1 -> 2. The first open by this build marks NOTHING: it
  finds the tracks with rows (`SELECT MIN(track) ... WHERE track > ?`, a
  step a track) and writes `meta env_up` = one cursor per track
  (`track:bound,...`, every bound past the newest minute) with `env = 2`, in
  one short transaction (0 ms on the user's store and on the 30-day store).
  The writer, after its dirty minutes each pass, takes the track whose cursor
  is newest, reads up to 64 rows under it (`m < bound ORDER BY m DESC`),
  makes again from the chunks those of format 1 that are not dirty (a dirty
  one is made by the dirty pass anyway) and moves the cursor - within the
  same 15 ms / 400 rows budget as the dirty pass, in its own transaction,
  the cursors written in it (a restart goes on where it stopped). When every
  cursor is through, `env_up` goes and the log says how long it took.
  Meanwhile an answer reads a format-1 row's max as before (`lvl` unchanged)
  and makes its mean from the chunks within the 240 minutes a question may
  make (`ENV_LIVE_MAX`, shared with the dirty minutes); beyond that the
  column's `avg` is `--` and `ok` false - asked again. An older build reads
  the first 60 bytes of a row: a format-2 file still works with it (its own
  rows are format 1 again, and this build makes them again only if `meta env`
  says 1 - an older build leaves it at 2, so its minutes show the mean as
  `--` until they are made dirty; acceptable: an older build writing into
  the file is a downgrade). Measured (x86 dev machine, load 15 - 70 from
  other jobs): the user's store (1026 minutes) 1 - 3 s; the 30-day 8-track
  store (345 600 minutes) 182 s, with the fake heimdall's three VFOs
  recording all through it (see *The mean level: how it was tested*). Size:
  `env_min` 21 -> 62 MB of payload on the 30-day store (a row 60 -> 180
  bytes; 29 -> 116 MB of pages, the B-tree's splits as the rows grow in
  place), the file 175 -> 262 MB - about 12 kB per hour and track (was 4 kB)
  on a real store, where a minute with audio has far more than its row in
  Opus. A store indexed from scratch makes format-2 rows directly (`meta env =
  2`).
- **Audio recorded before this change** keeps "level not kept" (`01`): its
  level is not backfilled. What it would take: the writer decoding stored
  Opus (a decoder per chunk; 3000 packets, a minute of audio, decode in
  ~120 ms on the x86 dev machine - ~7 s a recorded hour, ~4 - 6x that on a
  Pi 4) in slices between its passes, newest first, writing `env` with an
  UPDATE (the trigger marks the minute dirty, the coarse level follows), with
  an aligned code (the decoded packet IS the slot - no lookahead question).
  A full 500 MB store is ~65 hours of audio: ~8 minutes of one core here,
  ~40 on a Pi 4, on the thread that must also keep up with recording - so
  it would need its own budget per pass and a way to stop it. Not done: the
  levels of old audio are worth less than that risk, and the strip already
  shows where it was recorded.
- **Cost, measured** (`ub/w`, the keyed FM scene, two VFOs recording, the same
  scene and store for both builds, 120 s each, CPU from
  `/proc/<pid>/task/*/stat`): `baud-dsp` 19.3 ms/s (804a3c4a: 20.2 - within
  run to run noise), `baud-store` 0.50 ms/s (0.33: +0.17 ms/s, the envelope's
  bytes, the triggers and the minute rows), the process 159 ms/s (163).
  Size: 180 kB per hour of audio for the envelope (2.4 % of the Opus at
  7.5 MB/h) plus about 4 kB per hour and track for `env_min` (a 60-byte row
  a minute; 12 kB with the mean's 180-byte row, 2026-12-16). The 30-day store: 29.4 MB without, 33.7 MB with the envelope and
  its minutes.
- **Bytes written** (2026-12-15, a review found it): the writes are what
  wear an SD card, and the first build of the envelope (cbf2ff49) wrote its
  index once a second - the commit dirtied the minute being recorded, the
  next pass rewrote its `env_min` row and removed it from `env_dirty` in a
  transaction of its own. Measured on TEST builds (the fake heimdall, VFOs
  keyed all the time, 600 s after a 40 s warm-up, every `pwrite` to
  `bearing_audio.sqlite` / `-wal` counted with `strace`):

  | VFOs | 804a3c4a (no envelope) | cbf2ff49 | ended minutes only |
  |---|---|---|---|
  | 1 | 28.1 kB/s | 41.0 kB/s (+46 %) | 28.5 kB/s (+1.6 %) |
  | 2 | 37.8 / 41.8 kB/s (two runs) | 49.2 kB/s (+18 - 30 %) | 42.4 / 43.6 kB/s |

  The totals move ~10 % from run to run (when the WAL is checkpointed into
  the file, how the chunks split under load), so the 2-VFO pair was run
  again with each WAL frame's page put to its b-tree (`dbstat`): 804a3c4a
  4993 frames, this build 5123 (+2.6 %) - `env_dirty`, its index and
  `env_min` 50 frames in 600 s (a row a minute and track: 1.0 %), the
  chunks' own table 75 more (the `env` column's 50 bytes a second make the
  rows longer: 1.5 %); the commits 609 against 599 (a pass's transaction a
  minute). cbf2ff49 on the same count: 6861 frames (+37 %) in 1196
  commits - `env_dirty` 1196 frames (one in each transaction), `env_min` 598
  (one a pass).

## 4. Commands and status

Control commands (uWS loop, `ControlHandler`):

| Command | Meaning |
|---|---|
| `BRG_AUD:<0\|1>` | Record audio with the bearing history. Default 0. Persisted as `brg_aud_enabled`. Echoed (`sync_cmd`). |
| `BRG_AUD_MB:<MB>` | Size limit, 20 - 100000, default 500. Persisted as `brg_aud_mb`. Values outside are clamped (`set_applied`). |
| `BRG_AUD_DELETE` | Delete all recorded audio. Not persisted. Refused during a playback. |
| `BRG_AUD_KBPS:<kbit/s>` | Audio quality (2026-12-18): the Opus bitrate of what is recorded from now on, a whole number 6 - 64, default 16. Persisted as `brg_aud_kbps`. Anything else is refused ("Audio quality must be a whole number from 6 to 64 kbit/s."); a bad value in the settings file gives 16 and one line on stderr. A running encoder follows from its next packet; recorded audio is not changed. Section 7, *Audio quality*. |

The settings must be known before the first chunk could be written (the
bearing history pre-reads its own the same way), and the commands follow the
rules for `BRG_HIST` (who may send them, the assistant's read-only mode).

The `brg_hist` status gains one member; its presence tells a page that the
receiver has this feature (a page hides every audio control without it):

```
"audio": { "on": true|false, "mb": 500, "bytes": <used bytes>,
           "oldest": <epoch s of the oldest audio, 0 = none>,
           "newest": <epoch s of the newest audio, 0 = none>,
           "rec": [<vfo ids being recorded right now>],
           "dropped": <chunks dropped since start>, "err": "",
           "final": <epoch ms>, "env": 4 }
```

`env` (2026-12-15): the receiver keeps the envelope and answers
`BRG_AUD_ENV` (below); `2` (the segmented time axis): it also takes the
segment list; `3` (2026-12-16): its answers carry `avg`, the columns' mean
level (the RMS; from the peaks for audio recorded before the RMS was kept:
`pk` says where), beside `lvl`; `4` (2026-12-17): it takes several lanes in
one question (`M<lane>.<lane>...`, below). Absent: an older receiver - a page draws only where
audio was recorded (from `BRG_AUD_Q`). The members before it are unchanged,
byte for byte (shown in section 8, *The waveform: how it was tested*).

The counters (2026-12-17, work order TL3-REC item 3; after `env`, the
members before them unchanged byte for byte - an older page ignores them, a
newer page on a receiver without them shows `bytes` of `mb` only):

```
"rate": <bytes / h | -1>, "rate_s": <s>, "wrote": <bytes>, "wrote_s": <s>,
"last_w": <epoch s | 0>, "free": <bytes | -1>, "reserve": 536870912,
"cut": <epoch s | 0>
```

- `rate`: what the audio's WRITES take in the store an hour - the store's
  used bytes ((page_count - freelist) x page_size) after each commit less
  before it, SQLite's own pages included (a chunk of a WBFM decimator's Opus
  fills overflow pages: its payload alone is less - measured below), summed
  over every recorded VFO; not the file's net growth (at the limit the file
  stops growing while the oldest audio goes: the rate is the same). Averaged
  over the last `rate_s` seconds: a sample of the sum every 5 s, the window
  up to 600 s; it starts again when recording is switched on (or a playback's
  sandbox ends), so the time it was off is not averaged in. `-1` while it is
  off and for the first minute after (too little to say).
- `wrote` / `wrote_s`: the same sum since the receiver started, and the
  seconds recording was on since then (an average "since the start" =
  `wrote / wrote_s`).
- `last_w`: the last commit that wrote audio. The page says "nothing written
  for N min" instead of the rate once it is 120 s old (squelch closed on
  every recorded VFO), and gives no time to full then.
- `free`: the free bytes (for this user) of the file system the store's
  folder is on - the reserve check's own figure (every 5 s while the store
  is open, every 1 s below the reserve; every 5 s while it is not open);
  `reserve`: below it nothing is written (`err` says so).
- `cut`: the last time the size limit deleted audio - the page's "full"
  (with `bytes` at 85 % of the limit or more: it trims to about 95 % - down
  to 93 % measured on a 20 MB limit - and grows back to the limit; a limit
  raised since is not full).
- `armed` (2026-12-18, after `cut`): the VFOs fed to the recorder within the
  last 2 s (`ARMED_MS`; `publish_rec` on the dsp thread, with `rec`) -
  their audio is recorded when their squelch opens. The popover's line:
  "Records the audio of D0, D1, D2 while their squelch is open - open now:
  D1" ("none open now" in a silence; before, the line listed `rec` only and
  vanished in a silence).
- `kbps` (2026-12-18, the last member; the members before it unchanged
  byte for byte): the Audio quality in force (`BRG_AUD_KBPS`). Absent: a
  receiver without the setting (a fixed 16 kbit/s); the page then shows no
  Audio quality control.

What the page makes of them (`baCount`, section 8 *The counters*): the
size; the rate; the room to the limit and, at the present rate, the time
until it is full ("full in about 5 h 30 min - then the oldest audio goes"),
or at the limit how much time the store keeps (`newest - oldest`); the
disk's free bytes and a warning when they, less the reserve, are less than
what the recordings may still grow within their limits (the audio's room
while it records, the bearings' while they record, the archives' while they
are on).

`final`: the store is complete up to this moment - audio stamped before it
is never added later (audio is held back until its stamp is final: about
3 s normally, longer while a late stretch of the stream is being judged). It
never goes backwards except with the wall clock. A page treats "no audio"
in an answer as true only before `final`; after it, it asks again.

Per page (transport level, answered to that socket only, like `BRG_HIST_Q`):

`BRG_AUD_Q:<req>:<track>:<t0_ms>:<t1_ms>` ->

```
{"brg_aud":{"req":<req>,"track":<track>,"t0":<t0_ms>,"t1":<t1_ms>,
            "res":<ms>,"final":<ms>,"runs":[[a_ms,b_ms],...]}}
```

- `final`: as in the status, at the moment the answer was made.

- `runs`: where audio of that track exists in `[t0, t1)`, increasing, not
  overlapping, clipped to the range, at most 2000. `res` is the merge gap:
  stored stretches closer than `res` ms are one entry (`res` is 1000 unless
  that gives more than 2000 entries; then it doubles until they fit).
- Q1: every stored chunk in the range lies inside an entry. Q2: no entry
  holds a stretch without audio longer than `res`. Q3: a malformed question
  gets no answer and does no harm; one question per page is queued (a newer
  one replaces a waiting older one).
- Times are epoch ms on the receiver's clock (the page converts with its
  `bhClockOff`).

`BRG_AUD_ENV:<req>:<subject>:<t0_ms>:<t1_ms>:<cols>` (2026-12-15; status
`audio.env`) -> the envelope of `[t0, t1)` in `cols` equal columns:

```
{"brg_aud_env":{"req":<req>,"h":"<subject>","t0":<t0_ms>,"t1":<t1_ms>,"cols":<cols>,
                "res":20|1000,"final":<ms>,"lvl":"<2 x cols characters>","avg":"<2 x cols characters>",
                "ok":true|false,"ms":<ms>}}
```

- `subject`: a track (1 - 4294967295), or a lane `L<vfo>` (0 - 999): each
  second the track that VFO's lane was on then (the bearing history's lanes,
  across retunes - `lane_runs` / `lane_by_track`; its seconds the lanes do not
  know are "not known"). `cols` 1 - 2000; `t1 > t0`, a span of 400 days at
  most. `req` 0 - 4294967295.
- `lvl`: per column two characters - `--` not known (no answer for it yet:
  minutes not indexed yet, the lane not known there, the store unreadable);
  `00` no audio stored there; `01` audio recorded, its level not kept
  (recorded before this change or by an older program); `02` - `ff` the
  column's peak (the scale above: -60 .. 0 dBFS). A column takes the highest
  of what it covers (a level over 01 over 00; `--` only where nothing in it is
  known).
- `avg` (status `audio.env` 3, 2026-12-16): the same length and coding as
  `lvl`, beside it - the column's MEAN level: where one of its packets has
  its RMS (recorded since 2026-12-16), the power mean of its packets' RMS -
  each code -> dBFS -> linear, squared, averaged, the square root, back to a
  code (a packet without an RMS takes its peak); where none has (audio
  recorded before), the mean of its packets' peak amplitudes, as before -
  such audio draws with a fuller body. Fine columns from the packets (a
  packet in every column it meets, as for `lvl`); coarse ones from
  `env_min`'s per-second levels weighted by their packets (a second in every
  column it meets; a peak-only second in a column that also has power means
  counts with its mean of peaks - the one approximation, only where the RMS
  began). `--` where `lvl` is `--`, and
  where the column has a level but its mean is not known yet (a format-1 row
  not made again yet - `ok` false); `01` / `00` as `lvl` (a column with
  levels takes their mean, so a level over `01`). `lvl` is byte for byte
  what `audio.env` 2 answered.
- `pk` (with `avg`, 2026-12-16): the runs of columns whose `avg` is made from
  peaks only (no packet there has its RMS), `[[first, last], ...]` column
  indices, inclusive, over the whole answer (a segmented one: its joined
  columns); `[]` none. The page's title says "from the peaks" there. A client without `avg` (status `env` 2) draws
  from `lvl` alone (the page: section 8).
- **`final`** is not applied to `lvl`: a column after `final` is what the
  store holds at that moment - `00` where nothing is stored yet, a level that
  may still rise - and not `--` for being after it (a lane's seconds the
  history does not know yet are `--` there as anywhere). A client takes a
  column as settled only where it lies wholly before the answer's `final` and
  asks again for the rest (as for `BRG_AUD_Q`, above). The page draws nothing
  past `final` (section 8, *The waveform strip*).
- `res`: what a column was made from - `20` (columns under a second wide: the
  packets' own codes, read from the chunks) or `1000` (wider: the seconds of
  `env_min`, a dirty minute made on the spot, up to 240 a question; the rest
  `--` with `ok` false - asked again later). `ok` false: some of it was not
  read (not indexed yet); `ms`: the receiver's time for it.
- **What an answer reads**: a fine one (`res` 20) the chunks of the view;
  a wide one EVERY `env_min` row of the view for each track of the subject -
  60 bytes per minute with audio, whatever `cols` is (it is not bounded by
  the columns). A track: at most the view's minutes (30 days: 43 200 rows,
  2.6 MB). A lane: each track it was on, over the whole stretch from that
  track's first to its last second in the view (the rows outside its pieces
  are read and skipped) - up to (tracks of the lane) x (the view's
  minutes). Measured worst case (2026-12-15, x86 dev machine at load 30 -
  45 from other jobs): an 8-track store with audio on every track in every
  minute of 30 days (345 600 rows; more minutes with audio than a 500 MB
  store of real audio can hold - one second of Opus a minute is ~2 kB), a
  track over 30 days at 2000 columns 21 - 25 ms (max 50), 7 days 4 - 7 ms, a
  day 1 ms; a lane over all 8 tracks reads 8 x that, ~0.2 s (estimated from
  the track's time - the lane itself was not measured). On a Pi 4 about 4 -
  5 x. The reader thread (`baud-read`), never the uWS loop; one question per
  page waits.
- Answered to the asking socket only, built on the store's reader thread
  (`baud-read`; a lane's pieces first on the bearing history's worker), never
  on the uWS loop; one question per page waits - a newer one replaces it. A
  malformed question gets no answer (as `BRG_AUD_Q`); a receiver without the
  history running or without an audio store: `{"brg_aud_env":{... "err":"<why>"}}`.
- Supersedes nothing: `BRG_AUD_Q`, the status and the route are unchanged.

`BRG_AUD_ENV:<req>:<subject>:S<a_ms>_<b_ms>_<n>,...:S:<cols>` (2026-12-15,
the timeline's segmented time axis - `bearing-history.md`, *A segmented time
axis*; status `audio.env` 2) -> each segment `[a, b)` ms with `n` columns
answered as the uniform question of it, in one answer:
`{"brg_aud_env":{req, h, "seg":[[a, b, n]..], cols, "res":[<per segment>],
final, lvl (the segments' columns joined, oldest first), avg (the same, env 3), "sok":[<per
segment: its ok>], ok (all), ms}}`. The times stay MILLISECONDS (as the
uniform form; the history's segment lists are seconds). 1 - 256 segments in
order, not overlapping (touching allowed), `a` / `b` 1 - 16 digits (`b` <=
2^53), each at most 400 days, `n` 1 - 2000, `cols` = the sum of `n`; anything
else gets no answer. One exception to "as the uniform question": the 240
dirty minutes a question may make are counted over the whole question, the
newest segment first (an older segment may show `--`, `sok` false, while the
minutes are still being indexed). Same queue as the uniform form (one a page).

`BRG_AUD_ENV:<req>:M<lane>.<lane>...:<t0_ms>:<t1_ms>:<cols>` and
`...:M<lane>...:S<a>_<b>_<n>,...:S:<cols>` (2026-12-17, TL3-ROWS; status
`audio.env` 4) -> several lanes in one question, for the timeline's rows (each
row its own waveform: section 8, *The rows' waveforms*). A lane is a VFO id
0 - 15 (one or two digits, as `L<vfo>`) or `E` (the Earlier lane), 1 - 17 of
them, dot-separated, none twice, no trailing dot; anything else gets no
answer. Each lane is answered exactly as the one-lane question of it (`L<vfo>`
/ `E`: its pieces from the lanes' runs, uniform or segmented), in one answer:
`{"brg_aud_env":{req, h, (seg,) cols, res, final, "lanes":[{"l":"L<vfo>"|"E",
lvl, avg, pk(, sok), ok}..], ok (all), ms}}` - no top-level `lvl` / `avg`.
The dirty minutes are counted over the whole question (the lanes in the order
asked). Same queue as the other forms (one question a page). A receiver at
`env` < 4 refuses `M` (no answer): the page asks it only at `env` >= 4.
A refusal has the segmented head (`seg`, no `t0` / `t1`) and `err`.

HTTP (same protections as `/bearing_history/export`: Host / Origin check,
the API token when one is set, and the `X-Kraken-Export: 1` request header):

`GET /bearing_audio?track=<id>&t0=<ms>&t1=<ms>` -> `application/octet-stream`,
`Cache-Control: no-store`, little-endian:

```
header : "KBA1"  u32 version = 1  u32 track  u32 n_chunks
         i64 t0_ms  i64 t1_ms          (the range asked)
         i64 next_ms                    (0 = the range is complete; else ask
                                         again from here)
chunk  : i64 t_ms   u16 flags (bit 0: first chunk of a run)   u16 n_packets
         n_packets x { u16 len, len bytes: one Opus packet of 20 ms }
```

- Every chunk that overlaps `[t0, t1)` is returned whole, in increasing
  `t_ms`. A chunk holds at most 50 packets (1 s). One response holds at most
  60 s of audio (then `next_ms` is the `t_ms` of the first chunk not sent).
- The first chunk returned is flagged as a run start when it is not
  contiguous with a chunk before it in the store (the page resets its decoder
  at every flagged chunk and at the first chunk of every response it did not
  ask for as a continuation).
- 400 malformed, 401 / 403 as the export route, 404 unknown track with no
  audio is NOT an error: an empty answer (`n_chunks` 0).
- `&fmt=ogg`: the same audio as one Ogg Opus file (`audio/ogg`, attachment
  `bearing_audio_<MHz>_<UTC start>.opus`), pauses dropped, at most 6 h of
  audio (413 beyond); tags give the frequency and the UTC time of the first
  sample. For keeping a stretch as a file. No audio in the range (an unknown
  track too): 404, never a file with headers only.

## 5. The page

Everything follows the page rules of `kraken_doa_v2/CLAUDE.md` (no text on
controls beyond short labels, help tips, the icon set, palette tokens, no
browser dialogs, shared state only from the receiver's broadcasts).

- **Recording controls** (where the bearing history's own switch is): an
  Audio switch (`BRG_AUD`), the limit (`BRG_AUD_MB`), used size, Delete audio
  (`uiConfirm`, `BRG_AUD_DELETE`), Audio quality (`BRG_AUD_KBPS`). Drawn from the status, hidden without
  `audio` in it.
- **Audio lane**: in the Bearings graph (the recording's graph and a
  replay's graph) a narrow lane on the time axis shows when audio exists for
  the VFO shown (`BRG_AUD_Q` for the visible range; asked again when the view
  changes - debounced, the newest view wins - and while following the
  present; what is not known yet is hatched).
- **Listening with the window's clock** (since 2026-12-15; section 8, *The
  window's clock as the driver*): playing the Bearings window's playhead in
  the past at 1x plays the recorded audio of the subject's track at the
  playhead (a lane: the track of each second; a picked ID: the frequency it
  is heard on), in step. Its controls sit in the window's transport after
  the speed: the speaker (`#bh-aud-on`, remembered per browser), Skip
  silence (`#bh-skip`) and Mark (`#bh-mark`). The clock is the ONE player:
  a file opened in the window has no audio (the three are hidden while it
  is shown), a range's heat map plays nothing. While it is heard:
  - the audio of the track is heard in step with the playhead, only where
    audio is stored (the Audio strip above the selected lane - section 8,
    *The waveform strip*; nothing for a time without it);
  - a voice is never shown with another transmission's bearing: the moment
    at the playhead is that second's own (`BRG_HIST_AT` / `_ATS`, nothing
    held for 30 s), so a call's first half second shows "nothing heard
    then", not the previous call's row (principle 11);
  - **Skip silence** (on by default): when the playhead has no audio for the
    next 2 s it jumps to 0.5 s before the next audio (no jump when there is
    none);
  - the page's live audio is silent in this browser (nothing is sent to the
    receiver) and returns when playing pauses, goes faster than 1x, reaches
    LIVE, or the window closes / is hidden;
  - the page's volume control and its audio switch apply;
  - a pointer scrubbing the playhead silences it until it is let go.
- **Listening in a loaded replay** (2026-12-04 until the merge with the
  timeline, 2026-12-15): REMOVED. A replay of a span of the recording had
  its own Audio toggle, ran at 1x with it, shortened pauses and held the
  last row 30 s (hence "An earlier row", section 8). The timeline replaced
  the replay of a span by the window's own playhead over the recording, so
  the clock above is the one way to listen; its rules are the replay's.
- **Select by ear**: a Mark button (and a key) next to the Audio toggle -
  not a second "Select": the window's Select is the drag mode - adds the
  transmission heard to the selected timeframes, through the existing
  selection functions, so everything a selection already drives follows.
  (Since the timeline, 2026-12-15: the Mark button sits in the transport's
  audio group after Skip silence, M is its key; it adds to the window's
  RANGES, so the range bar's heat map on the map, export and zoom follow;
  it works in PAST on the clock, playing or paused - section 8, "Mark".)
  - The transmission is a run of audio as `BRG_AUD_Q` reports it at `res`
    1000 (the stretch between two pauses).
  - Which one: a listener knows who spoke only once they have spoken. The
    run under the playhead - but in a pause, during the first 1.5 s of the
    next run, and until the run heard last ended 3 s of listening ago
    (playback time while playing; Skip silence shortens a pause to half a
    second), still the run heard last. The control shows which run a press
    would take.
  - A run without a bearing row of its own cannot be marked (a timeframe
    with nothing in it); the control shows that.
  - Pressed on a run it marked before, it removes that mark. A run inside a
    larger timeframe made by hand is already selected: the press changes
    nothing (it never removes or cuts a hand-made timeframe).
  - It works whenever the runs around the playhead are known, the recorded
    audio on or off, playing or paused; in LIVE it does nothing (its tip
    says it works in the past); in a file it is hidden (a file has no
    audio).
- **Download** (the Export popover, or a lane's menu): the audio of the
  span or range as a file (`fmt=ogg`) - of one track: the popover says which
  frequency the file holds.

Sync invariants (the page's part of "the audio lines up"; written for a
replay - with the window's clock as the driver they hold with `bhClk.t` for
`lr.t`, the transport for the replay's controls and the states of section 8,
*The window's clock as the driver*):

- P1: while a replay plays with Audio on, the sample leaving the speakers
  was recorded at receiver time `lr.t` +- 150 ms. A larger error is corrected
  within 1 s (re-sync), never by playing at another pitch.
- P2: pause, seek, step, close, VFO change, a pointer scrubbing the graph,
  the toggle going off: sound from the old position stops within 100 ms and
  never resumes from a stale position.
- P3: nothing is heard for a time with no stored audio, and nothing while
  the replay is paused.
- P4: a hidden tab, a suspended AudioContext, a speaker clock that stands
  still (a stalled output device), a failed or slow fetch, a lost answer, a
  receiver without the feature or an older receiver never stall the replay's
  clock for more than the fetch timeout and never throw; the replay goes on
  silently and the toggle shows the fault. In a fault state a press on the
  toggle tries again; it does not switch Audio off.
- P5: memory stays bounded (decoded audio kept for at most 10 minutes of
  replay; fetches at most 60 s each, a few seconds ahead of the playhead).
- P6: everything the page keeps from the receiver (runs, "no audio here",
  fetched chunks) is used only up to the `final` it came with and asked
  again beyond it; it is asked again when the status shows that audio went
  away (`oldest` moved, `bytes` fell). The decoder is reset where the STORE
  is not contiguous (`prev.t_ms + duration != t_ms`, or a flag), not where
  an answer happens to begin. A `next_ms` that does not advance is a fault
  with back-off, never a loop.
- P7: the replay's controls keep the fit rules of *bearing-history* (the
  compact form is one line with nothing cut off or spilling at 1366 x 768
  and 1280 x 720; each form has its fixed height): the audio controls have
  their place in the order in which controls give way.

## 6. Compatibility

- An older page with this receiver: nothing changes for it (the new status
  member is ignored, the commands are never sent).
- This page with an older receiver: no `audio` in the status - no audio
  control, no `BRG_AUD_Q`, no fetch.
- No binary WebSocket message type is added.

## 7. The receiver

Code: `src/bearing_audio.cpp` / `include/bearing_audio.hpp` (the clock, the
runs, the store, the reader), the tap in `src/networking/data_receiver.cpp`
(after the Recorder's), the decoded-voice tap in `src/digital/`, the pairing
in `src/bearing_history.cpp` (`note_row`, `audio_track`), the route in
`src/networking/websocket_server.cpp`. Threads: the decimation thread only
copies each recorded VFO's IQ block into a bounded queue (3 s per VFO, 16 MB
in all) and tags it with its stream position; a dsp thread (woken every
20 ms, not per packet) demodulates, encodes and holds chunks until their time
is final; a writer thread pairs them with tracks and owns the SQLite file; a
reader thread answers `BRG_AUD_Q` and the route.

### Time: positions first, wall time when final

- **Positions.** `stream_stamp()` gives every IQ packet (`raw_packet.seq`,
  the receiver's own parse counter) a position: an epoch and the ms of
  stream before it (the sample count / 2.4 MHz). Everything up to the
  chunks works on positions; a position gets its wall time only when it is
  FINAL, 2 s of stream after it arrived (`HOLD_MS`), longer while a late
  stretch is still being judged or the stream catches up (below, at most
  120 s), and nothing of an epoch before its stream has run 6 s.
- **The anchor.** Each packet's lateness is `arrival - position - its
  length` against the earliest such value so far (the lower envelope; a
  later packet moves it forward by 200 ppm of the elapsed time at most, the
  crystal's drift). A packet's FINAL anchor is the least lateness over the
  hold window after it, so a stretch that arrives late and is caught up
  takes the anchor of the on-time packets around it: no stamp moves, no run
  ends, nothing is lost.
- **No offset lasts (T3b).** An arrival earlier than the anchor predicts
  proves the anchor late. The stream is CATCHING UP while the least
  lateness of the last 1 s is more than 4 ms (`CATCH_MS`) under that of the
  1 s before; meanwhile nothing is final, so the whole catch-up - at any
  rate, 1.02x is 20 ms a window - takes the anchor it ends on, in one piece.
  An epoch's first 6 s (`EPOCH_HOLD_MS`) are never final either: a stream
  that starts late for up to 5 s and then catches up is stamped as if it
  had been on time, one run. The hold is capped at 120 s (`HOLD_MAX_MS`: a
  2 s lateness caught up at 1.02x takes 100 s). A running run cannot be
  re-stamped (T1), so where the final anchor moves more than 20 ms
  (`ANCHOR_TOL_MS`) from its piece's - a late start that was final before
  its catch-up, a standing backlog that drained, the sample clock's drift -
  a new piece starts: one restart, costing at most the correction in audio.
- **The limits of T3a / T3b (contract section 2), measured on the net rig**
  (`rx/t3b_an_*.txt`; the sender's packets late by a schedule, a real
  socket and proxy, 50 - 90 ms of socket buffer). (1) A connection whose
  first burst already overflowed the sender's buffer: the packets before
  that loss arrived as late as the sender's backlog was when the epoch
  began, and after the loss nothing earlier arrives to prove the anchor
  late, so they keep the loss's anchor. The error is that starting backlog
  less about 100 ms (the part caught up before the overflow): 1209 ms for a
  start 1309 ms late caught up at 2.6x, 826 ms for 924 ms at 48x, 519 ms
  for 620 ms; never more than what was buffered when the epoch's first
  burst began, since no packet can arrive later than the sender held it.
  Everything after the loss is right (the T3a bounds). (2) A backlog that
  stands still at the nominal rate is a loss by every test the receiver
  can make until it drains: the audio stored meanwhile is late by the
  backlog itself - up to 342 ms on the rig for backlogs of 50 - 400 ms
  lasting 2 - 30 s - and the drain starts one new run (2 run starts in
  all). On the rig the backlog sits before the socket (the sender's own
  schedule), so the socket's span does not bound it; with heimdall it is
  bounded by heimdall's queue for the client plus the socket buffers.
  The dsp harness's `slow` scene (seed 7: four stretches of 7.5 - 31.8 s,
  0.3 - 0.9 s late, eased in and out over 2 s, nothing lost) makes 4 - 6
  run starts per stretch, not 3. The per-packet stamps (`recv.tsv`) show
  why: (a) the 2 s ease-in raises the lateness by about 350 ms a second -
  exactly what a throttled sender dropping packets looks like - so the
  sender model spreads the "loss" over the ramp and the marks group it into
  pieces of at most 300 ms (`MARK_MAX_MS`): 3 restarts at the step in
  (220 + 294 + 89 ms in the 16.6 s stretch, 228 / 290 / 200 ms in the
  first), each a placed loss of 100 ms or more with its unsure packets (82
  ms of audio each); (b) a few seconds later the flat lateness settles
  10 - 15 ms above the whole packets judged (the first judgement came while
  the window minimum still crept within `FLAT_TOL_MS`) and that is judged
  once more as a loss of 2 packets (+7 / +14 / +15 ms: one restart); (c)
  the disproof is one restart, the overlap it deletes is the backlog (729,
  623, 429 ms). No packet is stamped early (none by more than 3 ms in the
  whole run); the early tone edges a decoder reports there (-235 ms at
  195 s, -115 ms at 30 s) are its +-250 ms search window meeting stamps
  that are +431 / +716 ms LATE (the limit). Meeting 3 starts would need the
  ease-in told from a throttle - which T3a's 100 ms bound for throttles
  rules out with the mark groups as they are - or a lower bound on a second
  loss after the first, which a real second drop of 2 packets would break;
  neither is done (a rule for this scene only).
- **Measured (net rig, `rx/test_net.py` + `t3b_an.py` / `long_an.py` /
  `final_an.py`; x86, machine load 20 - 40).** No faults, 3 VFOs, squelch
  off, 30 min: one run per VFO for the whole 1800 s and the stamps 0.3 ms
  off throughout (min = max: the anchor did not move), both at the
  machine's load and with the receiver on 2 cores beside a CPU hog (there
  the hogged sender itself dropped 3 packets at 675 s: one restart, at that
  loss). `final` there: about 3.1 s behind now (median; p95 3.7 s). T3b
  envelope (late starts 0 - 2 s caught up at 1.02 - 50x, stalls with slow
  recoveries, standing backlogs, with the squelch off and keyed; 22 lanes):
  no sample more than 30 ms off once the stream was on time for 5 s; every
  catch-up without loss inside the envelope one run except a late start
  whose catch-up ran into a sender stall (2 runs: the first 8.9 s stamped
  123 ms late, then one restart). Catch-ups slower than 1.004x (under
  `CATCH_MS` a window) look like a standing backlog: a restart per 20 ms of
  correction (6 for a 143 ms stall caught up at 1.0038x). T3a's faults
  only (stops, throttles; 4 x 300 s): HARM 0 (no stamp > 100 ms off, none
  > 500 ms after a loss, gaps within 50 ms of the loss). Keyed bursts of
  0.3 s and longer with no loss or backlog near them: stored whole (26 of
  26, 6 of them under 1 s). No stored run under 200 ms on any lane. `final`
  (polled at 4 Hz, route and `BRG_AUD_Q`, 10 lanes): no audio ever added
  below it, never back. Open: in a stall that lost 2.4 s around an island
  of 5 packets, the model put the large loss before the island, which then
  got the anchor after it; its packets outside the unsure ranges (1 packet,
  7 ms of audio) are stored 2.37 s late at the start of the next run (1
  packet in 160 000) - accepted. Mutants killed: no correction of a
  running run (anchor tolerance 250 ms: 8699 packets > 30 ms off after slow
  catch-ups), an early arrival ignored after the first 10 s (a catch-up
  with > 3 run starts), the flat test without its slope allowance (only by
  catch-ups at 1.004 - 1.015x, below the contract's 1.02x: 9 of 25 one run
  against 23 of 25), short runs stored (64 runs under 200 ms), `final`
  taking a held chunk by its start only (8 polls with audio added below
  it), and no
  sender model (the loss placed where the flat lateness began: 501 packets
  > 100 ms off, up to 4.4 s; 28545 > 500 ms after a loss - the model
  stays).
- **Loss at the sender (T3a).** heimdall drops whole packets for a client
  that is behind (`tcp_data_server.cpp`: a pending tail is finished first,
  every new packet meanwhile is dropped; the header has no counter). Such a
  loss arrives as lateness that stays. Lateness over 10 ms opens an
  episode; it closes as "no loss" once the least lateness over the last 1 s
  is back within 10 ms, or as "loss" once two consecutive 1 s windows, each
  with packets at 90 % of the nominal rate at least, have least lateness
  within 10 ms of each other - and not falling by more than 4 ms: a slow
  catch-up is not flat -: the loss is that lateness, rounded to whole
  packets. While an episode is open nothing after its start is final (the
  hold grows, up to 120 s). The packets lost are then placed where the
  sender dropped them, by a model of the sender: a FIFO of Q packets that
  drops whole packets when full, fed at the nominal rate and drained at the
  observed arrivals; Q is chosen (binary search) so that the model drops
  exactly the packets lost, and each received packet gets the drops the
  model put before it. A throttled link drops a packet every few; the drops
  are grouped (1 s of stream and 300 ms of loss at most per group, placed
  at the group's middle) so the audio restarts once per group, not every
  few packets. Where two drop places are close the model can be a packet
  or two off, and the arrivals cannot settle it (the first fresh packet
  arrives in the tail of the backlog's burst); a packet on the wrong side
  would be off by the whole loss, so around a placed loss of 100 ms or
  more the 3 packets on each side are not stored (about 41 ms of audio; a
  new run after).
- **Pieces.** The final anchors are cut into pieces: a new piece where the
  anchor jumps by more than 5 ms (a placed loss), where it is 20 ms from
  the piece's start (`ANCHOR_TOL_MS`: a correction, the sample clock against
  the wall clock), and where the wall clock steps by more than 50 ms. Inside a
  piece the wall time is the piece's start plus the position's distance.
- **Epochs.** A new epoch (positions restart, the anchor is taken afresh)
  when heimdall calibrates (it flushes its buffers), on a reconnect, and on
  a jump of the parse counter whose arrival is more than 1 s off its count.
  Packets lost after the parse (a full queue, a stale packet dropped by the
  decimation thread) keep the epoch: the count goes on by them.
- **Runs (T1).** A run's samples are counted from its first position; its
  chunks are held until their last input position is final and then mapped
  to wall time. Where a chunk's packets fall in two pieces it is split at
  the piece change: the part after it starts a new run (flag bit 0), so the
  store holds `next.t_ms == t_ms + 20 * n_packets` exactly inside each run.
  A run itself ends when its VFO's packets jump (lost, or the VFO was not
  recorded meanwhile), on a new epoch, a change of demodulation mode or
  rate, the hang (500 ms after the squelch closed) and when its VFO enters
  or leaves Digital. A retune does NOT end it: the pairing follows the
  bearing rows per moment. Nothing of an open squelch is dropped at a
  restart: the next run starts with the next block.
- **Short runs.** A run as stored of 200 ms or less (`MIN_RUN_PK`, 10
  packets or fewer) is not stored, and what is left out is counted in `dropped`. At
  release (after the piece splits and the packets left out near a loss) an
  out-run's chunks wait in its map entry until it has 11 packets (one more:
  the writer may leave a run start's first packet out) and go if it ends
  first (`drop_short`; `final` stays before the waiting chunks). In the
  store, where newer audio cuts an older run (T2), the older run's part
  before the cut is complete; shorter than 10 packets in all, it goes too
  (`drop_short_head`). This is the one rule for short runs - zero-length
  ones included. Only stream faults make them (islands of a few packets
  between losses, piece changes close together): the shortest transmission
  is 300 ms + the 300 ms pre-roll + the 500 ms hang. Each place is held by
  a test (net rig, 4 squelch-off + 2 keyed lanes, each place removed
  alone): without the wait at release 5 + 2 stored runs are under 200 ms;
  without the cut-head rule 1 is. A third place (an island between two
  large losses joining their unsure ranges) was removed: no test noticed
  its absence. Such an island can get the anchor after the second loss and
  then be stored as the start of the run after it, off by that loss - the
  accepted 1 packet in 160 000 above.
- **A fast sample clock.** When the sample clock runs fast against the wall
  clock the stream holds more audio than its wall time; at each 20 ms drift
  piece the older audio overlapping the newer piece is dropped (T2, newer
  wins): about 20 ms of audio per restart - every 33 s at 600 ppm, every
  half hour at 10 ppm. A slow clock leaves a gap of the same size. With exact stamps
  and contiguous runs (T1) the excess cannot be stored any other way.
- **Held chunks** are written when the run ends however it ends (shutdown,
  `BRG_AUD:0`, the VFO removed - the writer opens the store for them even
  with recording off); at a shutdown or when heimdall goes away the clock
  finalizes what it has (an open episode is closed as it stands).
- **T2.** A wall-clock step starts a new piece, so no run spans it. The
  writer inserts newer over older at packet granularity: the overlapped
  packets of the older chunks are removed (their prefix kept, their suffix
  kept as its own chunk flagged as a run start) and a chunk contiguous with
  a neighbour of another run drops its first packet, so `t_ms` order and
  contiguity are all the reader needs for the flags.
- **T3.** `t_ms` is the wall time of the run's first sample minus the
  demodulator's group delay (per bandwidth) and minus the Opus encoder's
  lookahead (6.5 ms).
- **Runs of VFOs that get no blocks** (their gates closed, removed, the
  voice stopped) end by the STREAM's position: every packet sends a tick to
  the dsp thread, and a run ends once the stream is 400 ms past its hang. A
  stalled link therefore ends nothing; only no packet at all for 3 s
  (`STALL_IDLE_MS`: heimdall gone, recording off) ends every run.

### `final`

The status' `audio.final` and `BRG_AUD_Q`'s `final` is a floor passed down
the pipeline (a watermark). Invariant: after an answer with `final` = F, no
packet stamped before F is added to the store (so no chunk ending at or
before F appears either); F does not go back unless the wall clock does.
- The dsp thread, after each pass (20 ms), takes the earliest wall time
  that anything it has not released can still get: its held chunks - by
  their start, and by their end less their length, for a correction inside
  one gives the packets after it the newer, earlier anchor - (and a
  short run's released chunks waiting for its 10th packet), each
  run's chunk being filled, the pre-roll rings (a VFO's ring let go once
  the stream is 2 s past its newest block, `RING_STALE_MS`: before
  2026-12-18 a closed decimator's ring held F at the close for the minute
  until its entry went - every lane's audio after it "not known yet"; a
  block after such a stop comes after a sequence gap, which clears the ring
  anyway), held voice blocks, what
  waits in its input queue, and what is still to come (the clock's newest
  position less one packet and the largest decimator delay seen). A position
  that is not final yet is taken at the anchor it would get now (the newest
  piece's, with the newest wall offset where that is lower) less what a
  catch-up can still take back (T3b: 500 ms, `EARLY_MS` - a standing backlog
  is at most the buffers' span -, 2.5 s while an epoch starts: its first 6 s
  and the catch-up they run into, `EARLY_START_MS`; a catch-up after a stall
  runs above the reference the on-time packets set and moves no projection
  back); a loss only moves it later. Before the first packet: the wall clock
  less 100 ms, the largest decimator delay and 2.5 s (a late first burst is
  stamped back to its true time). Less 50 ms (`FINAL_MARGIN_MS`: a packet arriving earlier
  than every one before it moves the anchor back by its jitter).
- Voice: a decoder's block is never placed more than 2 s
  (`VOICE_BACK_MS`) before it came (a decoder that stalled longer puts its
  backlog later than it was), so while a voice tap is on (and 10 s after)
  the floor is 2 s before the stream's newest position.
- The floor goes to the writer under the queue's lock with the chunks
  released before it: every chunk released later starts at or after it.
  The writer's `final` is the least of that floor and the chunks waiting for
  their track or the next commit; it is published after the commit, and the
  reader loads it BEFORE it reads, so every chunk below it is in what the
  reader sees. A correction (T3b) moves the projections of what is not
  final back by up to the margin the floor kept in hand, so the floor itself
  can fall then: `final` keeps its last value instead (nothing lands below
  it) and goes back only when the wall clock steps back by more than 50 ms.
- While no packet arrives (a stalled link, heimdall gone) `final` stops:
  the stalled stretch's backlog can still come and is stamped at its true
  time. Otherwise it is about 3 s behind (a chunk fills 1 s, then the
  2 s hold, then the next commit - every 1 s, `COMMIT_MS`, so `final`
  follows closely) plus the bearing store's pairing wait in the receiver;
  longer while a late stretch is judged.
  On the real KrakenSDR (hw, x86, 713b9eea, 25 min): median 3.7 s behind;
  heimdall's calibration check every 5 min closes the "not calibrating"
  gate - the always-open VFO's run ends there (gaps of 1.26 - 1.32 s, the
  only restarts) and `final` climbs to 8.7 s behind for ~4 s after each.
  The tap's squelch is `squelch_open` (as the Recorder's): at a marginal
  level it opens for a tick that neither `decimator_squelch.open` nor a
  bearing row of an open squelch reports: hw counted runs of ~0.8 s with no such row (56 of 224
  runs at 1 dB over adjacent-channel leakage) - accepted: the recording
  holds what a listener heard (section 1).
- Rows below `final` do not change either: no row ending at or before a
  published F is committed after it, and the audio stamped before F stays
  as it was (only the user's deletions and the limit take it). The insert
  is where that could break: the newer audio wins where it overlaps older
  audio of the track, by whole packets, so the older packet that straddles
  the new chunk's start goes and its row is written again (a new id) without
  it. A run's tail and the next run's pre-roll on the same VFO overlap like
  that whenever the squelch reopens within the 300 ms pre-roll after the
  hang (the tail carries the encoder's lookahead and the zero padding of its
  last frame; the new run starts the lookahead before its first input) - so
  the writer counts a waiting chunk one packet early (`STRADDLE_MS`, 20 ms;
  the dsp floor's 50 ms margin covers what is not released yet), and the
  older run's head is not dropped as a short run (`drop_short_head`) where it
  reaches below the published `final` (a stored run of 160 - 200 ms can stay
  then). Without the margin, `final` could stand at the new run's start and
  the old tail's row come back 0.5 s later with a new id (seen once in 600 s
  on 713b9eea).
- Every path a chunk takes to the store, and where it is counted while it
  waits:
  - *Release at 50 packets*: the full chunk goes into the hold (counted by
    its start and its end) until its last input position is final, then to
    the writer's queue (taken with the floor under one lock), then waits for
    its track (`pending`), its stretch's 11th packet (`segs`, below) and the next commit (`batch`) - all counted by
    their start less 20 ms - and is committed.
  - *A run's end* (the hang over after the squelch closed, a lost packet, a
    new epoch, a mode or rate change, Digital): the last, partial chunk with
    the padding goes into the hold, the run's other held chunks get its end
    as their cap; then as above.
  - *The short-run rule*: released packets of a run with 10 or fewer wait in
    the run map (counted by their start) until the 11th packet (then to the
    writer) or the run's end (dropped, counted in `dropped`).
  - *A cut head* (packets near a large loss left out, or a piece change: the
    rest is a new run at release): the new run as the short-run rule.
  - *A VFO removed, its gates closed, `BRG_AUD:0`, DoA off*: no more blocks;
    the run (its chunk being filled is counted) ends once the stream has
    gone 400 ms past its hang, or after 3 s without any packet; then as a
    run's end.
  - *Digital voice*: held voice blocks are counted 2 s before they came,
    then as a run.
  - *Shutdown*: the dsp thread releases everything, then marks itself done;
    the writer's last pass takes the queue and the floor together and
    publishes its last `final` with what waits for a track counted; the
    chunks committed after it (the 3 s wait for the last bearing rows) were
    counted in it.
  - *The insert*: the straddling packet, above.
- No stored run of 200 ms or less: a stretch of one run stored under one track,
  contiguous, has more than 10 packets (`MIN_RUN_PK`; the insert may still
  leave a run start's first packet out: 200 ms at least). Every way a
  stored stretch can END, and where the decision is taken:
  - *The run ends in the dsp thread* (hang over, a lost packet, a new
    epoch, a mode or rate change, Digital, the VFO's blocks stop - removed,
    gates closed, `BRG_AUD:0`, DoA off, a calibration check -, no packet
    for 3 s, shutdown): at release, a run's packets wait in the run map
    until its 11th; ending with fewer, they are dropped (`drop_short`,
    counted in `dropped`).
  - *A piece change or packets near a large loss* (release): the rest is a
    new run, under the same rule; the part before it is complete and was
    either released (11 or more) or dropped.
  - *The track* (the writer): each packet goes under the track of its
    moment's bearing row; a track change inside a run, or moments without a
    row (a VFO whose rows begin or end inside the run - the first seconds
    after a start or `add_vfo`, DoA switched, a squelch level that opens
    for a tick with no row), cut a run into stretches. Per VFO the stretch
    being made waits in the writer (`segs`, counted in `final`) until it has
    more than 10 packets; one that ends with fewer - its run ended (the
    release marks the run's last stored packets), another run or track
    follows, a packet of it is not kept, or nothing came for 150 s (a
    backstop: longer than the longest hold) - is dropped (counted). Without
    this rule a stretch of 120 ms was stored on the real KrakenSDR (713b9eea,
    8 s after start while VFOs and squelch levels were set); the rig's
    `rowgaps` scene (bearing rows with gaps and track changes) makes such
    stretches.
  - *The deletions' cuts* (the writer, `is_cut`): a cut packet ends the
    stretch as a packet without a row does.
  - *The insert* (newer audio cutting an older run): the older run's head
    before it is complete; under 10 packets it goes (`drop_short_head`,
    counted) - unless it reaches below the published `final`, which never
    changes: then it stays, short - the contract's exception (section 2):
    "nothing below `final` changes" wins over the short-run rule. The path,
    by code (not reproduced; no dedicated scene was built): a restart that
    corrects the anchor back (T3b's disproof after a backlog taken for a
    loss) starts a run that overlaps the older one; the insert cuts the
    older run where the newer begins, by whole packets (a gap under 20 ms
    before the newer run), and the head left can be under 10 packets with
    its start already below `final` - the cut itself is at or above
    `final` (audio below it never changes), so `final` stood inside the
    head, a window of the head's length at the one commit that inserts the
    newer chunk. Seen once (2d8c56da, the acceptance worker's 600 s
    session): a run of 140 ms on an always-open VFO inside a 0.31 s sender
    stall, between restarts with gaps of 48 ms and 10 ms. Why `final` wins:
    deleting the head would change audio a client was told is complete;
    avoiding the cut would change the overlap rule (newer audio wins), and
    holding `final` back over every young stretch would change `final`'s
    bookkeeping - for 140 ms of real audio kept. The harness lanes with
    stalls and corrections (`run_fin7.sh`, `run_b2b.sh`) store no run of
    200 ms or less (section *How it was tested*). The part
    of the older run after the newer chunk (stored as a run start) is not
    checked: a VFO's chunks never start before its previous chunk's end by
    more than the straddle (< one chunk), so it arises only where two VFOs'
    audio goes under one track - verified by code only.

### T4 in a stall

The bearing rows are stamped when MUSIC publishes them (the `secs` rows at
the MUSIC stamp minus 300 ms), the audio by the stream clock. On time both
describe the same moment. During a stall of s seconds MUSIC computes the
backlog when it arrives, so the rows of those seconds are LATE by up to s
(and a backlog's rows crowd into fewer wall seconds) while the audio is
stamped right: a transmission's audio then starts up to s before its first
row, and audio of seconds with no row of its VFO is not stored. A replay
shows the voice at the true time and the bearings up to the stall's length
after it.

### Track pairing

Audio pairs with a track by VFO and moment only. The bearing history's
worker notes, for every row it writes, which track that VFO's row went to
and when (`note_row`: per VFO per second, the track and its first and last
row ms; kept 10 minutes). The writer asks `bhist::audio_track(vfo, t)` for
each packet of a chunk (a chunk whose packets go to different tracks is
split there): a row of the same second wins (the nearest), else a row of a
neighbouring second within 500 ms. A moment the worker has not passed yet
(its progress below the end of that second plus a margin) waits; chunks
wait at most 60 s and 64 per VFO, then are decided as they stand. A moment
with no row of that VFO is not stored - section 1's "a second with no
bearing row has none". The frequency is not compared: a VFO dragged along a
transmission stays one track, as its rows do.

### Deletions

Cuts are by wall time and run in the writer, so held, pending and queued
chunks are cut the same as stored ones. `BRG_AUD_DELETE` cuts every chunk
before the command's time (the store keeps the packets at or after it: a
chunk across the cut is trimmed and flagged as a run start). A
`BRG_HIST_DELETE` forgets the deleted tracks' row notes first, then cuts
that VFO's audio paired with the deleted tracks up to the command's time;
since track ids can be reused after a delete, a chunk paired after the
deletion ran is kept unless its track is still among the deleted.
The delete of one earlier frequency (`BRG_HIST_DELETE:T<track>`,
`bearing-history.md`; since the merge with the earlier frequencies,
2026-12-14) takes that track's audio the same way: it comes as VFO -1
with every other track kept, so of the audio still on its way only what
is not on a track that stays goes (`delete_audio_part`).

### The playback sandbox

Principle: the sandbox is a stretch of time, not a flag. It begins when a
debug playback is first seen and ends only when the user's settings are back
- `playback::stop()` clears the playback flag BEFORE its settings replay,
so in between the sandbox's `BRG_AUD` / `BRG_AUD_MB` are still in force
(the window). `sandboxed()`: a playback seen at restore generation g holds
the sandbox until a settings replay outside a playback
(`settings_restored()`) has counted past g. Whoever looks first raises the
mark - the tap's gate (`gates_global`, every block), the writer (every
pass), `BRG_AUD` / `BRG_AUD_MB` / `BRG_AUD_DELETE` - and a look that races
the replay can only see the sandbox one call late, never end it early.
Invariants, while sandboxed:
- nothing is recorded (the gate), and a chunk stamped after the writer saw
  the sandbox is never kept;
- the store is not created and not set aside (`ensure_open`), not written
  (`commit`: the chunks recorded before the playback wait in the batch and
  are written when it ends), not trimmed (`bound`: a limit set in the
  sandbox is never applied - after the replay the limit is the user's
  again) and not deleted from: `BRG_AUD_DELETE` is refused (also in the
  window); a deletion that reaches the writer inside the sandbox (sent, or
  run by the bearing store, just before the playback) has its cut in force
  at once - nothing it covers is placed - and its file part waits for the
  sandbox's end (`file_job`; a deletion is never lost);
- at shutdown inside a sandbox the user's pending audio and deletions are
  written (they are the user's, not the playback's).
Test hook: `KRAKEN_BAUD_TEST_WINDOW=1` - `settings_replay_begins()`, at the
start of every settings replay, forces one whole writer pass with a trim
pass and waits for it: after a playback that pass falls inside the window.
Tested (2026-12-04): the harness (`sandbox` mode) - 200 cycles with no file
and the user's audio off (the sandbox switches it on: never created), 1000
playback ends against a 60 MB store with sandbox limits of 20 - 59 MB and
the writer's pass forced into every window (main + wal bytes the same
before, in the window, after), every 10th cycle with chunks recorded before
the playback still on their way and a track deletion queued (the file the
same inside the sandbox; afterwards the chunks all there, the deleted
track's audio gone); the last cycle a `BRG_AUD_DELETE` queued (all gone
afterwards). Mutants killed: the writer looking at the playback flag only,
the trim in the sandbox, a commit in the sandbox, the store opened in it, a
deletion acting on the file in it, a deletion dropped in it (the code
before), the replay not ending it. End to end on the test receiver: real
debug playbacks (a Recorder IQ recording) sending `BRG_AUD_MB:20-59`,
`BRG_AUD:0|1`, `BRG_AUD_DELETE`, `BRG_HIST_DELETE:-1` at random against a
60 MB store, the window pass forced: the file's bytes unchanged.

### The route: the Ogg file in pieces, 503

`fmt=ogg` is built and sent in pieces, never whole in memory (a 6 h file is
~56 MB). The reader thread plans first, in steps of 2000 chunks (~33 min of
audio each): it counts the chunks and their packets and computes the Ogg
pages' exact total, so the answer has a Content-Length; between steps it
answers the KBA fetches and `BRG_AUD_Q` questions waiting (the bulk queue is
taken only when the others are empty). Then each piece of ~256 KB of pages is
built by one more reader step when the connection has sent the one before
(uWS `tryEnd` with the total, `onWritable` for the next), checked against
the plan (each chunk's time, packets and length) - a store changed meanwhile
(the limit, a deletion) ends the connection, never a wrong file; an aborted
download cancels its steps. The pages: BOS on the head, the tags page, then
the audio; granule = 960 x the packets completed; EOS on the last page;
pre-skip 0 (the stamps are the decoded audio's). Measured (`test_ogg.py`,
x86, 5.95 h of audio from 42332 chunks, 5 % of packets of 255+ bytes): the
KBA fetch's and `BRG_AUD_Q`'s extra delay during a download at full speed
and at 3 MB/s at most 7.9 ms (limit 200 ms); the receiver's RSS +5 - 7 MB;
RFC 7845 checks clean, ffmpeg decodes it, duration = the stored audio.

The route answers 503 when 8 route requests already wait for the reader
("busy: too many audio requests waiting"; a page tries again after ~1 s),
while the receiver shuts down ("shutting down": again after it is back) -
the same for `fmt=ogg`, whose planning takes a place in that queue. 404 /
413 / 500 are not retried.

### The limit

The writer measures the used bytes (pages minus the free list) after its
commits; past `BRG_AUD_MB` it deletes whole chunks in `t_ms` order, any
track, 400 per transaction and at most 25 transactions per pass (the writer
goes on between passes), until 95 % of the limit, never a chunk ending within
60 s of the newest audio. Freed pages go back to the file system by
incremental vacuum.

Since 2026-12-28 `BRG_AUD_MB` acts no more: By size the one limit of everything
(`BRG_TOTAL_MB`, bearing-history.md "One size limit") cuts the audio the way
By time does.

By time (2026-12-21, `BRG_KEEP_H`; bearing-history.md "By size or by time"):
no MB limit - the chunks ending before the bearings' oldest kept second go
(the bearing rotation hands that second over: `set_time_rule`, `keep_cut` in
the status), oldest first, the same batches and protection. The disk: one
shortfall for both stores (fix round 1) - the bearing rotation walks the
oldest data of both together (`disk_items`: the audio's bytes per minute and
its free pages, a read-only look) and hands over one cut second; the audio does
not cut for the disk on its own, and under the margin gives its free pages back
(`disk_s` in the status: when it last cut audio for the disk). `rate_h` / `rate_hs`: the bytes written an hour over the last hour
(the popup's estimates; `rate` stays the 10-minute one).

The store is WAL with `synchronous=NORMAL` (the bearing store's settings) and
commits every 1 s or 200 chunks (`COMMIT_MS` stays 1 s: `final` waits for
the next commit). NORMAL means no fsync per commit, only when the WAL is
checkpointed into the file: a crash of the process (kill -9) loses nothing
committed, only what was still held back (`final`'s lag, ~3 s, plus the
hang); a power cut can also lose the last commits not yet synced - at worst
those since the last checkpoint (every ~4 MB of WAL - 1000 pages of 4096
bytes, 8000 of 512 since W9-PACK: about 3 min of one VFO's writes before,
~12 min now - the WAL grows 3.5 x slower), in practice the last ~30 s (the OS writes dirty pages
back within that) - but the file stays consistent and opens again (SQLite's
WAL guarantee: a commit is lost whole or kept whole). Measured on the harness
(`wal_cmp1.txt`, 3 VFOs, 300 s): FULL wrote 65 MB/h per VFO, NORMAL 61 MB/h,
the WAL at most 4.2 MB, `final`'s lag the same (2.76 / 2.74 s median).
Killed with SIGKILL 50 times while recording (`rx/test_kill.py`, one
always-open and one keyed VFO, 12 - 40 s a run, the same file throughout):
it opened with `integrity_check` ok every time and grew every time; the
always-open VFO's newest stored end was 3.7 s before the kill (median; max
4.8 s); over the whole file (2370 chunks) no T1 / T2 fault and every tone
second right on the always-open VFO (7 of 752 wrong on the keyed one, each
a key off inside that second).

### When the store cannot be used

The status' `err` names the cause while it lasts: the file cannot be opened
or created (a read-only directory, a file that is not a database, one of a
newer format, one of another bearing store that cannot be set aside), a
write failed (SQLite's message), or the disk is below its reserve. The log
gets one line per cause (stderr) when it begins and one line (stdout) when
the store is usable again - not one per retry: the open is retried every
10 s, a write at every commit, the reserve looked at every 5 s while the
store is open (every 1 s while below it, and at once when a write fails, so
a full disk is one cause, not a failed write and then the reserve). What is
recorded meanwhile is dropped and counted in `dropped`. Recording resumes
by itself when the cause goes: within 10 s for an open, at the next look
for the reserve, at the next commit for a write. Tested on the test
receiver (`rx/test_err.py`, one always-open VFO, 45 s of each fault): a
file that is not a database, a read-only directory (audio switched on
after it was made read-only), a full disk (the cwd a 130 MiB tmpfs of its
own, filled): one log line each, `err` naming it at every poll, the audio
in the meantime counted in `dropped`, `err` empty again 1 - 16 s after the
cause went and chunks stored again.

### The store's page size (2026-12-19; work order W9-PACK)

**What.** `bearing_audio.sqlite` is made with 512-byte pages (`PAGE_SIZE`,
was SQLite's default 4096). A store made before is copied into
`bearing_audio.pack.sqlite` by the writer while it records on, and the copy
is put in its place (*Packing an older store*, below). Nothing else changed:
the schema, what is encoded, the wire, the commit cadence (`COMMIT_MS` 1 s),
`final`, the bearing store. The WAL is checkpointed at 4 MB as before
(`WAL_CHECKPOINT_BYTES`: SQLite counts pages - 1000 of 4096 bytes before,
8000 of 512 now), so the fsync cadence per byte written is the same.

**Why.** A chunk is one second of one VFO's audio: ~2.1 kB at 16 kbit/s
(Opus, its 2-byte lengths, the envelope's 2 bytes a packet). SQLite keeps a
row whole in its leaf up to 4061 bytes of a 4096-byte page, so two such rows
never fit one page: each sat alone, the store took 1.9 x its audio (14 MB an
hour for ~7 MB of Opus). With 512-byte pages a row over 477 bytes spills
into overflow pages of 508 bytes each, filled whole, and its head shares a
leaf with others: 1.05 - 1.28 x for one-second rows (8 - 64 kbit/s). The WAL
writes every page a commit touches, whole: at 4096 a commit of three VFOs
wrote ~10 pages = 42 kB, at 512 ~26 pages = 14 kB (below).

Page sizes compared (`exp/sweep.py`, `exp/replay.py` in the job's scratch:
real rows written again a commit per second; the user's live store - a
real KrakenSDR, 7269 rows, 99 % of them whole seconds, 1772 B on average):
512 1.20, 1024 1.24, 2048 1.30, 4096 1.37 x the payload. 1024 is as good at
2.1 kB rows but poor at 1.6 kB (12 kbit/s, or quieter content at 16): 1.32.
512's weak spot: rows under ~480 bytes are kept whole in a leaf, one a page
(300-byte rows: 1.9 x, 4096: 1.3 x) - only the tail of a squelch run, or
rows split under load (below).

**Measured** (x86 i7-11800H, this machine's load 15 - 37 from other jobs;
the fake heimdall's programme scene, three WBFM decimators always open, and
the keyed NBFM scene - each transmitter on 0.3 - 5 s, off 1 - 8 s; da426c50
and this build side by side at the same time on the same scene, a fresh
store each; 600 s window, then stopped cleanly and the files' sizes taken -
the WAL checkpointed). MB of store an hour of open squelch per decimator;
row = mean chunk bytes (data + env + rms); audio = the stored seconds per
decimator (the bearing store's pairing starts late on this loaded machine:
less than the window):

| kbit/s | Opus kbit/s | before: row, audio, MB/h, store / payload | after: row, audio, MB/h, store / payload |
|---|---|---|---|
| 8 | 7.44 | 437 B, 378 s, 5.58, 1.51 | 488 B, 384 s, 5.80, 1.57 |
| 12 | 10.9 | 878 B, 530 s, 7.57, 1.44 | 935 B, 550 s, 6.90, 1.31 |
| 16 | 15.1 | 2046 B, 407 s, 13.67, 1.91 | 2051 B, 410 s, 8.35, 1.17 |
| 24 | 23.2 | 1591 B, 378 s, 15.20, 1.41 | 1062 B, 338 s, 13.53, 1.26 |
| 32 | 31.0 | 1767 B, 415 s, 18.80, 1.31 | 1971 B, 423 s, 16.48, 1.15 |
| 64 | 64.4 | 4258 B, 456 s, 35.20, 1.20 | 3969 B, 460 s, 31.70, 1.08 |
| 16, keyed NBFM | 17.7 | 1998 B, 341 s, 14.03, 1.69 | 1991 B, 340 s, 9.75, 1.17 |
| 64, keyed NBFM | 64.5 | 6622 B, 338 s, 33.08, 1.13 | 6639 B, 339 s, 31.24, 1.06 |
| 8, keyed NBFM | 7.9 | 947 B, 339 s, 5.55, 1.42 | 953 B, 339 s, 5.30, 1.36 |
| 16, 1500 s window | 15.1 | 2051 B, 336 s, 13.62, 1.90 | 1651 B, 596 s, 8.52, 1.19 |
| 64, 1500 s window | 64.4 | 5548 B, 933 s, 33.67, 1.15 | 5855 B, 912 s, 31.16, 1.06 |

This machine splits chunks under its load (a stream-clock piece change
ends a chunk): 24 kbit/s should give ~3.1 kB rows and gave 1.0 - 1.6 kB, 8
kbit/s ~1.1 kB and gave 440 - 490 B - there 512 lost (+4 %). A real
KrakenSDR writes whole seconds (the user's live store: 99 %). The same runs'
rows joined into whole seconds and written again at both page sizes
(`exp/replay2.py ... whole`; MB/h per decimator, 4096 -> 512): 8 kbit/s
1128 B rows 5.26 -> 4.73, 12: 1560 B 7.70 -> 6.33, 16: 2085 B 13.93 ->
8.30, 24: 3093 B 15.14 -> 12.08, 32: 4074 B 19.07 -> 15.70, 64: 8242 B
32.02 -> 30.88. As recorded (split): 8 kbit/s 436 B 5.56 -> 6.06 (the one
loss), the others as in the table. The keyed NBFM scene (408 runs, 407 of
them ending in a part-second row, 57 rows under 480 B) gained like whole
seconds: short runs cost less, not more. The Audio quality select's figures
(`BA_KBPS`, section 7 *Audio quality*): 5 / 7 / 8 / 13 / 16 / 31 MB/h
(were 5 / 8 / 14 / 15 / 17 / 32).

**Bytes written.** `/proc/<pid>/io` `write_bytes` of the whole receiver an
hour of the window (the same runs), and its fdatasync calls over the
process' life (~11.5 min; `strace -c`):

| run | before: MB/h, of it audio per VFO, fdatasync | after: MB/h, of it audio per VFO, fdatasync |
|---|---|---|
| audio recording off (the rest of the receiver) | 67.2, -, 18 | 67.4, -, 18 |
| 8 kbit/s | 101.3, 11.4, 33 | 81.5, 4.7, 30 |
| 12 | 146.8, 26.5, 36 | 113.6, 15.4, 33 |
| 16 | 183.5, 38.8, 42 | 104.2, 12.3, 33 |
| 24 | 120.4, 17.7, 36 | 86.8, 6.5, 30 |
| 32 | 135.6, 22.8, 33 | 121.8, 18.1, 33 |
| 64 | 238.3, 57.0, 42 | 188.3, 40.3, 36 |
| 16, keyed NBFM | 192.3, 41.7, 39 | 111.6, 14.7, 30 |
| 64, keyed NBFM | 248.7, 60.5, 42 | 177.5, 36.7, 33 |
| 8, keyed NBFM | 156.6, 29.8, 36 | 97.0, 9.9, 27 |
| 16, again (309 s of audio a VFO, 13.58 -> 8.35 MB/h of store) | 154.7, 29.2, 39 | 101.5, 11.4, 33 |
| 16, 1500 s (336 / 596 s of audio a VFO) | 135.3, -, 54 | 107.6, -, 45 |
| 64, 1500 s (933 / 912 s of audio a VFO) | 265.9, 66.2, 81 | 196.4, 43.0, 60 |

(the audio's share = the run less the audio-off run, per VFO - for the keyed
NBFM runs only roughly: their scene's other writes may differ; fsync calls 10
in every run, none from the audio store). The bytes the WAL and the
checkpoints write depend on how often the OS writes a dirty page back -
this x86's numbers are lower than a Pi's - the ratio is the point.

Per commit (`exp/commits.py`: the 16 kbit/s run's rows written again a
commit per second with the receiver's schema, each WAL frame put to its
b-tree): 4096: 10.2 pages = 42 kB a commit of three VFOs (chunks 3.8 pages,
the (track, t) index 3.2, the t index 1.1, ptrmap 1.0, page 1 1.0); 512:
25.5 pages = 13.7 kB (chunks 14.5, indexes 6.2 + 2.1, ptrmap 1.6, page 1
1.0). WAL + checkpoints per VFO an hour: 65.1 -> 24.9 MB (the Pi 5
measured 200 MB an hour for three VFOs at 4096: 67 each). One VFO alone
(the live store's rows): 4.9 pages = 20 kB -> 10.6 pages = 5.7 kB a commit,
82.8 -> 28.4 MB an hour. Commits of 2 s instead of 1 would save 12 % more at
512 (22.0 MB) - not done: `final` would lag a second more.

**CPU** (the same runs, the receiver's user time an hour of the window; noisy
at this load): 16 kbit/s 1161 -> 1168 s (again: 971 -> 980; 1500 s: 1057 ->
1063), 64 kbit/s 1186 -> 1220 s (1500 s: 1110 -> 1109). The
store thread's own share (`baud-store`, per-thread ticks over 150 s of the
1500 s pairs): 16 kbit/s 0.53 -> 0.67 ms a second, 64 kbit/s 0.87 -> 1.07
ms a second (~0.1 % of a core); baud-dsp the same. SQLite handles ~2.5 x the
pages - the simulation
(`exp/wsim.py`, 3 VFOs 20 min) took 0.54 -> 1.98 s of CPU at 161 B a packet
(64 kbit/s), 0.42 -> 0.74 s at 38 B (16 kbit/s): 0.3 - 1.2 ms a second
more there; measured in the receiver less (above).

### Packing an older store

The writer copies the old file into `bearing_audio.pack.sqlite` (512-byte
pages, the store's schema with the column order of a new store) 20 s after
it opened it (`PACK_DELAY_MS`), in slices of at most 25 ms of its time
(`PACK_SLICE_MS`) and 128 kB of rows (`PACK_SLICE_BYTES`), its passes 50 ms
apart while it copies (`PACK_WAIT_MS`, 200 otherwise): at most one `slice()`
a pass, after the pass' own work (the commit, the envelope, the limit). The
old file stays the store until the end; recording, playback, deletes and the
limit go on in it.

**Paced by the storage (round 2, 2026-12-19).** Copied as fast as the CPU
went (~1.7 MB/s, the copy's own 4 MB checkpoints) the conversion held a Pi
5's SD card for seconds at a time; the uWS loop's host-log append waited
behind it and the live audio overran (`RingBuffer OVERRUN`, "late audio
dropped": 14 - 20 s trains in 3 of 4 conversions, the orchestrator's gdb
stacks). Now:
- The copy's connection has no automatic checkpoint (its WAL hook counts
  the frames instead); the writer checkpoints it itself every 256 kB of WAL
  (`PACK_SYNC_BYTES`, PASSIVE: no reader has the copy open, so all of it).
- After a slice the next one waits until the WAL bytes it wrote fit
  `PACK_RATE_BPS` (768 kB a second); after a sync of t ms, at least
  `PACK_SYNC_REST` x t (2 t) more: a slow card gets a slower copy, and a
  third of the time at most goes to the copy's syncs.
- Before the reader is asked to let go, both files' WAL are checkpointed
  (the copy's, then the old file's, PASSIVE) and the writer rests 2 t: the
  last step's own syncs (`journal_mode=DELETE` twice, the directory) then
  have only seconds of recording left to write.
- A slice or a sync that fails leaves both files as they were (the copy's
  transaction rolled back, or committed with the log entries still in the
  old file); it is tried again a second later, and only 30 failures in a
  row (`PACK_FAIL_MAX`) give the copy up (round 1 gave it up at the first:
  one kill test lost 126 MB of copy to a failure with another program
  writing the old file). The first failure is logged with the step and both
  connections' errors.
- The status' `audio` object gains `packed` (the stores packed since the
  start, its last member): the page's rule "the store's bytes fell: audio
  was deleted" (`baOnStatus` -> `baGone`, which restarts a playing session)
  skips a fall that comes with a new `packed`; a fall of `oldest` is still
  a deletion. An older page keeps its one restart (~0.2 s) at the swap.
- The telemetry logs (host log, WB board log) are appended by a thread of
  their own, no longer on the uWS loop (*wideband-variant.md*, "The
  writes", which lists the loop's periodic writes still left).

- From the copy's first moment, triggers in the old file log every change
  of a chunk (its id) or of an `env_min` row (track, minute) into
  `pack_log`, in the same transaction as the change - whichever connection
  makes it.
- A slice applies the log to the copy (the row deleted there and copied
  again as the old file has it now: an entry applied twice does no harm),
  then copies on from its cursors (chunks by id, then `env_min` by (track,
  minute)). The cursors are written in the copy's own transaction; the
  applied entries are deleted from the old file only after that commit (a
  kill between: they are applied again).
- When the log is empty and nothing lies past the cursors, the reader is
  asked to close its connection (`rd_hold`; it answers nothing meanwhile,
  questions wait); the writer applies what came since, takes the old file
  out of WAL (refused while any other connection has it open: then later
  again), gives the copy `env_dirty`, `meta` and the envelope's triggers,
  takes it out of WAL, closes both, `fs_replace`s the copy into the old
  file's place, syncs the directory and opens it; the reader opens it again
  at its next question. Recording waits meanwhile (chunks queue in memory).
- A kill at any moment: each file is consistent by its own commits; the
  next start goes on from the cursors - on the same boot only (Linux' boot
  id in the copy's meta): after a power cut the last commits of either file
  may be lost (`synchronous=NORMAL`), so the copy could hold what the old
  file lost; it starts again from nothing then (and at every start outside
  Linux). A start that finds the old name missing and a finished copy
  beside it renames the copy (`rescue`); a packed store drops what is left
  of the log (`tidy`).
- Disk: it begins only with room for what the copy still needs (the old
  file's used bytes less the copy's) plus the 512 MiB reserve and 32 MiB
  (`PACK_MARGIN`); it gives up (the copy deleted, the triggers dropped, the
  old file as it was) when the room shrinks below the reserve; either way
  it looks again after 10 min. Never in a playback's sandbox.
- Log lines (stdout): "Bearing audio: packing the store (499.2 MB, pages of
  4096 -> 512 bytes) - recording goes on", "... goes on (... MB written of a
  ... MB store)" after a restart, "... the store is packed - 499.2 MB ->
  301.5 MB, 130326 chunks copied in 558 s (558 s since it began), its last
  step 225 ms - 0 the last slice, 24 the store's WAL, 41 the copy's, 110 the
  swap, 50 the open; 1023 syncs of the copy (the longest 1057 ms), 23 ms
  before the reader's hold"; "put off - the disk has ..." (stdout); "packing
  the store: <step> (the copy: <error>, the store: <error>) failed - tried
  again" (the first of a row), "stopped (...) - the store goes on as it is;
  tried again in 10 min" (stderr). The store's own checkpoints: "Bearing
  audio: N checkpoints of the store since the start, M ms on average, the
  longest L ms" at the end, "a checkpoint of the store took N ms (the disk
  is slow)" for one of a second or more (one a minute at most). No UI.
- An older build (da426c50) opening the old file meanwhile records into it,
  plays it, deletes and trims it as always: the triggers log its changes
  too (`pack_log` is a table it does not know), and the next start of this
  build applies them. A packed file is an ordinary store to it (the same
  schema; SQLite reads any page size).

Timed (`pack_time.sh`: the receiver alone, no heimdall, the store copied in;
x86 NVMe, load 5): 499 MB (130326 chunks, 16 kbit/s rows) -> 302 MB in 7 s,
its last step 164 ms, the receiver's CPU 6.1 s from start; 1498 MB (390978
chunks) -> 905 MB in 39 s, last step 505 ms. With three WBFM decimators
recording (load 15 - 25): 499 MB in 11 - 13 s (last step 171 - 250 ms),
1498 MB in 36 s (324 ms). Meanwhile (`e2e/mon.py`, a status a second and a
60 s fetch every 2 s): every fetch answered with the same bytes before,
during and after, in 4 - 115 ms; the store thread used 4.3 s of CPU over the
499 MB copy. `dropped` rose in those runs at the first audio after the
start - so did it without any copy (a 512 store, the same scene: 3, 24, 39;
da426c50 on its own: 75): the bearing store's pairing on this loaded
machine, not the copy.

Round 2 (paced, the same x86): 499 MB -> 302 MB in 558 s (1023 syncs of the
copy, the longest 1057 ms - this machine at load 7 - 12 from other jobs; its
last step 225 ms); with three WBFM decimators recording during the kill
tests below 504.6 MB -> 305.0 MB in ~9.5 min.

On a Pi 5 (to time it where it matters, the SD card): see *On the Pi 5's SD
card* below.

**The store's own checkpoint stays at 4 MB (decision, round 2).** Measured
on x86 (`meas2.sh`, 15 min, three WBFM VFOs at 16 kbit/s, a new 512 store,
`KRAKEN_BAUD_TEST_CKPT_KB`): the audio's writes per hour of recorded audio
(the run less the audio-off run, 67.4 MB/h) 14.6 MB at 4 MB, 16.1 MB at
1 MB, 32.2 MB at 256 kB (fdatasync calls 36 / 48 / 171 over the process'
~16 min): every checkpoint writes the b-trees' hot pages and the file
system's journal again. At 4 MB a 512 store checkpoints every ~5 min at
16 kbit/s with three VFOs (the second Pi soak below: 3 in 20 min, 1.4 s on
average, 2.5 s at the longest on that card - none of them seen in the audio
or the web answers: the store's thread waits, the loop does not); the stall the orchestrator saw
without a conversion (one burst of 9 OVERRUN lines in 18 min) came from the
loop thread's host-log append, now on a thread of its own
(*wideband-variant.md*, "The writes"). Each checkpoint is timed (a log line
at the end, and one for a checkpoint of a second or more).

**Tests** (all on the TEST build, the job's scratch):
- Kills: the receiver killed with SIGKILL at random moments of the copy
  (`killtest.py`): 4 kills on a 499 MB store, 40 on a 1498 MB one (each
  0.3 - 1.3 s after a start; the copy went on 38 times), 24 on a 499 MB one
  while a second connection inserted (1083), deleted (754) and updated
  (624) chunks and put (343) and deleted (246) `env_min` rows. After every
  kill both files' `integrity_check` ok (and, without the second
  connection, every chunk of the old file at that moment in the store just
  before it was replaced: 44 of 44); at the end of each run the replaced
  store equal row by row (chunks, `env_min`, `env_dirty`, `meta`) to the
  packed one just after (`cmpstore.py`), no pack file or log left (and,
  without the second connection, the seed's chunks unchanged in the final
  store). And at each step of the
  last step (`KRAKEN_BAUD_TEST_PACK=kill:1..5`: after the old file left
  WAL, after the copy was finished, after both closed, after the rename,
  after the open): the next start finished, the seed's 1428 chunks in the
  final store unchanged, integrity ok.
- Disk (`KRAKEN_BAUD_TEST_PACK_FREE`): 100 MB free -> "put off", the store
  untouched (4096 pages, no pack object); free falling to 300 MB during a
  499 MB copy -> "stopped (the disk is getting full)", the copy deleted,
  the old file with every seed chunk and no pack object, recording on.
- An older build on a half-copied 1498 MB store (2.6 min, 1089 chunks
  recorded, 1194 log entries), then this build: it went on and finished,
  the replaced store equal to the packed one row by row.
- What is heard: 30 ranges (5 - 60 s; `e2e/fetch.py`) fetched from
  da426c50 serving a 4096 store and from da426c50 serving the same store
  packed - the KBA bytes, the Ogg file (its stream serial and page CRCs set
  aside: random per file) and the `BRG_AUD_Q` answer identical; 20 ranges
  the same from da426c50 on a 1498 MB store and on that store half copied.
- The size limit: a packed 301 MB store with the limit set to 200 MB
  trimmed to 190.5 MB, exactly its oldest chunks gone (by time, any track),
  integrity ok; a 499 MB older store, limit 200 MB, packed while the limit
  trimmed it (the copy began at 384 MB, the old file at 192.7 MB when it was
  replaced): 116.3 MB, the same 50326 chunks, every chunk newer than the
  oldest kept one kept.
- The orchestrator's journeys (`orch/run_final.sh`'s, ports moved) on a
  clean build of the branch: at load 5 - 7 t_wavegap's longest gap 0.31 s,
  t_rec2 52 / 52, t_journey_m1 41 / 41, t_audq 11 / 11, t_acc_fm 46 / 46; at
  load 17 - 50 t_scope 24 / 24, t_banner 19 / 19, t_banner2 24 / 24. At
  load 25 - 50 the recording journeys lost audio on both builds alike (the
  pairing above): t_rec2 51 / 52 on da426c50 and 51 / 52 on this one (the
  `dropped` check), t_journey_m1 38 / 41 and 39 / 41 (waveform coverage),
  t_wavegap 8 - 22 s and 8 - 24 s; t_acc_fm 44 / 46 on this one at load 45
  (two bearing lanes' fill; not run on da426c50 at that load).
- Round 2 (the paced copy, on x86): the kills again, 10 each on the 499 MB
  store, 10 - 90 s after each start (the first once the copy had begun),
  three WBFM VFOs recording: without a second connection all passed (every
  snapshot's chunks in the store just before the swap 10 / 10, the replaced
  store equal to the packed one, the seed's chunks unchanged in the final
  store, integrity ok after every kill); with the second connection writing
  (32039 inserts, 22802 deletes, 18502 updates of chunks, 10992 / 7311
  `env_min` puts / deletes) the same, packed, integrity ok, equal. kill:1 -
  kill:5 each passed again. A run of the round-1 build with the second
  connection lost its copy once ("copying failed: not an error" - an error
  of the old file's connection, read from the copy's: the reason the
  failures are now retried and logged with both).
- The final build (the checkpoint hook too) again: 10 kills without and 10
  with the second connection (31896 / 22882 / 18465 chunk inserts / deletes
  / updates): both passed as above; the store's own checkpoints there 153,
  4 ms on average.
- The page during the swap (`t_swap.py`, the orchestrator's: the recorded
  audio playing while the copy is put in place): this page and receiver -
  no deletion seen, the session on through the swap (one stall at the start
  of playback, 0.1 s, as in the orchestrator's control run); the previous
  page (8bb924cb) on the same receiver - one `baGone` and a 0.2 s stall at
  the swap, as the orchestrator saw.

### On the Pi 5's SD card (round 2)

The orchestrator's Pi 5 (krakensdr-roof, a 59 GB card 86 % full, the user's
own heimdall and kraken_doa running): a TEST build with moved ports
listening to the user's heimdall, three WBFM VFOs recording, the 500 MB
4096-page store `big500` (232k chunks of ~1.6 kB rows - noise at 13 kbit/s, two to a
4096-byte page already: it packs to 483 - 507 MB, little gain - the test is the load). Each run: the web port asked
twice a second (`curl`, HTTPS), the `RingBuffer OVERRUN` and "late audio
dropped" lines counted, the recorded chunks' gaps, `cmp_store.py` (every
chunk and envelope minute of `big500` in the result, unchanged). Logs in
/dev/shm.

| run | time of the copy | OVERRUN lines | late-audio lines | web answers (slowest) | last step | store vs big500 |
|---|---|---|---|---|---|---|
| soak, da426c50 (no copy), 20 min | - | 0 | 0 | 1982 (0.115 s) | - | - |
| soak, this build (no copy), 20 min | - | 0 | 0 | 2113 (0.259 s, at the start) | - | - |
| soak, this build again (after c2, load 7 - 9), 20 min | - | 0 | 0 | 1984 (0.105 s) | - | - |
| c1: conversion | 4290 s (72 min) | 0 | 6 (101 - 111 ms each) | 7247 (0.180 s), none slower than 0.3 s | 477 ms | PASS |
| c2: conversion, the receiver killed (SIGKILL) 600 s into the copy | 3573 s (60 min; 2948 s after the restart, from 85.7 MB) | 0 | 0 | 6019 (0.154 s); 2 unanswered at the kill (the restart) | 924 ms | PASS |
| c3: conversion | 2503 s (42 min) | 0 | 1 (102 ms) | 4457 (0.175 s) | 628 ms | PASS |
| c4: conversion, the final build (the slow-checkpoint line) | 3307 s (55 min) | 0 | 0 | 5779 (0.204 s) | 376 ms | PASS |

(Round 1's copy on the same card, the orchestrator's runs: OVERRUN trains
of 14 and 20 s and 1240 ms "late audio" drops in 3 of 4 conversions, its
last step 0.6 - 2.4 s.) The recorded
audio's only gaps in every run: 1.3 - 1.5 s every 5 min - the user's
heimdall (its periodic work), in the soak of da426c50 too.

The merged build (this change, the status right after a command and the 64-level
heat map; the orchestrator's own runs on the same Pi, 2026-12-20): a 17-minute
soak on a new store, three decimators recording - 0 OVERRUN and 0 late-audio
lines, 1806 web answers (the slowest 0.141 s), three checkpoints of the store
(1.2 s on average, 1.45 s the longest), the receiver's writes 172 MB an hour
(da426c50: 272 - 280), CPU 89 % of a core (87 %), the store 7.3 MB an hour of
audio per decimator (x1.24; 8.4 before). One conversion of `big500`: 2255 s
(38 min), 0 OVERRUN lines, the result equal to `big500` row by row, its last
step 389 ms, the longest single sync of the copy 30 s - but the recording was
on for its first 3 minutes only (a click of the latency journey's quick burst
landed on the Record switch beside the Audio switch), so the runs c1 - c4
above are the ones with the recording's load. The Audio switch during that
conversion: confirmed by the status in 30 - 33 ms (median), 102 - 213 ms at
the worst, three journeys of 20 clicks.

What the card does: during c1 the card wrote ~280 kB/s at about a third of
its time busy (`/sys/block/mmcblk0/stat`), each write waiting ~380 ms; a
single 256 kB sync of the copy took up to 26.9 s (1602 syncs), and the old
store's own checkpoints (4 MB of 4096-byte pages, every ~100 s) took 1.9 -
5.9 s on average, up to 28.7 s (28 - 44 a run; c4 logged the nine of a
second or more). A thread sampler (the receiver's
threads in D state, every 50 ms, 25 min of c1) saw the audio store's thread
(its syncs), the bearing store's and once an unnamed thread in `write()`
(6 s; the telemetry logs' writer is one) wait for the card for seconds at
a time - never the uWS loop, and no OVERRUN. `dd` of 4 MB with fdatasync into the same
folder: 0.2 s when the card was idle, 1.7 - 3.4 s while it was busy. The
conversion's time is the card's: 1 GB written (WAL + file) at a third of a
slow card's time. Faster on such a card only by a larger share of it
(`PACK_SYNC_REST` 1: about half the time) - not done: what else waits then
was not measured.

The late-audio lines (c1: 6, c3: 1, c2 / c4: none; ~100 ms each, the
mixer's buffer held 200 ms for 2 s - not an OVERRUN, no gap in the
recording): at the one the thread sampler covered no thread but the store's
writers waited for the disk; the Pi ran at load 7 - 10 then (two receivers
and the user's heimdall on 4 cores). None in the three soaks.

### CPU

While a VFO's squelch is closed the decimation thread copies its IQ block
(about 2 kB per packet at a 25 kHz VFO) into a queue and the dsp thread keeps
the last 300 ms in a ring - no demodulation, no encoding. While it is open,
the dsp thread runs a second instance of the live demodulator, resamples to
48 kHz and encodes Opus (VOIP, 16 kbit/s by default, complexity 3); the writer does one
SQLite transaction every 1 s.

Measured (`rx/test_cpu2.py`, x86 i7-11800H, the machine's load 31 - 43 from
other jobs, 3 VFOs of a kind, 60 s, per-thread user + system time; perf is
not allowed on this machine), per VFO, % of one core:

| VFO | baud-dsp | baud-store |
|---|---|---|
| NBFM 12 kHz, squelch open (off) | 1.66 | 0.02 |
| AM 10 kHz, open | 1.67 | 0.02 |
| WBFM 200 kHz, open | 4.94 | 0.02 |
| NBFM 12 kHz, closed (pre-roll only) | 0.05 | 0.01 |
| WBFM 200 kHz, closed | 0.04 | 0.01 |

With the feature off the dsp thread costs 0.1 % (its 20 ms wake). The
receiver's own total moved by about the same as baud-dsp (noisy at that
load). The real KrakenSDR run (x86) measured baud-dsp at 3.9 - 4.8 % for
one 200 kHz WBFM VFO: the same. Estimate, not measured: a Pi 4 core is
~4 - 6x slower than this one for this float DSP (as estimated for deflate
in *bearing-history*), a Pi 5 core ~2 - 3x - so per open VFO ~7 - 10 %
(Pi 4) / 3.5 - 5 % (Pi 5) of a core for NBFM / AM and ~20 - 30 % / 10 -
15 % for WBFM; the dsp thread is one thread, so one Pi 4 core holds about
4 open WBFM VFOs or 10 - 14 narrow ones before it overloads (below). A Pi
run should check: baud-dsp's share per VFO kind (`top -H`), `dropped`
staying put and `err` empty with the VFOs a user really records, and how
many open WBFM VFOs it takes to reach the overload.

The envelope (2026-12-15; section 3, *The envelope*): the same two-VFO
keyed NBFM scene for 120 s with and without it (804a3c4a): baud-dsp 19.3 vs
20.2 ms/s (the max over a frame it already holds: within the runs' noise),
baud-store 0.50 vs 0.33 ms/s (the envelope's bytes, the triggers and the
minute rows; per VFO about 0.01 % of a core more), the process 159 vs
163 ms/s.

The encoder's share at each Audio quality: section 7, *Audio quality*.

WBFM: the live demodulator's resampler passes the 19 kHz stereo pilot to
48 kHz (-46 dBFS, 24 dB under the audio, on a synthetic multiplex; nothing
else above 15.5 kHz over -74 dB), and Opus at 16 kbit/s codes fullband. A
WBFM run's encoder is capped at superwideband (`OPUS_SET_MAX_BANDWIDTH`,
12 kHz): at this rate Opus keeps nothing above ~12 kHz anyway (tones at
12.5 / 14.5 kHz decoded 31 dB down uncapped), the decoded pilot goes from
-80 to -142 dB, below 12 kHz nothing changes, 3 % fewer bytes
(`rx/item4c_wbfm.txt`). Other modes are not capped: their packets are
byte-identical with and without this (harness, 30001 NBFM packets). Opus
codes them fullband too, spending bits above 8 kHz on a voice channel's
noise - left as it is (the contract's voice settings). From 24 kbit/s a WBFM
run is coded fullband (section 7, *Audio quality*); at 16 and below the cap
stays.

### Overload

When the dsp thread cannot keep up, its input queue (3 s per VFO, 16 MB in
all - about 1.25 s of eight 200 kHz VFOs) fills and the decimation thread's
newest blocks are dropped whole: the run ends at the jump, a new one starts
with the next block taken (stamped by its position, as after any gap).
What bounds memory and lag, however long the overload lasts (constants in
`bearing_audio.cpp`):
- memory: the input queue `QUEUE_BYTES` (16 MB) plus the one batch the dsp
  thread works on (taken whole from the queue: 16 MB at most); the chunks
  held until final (`HOLD_MAX_MS`, 120 s of Opus per VFO: ~0.3 MB at
  16 kbit/s, ~1 MB at 64), the writer's queue (`STORE_Q_MAX`, 1500 chunks,
  ~3 MB at 16 kbit/s, ~12 MB at 64; beyond it dropped and counted), the
  pairing's wait (`PENDING_MAX`, 64 chunks per VFO). The feature's own
  buffers stay under ~40 MB for eight VFOs at 16 kbit/s, ~60 MB at 64.
- lag (now - `final`): the input waits at most the queue (`QUEUE_S`, 3 s
  per VFO) plus the batch; a position is final `HOLD_MS` (2 s) later, at
  most `HOLD_MAX_MS` (120 s) while a late episode is open; a chunk waits
  for its bearing rows at most `PEND_MAX_MS` (60 s); a stretch for its 11th
  packet at most `SEG_IDLE_MS` (150 s, a backstop: another run or track
  ends it at once); then the commit (1 s). Worst case about 150 s +
  the queue; in practice the pairing's wait for the bearing store, which
  falls behind on a machine that loaded, is the larger part.

Measured (`rx/test_over.py`, 8 WBFM VFOs open on noise, the dsp thread
pinned to one CPU beside 3 CPU hogs - it got 7 - 10 % of a core against
the ~30 - 40 % it needs; machine load 35 - 50), 90 s and 900 s of
overload:
- memory: the receiver's RSS 102 - 228 MB in the 90 s run (from 102 MB
  before the overload: the queue and batch filled, and the allocator keeps
  what was freed), 185 - 231 MB through the 900 s run - flat, no growth;
- lag: `final` up to 37 s behind in the 90 s run, up to 54 s in the 900 s
  run (42 s at its end, 44 s 30 s after the hogs stopped) - not growing;
- what is lost is counted in `dropped` (the queue's drops in ms, counted as
  chunks of 1 s; 840 in the 90 s run, 26 500 in the 900 s);
- `err` says so: "the audio thread cannot keep up: audio is dropped (D<n>
  and others)" from the first drop until 10 s after the last, and one log
  line per such episode;
- the decimation thread does not wait for the dsp thread's work, only for
  its locks, which the dsp thread holds briefly (the queue's swap; the
  floor and the release under the stream clock's lock). In the 90 s run
  (~200 000 blocks) the wait for `in_mu` was at most 0.7 ms and for
  `ck_mu` at most 2 ms; in the 900 s run (1.1 million blocks) 99.98 %
  under 1 ms, but 6 waits of 65 - 105 ms (`in_mu`) and 45 ms (`ck_mu`):
  the dsp thread, starved by the hogs on its CPU, was preempted while it
  held the lock. A limit of a starved machine, accepted: the lock is held
  for a swap or the closed clock bookkeeping, nothing that could be moved
  out without a change there.
- Even unpinned, at that machine load, eight open WBFM VFOs overflowed the
  16 MB now and then (a few hundred chunks in 25 s, with the dsp thread at
  ~40 % of a core): its passes are not evenly spread. Not tuned: the queue
  is a memory bound; overload is reported, not prevented. Narrow VFOs
  beside wide ones are not served first (no priorities): every VFO's blocks
  go through the one queue in order (a narrow VFO's small blocks fit a
  little more often when it is full).

### Digital voice

Voice in a private scope that is not kept (`decoder-secrets.md`: played
live only) is not handed to the bearing audio - `deliver_brg_voice` takes
the engine's `may_leave(r)` like the Recorder's voice track, so nothing of
it is stored (since the merge with the decoder secrets, 2026-12-14; by the
same gate as the Recorder's, not tested end to end here).

The decoded voice (8 kHz, the same tap as the Recorder and Voice to Text)
comes in blocks whose arrival is late by the plugin's decoding and vocoder
delay and its pipe. Its blocks are held 1 s: each block's start is the
least, over it and the blocks after it, of (arrival end - its length - the
voice between), so a block that came late behind its successors takes their
time. A gap between blocks is silence only when over 40 ms and confirmed by
the blocks after it; a gap longer than the hang, or voice ahead of the
count by more than 250 ms, starts a new run. No per-plugin correction is
applied (contract section 2: none is known well enough to subtract), so
the stamps are late by the plugin's own delay - decoding, the vocoder's
frames, the pipe. Measured for P25 (the plugin on the test receiver, 30
synthetic calls): the voice's onset 110 ms after the call's RF start
(median; p95 154 ms, 96 - 180 ms), its end 5 ms before the RF end
(median); the other voice plugins are not measured. One case the arrivals cannot
settle: blocks a decoder stall held back, right before a real gap, fit
before the gap or after it; they are placed after it (late by up to the
gap) and the silence before them. On the harness (`voice` mode, 6 x 300 s,
decoder delays 62 - 111 ms with jitter and stalls) 1 real gap of 266 came
back 67 ms late (limit 40 ms) without the test classing it as that case;
not investigated further - most likely the same limit with the stall's
blocks outside the test's 300 ms window, unproven.

### Audio quality (2026-12-18; work order W7-AUDQ)

The user's question: what compresses the recorded audio, and can the amount
be a setting. Before: Opus, mono, 20 ms frames, VOIP, voice signal,
complexity 3, a fixed 16 kbit/s (`BRG_AUD_KBPS` in `config.hpp`), a WBFM
run capped at superwideband. Now the bitrate is a setting:

- `BRG_AUD_KBPS:<n>`, a whole number 6 - 64 (`BRG_AUD_KBPS_MIN` / `_MAX`),
  default 16, persisted as `brg_aud_kbps`; the status' `audio.kbps` (section
  4). The page offers 8 / 12 / 16 / 24 / 32 / 64 (Audio quality, the
  Recording popover's Audio box); a value set through the API is shown as
  its own entry.
- It applies at once, to running encoders too: `g_kbps` is an atomic the
  dsp thread compares with each run's own (`Run::kbps`) before every frame;
  on a difference `enc_apply` sets the bitrate (and, for WBFM, the band and
  signal below) between two packets. Opus packets describe themselves (the
  TOC byte: mode, band, frame size), so a change mid-run needs nothing from
  the store, the route, the players or the Ogg writer; the lookahead (312
  samples at 48 kHz) does not depend on the bitrate, so the timing does not
  move. Audio already recorded is not changed. No packet exceeds 1275
  bytes at any bitrate (RFC 6716 3.2.1; the encode buffer is 1500, a
  chunk's packet length 16 bits) - 248 B the largest measured at 64.
- At 16 kbit/s and below the encoder is byte for byte that of 59a8edfc
  (`same16`: the real encoder input of three WBFM decimators, 118 s each,
  dumped from the receiver, coded with 59a8edfc's ctl order and with
  `enc_apply`'s, as a WBFM run and as another mode's run, at 8 / 12 /
  16 kbit/s: 18 x 5899 packets, 0 different).
- Inside a debug playback a value set is in force only there (nothing is
  recorded then); the settings replay at its end puts the user's back, like
  `BRG_AUD_MB`.
- The digital-voice runs (8 kHz input) follow the setting too. Measured (the
  programme decimated to 8 kHz as a stand-in, fullband voice): 7.2 / 11.2 /
  15.3 / 22.9 / 30.4 / 45.6 kbit/s at 8 / 12 / 16 / 24 / 32 / 64, the
  log-spectral distance 50 - 3800 Hz 8.6 / 7.3 / 6.3 / 4.7 / 3.7 / 2.2 dB,
  the coherence 0.31 / 0.55 / 0.72 / 0.88 / 0.94 / 0.98 - each step still
  improves; at 64 the coder stops at ~46 kbit/s (narrowband SILK).

**What it costs on disk** (test a, below: one WBFM decimator, squelch always
open, 180 s per setting, the store file read-only; "store" = the used pages,
what the limit and the disk see):

| kbit/s | Opus payload, kbit/s | packet mean / max, B | store, MB/h | store / payload | page entry |
|---|---|---|---|---|---|
| 8 | 7.30 | 18 / 29 | 5.08 | 1.40 | 8 kbit/s · speech only · 5 MB/h |
| 12 | 11.19 | 28 / 43 | 7.61 | 1.41 | 12 kbit/s · speech · 8 MB/h |
| 16 | 15.12 | 38 / 59 | 13.84 | 1.92 | 16 kbit/s · standard · 14 MB/h |
| 24 | 22.35 | 56 / 80 | 15.15 | 1.45 | 24 kbit/s · speech + music · 15 MB/h |
| 32 | 29.81 | 75 / 102 | 17.36 | 1.26 | 32 kbit/s · music · 17 MB/h |
| 64 | 64.39 | 161 / 248 | 31.93 | 1.09 | 64 kbit/s · best · 32 MB/h |

The store's overhead is not even: a chunk (1 s) of 16 kbit/s is ~1.9 kB,
too big for two in a 4 kB page, so each takes a page of its own (section 8,
*The counters*, found the same: 1.82 x on three WBFM decimators). 24 kbit/s
costs only ~10 % more disk than 16. Packing the chunks closer is outside this
change (the store's layout); it would lower 16 the most. The page's
figures are these measured ones (rounded), for a WBFM programme; another
signal at the same setting gives nearly the same payload (the coder spends
the bitrate it is given; less on silence).

**WBFM: band and signal by measurement.** The encoder input of three WBFM
decimators dumped from the receiver (D0 a programme with a 19 kHz pilot at
10 %, D1 the same programme, D2 another), coded offline with libopus 1.3.1
at the receiver's settings and decoded; compared with the input:
log-spectral distance (LSD, 2048-point Hann frames, 50 Hz - 15 kHz and to
12 kHz, a floor 80 dB under each frame's peak), segmental SNR (20 ms frames,
-10 .. 35 dB), the band's magnitude-squared coherence (independent of the
coder's delay: 1 = the content kept, 0 = noise fill) and the decoded pilot.
`OPUS_AUTO` gave the same bytes as `OPUS_SIGNAL_VOICE` in every case
(36 of 36 combinations of input, bitrate and band; libopus runs its own
speech / music analysis only from complexity 7), so only voice and music
are listed:

| kbit/s | encoder | kbit/s out (D1 / D2) | LSD 50 Hz - 15 kHz, dB (D0 / D1 / D2) | LSD to 12 kHz | segSNR, dB | coherence 8 - 12 kHz | 12 - 15 kHz | pilot out (D0, in -73.8 dB) |
|---|---|---|---|---|---|---|---|---|
| 16 | SWB cap, voice | 15.1 / 15.8 | 6.82 / 7.48 / 11.57 | 6.63 / 6.74 / 7.52 | 4.92 / 4.83 / 1.96 | 0.24 / 0.32 / 0.13 | 0.01 / 0.01 / 0.00 | -143 dB |
| 16 | fullband, voice | 15.1 / 16.0 | 6.23 / 6.43 / 7.54 | 6.65 / 6.75 / 7.52 | 4.87 / 4.80 / 1.95 | 0.27 / 0.36 / 0.14 | 0.01 / 0.01 / 0.00 | -88 dB |
| 24 | SWB cap, voice | 22.1 / 23.8 | 6.30 / 6.96 / 11.13 | 5.96 / 6.02 / 6.72 | 5.79 / 5.74 / 2.20 | 0.57 / 0.64 / 0.44 | 0.01 / 0.01 / 0.00 | -143 dB |
| 24 | **fullband, voice** | 22.3 / 24.2 | 5.61 / 5.77 / 6.87 | 5.94 / 5.99 / 6.69 | 5.74 / 5.71 / 2.19 | 0.70 / 0.74 / 0.46 | 0.01 / 0.01 / 0.00 | -87 dB |
| 24 | fullband, music | 24.4 / 24.4 | 6.04 / 5.59 / 7.00 | 6.30 / 5.59 / 6.73 | 8.27 / 8.93 / 3.59 | 0.08 / 0.19 / 0.03 | 0.01 / 0.01 / 0.00 | -74 dB |
| 32 | SWB cap, voice | 29.6 / 31.9 | 5.86 / 6.54 / 10.73 | 5.38 / 5.42 / 6.00 | 6.18 / 6.14 / 2.30 | 0.85 / 0.87 / 0.69 | 0.02 / 0.01 / 0.01 | -144 dB |
| 32 | **fullband, voice** | 29.8 / 32.2 | 5.15 / 5.33 / 6.35 | 5.40 / 5.44 / 6.02 | 6.15 / 6.13 / 2.30 | 0.85 / 0.86 / 0.70 | 0.01 / 0.01 / 0.00 | -87 dB |
| 32 | fullband, music | 32.4 / 32.4 | 5.20 / 4.85 / 6.27 | 5.35 / 4.77 / 5.79 | 9.02 / 9.37 / 3.78 | 0.62 / 0.73 / 0.44 | 0.01 / 0.05 / 0.00 | -74 dB |
| 64 | SWB cap, voice | 58.9 / 63.7 | 4.78 / 5.54 / 9.83 | 3.91 / 3.93 / 3.99 | 6.81 / 6.79 / 2.39 | 0.96 / 0.96 / 0.96 | 0.02 / 0.01 / 0.01 | -144 dB |
| 64 | fullband, voice | 59.0 / 64.0 | 4.10 / 3.78 / 4.25 | 4.34 / 4.09 / 4.36 | 6.81 / 6.78 / 2.39 | 0.89 / 0.94 / 0.88 | 0.93 / 0.96 / 0.85 | -74 dB |
| 64 | **fullband, music** | 64.4 / 64.4 | 3.14 / 2.89 / 3.88 | 3.25 / 2.95 / 3.77 | 9.90 / 9.97 / 4.11 | 0.93 / 0.95 / 0.84 | 0.95 / 0.95 / 0.80 | -74 dB |

Decisions (bold above; `enc_apply`, `WBFM_FB_KBPS` / `WBFM_MUSIC_KBPS` in
`bearing_audio.cpp`):
- 16 kbit/s and below: the superwideband cap stays. Uncapped, the 12 -
  15 kHz band is noise fill (coherence 0.00 - 0.01: the lower LSD there is
  noise that happens to have the right level, not the content), up to
  12 kHz nothing changes, and the pilot comes back (-143 -> -88 dB). At 8
  and 12 the coder is in SILK anyway (both the same).
- 24 and 32: fullband, voice. Up to 12 kHz the same as capped, above it a
  closer spectrum (LSD 15 kHz 0.7 - 4.3 dB lower), 8 - 12 kHz coherence a
  little higher at 24 (0.57 -> 0.70 on D0). Music at 24 throws the 8 -
  12 kHz content away (coherence 0.08 - 0.19) for a better segSNR in the low
  band; at 32 it is mixed. Voice kept.
- 64: fullband, music - the best on every measure (LSD 2.9 - 3.9 dB,
  segSNR +3 dB over voice, 12 - 15 kHz kept: 0.80 - 0.95). The capped coder
  keeps nothing above 12 kHz (0.01 - 0.02).
- The 19 kHz pilot passes once uncapped (-74 dB out for -73.8 in at 64):
  +0.4 - 1.7 % bytes against the same programme without it; not filtered
  (a change to the demodulator's output, not the coder's).
- No listening test was possible here: the decisions rest on these
  measurements only.

**CPU.** The encoder alone (`bench/cpu_bench.sh`: opus_encode_float's thread
time, 60 s each, median of 5, x86 i7-11800H, the machine's load ~2.5), ms
of CPU per s of audio, at the receiver's settings per bitrate:

| kbit/s | WBFM (48 kHz) | other modes (48 kHz) | digital voice (8 kHz) |
|---|---|---|---|
| 8 | 2.40 | 2.34 | 1.99 |
| 12 | 4.03 | 4.02 | 2.08 |
| 16 | 4.83 | 4.91 | 2.21 |
| 24 | 5.16 | 5.07 | 2.24 |
| 32 | 5.20 | 5.20 | 2.30 |
| 64 | 2.06 (CELT) | 5.76 | 2.43 |

At most +0.9 ms/s (0.09 % of a core) against 16 kbit/s - small beside the
whole run's ~30 ms/s (demodulation, resampling). In the receiver (test a,
`baud-dsp`'s thread time, one WBFM decimator open) 30.3 / 29.9 / 29.8 /
39.6 / 33.2 / 26.7 ms/s at 8 / 12 / 16 / 24 / 32 / 64 with the machine's
load at 4.8 - 11.9: within its noise. A Pi was not measured; by the factors
in *CPU* above a Pi 4 core would spend ~4 - 6 x these encoder figures.

**Alternatives not taken.**
- FLAC (lossless): one minute of D1 is 3,052,212 B at 16 bits (~183 MB/h;
  24 bits 5,934,654 B) against 112,203 B of Opus at 16 kbit/s: 27 x bigger
  (6.3 x the 64 kbit/s fullband music coder's 483,135 B). For demodulated
  radio, noise included, lossless keeps nothing a listener needs at that
  cost; the players and the route are Opus.
- Codec 2: speech only, 8 kHz, 0.45 - 3.2 kbit/s; a vocoder, made for
  speech, not for music, tones or data audio; and it is LGPL - only as a dynamic system library
  (`docs/dev/licensing.md`, the M17 case: present on some receivers only).
  Not measured.
- Excluded by `docs/dev/licensing.md`: AAC (libfdk-aac, never linked or
  shipped), AMBE / IMBE (mbelib, never committed), anything GPL in
  kraken_doa. MP3 / Vorbis were not measured: every player, the route and
  the saved recordings are Opus already.
- Opus DTX (discontinuous transmission: frames of comfort noise not sent):
  on the same minute of programme 2.4 % fewer bytes at 16 kbit/s, on an 8 kHz
  voice run 0.4 %, on a synthetic quiet carrier (noise at -50 dBFS) 43 %.
  Audio is only recorded while the squelch is open, so the quiet stretches
  it saves on are few. Not taken; if a store of mostly quiet carriers makes
  it worth it, its 1 - 2 byte packets could be stored as they are (the
  store's and the players' one packet every 20 ms would hold) - not tried
  with the players.

**How it was tested** (2026-12-18; the scratch scripts `vc/e2e/t_q*.py`, a
clean build of the commit, the fake heimdall `fb_prog.py` with one WBFM
decimator always open (`scene_d1`) unless said; headless Chromium, real
clicks and keys):
- a (`t_qa.py`): from nothing (a settings file without the key) the select
  says 16 = the status, six entries inside the popover (1600 x 1000); each
  setting chosen by real input (a click on the label, then arrow keys) in
  0.8 - 1.0 s; per setting 180 s of store growth and payload (the table
  above) - monotonic, payload within -9 .. +1 % of nominal, 50 packets a
  second throughout; then 64 held: the status' `rate` (window 600 s) went
  22.4 -> 32.0 MB/h over the window and matched the store's growth (32.02)
  from 600 s on, the popover's line "Writes 32 MB an hour". 15 / 15.
- b (`t_qb.py`): D1 recording at 16, changed by the select to 64, 8 and 16
  a minute apart, a named recording spanning them: D1's 216 chunks
  contiguous to the packet, no run start; packets 37.9 B (hybrid SWB) ->
  161.0 (CELT fullband) -> 18.0 (SILK) -> 37.1; the page played 26 s across
  T1 and across T2 at 1x - one segment each, no decoder reset in the
  stretch, no fault; the recording's Save as one file: ffmpeg decodes D1's
  Ogg (246.000 s, `audio_ms` 246000, ffprobe 246.0) without an error.
  17 / 17.
- c (`t_qc.py`): `BRG_AUD_KBPS:` 5, 65, 16.5, abc, empty, -8, " 16", 0x10
  each refused, the status and the file stay 16, one log line each with
  the sentence; 20 through the API: the page shows "20 kbit/s · custom" in
  its place; 32 survives a restart; a file without the key gives 16 (and
  the key is written back); 99, "abc" and 12.5 in the file give 16 and one
  stderr line each. 21 / 21, and 25 / 26 on a second run with a pid check
  (one restart's helper printed nothing though the pid had changed - the
  harness's output, the setting came back).
- d (`t_qd.py`, 1600 x 1000 and a 390 x 844 touch screen, taps): 59a8edfc's
  page on this receiver - no error, its audio box as before (8 / 8); this
  page on 59a8edfc's receiver - no error, the Audio quality row hidden
  (8 / 8). On a phone the closed select shows "16 kbit/s · standard" (its
  MB/h cut by the width; the phone's own list shows the whole entries).
- e (`t_qe.py`): the user's 24 kbit/s and 600 MB; a debug playback
  (p25-three-units) with 64 / 40 MB sent during it: in force there, the file
  keeps 24 / 600, after the stop 24 / 600 back within 1 s. 8 / 8.
- The orchestrator's journeys on the clean build: `t_rec.py` 44 / 44,
  `t_journey_m1.py` docked 41 / 41 and maximised 39 / 39, `t_acc_fm.py` with
  Hide silence 46 / 46 (as 59a8edfc's branch). `t_wavegap.py` longest gap
  1.80 s in one run (after a decimator's close, the machine's load ~7; the
  page sampled a third as often), then 0.32 / 0.36 s against 59a8edfc's
  build 0.31 / 0.31 s alternating on the same scene - the one run's gap not
  reproduced.
- Not done: a listening test; a Pi; a real KrakenSDR (the fake heimdall
  only); NBFM / AM store growth (the payload follows the bitrate the same
  way; the store's page packing is per chunk size).

## 8. The page

The page's side (`kraken_doa.html`, the section "🔊 BEARING AUDIO" after
the bearing history; its state `baUi` / `baLane` in the globals block).

### Design principles

1. **One clock while listening: the AudioContext's.** While a replay plays
   with Audio on, the playhead is not moved by the animation frames' time
   but by the time of the sample leaving the speakers (`baE`:
   `getOutputTimestamp`, else `currentTime` less the output latency). The
   session's clock (`baS.clk`) has two modes: where sound is scheduled the
   playhead moves 1:1 in the recording's time from the sound's anchor
   (`lr.t = v0 + (E - E0)`, the playback axis follows with `lrAxisOf`);
   in silence it moves 1:1 on the playback axis (`lr.a = v0 + (E - E0)`,
   `lrTimeOf` gives the time). The switch points are fixed in advance:
   a run's first chunk is scheduled at the context time at which the
   playhead's axis motion reaches its first sample, and the sound's end is
   where the playhead leaves it. Because the sound and the playhead are
   two readings of one clock, P1 does not depend on the frame rate: a
   shortened pause (time runs faster than the axis there) is crossed on the
   axis and the next run starts where the axis reaches it; a thinned
   replay's holds only change which row is shown, not the clock; a hidden
   tab keeps the clock (a 250 ms timer ticks while hidden and sound is
   scheduled 5 s ahead then), and after a frozen page the position is read
   from the clock again. A chunk that could not be started on time (late
   decode or fetch) is started at the offset the clock says - joined late,
   never shifted. A suspended or missing AudioContext: no session - the
   replay plays at 1x on the animation-frame clock, silent, the toggle says
   why.
2. **P2 by construction: one writer of the playhead while sound plays.**
   Sound comes only from the session (`baS`, one generation of source nodes
   behind one GainNode). `baSync()` - called by `bhOnReplay` (every seek,
   step, pause, close, signal change and every tick), by the tick and by a
   100 ms timer - ends the generation when the replay should not be heard
   (paused, closed, the toggle off, not shown, another replay or track) or
   when the playhead is not where the session's clock last put it
   (`lr.a !== baS.lastA`): any other writer of the playhead is a seek. A new
   generation starts from the playhead as it is, with a new GainNode; the
   old one is faded (2 ms) and disconnected. No caller has to remember to
   stop the sound.
3. **Fetching.** The audio is fetched by time from the playhead: whatever
   is not yet known from the playhead (less 0.3 s) to 12 s of playback
   ahead (on the playback axis - a shortened pause is minutes of time),
   when less than 7 s ahead is known; one fetch at a time, 6 s timeout,
   aborted when the replay or track changes (an answer for another store is
   dropped). A `next_ms` is asked again from there as a continuation. The
   raw chunks are kept from 20 s behind the playhead (at most 10 minutes of
   audio in all); they are decoded (the page's own Opus decoder instance)
   at most 4 s ahead (8 s in a hidden tab) and the decoded samples are
   dropped 3 s behind. After a start or a seek while playing the playhead
   waits for the audio under it to be known, at most 1.5 s; a late fetch is
   silence while the playhead goes on, and the sound joins at the right
   offset when it comes. Skip silence reads the fetched chunks where they
   are known and otherwise the `BRG_AUD_Q` runs of the replay. The fetch
   starts 1.3 s behind the playhead (the pre-roll's reach, principle 5).
   A play or a seek retries a failed fetch at once (not after its back-off)
   and drops a fetch still out for another stretch.
4. **The lane** (`baLaneDraw`, its data from ONE function, `baLineOf`).
   A lane the graph's subject (`L<vfo>`, the lanes' wire): the lanes'
   answer's `aud` columns (`bhLaneAud`: per column the share of seconds
   with stored audio, -1 not known - every frequency the lane recorded,
   across retunes), nothing asked by the line itself; `--` (-1) is drawn
   unknown (hatched), never as no audio - a lane's activity not known, a
   run whose chunks the store could not read, and ALL of them when the
   receiver records audio but could not open its store (wire point 26):
   then the transport's line says "The recorded audio cannot be read now:
   the receiver could not open its audio store" when it begins (taken back
   when an answer can read it again; `baLaneUnread`: aud all `--` while the
   lane's activity is known somewhere in the view) and the speaker keeps
   the warning. `aud` absent: no audio store, no line. Otherwise (a
   frequency - the filter, an Earlier block -, an ID, a replay, a receiver
   without the columns) it asks `BRG_AUD_Q` for the view and a quarter more on each side; again
   when the view leaves that, when the view is much narrower than what was
   asked, and past its final (principle 6). Debounced (`baLaneFeed`, since
   2026-12-15): asked once the view stood still 300 ms, at the latest 1 s
   after it began to move - nothing per wheel or drag step, the newest view
   wins; the part of the view no answer covers yet is hatched. The lane's
   track: a replay's own, else the subject's at the playhead (or the
   present) - `bhAudTrackAt`. All questions go through one queue
   (`baQPump`): one out at a time, one every 250 ms at most, kinds by
   priority (Mark's own > the clock's runs > the replay's runs > the lane),
   a newer question of a kind replaces an unsent one.
5. **Audio only where the replay has rows** (round 2, the review's class
   1). A *stretch* of a replay is a run of its rows no farther apart than
   its pause threshold (`lr.gap`: 60 s, or 2.5 x the median spacing of a
   thinned replay - so a thinned replay's holds lie inside a stretch: "has
   rows" there means "inside the stretch its kept rows span") and, in a
   replay of selected timeframes (`src.spans`), inside one timeframe
   (`baZones`, cached per replay). Between stretches nothing sounds: the
   timeline is shortened there (a pause over the threshold takes 4 s) or
   the rows were left out (the stretches between selected timeframes, in
   real time when under 60 s). The rule is applied where sound is made, to
   every decoded chunk (`baAudOf` -> `baSched` schedules only its heard
   parts); the playhead then runs on its own clock through the rest
   (principle 1's silence mode). The edges: a run that STARTS within 1 s
   before a stretch's first row (`BA_PAD0`: the 300 ms pre-roll plus T4's
   0.5 s) is heard from its start, one that ENDS within 1.5 s after the last
   row (`BA_PAD1`: the 500 ms hang plus T4 and a row's spacing) to its end;
   a run that goes on past either reach (a squelch left open) is cut at the
   row - so always-on audio crosses a shortened pause in exactly `LR_GAPC`,
   silent. Where the store around an edge is not fetched yet the decision
   waits (nothing is scheduled past it). Skip silence looks for the next
   HEARD audio (the chunks through `baAudOf`, the runs through `baRunAud`,
   cut the same way), so it never lands in a left-out stretch.
6. **Everything kept from the receiver has a horizon: `final`** (P6, the
   review's class 2). `baFin` is the newest `final` seen (status, every
   `BRG_AUD_Q` answer; it goes back only by more than a minute - the
   receiver's clock stepped); a receiver without it: now less 6 s
   (`BA_EDGE`). A fetch carries the final known BEFORE it was sent (the
   route has no final of its own; final never goes back, so that one is a
   floor at the moment of reading): its answer is known only up to it,
   chunks starting at or after it are not kept, chunks it overlaps are
   replaced and chunks it no longer holds are dropped (deleted meanwhile).
   No fetch starts at or past final: while final stands still nothing is
   fetched, and the replay's runs are asked again (`baRpAsk`) after 1 s,
   doubling to 8 s while their final does not move (`baReGap`) - only
   while the replay's span reaches past their final; the lane the same with
   2 s as its shortest gap; Mark's own window the same. The decoder is reset
   at a run start's flag and wherever decoding does not continue the chunk
   it decoded last (a seek, another store) - never where an answer happens
   to begin (`baResets` logs each for the tests). A `next_ms` that does not
   move past the asked start is a fetch fault (back-off 1 - 8 s, shown on
   the toggle), thrown before anything is stored. A status whose `oldest`
   moved or whose `bytes` fell (a deletion, the limit) drops everything kept
   (`baGone`): the runs, the lane, the fetched audio; a session sounding
   stops and starts again from the audio as it is now.
7. **Faults never stall and never mislead** (P4, class 3). One watchdog on
   the speaker clock (`baCkCheck`, every tick and every 100 ms): a session
   whose context time has not moved for 1.5 s of performance time
   (`BA_CK_STALL`; a context that says 'running' with a stalled device)
   ends with a fault on the toggle, and the replay's own clock takes over
   at 1x; the fault ends by itself when the context time moves again, or a
   press on the toggle tries again. The question queue owns its give-up
   timer (4 s after a question: the queue pumps, the lost question is put
   back unless a newer one of its kind waits - `baQLost`) and pumps again
   on a socket opened again (`baReconnect`, from `bhReconnect`). In a fault
   state (`baFaultText`: the page's audio not started, held by the browser,
   the output stalled, a fetch fault, a decoder fault) the toggle's press
   tries again (resume the context, retry the fetch at once, a new
   session) and does not switch Audio off. A decoder fault ends with the
   next chunk decoded. The race the review suspected in `baPump` (the
   store changed during `await baDec.reset()`, then `continue`) is
   harmless: `decAt` is cleared before the await, so the next chunk resets
   again - at worst one reset too many, never a chunk decoded on a stale
   state.
8. **Mark** (the contract's Select by ear, class 4). *Since the timeline (the
   fix round after the reviews, 2026-12-15)* Mark is rebuilt on the clock - the
   rest of this principle describes the replay's version it replaces, whose
   rules it keeps. `#bh-mark` (the `mark` flag) in the transport's audio group
   `#bh-aud` after Skip silence, and M with the focus in the window
   (`bhClockKey`). The runs: Mark's own `BRG_AUD_Q` (kind `mk`, first in the
   queue) of the track at the playhead (`bhAudTrackAt`), +-10 min
   (`BA_MK_WIN`), narrower while the answer is coarser than 1 s, again near
   its edges and past its final. `baMkTrack` (from `baSync`: every tick and
   every change of the clock) follows the clock's playhead: the run it is in
   and the run heard last, the listening time (performance time while
   playing - Skip silence's jump shortens a pause). The target
   (`baMkTarget`, `BA_MK_HEARD` 1.5 s, `BA_MK_AFTER` 3 s) as below. A run's
   own bearing row: one `BRG_HIST_AT` over the run's seconds of its track
   (`T<track>`; found = a second with a lobe), cached per run, inside the
   moment questions' gap (`baMkHasRow`, `baMkOnAt`). A press (`baMark`,
   `baMkAction`): the run itself (ms) into `bhSelLive` through `lrSelAdd` /
   `bhSelPut` - the range bar follows; on a range Mark made (`baMk.marks`)
   it takes it out; inside a hand-made range nothing; a range Mark merged
   with a hand-made one counts as hand-made. The target is outlined amber on
   the Audio strip above the lane (dim when it cannot be marked), from the
   same function a press uses; the button's tip says what a press would do
   (add / take out the transmission <time - time>, inside a range you made,
   no bearing row of its own, nothing heard yet, LIVE). It takes part in the
   transport's one fit (`bhTrFit`) as one of the audio group's buttons:
   never hidden, an icon (no word), so the fit's steps are unchanged.
   The replay's version: `baMkTrack` (from
   `baSync`: every tick, seek and status) follows the playhead through the
   runs at res 1000 (the replay's, or Mark's own window of +-10 min around
   the playhead when the replay's are coarser - `baMkAsk`): the run it is
   in (`in`: where it came in, the furthest point heard) and the run heard
   last (`last`: left after it had sounded 1.5 s, or wholly from its
   start), and the listening time (`play`: performance time while playing)
   at which that one ended. The target (`baMkTarget`): the run under the
   playhead once it has sounded 1.5 s AND the one before ended over 3 s of
   listening ago; until then, and in a pause, the run heard last
   (`BA_MK_HEARD`, `BA_MK_AFTER`, the contract's text). So a transmission
   that starts within 3 s of listening after the previous one ended is
   taken by a press only from 3 s after that end - a press before then
   takes the previous one (the lane shows it); a transmission shorter than
   that window and followed by a pause is taken in the pause after it (it
   is then the run heard last). The target is drawn in the audio lane
   (amber, `--warn-t`, a pixel wider on each side) at every frame, from the same
   function a press uses, so what is shown is what a press takes.
   A press (`baMark`, the button or M): the run as `lrSelAdd` would add it
   (cut to the rows; a run that holds none: nothing - principle 12); a
   stored timeframe that holds it - one Mark made: out again; one made by
   hand: nothing. Otherwise added through `lrSelAdd` / `bhSelPut`; the new
   timeframe is remembered as Mark's (`baMk.marks`, per track) only when
   everything it swallowed was Mark's - so a mark merged with a hand-made
   timeframe counts as hand-made, and a press never removes or cuts a
   hand-made timeframe. The reviewer's suspicion (a mark widened into its
   neighbour turns the neighbour's press into a removal) cannot happen: a
   press removes only when a mark HOLDS the run, else it adds (and the
   merged mark then holds both). The button is enabled exactly when
   `baMkAction` says a press would change something.
9. **The fit** (P7, class 5). The audio controls give way first, before
   anything the strip had: `baFit` (run by `lrPanelFit` before it measures
   the forms, and when the controls appear) picks for each form the most of
   them that leaves the form exactly as without them - its height, the
   name's width, nothing spilling past the strip: full form 3 (Audio, Skip,
   Mark with labels) / 2 (icons) / 1 (the Audio toggle alone) / 0; compact
   2 / 1 / 0 (`data-audf`, `data-audc`, CSS); a phone (under 480 px, where
   the lines wrap by design) icons. More always opens the full form, which
   holds the rest where it fits. The top line's Audio record chip
   (`#dr-aud`; until 2026-12-20 a switch with a speaker, `#dr-aud-l`, shown
   only where it fit) is always shown with its word, phone included -
   bearing-history.md *Rec: DoA / Audio*.
10. **Listening and the rest of the window** (class 6). The listening needs
    the replay's controls on screen (`baCtlShown`: the Bearings window shows
    the replay, not drive mode); the replay may go on playing on the map
    alone, silent, with the live audio back. No hover scrub while the sound
    is heard (`baHeard`): `bhHistScrub` / `bhWfScrub` ignore a pointer that
    is not pressed and forget the hover's anchor (leaving does not seek
    back); a press (a click) and a drag of the timeline still seek. With
    Audio off, or paused, the hover rule is untouched. The top bar's audio
    switch (`fmEnabled`) mutes the replay's path too (`baRpMute`, its own
    gain node); the volume is the engine's one gain, after both paths. A
    hidden tab's ticks (the 250 ms timer) move the clock and draw nothing
    until the replay stops.
11. **A voice is never shown with another transmission's bearing** (round
    3, the contract's Listening; measured on the hardware: a call's first
    row comes a median 564 ms after its audio starts, worst 4.5 s, and the
    replay holds the previous call's row for up to 30 s). *Invariant*: while
    a run of the replay's audio sounds, a row whose time is before that
    run's start is never drawn as the current one; with no run sounding the
    drawings are exactly as without the feature. *Sounding* is the
    session's own clock (`baRunNow`): the speaker time `baS.lastE` lies
    inside a piece of sound it scheduled - not a level, not a guess. *The
    run's start* is the store's: from the chunk sounding back through the
    chunks contiguous with it (T1) to a run-start flag, or to a gap the
    page has fetched and knows to be empty. Where the walk reaches the
    start of what was fetched (a seek into a long run; 20 s kept behind)
    the start is not known: the replay's runs at res 1000 (`baMkRuns`, the
    transmission as Mark takes it) decide when they hold both the row and
    the playhead, else the row counts as earlier - the safe side. A row
    that counts as earlier (`baRowOld`: its age) is drawn as an earlier one
    everywhere a user reads "the bearing now": the replay's line ("3.1 s
    earlier:" then the row dimmed, its tip says why), the playhead's ring
    in the graph (dashed, dimmed, "-3.1 s" beside it), the map's lobe and
    bearing line (dimmed; the age is in the line), and the DoA display's
    moment (the Bearings window's moment line and the tag on the MUSIC
    pane: "3.1 s earlier"; the polar plot keeps its shape - it shows the
    row's own time already). Left as they are: drive mode (the listening
    ends there - principle 10 - so no run sounds), the live DoA (not the
    replay), the heat map and its estimate (a sum over rows, not "the
    bearing now"). The readout's 150 ms refresh limit does not hold back a
    row turning earlier or current (`lrInfoOld`: redrawn at once).
12. **A run without a bearing row of its own cannot be marked** (round 3,
    Select by ear; section 1: a squelch opened for a moment at its
    threshold - 56 of 224 runs on the hardware). *Invariant (HARM)*: a press
    on Mark never selects a row outside the run it takes. The run's rows
    are the replay's rows of its signal inside it (`baMkHasRow`); without
    one `baMkAction` gives nothing - before, `lrSelAdd` widened such a run
    to the nearest row, another transmission's. The control shows it: Mark
    disabled, its tip "has no bearing row of its own ... it cannot be
    marked", and the target lit dimly (40 %) in the audio lane. Such a run
    is still heard like any audio in the replay's span (principle 5) and,
    as it has no row, the row shown meanwhile is an earlier one
    (principle 11). Nothing else changes for it: it is still the run heard
    last once heard, so a press after a real transmission that a
    row-less run followed takes the row-less one - and does nothing.
13. **A 503 from the audio route** (the receiver's reader busy, or shutting
    down): the fetch is asked again after 1 s (`BA_BUSY`), never backed
    off further; the toggle says why meanwhile (P4).

### The controls

- **Recording** (the Recording popover, `baRecRender`): the Audio switch
  (`BRG_AUD:<0|1>`; since 2026-12-19 it shows what was clicked while the
  command is on its way and the receiver's state from the status that
  follows its echo - `drPend`, 3 s at most; bearing-history.md "The status
  after a command"), the space used, of the limit (`BRG_AUD_MB`; the input
  shows the value as the receiver will clamp it, the same way) and Delete (`BRG_AUD_DELETE`,
  after a `uiConfirm`); Audio quality (`#dr-aud-kbps`, `baQualRender`,
  since 2026-12-18: a select of 8 / 12 / 16 / 24 / 32 / 64 kbit/s, each with
  its use and measured MB an hour; a setting just chosen stays shown while
  the command is on its way - the status has the last word: once it says it,
  or after 3 s without it, the select shows the receiver's value (the status
  goes out at most once a second: snapping back until then showed the old
  setting for up to a second and lost quick arrow-key steps); a value set
  elsewhere is its own entry, "custom"; hidden on a
  receiver without `kbps`); the oldest / newest kept, chunks dropped and a
  fault (`err`, escaped) as notes. The switch (aria-label "Record audio")
  is also the Bearings top line's **Audio** chip: "Rec: [Audio]" since
  2026-12-21 (W20: the bearings are always recorded in coherent mode, so
  Audio is never greyed). With an older receiver (no `always` in the
  status) as W16 made it, 2026-12-20: "Rec: [DoA] [Audio]", a red dot while
  recorded; both greyed with the tip "Needs DoA recording on" while the
  bearings are not recorded - a press then switches audio off but never on:
  no command, the message "Needs DoA recording on". No speaker on either:
  the speaker is the playback's (`#bh-aud-on`). bearing-history.md *Rec:
  DoA / Audio* and *Always on*.
- **The transport's audio group** (`#bh-aud`, `baClkRender`, after the
  speed; since the timeline - the replay's strip `baStripHtml` that held
  them before was removed): Audio (`#bh-aud-on`, speaker / mute; the `warn`
  icon and a tip saying why while it cannot sound, and that a press tries
  again - principle 7), Skip silence (`#bh-skip`, its own pictogram
  `skipsil`) and Mark (`#bh-mark`, a flag; principle 8). Audio is heard at
  1x only (faster plays silently, the live audio on). Audio and Skip are
  remembered per browser (localStorage `kraken_ba`). Hidden while a file is
  shown (it has no audio). In the transport's one fit (`bhTrFit`) they are
  icons that are never hidden.
- **Skip silence** (`baClkSkip`): when nothing is sounding and the next 2 s
  of the playhead hold no heard audio (principle 5), jump to 0.5 s before
  the next.
- **Mark** (M, `baMark`; principles 8, 12). Its tip says what a press would do
  (mark, take out, nothing: inside a hand-made range, or a run without a
  bearing row of its own).
- **An earlier row** (principle 11) - REMOVED with the replay's listening:
  the replay held its last row up to 30 s, so a row from before a run was
  drawn dimmed with its age. The clock's moment is the playhead's own second
  (nothing held), so there is no earlier row to dim: a run's first second
  without a row shows "nothing heard then".
- **Download** (the Export popover, `baDownload`): the graph's span (a
  replay: the part the graph shows) of the chosen VFO as one Ogg Opus file
  (`fmt=ogg`); 404 says no audio, 413 more than 6 hours (zoom in).
- **The lane**: a 4 px band left of the plot, right of the activity strip
  (the plot starts 5 px further right), the runs in the palette's `--spec`
  on a `--s0` well; a run cut by a gap of the graph is drawn on both sides
  of the cut; the run Mark would take lit in amber (`--warn-t`; dim when it
  cannot be marked). The
  Bearings window's help explains it (a canvas has no tip of its own).
- A receiver without `audio` in its status: none of it - no control, no
  `BRG_AUD_Q`, no fetch; the timeline is as before.

### The counters (2026-12-17, work order TL3-REC item 3)

The user: "We need to show a counter of the audio filesize, and how much
data it's using over time, and how much space is left." `baCount(status)`
makes three figures from the status (section 4's `rate` ... `cut`), on every
status:
- **Size**: the used bytes of the limit.
- **Use over time**: "Writes 61 MB an hour (the last 10 min; 58 MB/h over the
  3 h recorded since the receiver started)". Never a stale figure: not
  recording - "Not recording audio: nothing written"; the first minute -
  "measuring"; nothing written for 120 s (`BA_IDLE_S`; every recorded VFO's
  squelch closed) - "Nothing written for 12 min".
- **Space left**: "333 MB left: full in about 5 h 30 min - then the oldest
  audio goes" (the room to the limit at the present rate; with no rate, the
  room alone); at the limit (`cut` set, `bytes` at 85 % of it or more):
  "Full: keeps the newest 8 h of audio - the oldest goes as new audio comes"
  (`newest - oldest`). And "Disk: 41.2 GB free"; a warning when the disk
  less the reserve holds less than the recordings may still grow within their
  limits (the audio's room while it records, the bearings' while they record,
  the archives' while they are on), naming each and saying that recording
  stops when the disk is full.
- **Where**: all of it in the Recording popover's Audio row (the note under
  it, `#dr-aud-note`, before the kept-from line). In the top line, while
  audio is recorded, short, as the first parts of the recording's chip
  (`bhRecLine` -> `bhHeadParts`, fitted by `bhHeadFit`: parts give way from
  the end): "167/500 MB · 61 MB/h · 5.5 h left" right after the audio
  switch's speaker ("audio 167/500 MB" where that switch is not shown - P7),
  then "bearings 12.3/500 MB" (the bearings' figure says what it is once the
  audio stands before it) and the rest as before; the disk's warning first as
  "disk: 300.0 MB free", an audio `err` as "audio error", and the chip in the
  caution colour (`.wait`) while either holds; the chip's tip carries the full
  sentences (and the error's words). The fit (stage 2, 2026-12-18, A1:
  `bhHeadPlan`, `bhHeadFit`'s ladder): the bearings' figure and "every 1 s"
  give way first; then the button labels (View's word - `.noview`; the word
  "Recording" - `.noword`; the dot and the switch stay) before any audio
  figure; then the audio's shorter forms, each tried with the labels there
  and gone: "7/500 MB · 22 MB/h · 22 h left" -> "7/500 MB · 22 h left" ->
  "7 MB · 22 h"; size and time left go last. Measured (t_topline, load ~27):
  1920 every part; 1600 with the DoA pane open, docked and maximised, all
  three ("1.1/500 MB · 20 MB/h · 25 h left", Export's word gone); 1366 with
  the pane open "7.1/500 MB · 22 h left" (labels gone), closed every part;
  at the limit "482 MB · full", the disk's warning "disk: 300 MB free".
  1100 with the pane open: the chip empty and #bh-morebtn / #bh-maxbtn
  overlap by 24 px - 92694077's page overlaps there too (#bh-viewbtn /
  #bh-maxbtn 24 px, #bh-morebtn / .info-close 20 px): not this change's,
  left; 390: the chip is not shown (CSS), the more button and the close
  overlap by 14 px in both pages. Pictures: um/shots/a2_*, o92_*.
- `armed` (A2): the popover's line says both - "Records the audio of D0, D1,
  D2 while their squelch is open - open now: D1" (or "- none open now");
  an older receiver: the old line.
- An older receiver (no `rate` / `free`): the size only, as before.

What the rate counts: the store's pages each commit takes (`used_bytes()`
after it less before it), not the Opus payload - the figure the limit and
the disk see. A ~2 KB chunk takes nearly a page of its own: on the fake
WBFM scene below the pages are 1.82 x the payload (22.3 MB/h of store for
12.2 MB/h of Opus, three tracks); the user's store holds 114 MB of Opus in
167 MB (1.46 x). A later change that packs chunks closer would lower both.

Tests (x86 dev machine, the TEST receiver on 29850 with the fake heimdall,
`tmp/um/e2e/t_cnt.py` polling the status every 5 - 10 s against the store
file read-only, `statvfs` and the load; three WBFM decimators with
programme audio, two keyed at random and one always on):
- Size: the status' `bytes` against the file's used pages at the same poll:
  0 B median, 12 KB max (198 polls; the commit in between), load 16 - 28.
- Rate: against the store's growth over the rate's own window (`rate_s`
  >= 540 s): 0.4 % median, 1.0 % max (40 windows, ~22.3 MB/h), load 20 - 24.
  Off: -1 within 5 s; on again: "measuring" for 60 s, then 22.1 MB/h. One
  decimator keyed in 31 bursts (169 s on in 600 s), then 300 s of silence,
  then on: 0.5 % median, 4.5 % max (108 windows, 4.4 -> 2.3 MB/h as the
  silence entered the window; load 26 - 34); "nothing written" from 123 s
  to 303 s of silence in every poll (37), "0.8/500 MB · nothing written ·
  499 MB left" in the top line (`quiet_top_1920`).
- 20 MB limit: the predicted time to full against the first `cut` (3 260 s
  after the start): 1.8 % median of the time left, every prediction within
  10 % from 160 s on; the first ones (60 - 150 s: the first minutes' rate
  reads low - 19.4 MB/h against 22 - while the decimators start) up to
  18 % (290 predictions while 5 min or more were left; load 18 - 37). The
  limit trimmed the store from 19.99 to 18.63 MB (93 %); the page then said
  "Full: keeps the newest 51 min of audio" (the newest - oldest span: 50.3 -
  51.6 min against the limit / rate's 53 min) and "19/20 MB · 22 MB/h ·
  full, keeps 51 min" at 1920. (The page's first "full" test, at 94 % of the
  limit, missed the trimmed store: now 85 %.)
- Disk: `free` against `statvfs` at the same poll: 30 MB median, 950 MB max
  of 523 GB (a shared, busy disk; `free` up to 5 s old). The test hook (a
  file that fakes the free bytes, in the TEST build only): 300 MB -> the
  warning in the top line and the popover within 5 s (pictures
  `w_top_1920`, `w_pop_1600`); 50 MB -> `err` "the disk is full: audio is
  not recorded", writes stop, and back within 5 s once the file went.

### The waveform strip (2026-12-15)

The user: "display an audio waveform just above D0, that shows the audio
waveform on the timeline, and where audio was active". It replaces the 4 px
audio line under the selected lane (one place for the audio on the timeline).

- **Where** (2026-12-16, the user: "keep the audio bar in the same spot
  always"): right under the graph, above ALL the lane rows, on the graph's
  time axis - the same place whichever row is selected, however many rows and
  ID sub-rows there are (it was above the selected row: it moved with the
  selection). The label in the gutter says whose audio it is: "Audio D1" on
  one line where it fits, "Audio" / "D1" on two in a strip 22 px or taller,
  else the name alone (just "Audio" with one lane). Height (`baWaveH`,
  `BA_WAVE_H`): 26 px in the small layout, 40 px maximised (22 / 36 before
  2026-12-16), 16 px on the phone and in a low window (under 900 px tall -
  1366 x 768 - or a canvas under 120 px). The plot gives the height up:
  `bhLnLay` places it (`wy` 0, `wh`) at the lanes' top, `bhGeom` gives it
  (`R.ay`, `R.aw`; the turned frame's `ax0`, `aw`); `bhLnRowAt` counts it as
  the selected row's, so a press, a drag (the playhead), a hover (the moment)
  and Shift + drag (a range) act exactly as on the row. A replay or a file
  shown keeps the 4 px well under its row as before (`R.au` 1; a DoA log has
  no receiver audio); a receiver that records no audio: no strip, the layout
  as before (`R.au` 0).
- **What** (`baWaveDraw`, one column per device pixel, the newest at the
  right; 2026-12-16, the user: "the waveform image looks like it's always
  clipped, it basically looks like a solid bar"): a mirrored waveform on a
  LINEAR amplitude scale - full scale (0 dBFS) = half the strip's height. The
  BODY is the column's MEAN level (`avg`: `baMeanOf` over the answer's columns
  a pixel covers - their power mean, as the receiver's), in the bearing's hue
  with Bearing colours, plain `--spec` without; the PEAK (`lvl`) a tint of the
  same colour behind it at 0.45 of its strength (`BA_WAVE_PK`; 0.33 until the
  body became the RMS - see below). The body is the RMS (2026-12-16, a
  review of the pictures: the mean of peaks still read as a solid
  band at 30 s, where a column is one 20 ms packet and broadcast packets all
  peak at 0.7 - 0.95): what a person expects from an audio editor - the RMS
  as the body, the peak as the outline. Audio recorded before the receiver
  kept the RMS keeps the mean of its peaks (`pk` in the answer): it draws
  with a fuller body, and the title says "level ... from the peaks (recorded
  before the receiver kept the RMS: drawn fuller)" there; elsewhere "RMS ...
  dBFS". Measured on real broadcast programme audio through the receiver
  (WBFM, limited at -0.5 dBFS peak as the user's FM recordings are): the
  body at -8.8 dBFS median (0.36 of full scale) where it was -2.1 dBFS (0.79)
  from the peaks, 7.8 dB under the peak. The tint's strength, chosen by eye
  on those recordings (0.33 / 0.45 / 0.55 / 0.65 compared, docked and
  maximised): with a body a third of the height the outline is most of the
  strip, so it must still say at a glance where audio was - at 0.33 it read
  as a dark band on the dark well, at 0.55 and over as a solid band again
  with the body lost in it; 0.45 keeps both. Each half
  height `max(1, min(hh, round(a * g * hh * d) / d))` (`baRowWave`; g the
  row's gain, 2026-12-21 - *The rows' waveforms*): at least 2 px of body
  wherever audio is, edges on whole device pixels. Linear, each row scaled to
  its loudest in view (*The rows' waveforms*, the gain): a dB scale put an FM
  broadcast's -0.5 dBFS peaks (every 20 ms packet) at full height in every
  column - "a solid bar" (2026-12-16); the plain linear scale that replaced
  it drew NBFM / data at -20 to -45 dBFS as a 1 px line (2026-12-21). A
  receiver without `avg` (status `env` 2): the same drawing from `lvl`
  alone (the body the peak, no tint). A pixel whose mean is `--` (a minute
  not made again yet) draws the 1 px body, the peak's tint around it.
  The rest as before: a 1 px base line in `--spec-m` wherever audio
  was recorded, also where it is quiet (so where audio was active reads at
  every zoom); "recorded, level not kept" a flat band of half height in
  `--spec-d` outlined in `--spec-m`; nothing (the well, `--s0`) where no
  audio was recorded; hatched (the lane row's two tones) where not known.
  Each kind is one path and one fill: 0.2 ms median, 0.3 ms max at 2560 x
  1440 ratio 2. Mark's target: an amber (`--warn-t`) outline around its run,
  dim when it cannot be marked. The playhead and the moment lines cross it.
- **The title** (`baWaveTip`, from what the last draw drew - no layout and no
  question per pointer move): "Audio · 17:50:01 · audio recorded 17:49:56 –
  17:50:02 · 446.05 MHz · RMS -18 dBFS · peak -12 dBFS", "no audio recorded", "not known
  yet"; level not kept says so.
- **Which audio** (what the line showed): a lane - `BRG_AUD_ENV` with `L<vfo>`,
  each second the track the lane was on (the receiver joins them); the
  frequency filter / an Earlier block - its track; a picked ID - the track of
  the frequency it is on at the playhead (the present in LIVE: `bhAudTrackAt`,
  the audio the clock plays). Chosen because the store keeps audio per
  frequency, not per ID: the strip shows that frequency's audio, the ID's own
  sub-lane right under the lane row says which of it is the ID's - an "ID's
  audio" would be the same audio cut by the ID's seconds, and hide the other
  stations the user hears when playing.
- **The question** (`baWaveFeed` / `baWaveAsk` / `baWaveOnAnswer`): the view and
  a quarter more each side, about a column a device pixel (at most 2000: at
  2560 ratio 2 a column is ~2 device pixels; a whole number of ms a column, the
  columns on its multiples from the epoch); asked again when the view leaves
  that, when its columns are much coarser than a question now would give, and
  with a back-off (1 s doubling to 8 s) while the answer is not all known.
  Debounced as the line was (`BA_LANE_DEB` 300 ms, at most `BA_LANE_MAXW` 1 s
  after the view began to move); one out at a time (lost after 5 s), the
  newest view waits. Within the receiver's caps (`parse_env`: at most 2000
  columns, at most 400 days - anything else gets NO answer): the margins
  shrink to the 400-day hull less two columns of aligning (the older first;
  a view longer than that its newest part), the columns widen when aligning
  the first column made one more than 2000. A question lost (no answer in 5 s)
  is asked again by itself, one per 5 s (`baWaveLostT`: the question waiting
  behind it too). The uniform and the segmented form (Hide silence) share the
  receiver's one waiting question a page: sending either clears the other's
  in flight. After a reconnect nothing is asked before the new connection's
  status (`baEnvCap`: `bhIdCapKnown()`; `baEnvShown` what is drawn).
  (The page review's findings, 2026-12-15: bearing-history.md's test history.)
- **LIVE** (merged with the timeline's one cadence, bearing-history.md "LIVE:
  one cadence"): the strip has NO timer of its own - `bhLiveTick`'s `bhDraw`
  draws it with the graph's own view end, from the cached answer. Its pixels
  are on a grid fixed in time (multiples of a device pixel's ms), each
  column's edge on the device pixel where the graph shows the same time (the
  graph's image is placed exactly, without smoothing - the same rounding): the
  strip moves with the graph, its content does not shimmer. Past the answer's
  `final` only the TAIL is asked - from the answer's last column before its
  final on, on the same columns - every `BA_LANE_LIVE` (1 s; doubling while
  final stands still), and put into the answer: nothing the page has is asked
  again. A pixel wholly past the store's final is "not known" (hatched): no
  audio is drawn that the store has not confirmed. A PAST view whose end is
  past the final asks every 5 s (`BA_WAVE_PAST`). The known end therefore moves
  in the store's commit steps (HOLD 2 s, COMMIT 1 s): measured below.
- **Only while audio can arrive** (`baAudArrives`; the orchestrator's
  acceptance: 0.8 `BRG_AUD_ENV` a second with recording off): the tail past
  the final - and an older receiver's `BRG_AUD_Q` tail (`baLaneFeed`,
  `baLineOf`) - is asked only while the status says recording is on (or went
  off less than `BA_WAVE_TAIL` 12 s ago) AND a VFO of the subject (the lane's;
  for a track, a VFO on that track) is in the status' `rec` (a run open) or
  was within 12 s (its last packets reach the final after the run closes).
  Otherwise nothing is asked in LIVE (a view change still asks), and the
  status' own `final` says how far the subject is known to have none: those
  pixels are drawn "no audio", not hatched. A run opening asks at once (the
  status is sent when `rec` changes). Assumed: a run shorter than the
  status' step could be missed until the view changes.
- **An older receiver** (no `audio.env`, e.g. 804a3c4a): the strip is there,
  in the same place, the blocks of the line's source (`baLineOf`: the lanes'
  `aud` columns, else `BRG_AUD_Q` for the track) drawn as "level not kept";
  its title adds "The waveform shows once the receiver is updated (this one
  keeps no audio level)". Nothing is asked with `BRG_AUD_ENV`.

### The rows' waveforms (2026-12-17; work order TL3-ROWS)

The user: "Just show the waveform in the decimator timeline row. If audio is not recorded, show a solid bar." The
strip above (*The waveform strip*, above) is gone from the live timeline: each lane row draws its own decimator's
audio over its bar (`baRowsPrep` once a draw, `baRowWave` per row, `baRowGround`) - the strip's waveform (linear,
mirrored, the RMS as the body, the peak as a tint), in the colour the row's column has (bearing / frequency tint /
merged grey) on the strip's neutral dark (`--s0`; round 2: a clip on a track - the row's dim tint stays where the
decimator recorded without audio); recorded where nothing was heard: grey (`BA_ROW_NEU`); heard but no level kept, or
not known and no audio arriving: the bar; heard, not known yet while audio is arriving (the newest second or two in
LIVE): the row's ground - not the bar, which says "no audio" (it flashed at the live edge). The question asks every
row shown at once (`M<lane>.<lane>...`, status `env` 4, section 4) on the strip's cadence, in LIVE on the lanes' own
tail cadence (`baRowsEvery`): one question where the strip had one; older receivers (env 2 / 3) give the selected row its
waveform as the strip did, the other rows their bars; without the envelope, bars. The details, where each of the
strip's parts went (the title, the Mark frame, presses, the hatch, the test handles) and the tests: bearing-history.md,
*Closed lanes leave the view, each row its own waveform, the lobe in the DoA window*. The replay / file well is as
before.

**The gain** (2026-12-21; work order W18-A). The user: "I'm still not seeing any audio waveform on the lane, it just
looks like a straight line." On the linear scale 0 dBFS is the half height: their NBFM / data on 415 - 416 MHz (RMS
-22 to -45 dBFS, peaks -16 to -34 dBFS p50) drew as the 1 px minimum. Now each row has one gain a draw (`baRowGain`):
its loudest in view fills the half height - the body (RMS) and the peak's tint scaled alike, still mirrored. The
loudest is the 90th percentile of the peaks of the pixels the row's waveform is drawn on (`BA_GAIN_PCT`), not the
highest: the user's tracks 42 - 44 each hold a few -0.5 dBFS clicks (36 of 457 pixels in D0's 14:21:40 - 14:24:40),
which held the highest at full scale and the gain at 1; louder pixels clip at the full height. The gain: 0 dB to
`BA_GAIN_MAX` 40 dB (a -40 dBFS loudest fills; quieter hiss stays small), whole dB, rounded down - FM broadcast
(peaks -0.5 dBFS) stays at 0 dB, drawn as before. Outside LIVE it comes from the view alone (a pan or zoom changes it
only where the row's loudest changes); in LIVE the loudest is held and falls `BA_GAIN_FALL` 3 dB a second after it
leaves the view (a louder one takes over at once), so a burst scrolling out does not jump the row. The title keeps the
true levels (RMS / peak in dBFS); the gain is not in it (the title is ~100 characters already). Measured on a copy of
the user's stores (D0's row, 14:21:40 - 14:24:40, 1600 px, body half height p50 in device px, b139d706 -> this): gain
14 dB; track 10 (steady data, RMS -22) 1 -> 4; tracks 42 / 43 1 / 1.5 -> 1 / 1.5, their waveform with the peak's tint
1 / 3 -> 6 / 6. Tracks 42 / 43's body stays thin: their RMS p50 (-44 / -41 dBFS) is the hiss between bursts, 20 dB
under track 10 in the same row - one linear gain cannot show both (track 42's body at 2 px would put track 10 in
clip); their bursts show (body p90 2 / 11 px). The tests: bearing-history.md, *The rows' waveforms scaled to the
loudest; the Bearing frame's `?`*.

### The window's clock as the driver (2026-12-15)

The Bearings window became a timeline (*bearing-history*, "The window as a
timeline"): one clock, `bhClk` (LIVE / PAST, the playhead `t` in the
receiver's seconds, playing, the speed), written by `bhClockSet` alone. The
recorded audio now follows that clock; a loaded replay (the heat map of the
view, a file) keeps its own listening while the window shows it, until
stage 4 removes the playing of a replay.

**One sound (the merge into the timeline, 2026-12-15).** Stage 4 removed
the playing of a replay, so at the merge the clock became the ONLY driver:
a file carries no receiver audio, a range's heat map is loaded at its end
and never plays (`lrPlay` refuses it), and the play tick drives no audio
while a file or its lists are shown. `baDvId()` is the clock or nothing;
`baStart` always opens `BA_CK`. Everything below that speaks of the replay
as a driver - its stretches (`baZones`, `baAudOf`, `baSpan`), `baTick`,
`baSkip`, the replay's Mark, the strip's Audio controls and `baFit`, the earlier row,
`bhRpOpen` in `baDownload` - was removed as unreachable (Mark was a feature
the user had: rebuilt on the clock in the fix round after the reviews -
principle 8); what plays with a
picked ID is `bhAudTrackAt` (the moment's track of an X pick). The list
and the reasons: *bearing-history*, "The audio merged; the transport's fit".
The audio's buttons give way in the transport's ONE fit (`bhTrFit`); they
are never hidden.

**What changed in the section.** It has two *drivers*: the clock (`BA_CK`)
and a loaded replay (`lr`). The session (`baS.id`) and the fetched audio
(`baSt.id`) belong to one driver; `baDvId()` says which one drives now - the
clock first, so there is one sound at a time. What used to be the replay's
asks the driver: its axis (`baTOf` / `baAOf`: the clock's axis IS its time -
no shortened pauses, no stretches), its playhead (`baHeadOf`), whether its
fetched audio may be kept (`baKeep`) and decoded (`baDecOk`). The hooks
into the window (outside the section, one line each): `bhClockSet` calls
`bhClockAudio(was)` after every change of the clock - a press on Play wakes
the page's audio there (the browser's gesture) and `baSync` follows;
`bhReconcile` calls `baSync` (another subject, the window closed);
`bhPlayTick` asks `baClkT()` for the playhead while a session of the clock
exists.

**The clock's session** (`baClkOn` / `baClkWant`): PAST, playing at 1x, the
recorded audio switched on (the transport's speaker, `#bh-aud-on`,
remembered as `kraken_ba.clk`), the window showing the recording's timeline
(not a replay, not drive mode) in coherent mode, the socket open, the
receiver keeping audio around the playhead (`oldest` - 5 s ... `newest` +
5 s - a page that never recorded audio keeps its live audio while playing),
a track at the playhead, the pointer not holding the playhead (a scrub), the
page's audio running and its clock moving. While it runs the play tick takes
the playhead from the speaker clock (`baClkT`: `baPos` of principle 1 at the
speaker time; held at the session's start until the audio under it is known,
1.5 s at most) and writes it through `bhClockSet` - so the clock keeps one
writer and the lobe asked at the playhead and the sound are two readings of
one clock. Where nothing was recorded `baPos` runs 1:1 on, silent, and a
stored run that comes is scheduled at the speaker time the playhead reaches
it: the audio joins without a jump. Anything else that moves the playhead (a
click, a scrub, a key, previous / next heard, Go) leaves `bhClk.t` where the
session did not put it (`!== baS.lastT`): `baSync` ends the session and
starts one there (P2 by construction, as principle 2). The track:
`bhAudTrackAt(t)` - a lane (`L<vfo>`): the track of the lane's block at t
(`bhLaneTrackAt`: before a retune the earlier frequency's; none in a merged
or not known stretch or between blocks). The lanes' answer covers the view:
past the lane's last block, or outside the answer (the playhead moved out
of the view, the answer for the new view not here yet), the track the VFO
records now, from that track's first second on - a stand-in only: a VFO
back on a frequency it had before gets that frequency's old track again,
whose `first` is the old one (so the status' `first` cannot tell where the
lane's current block begins); the frequency filter or an Earlier block
(`T<track>`): that track; a picked ID: its frequency's; an ID on every
frequency: the track it was heard on at t (where two hold t, the one the
moment shown names, else the newest); a receiver without the lanes' wire:
the VFO's frequency. A track change under the playhead (a retune's block
boundary) ends the session and starts one on the new track.

**Fetching for the clock**: as principle 3, from the playhead; while paused
only once the playhead stood still 400 ms (`BA_STILL`) - one fetch ahead,
nothing decoded; nothing at 2x - 8x, in LIVE, with the window closed or the
recorded audio off (what was fetched is kept while PAST in the window - a
pause, a scrub, 2x - and dropped otherwise). A fetch that fails is said in
the transport's line and on the speaker in a person's words - "the receiver
did not answer" (the network), "the receiver did not send the audio in
time" (the 6 s timeout), the receiver's status otherwise - "- trying again",
and asked again (principle 7's back-off; a play or a jump at once).

**Skip silence** (`#bh-skip`, shared with the replay's): the clock's runs
(`baCr`: `BRG_AUD_Q` kind `ck` from 2 s behind the playhead to an hour ahead,
asked like the replay's - P6) and the fetched chunks; every stored chunk is
heard (the clock's timeline is real time - principle 5's stretches do not
apply). The jump is a write of `bhClockSet` (a new session there). Where
nothing is heard from the playhead up to the receiver's final and that
final is the present (a subject recorded now - `baClkToNow`) the jump goes
to the present: LIVE - at 1x the playhead would trail the present by the
silence for ever. "The present" is measured when the runs arrived: the
final within 4 s of the page's present at that moment (`BA_FIN_NOW`; the
receiver's final trails its present by its 2 s hold and 1 s commit), the
answer at most 3 s old (`BA_FIN_AGE`; the runs are asked again about every
2 s). The first rule (within 3 s of the page's present now) was seldom
true with that lag: playing from 45 s back the playhead waited ~5 s behind
the present in a silence until a lucky tick (the test's 120 s ran out in 2
of 4 runs; a trace: the final 3.5 - 5 s behind the page's present at most
ticks).

**What the user hears** (the rule of a replay with Audio on, section 5 -
one voice at a time, the one the window shows):

| The window's clock | Heard in this browser |
|---|---|
| LIVE | the live audio, as always |
| PAST, paused | the live audio (one fetch ahead of the playhead, nothing decoded) |
| PAST, playing 1x, the recorded audio on, audio kept at the playhead | the recorded audio of the subject's track at the playhead; the live audio silent (nothing sent to the receiver: what it records and other browsers hear is unchanged) |
| ... where nothing was recorded (a gap, a squelch closed) | silence - the session goes on; Skip silence jumps it |
| PAST, playing 2x - 8x | the live audio (the recorded audio is heard at 1x only; nothing fetched) |
| PAST, playing, the recorded audio off, or no audio kept around the playhead | the live audio |
| a scrub held, the window closed (the clock plays on), drive mode, the socket closed (the clock pauses) | the live audio; the recorded audio from the playhead again when it ends |
| a loaded replay is the graph | the replay's own Audio (its strip), as before; the clock's transport is hidden |

Why the live audio is silent while the past is heard: two voices at once
cannot be told apart, and the window shows the past one's bearing; the
muting is local to the page, so R-live (entering PAST changes nothing
outside the window: the recording, the VFO's live audio on the receiver,
the DoA display, the map) holds - entering PAST paused, or at 2x, changes
nothing at all. Within a session the live audio stays silent across a gap
of the recording: switching to the present between two past calls would
mix the present into what is listened to.

**The invariants with the clock** (P1 - P7 of section 5, principles 1 - 13):
P1 the playhead the tick writes is the speaker clock's (measured below); as
drawn it is at most one tick (100 ms, `BH_PLAY_MS`) and a frame behind the
sound. P2 pause, a jump, a scrub, another speed, LIVE, another subject, the
window closed, the socket closed, the speaker off: the session ends in the
same call (silent within the 2 ms fade) and the next starts from the
playhead. P3 nothing where no audio is stored, nothing paused. P4 the
watchdogs as before; no session means the tick moves the playhead (the
clock never waits longer than the 1.5 s hold); the autoplay rule: Play is
the gesture - if the browser still holds the page's audio the transport's
line says "The browser holds the page's audio: press the speaker beside
the speed ...", and a press on the speaker (a gesture) starts it. P5, P6
unchanged (the clock's store and runs have the same horizons). P7: the two
buttons sit beside the speed and give way first: while the transport line
has no room for them Skip silence is not shown, then neither (their states
kept). Measured, not by width breakpoints (`baFit`: a ResizeObserver on the
line and its items, the classes set in the next frame - the line's items
vary since the lanes: the lane, zoom and frequency buttons, the filter
chip, PAST's long clock text); the first version's container query (440 /
400 px of transport) went with the lanes' merge. They add nothing to a
line that spills without them (1280 x 720 and 1024 x 700 with the lanes'
buttons: the lanes' to fit, not the audio's); on a phone the line wraps by
design (`.bh-tr` wraps under 768 px) and shows both.
Principle 10: pointing at the graph never moves the clock's playhead (only
a press does), so hover needs no rule. Principle 11: the moment shown at the
playhead is that second's own (`BRG_HIST_AT` / `_ATS` - nothing held for
30 s as a replay does), so a call's first half second shows "nothing heard
then", not the previous call's row - by construction (and measured on the
real receiver with audio in the fix round after the reviews: the test
history, "the page's fix round after its reviews"). Mark (principle 8) is
the clock's since that round.

**Decoding in slices** (since the lanes' merge): `baPump` decodes at most
`BA_DEC_SLICE` (1 ms) in one task, then yields (`setTimeout` 0) - between
chunks and between a chunk's frames; a store or chunk gone meanwhile resets
the decoder at the next chunk (its state is half way). Before, a fetch's
burst was decoded in one task: 2.5 - 4 ms, and at 2560 x 1440 ratio 1 the
wheel step whose interval it fell in went over 5 ms (5.2 - 5.8; without the
recorded audio 3.0). The first sound after a seek is the first chunk's
decode, as before.

**Measured** (2026-12-15, the test receiver of `tl-rx` with the fake
heimdall's time-coded tone, headless Chromium with a fake audio device; the
measure of the audio job: the playhead when a tone change leaves the
speakers less the change's recorded time): see the test history below,
*The clock as the driver*.

### The top bar's warning while it plays (2026-12-18)

While a session of the clock plays, the live audio is muted (`baLiveMute`)
and what the speakers give is the recording's - with nothing on the screen
above the Bearings window saying so. The top bar now carries a bar for it,
in the place and the form of the Debug / IQ playback bar (`#pb-banner`) and
the trunk excursion's (`#tk-exc-banner`): `#ba-banner`, "REPLAYED AUDIO -
not live", the lane and the frequency it was on then, the moment played
(the day only when it is not today's), and a LIVE button (`bhGoLive`). Its
colour is the "Past" badges' (the map's, the DoA windows': the warn
tokens), not the Debug bar's red: the spectrum and the waterfall stay live,
only the audio is the past's - the bar's tooltip says so, and there is no
overlay on the spectrum for the same reason. (Since 2026-12-25 no longer so: in the past the
live audio is muted all the time and the spectrum shows its recording, or
black - `timeline-spectrum.md`.)

`baBanner()` is called from `baSync` right after `baLiveMute`, so the bar
and the muting cannot disagree: shown while `baS` is the clock's session
and the page's audio switch is on (switched off there was no bar - changed
the day after, below); paused in the past, the live audio is back and the
bar goes. It is taken away 700 ms after the session ended (`BA_BN_OFF`), so
a seek or a scrub while playing does not make the top bar's controls jump;
its text is written once a second at most.

**Whenever the past plays (2026-12-19).** The user played the past with
the top bar's audio switched off and reported no warning: the bar was the
audio's alone. `baBannerWant()` now has three states. 2: a session of the
clock with the page's audio on - "REPLAYED AUDIO - not live", the speaker,
as above. 1: the recording's clock playing the past without it - "REPLAYED
BEARINGS - not live", the clock pictogram (the page's audio off, a speed
other than 1x, Recorded audio off, no audio kept there, the Bearings window
closed: the map still shows the playhead's moment); what is heard then is
live, and the tooltip says so. 0: no bar - LIVE, paused, a file in the
window, not coherent mode. State 2 is taken at once; every other change
once it held `BA_BN_OFF`, so a seek while the audio plays and Play's first
moment (the session starts a moment after the clock) never show the
bearings' words. On its way out the bar keeps its last words (in LIVE the
playhead is no moment). While it shows it is also looked at twice a second:
a change of mode writes no clock. Paused in the past stays without a bar:
nothing plays, and the map's and the DoA plot's own "Past" badges mark what
is drawn. (Superseded 2026-12-20: the bar now shows whenever the map shows
the past, paused too, and names both when the audio plays - "REPLAYED
BEARINGS + AUDIO"; `bearing-history.md`, W10-A's section.)

Tested by a second click journey on the programme scene (24 checks, 24
pass; on the page from before 12 of 22, every miss a missing bar): the
page's audio off - paused in the past no bar, Play the bearings' bar in
0.7 s with the decimator and the moment, its time moving; the audio
switched on - the audio's words, the live audio muted; a seek - 30 looks,
always the audio's words; the audio off again, 2x by the select's arrow
key, Recorded audio off - the bearings' words with the live audio not
muted, and back each time; Pause - gone in 0.7 s; Play with the audio on -
40 looks, never the bearings' words first; the window closed while
playing - the bearings' bar; its LIVE button - LIVE, the bar keeping its
words on the way out (a first try wrote the LIVE clock's "1 Jan" there:
the check caught it); at 390 px inside the screen. The first journey (19
checks, its audio-off check now expecting the bearings' bar) and the
timeline's (41) pass.

Tested by clicks in headless Chromium on the programme scene (one journey,
19 checks, 19 pass): no bar in LIVE nor paused in the past; Play - the bar
within 4 s with the live audio muted and audio fetched; its time moves; a
click elsewhere on the graph while playing - 30 looks over 1.5 s, never
hidden; Pause - gone in 0.7 s; the audio switch off - no bar, on again -
the bar; its LIVE - the timeline LIVE, the bar gone; beside the Debug bar
(forced) the same height and line; at 390 px inside the screen, no
sideways scroll. The timeline's own journey (41 checks) passes unchanged.

### How it was tested (2026-12-04)

A fake heimdall sending a time-coded tone (the second number as one of 20
tones), keyed in scenes (always on; keyed 0.3 - 60 s on / up to 600 s off;
short calls), into a test receiver at 49ae13c2; headless Chromium (muted)
with a tap on `audioEngine.rp` (an AudioWorklet: the tone heard every
10 ms over 40 ms) and a log of every frame's `lr.t`, `lr.a` and session.
The tone heard is compared with the stored audio's tone at `lr.t`. The
scripts are not in the repository.

- **P1** (every 250 ms of 10 min, the tone changes heard against `lr.t`;
  |error| median / p95 / max in ms; the machine shared, load 7 - 55):
  plain 1.7 / 8.3 / 8.3, shortened pauses 4.4 / 8.6 / 33, thinned
  2.3 / 7.7 / 7.7, after 20 seeks 3.3 / 6.0 / 26, after 30 s hidden
  2.0 / 2.0 / 2.0, fetches delayed 0.5 - 4 s 5.3 / 5.3 / 5.8; Chromium on
  two cores (`taskset -c 0,1`): 1.0 / 1.0 / 9.0, 6.6 / 9.0 / 9.4,
  4.0 / 4.0 / 6.0, 3.0 / 5.1 / 5.9, 5.0 / 6.3 / 6.4, 4.3 / 4.4 / 7.6.
  No sound for a time without stored audio in any case; silence where
  audio is stored only in the hold after a seek and while a delayed fetch
  is out.
- **End to end** (short calls, Skip silence on, 105 call starts):
  `lr.t` against the second the tone says, at the first sound of a call:
  median -6 ms, extremes -18 / +10; at its end -16, extremes -24 / +24.
  The first sound comes 322 ms before the key-up (the pre-roll). The
  replay's row shown at a call's start is the previous call's last (a
  squelched VFO has rows only with a bearing).
- **P2 / P3**: thousands of random mouse and key actions (play, pause,
  the timeline, the graph, steps, keys, the speed, Audio, Skip, Select,
  reopen) on D0 / D1 / thinned replays; after each, within 100 ms the tap
  is silent or carries the tone of the new `lr.t`; never sound while
  paused or for a time without stored audio. Six planted faults were
  caught (not stopping on a seek or a pause, a store of another replay, a
  decoder not reset at a run start, scheduling one chunk late, a run
  placed by time instead of on the axis - the last by P1's pauses case).
- **P4 / P5**: every fetch fault (errors, timeouts, a hanging receiver,
  wrong answers, late or lost `BRG_AUD_Q`): the playhead never stalled
  longer than the hold (1.5 s), no exception, the fault on the toggle, the
  sound back after it. 30 min at 1x: the page's heap 29 - 38 MB, at most
  33 chunks and 1.5 MB of decoded audio.
- The lane: pixel for pixel against `BRG_AUD_Q` across a cut gap; 4
  questions in a 5 s drag; following the present, one question every 2 s
  and its newest audio at most ~7 s old (round 1; since round 2 it asks
  past its final instead, principle 6).

### Round 2 (2026-12-04): the review's classes, as properties

The same rig (the test receiver at 2c37a3ea and this page), the machine
shared with other jobs (load 10 - 20). Each class: an invariant (the
principle above), a randomized run over real input (the stored tones,
real clicks and pointer moves), and planted faults (mutants) the run must
catch. The scripts are not in the repository.

- **Class 1, rows** (principle 5): random replays of 1 - 8 selected
  timeframes (D1 always on, D2 short calls; seeds 2 - 12, pauses of
  8 - 358 s, real time and shortened). Every piece of sound scheduled lies
  inside a stretch's heard reach, computed by the test from the store's
  runs (193 / 201 / 117 pieces, none outside); every loud 40 ms window of
  the tap has `lr.t` inside one (+-60 ms; 18 475 windows in one run, none
  outside); a shortened pause is crossed in 3.96 - 4.08 s of playback, a
  real-time one in its length -0.07 s, silent. Mutant (each chunk heard
  whole): caught (3 - 187 pieces outside). The first test version flagged
  sound past the rows that the rule allows (a run ending within 1.5 s) and
  windows straddling a pause (20 ms of playback are seconds there); both
  were the test's.
- **Class 2, final** (principle 6): the mock holds the receiver's final
  back to 3 s behind - 15 s ahead of the playhead (random), freezes it for
  40 s, releases it; D1 and D2. Nothing stored is missing from the runs
  and the lane up to their final (Q1 / Q2 0); no window silent where audio
  is stored once final had passed it 2 s before with the playhead moving;
  no fetch starting at or past a frozen final; 12 - 15 questions in the
  40 s stand-still (the re-ask gaps 1, 2, 4, 8 s); a `next_ms` that does
  not move: one fetch in 3 s and the fault shown, one press recovers; a
  deletion (`oldest` moved): runs, lane and audio asked again. Every
  answer cut after 2 - 4 chunks (the receiver's size cap: answers begin at
  chunk boundaries inside runs): 32 split answers, no reset where decoding
  went on. Mutants caught: final ignored (7 fetches past the frozen final,
  13 silent windows), a reset at every answer's first chunk (21 resets
  where decoding went on), `next_ms` unchecked (670 - 790 fetches in 3 s).
- **Class 3, faults** (principle 7): 34 faults at random moments of
  playing sessions (the speaker clock frozen with the context 'running',
  the context suspended, `BRG_AUD_Q` answers lost, the socket closed, a
  fetch hanging / 500 / 401). The playhead never stood still over 1.5 s;
  each fault the toggle can know was shown (a hanging fetch at its 6 s
  timeout), the others healed by themselves; after the cause, at most one
  press and the sound was back; no sound while paused or without stored
  audio. A lost answer while paused with no status coming: answered again
  after 4.0 s (the queue's timer). Mutants caught: no clock watchdog (the
  playhead stood 8 - 11 s), the press switching Audio off in a fault, the
  queue without its own timer (never asked again). The real case from the
  hardware run (a context 'running' whose time never moves from the
  start, Audio on, play): the fault on the toggle after 1.6 s, the
  playhead at 1.02x from then on; without the watchdog (mutant) exactly
  that run's symptom - the playhead still, no fault.
- **Class 5, fit** (principle 9): 1600x1000, 1366x768, 1280x720,
  1024x768, 900x700, 768x900, 390x844, 360x740, both forms, Audio on and
  off: each form's height and the name's width as without the audio
  controls, nothing spilling that did not before (at 1024x768 Close and
  More spill from the compact form with or without them - not this
  feature's), the top line's switch whole or not shown. Levels seen: full
  3 at 1600 and 768, 2 at 1366 - 1024 and on phones; compact 2 at 1600 /
  900 / 768, 1 on phones, 0 at 1366 - 1024 (More opens the full form).
  Mutant (no `baFit`): caught (heights +16 / +25 px, the name 61 / 30 px
  instead of 130 / 103). The reviewer's "not clickable: #bh-replay" at
  900x700 was the test's: under 1000 px the rail is not on screen (the
  page opens the window from the menu).
- **Class 6** (principle 10): six rounds per seed, each at a random place
  of a D1 replay heard: drive mode ended the session at once with the live
  audio back, and it was heard again on leaving; eight pointer moves over
  the graph kept the session and moved the playhead 1:1 (630 - 660 ms in
  700 - 730 ms), leaving kept it too; a click still seeked; the top bar's
  switch off: the replay's path silent (peak 0.0000), on: 0.17; 2.5 s
  hidden: no draw, the playhead on. Paused (Audio on) and Audio off while
  playing, a hover moved the playhead 5 of 5 times. Mutants caught: drive
  mode not ending it, the hover scrub while heard, the switch not muting,
  drawing while hidden.
- **Class 4, Mark** (principle 8): D2 (short calls) and D0 (long) replays
  at 1x, Skip silence on and off, a fifth of the runs with a hand-made
  timeframe around, over half or beside them; real clicks on Mark at
  moments drawn from the envelope: 0.2 - 3 s of listening after a
  transmission ends ("after"), or from 0.5 s after it starts to its end
  ("during"); each run pressed once. Final runs (seeds 8 - 10, 40 presses
  each): HARM 0 (no run marked before it had sounded 1.5 s or wholly, no
  hand-made timeframe removed or cut); SHOWN 0 (the run the lane drew at
  the last frame before a press is the one the press took, and the lane
  always drew the target function's value); YIELD after 20 / 20, 23 / 23
  and 23 / 23, during 5 / 5, 12 / 12 and 6 / 6. Counted apart, as the contract asks:
  "after" presses where a later run had been heard since (it is then the
  run heard last: the rule takes it) - 0 - 1; "during" presses on a
  transmission that started within 3 s of listening after the previous one
  ended - 9 and 5 with Skip silence on, 0 with it off (Skip lands 0.5 s before
  the next audio) - each took the previous one, as defined; presses under
  1.5 s heard - the rest; presses on a run whose rows a hand-made
  timeframe holds (nothing, by design) - 2 - 5. Mutants caught: a run
  qualifying at once (HARM 4), the 3 s after the previous one ignored
  (with Skip on: 2 YIELD misses, 3 rule breaks), a press removing a
  hand-made timeframe (HARM 28), the lane drawing the run under the
  playhead instead of the target (SHOWN 22 of 25). The first test version
  read the press's record 150 ms late (a live object) and counted the
  rule's own cases as misses; both were the test's.

By code only (read, not run): the race in `baPump` (principle 7); a
receiver without `final` (the page takes now less 6 s - its round 1 tests
ran so); the clock's step back of more than a minute (`baFinSeen`); the
socket opened again pumping the queue (`baReconnect`; the socket test
healed through the status too). Not tested: a real phone (the 390 / 360
sizes are Chromium's mobile emulation), Safari / Firefox, a real
output-device stall (the frozen clock is a patched `currentTime`), the
resize listener of the top line's switch apart from the sizes above.

### Round 3 (2026-12-04): rules 11 - 13, the leftovers, acceptance again

The same rig: a test receiver from the integration branch (2d8c56da for
the rules, bc251130 for the end-to-end run), the fake heimdall, this page.
The machine was shared and overloaded (load 30 - 60 on 16 cores); the
fake heimdall ran up to 33 s behind its own clock for half an hour
(its log of late packets), so no timing result below is judged without
the load beside it, and live-edge timings in that window are not judged.

- **Rule 11 (an earlier row)**: every drawing of "the row now" logged as
  drawn (the graph's ring, the replay's line, the DoA display's moment),
  with the speaker time; the truth is the test's own - the tap's sound and
  the store's runs read from the route (run starts by flag). *Sounding*:
  loud in every tap window over the last 60 ms and the playhead inside a
  stored run; *quiet*: no sound within 60 ms either side; the 60 ms around
  a sound's start or end (the tap's 40 ms window and a frame) are not
  judged. D2 (short calls, Skip silence on, 300 s of random seeks and
  play): 16 556 drawings while a run sounded, 2 431 of them an earlier row
  (63 runs, 10 of them runs without a row of their own); none current
  with a row from before the run (RULE 0) and none dimmed while quiet or
  with the run's own row (OVER 0). D0 (long, Skip silence off): RULE 0 /
  OVER 0, 412 earlier in 15 runs. With the map pane open: 0 / 0 (830
  earlier). Mutants caught: the rule off (RULE 879), the run's start taken
  from the chunk sounding without the walk back (OVER 531: the run's own
  rows dimmed), "sounding" taken as the run scheduled last (OVER 1 404 with
  Skip silence off; with it on the silence after a run is skipped, so that
  run caught nothing - the reason for the second run).
- **Rule 12 (no row, no Mark)**: the fake's transmissions all have rows,
  so 78 row-less runs (the time-coded tone, 1.1 - 1.9 s, at least 2.5 s
  from any row) were written into the test store with the receiver
  stopped. Class 4 with them (D2, Skip on and off, 40 presses each): 5 and
  8 presses took a row-less run, each did nothing with Mark disabled and
  its reason in the tip; HARM 0 (no press selected a row outside the run
  it took). Mutant (today's widening to the nearest row): HARM 6. Class 1
  (timeframes around row-less runs): one inside a stretch's heard reach,
  heard whole like any audio; the others lie farther than the reach from
  any row and are not heard (principle 5). Rule 11 dimmed the row shown
  all through the row-less runs heard (10 in the D2 run above). The two
  YIELD misses of those runs were the test's: a press on a row-less run
  inside a pause over a minute, which the replay shortens and never plays.
- **Rule 13 (a 503)**: 4 - 6 rounds of the busy and the shutting-down
  answers: re-asked every 1003 - 1051 ms, the fault shown, the sound back
  after; mutant (the usual back-off): gaps of 2 s caught.
- **The receiver's `err`** (the overload text "the audio thread cannot
  keep up: audio is dropped (D2 and others)" and a 300-character one with
  unbroken words, through the real status path): shown in the Recording
  popover's note as sent, inside the popover and the window, no sideways
  scroll, at 1600, 1366, 1024 and 390 px; gone when the status has none.
- **Round 1's leftovers** (60 - 110 ms of sound after "reopen" and a
  click): the page's own stop moments logged (`baStop`, on the render
  clock the tap uses). Re-run focused on reopen / clicks / play-pause with
  Chromium on one core at load 33 - 50: sound went on 101 - 661 ms after
  the test sent an action at 7 actions, and stopped each time within one
  render quantum of the page's stop, which came in the same frame that
  first showed the action handled (the frames ran at 8 fps then). That is
  the main thread handling the input late, not a late stop: the P2 check
  now measures from the page's handling (a sound after the first frame
  showing the action handled is still a violation). Round 1's mutants
  again: no stop on pause, no decoder reset, a chunk off by one caught;
  no stop on a seek is not reachable by B's actions any more (a press on
  the timeline or the graph pauses first, so the session ends through
  `baWant`) - the Skip check catches it (2 637 skips, the playhead back
  15 times); a stale store is not reachable either (closing the replay
  drops the store, and B reopens through Close).
  At load 10, 300 actions (43 reopens): nothing. The silences after a
  click / play (110 / 70 ms past the 0.3 s allowance) did not occur in 600
  focused actions. Round 1's harness edge in Select (a press 6 ms before
  a run's end) belonged to the old rule; Mark's suite reads the run each
  press took from the press itself, so it cannot occur there.
- **Acceptance A - G again** (the page of 019813e5, the receiver of
  2d8c56da). A, P1 measured: tone changes heard within 9.3 ms of the
  playhead at worst, unpinned and on two cores, no mismatch, no sound
  without stored audio; 6 - 8 silent windows only in the seeks and the
  late-fetch cases (the fetch after a seek; round 1 had 5 - 7). B: 600
  random actions (seed 15) and 300 focused on reopen / clicks on one core:
  nothing at load 8 - 12; at load 28 - 33 one 1.1 s silence after a play
  on recent D1 audio that a run of the same seed at load 12 did not show
  (not explained; the fake was up to 11 s late then). C, Skip silence: 30
  and 23 jumps, all to the next HEARD audio, 0.5 s before it (the first
  run's two "not the next audio" were the test, which still counted audio
  outside the rows' reach - principle 5). D, the controls: 30 checks ok.
  E, the lane: ok; its live case (the newest audio pixel 4 - 7 s old,
  failing) passed at load 11 (3.6 - 5.2 s). The live edge: ok. F: the
  faults ok; memory over 30 min of play: heap 31 - 39 MB, +2.2 MB from the
  first half to the second, at most 51 chunks. G: page checks and
  screenshots ok. H, main's receiver (no audio) on a copy of the
  history: no audio control, question or fetch, the same replay, axis
  and 60-action session as main's page. Classes 1 - 6 (one seed each):
  ok; class 2's split answers had one tone mismatch at load 47, none
  again at load 8.
- **The reviewer's checks** (its scripts, moved to these ports): the
  clock (the playhead stood still) now moves 10.0 s in 10 s; the queue (a
  lost answer never asked again) has the runs and the lane back after 5 s;
  the live edge (the replay's runs ending 2 s before the fetched audio, a
  reset inside a run) now ends where the audio ends, no reset; Skip as
  before (16 jumps, none off); the spans (Audio on stuck inside a
  shortened pause) now past it after 3 s; the layout's eight differences
  now two (1024 x 768 with the map pane: four lines counted where three
  were, the height unchanged; 900 x 700: the test's - no rail there); the
  look (a hover moved the heard playhead; drive mode kept the session) and
  the top line's switch (cut at 1366 / 1280) as principles 9 - 10 say; the
  exits as before (three cases keep playing: Replay off on the map, the
  graph's VFO, the replay refreshed - the replay's controls stay on screen,
  principle 10). The late-press check calls the old Select and does not
  run against Mark (class 4 replaces it).
- **End to end on the final receiver** (bc251130, its own 20 min
  recording, the mock off, load 11, the fake on time but for 1.1 s once):
  a D2 replay of 1 140 s played whole at 1x with Skip silence (825 s),
  123 transmissions heard, the second each one says (its time-coded tone)
  against the row the graph's ring draws as current. At the sound's
  start (the first drawing 60 ms after the tap's first loud window) the
  previous call's row is shown as an earlier one in 105 of 106; this
  call's first row becomes current a median 489 ms later (p95 508, max
  1.08 s), its time 460 ms after the heard start (the stored pre-roll:
  the heard start is 320 ms before the transmitter's key-up); no row from
  before the heard start drawn as current (rule 11 end to end: 0 of 106).
  The playhead's time against the time heard: 66 ms ahead (p95 79) at a
  start (the drawing judged is 60 ms in), 37 ms behind at an end. At the sound's end the row shown is the call's
  last, 613 ms (p5 - p95 534 - 670) before the end - the squelch's hang.
  On the same recording rule 11's suite (D2, 240 s): RULE 0 / OVER 0
  (1 274 earlier rows dimmed in 49 runs); class 4: HARM 0, YIELD 26 / 26
  and 5 / 5; B, 240 random actions (seed 43): no violation (its first
  run counted a timeline click after which Skip silence jumped on as
  not honoured - the test's). The first try replayed a stretch where the fake heimdall's
  key schedule had run out (D2 keyed for good): not judged.

### Merged with the earlier frequencies, the IDs and the decoder secrets (2026-12-14)

Where this feature met the bearing history's later work (`bearing-history.md`: earlier frequencies, IDs, jumping
to activity, the maximised window) and the decoder secrets (`decoder-secrets.md`):

- Decoded voice in a private scope that is not kept is not handed to the audio (`deliver_brg_voice` takes
  `may_leave(r)`, as the Recorder's voice track does). By the same gate; not tested end to end.
- A delete runs through the history's `delete_store_part` (by VFO, by track, everything; the IDs' rows too), then
  `delete_audio_part`: the deleted tracks' row notes forgotten, their audio cut. `BRG_HIST_DELETE:T<track>` (one
  earlier frequency) comes as VFO -1 with every other track kept.
- The page: the audio lane of an earlier frequency asks for that frequency's own track (before: no lane without a
  VFO on it); the graph's geometry is the measured size (the maximised window too) plus the lane; a replay
  moment's "N s earlier" sits in the history's moment text (earlier frequencies, IDs) and its key carries the
  bearing frame and the age.
- Tested on the merged build (a real receiver + fake heimdall, headless Chromium; the scripts are not in the
  repository): audio recorded and asked per track, the route as KBA1 and as Ogg; after a retune the earlier
  frequency keeps its audio and the page's lane asks for its track; `BRG_HIST_DELETE:T<track>` takes that track's
  audio only (the route's Ogg: 404), the VFO's own stays and goes on; `BRG_HIST_DELETE:0` takes the audio up to
  the command, recording goes on - 19 of 19. The top line with an ID picked and the audio's switch: nothing
  clipped or overlapping at 1600 / 1366 / 1280 px (three rows at 1366 and 1280). The bearing history's own
  sessions unchanged (38 / 38, 21 / 21, 53 / 53, 13 / 13, 40 / 40, live P25 25 / 25 + 12 / 12, two frequencies
  24 / 24 + 18 / 18). NOT run again here: this feature's own suites of sections 7 and 8 (the timing, pairing,
  loss, sandbox and page-property tests) - their harness lives in the audio job's scratch.

### The clock as the driver: how it was tested (2026-12-15)

A clean build of `tl-rx`'s receiver (no C++ change in this piece) with the fake heimdall of the audio job (the
time-coded tone: 500 + 50 x (s mod 20) Hz in second s; D1 always keyed, D0 and D2 keyed in random calls - gaps),
`BRG_AUD:1`; the page in headless Chromium, muted, with a fake audio device (`--disable-audio-output`: a moving
context clock; with `--mute-audio` alone the context's time stands still - the stall watchdog then ended the
session and said so, as it should). The measure of the audio job (section 8, *How it was tested*): an
AudioWorklet tap on the recorded audio's output (Goertzel over 40 ms every 10 ms) and a per-frame log of `bhClk.t`
with the speaker time; for every tone change heard, the playhead at the speaker time it left less the change's
recorded time (the stored chunks decoded by the test, `kba.py`). The scripts are not in the repository.

- In step: D1 for 90 s at 1x - 83 tone changes, median 5.3 ms, p95 5.4 ms, max 5.4 ms (an earlier run: 80, median
  1.3, max 8.7 - the error is a constant per session, a few ms), no drift (0.000 ms per s over 89 s), the
  playhead 90.2 s in 90.5 s; the session heard and the live audio muted at every look; no jump. As drawn (the
  playhead at each animation frame against the sound leaving then) it trails by the play tick's age: median 41 ms,
  p95 90 ms, max 93 ms - P1's 150 ms holds.
- Across gaps (D2, 40 s): every tone change within 10 ms on both sides of each gap; no sounding 10 ms window
  outside the stored audio (of 1285 and 3378); Skip off: no jump; Skip on: 8 jumps, forward only (3.6 - 19.5 s),
  101 s of the recording played in 40 s; playing into the present with Skip on: LIVE, the recorded audio
  stops, the live audio back.
- Pause (a real click on Play), a jump, a real scrub, another subject, 2x, the window closed, the socket closed:
  0 s of sound after the action; a new session in step after a jump (first sound 0.01 - 0.1 s after it), after
  the scrub's release, the window opened again, a press on Play after the reconnect (PAST kept, paused); 2x and the
  closed window fetch nothing; paused, five moves of the playhead 200 ms apart cause one fetch.
- An earlier frequency (VFO 0 retuned away): its own track heard in step (46 changes, max 6 ms), its end paused
  with "End of this recording". An every-frequency subject (stood in: `bhXOn` / `bhXW` - the IDs' own code then
  logs errors for a view it has no data for; they are the stand-in's): `bhAudTrackAt` gives the track the time
  lies on, the session went D1 -> D2 at the boundary, in step on both.
- A4: the heat map loaded while the clock's audio played - the clock's session ended, the replay's own Audio
  played alone, closing it brought the clock's back; never two sessions.
- Faults: a fetch the network refused - "The recorded audio could not be fetched: the receiver did not answer -
  trying again" (the speaker's warn icon, its title "press to try again"), asked again; a fetch that hangs - "...
  did not send the audio in time ..." after 6 s; the network back - heard, the fault gone.
- A deletion (`BRG_AUD_DELETE` from another client) while listening: seen 0.9 s after it was sent (the next
  status), silent from then, the clock playing on.
- The autoplay rule (one run WITHOUT `--autoplay-policy=no-user-gesture-required`): a real click on Play starts the
  page's audio and the recorded audio; playing started without a gesture says "The browser holds the page's
  audio: press the speaker beside the speed ..." and a click on the speaker starts it.
- The audio line (A3): 30 Shift + wheel steps over 2.5 s asked 2 questions (at most one per second while the
  view moves), then one for the view where it stopped (the view and a quarter more each side).
- Budgets with the recorded audio playing (TL_SPEC 6; maximised; the page's work per event incl. the draws and
  the audio's timer work in its interval), median / p95 ms: 1600 x 1000 ratio 1 a wheel step 2.0 / 4.5, a ruler
  drag step 1.1 / 3.9 (max 5.5); ratio 2 1.9 / 2.3, 1.5 / 2.4; 2560 x 1440 ratio 1 2.4 / 3.5, 1.2 / 4.3; ratio 2
  2.2 / 2.6, 1.2 / 2.4. An event in whose interval an answer arrived carries that answer's work (p95 up to 27 ms
  at 2560 x 1440, the graph's image built anew - as stage 1 measured). The audio's own work per timer call:
  median 0.1 - 0.2 ms, p95 0.5 - 2.5, max 3.6.
- The transport with the two buttons: one line, nothing spilling, its height unchanged at 1280 and 1366 px; at
  1024 px in PAST (the long clock) the buttons gave way; on a phone (390 px) it wraps (by design).
- Mutants, one per rule, each run against the test that guards it: 12 of 13 killed - the session not ended when
  not wanted (pause), 2x heard, the window closed still heard, a jump not ending the session, another subject
  keeping its track, the play tick alone moving the playhead, the live audio not muted, the clock's audio while a
  replay is the graph (A4; a first version of this mutant was equivalent - `bhNavCan` already excludes a
  replay), the browser's words for a failed fetch, a fetch at every paused move, the audio line undebounced,
  Skip silence never reaching the present. Alive: Play not waking the page's audio itself - equivalent while
  the live audio flows (its packets resume the context once the page has had a press); it matters only with the
  top bar's audio off, where the recorded audio is muted too.

Not tested: a Pi; the receiver of 804a3c4a (R-old) with this page's audio; real hardware audio; the hidden browser
tab (its timers; by code: the play tick and the 100 ms timer go on); the principle-11 claim (by construction).

### The clock with the lanes: merged and tested again (2026-12-15)

`tl-lanes-s2` and `tl-rx` (to 953947c3) merged into the audio's branch; the TEST receiver built from the merged
tree, a fresh store each time it was rebuilt. What changed for the audio: the track heard (`bhAudTrackAt`) and the
audio line (`baLineOf`) come from the lanes (above, principle 4 and the clock's session); the transport's buttons
give way by measure (`baFit`); Skip silence into the present measured when the runs arrived (`BA_FIN_NOW` 4 s,
`BA_FIN_AGE` 3 s); decoding in 1 ms slices; the unreadable store said (point 26). The tests that drove the VFO
select now use the lane or the frequency filter.
- `c1` 45 of 45 (`fin10_c1`): in step at 1x on D1 (75 tone changes, every one within 5.7 ms; drift -0.016 ms/s),
  gaps (0 sounding windows outside stored audio), Skip silence (9 jumps), pause, jump, scrub, subject, 2x, the
  window closed, into the present, reconnect.
- `c2` (`fin8_c2` 37 of 37; `fin10_c2` 35 of 37 - a budget's sample of 9 events, under the 10 asked for, and the
  fault's "asked again" in a 4 s window the back-off's 1 / 2 / 4 s can fall between: the window is 6 s now - `fin11_fault` 6 of 6): an
  earlier frequency through the filter, the IDs, a replay (A4), faults, the audio line's questions with the filter as
  subject, the fit, the budgets; `lanert` - D2 retuned live: its lane two blocks (track 2, then 5), `bhAudTrackAt`
  [2, 5] either side, the session followed them [2, 5], in step on both sides (12 tone changes, max 7.9 ms), the line
  from the lanes' columns with no `BRG_AUD_Q` of its own.
- Skip silence into the present: the first rule (the final within 3 s of the page's present) failed the test's 120 s
  in 2 of 4 runs; the new one reached LIVE in 4 of 4 runs (~30 s each; a trace: LIVE after 14 s). The mutant that
  puts the first rule back survived its one run (it fails only part of the time); "never into the present" killed.
- The fit (`fin4_c2`): with the audio buttons the line spills no more than without them at 1280 x 720, 1366 x 768,
  1024 x 700, 1600 x 1000 (at 1366 Skip silence gives way, at 1280 / 1024 both - the lanes' buttons alone spill
  there: 553 px in 518 / 382); a phone wraps. Mutant (no giving way) killed.
- Budgets with the recorded audio playing, maximised, median / p95 ms (`fin10`): 1600 x 1000 ratio 1 wheel 1.7 / 2.4,
  drag 1.5 / 2.4; ratio 2 1.9 / 2.2, 0.9 / 1.9; 2560 x 1440 ratio 1 2.6 / 4.0, 1.6 / 2.8; ratio 2 2.4 / 2.7, 1.6 /
  2.3. Before the decoding slices 2560 ratio 1's wheel had p95 5.2 - 5.8 (without the recorded audio 3.0).
- The unreadable store (`probe_unread`, `bhLaneAud` stood in with every column -1): said in the transport's line,
  the speaker warns; taken back when the real answer is back; nothing said with the real answer.
- Mutants (`fin3_mut`, `fin4_mut`, `fin9_mut`): another subject keeping its track, a jump not ending the session,
  the live audio not muted, the clock's audio with a replay, a lane's blocks not used for the track, the line not
  fed from the lanes' columns, the buttons not giving way, Skip silence never into the present - all killed.
- The lanes' fake-receiver suites on this page: `t_p1` 14, `t_p2` 19, `t_p3` 31 every run; `t_ln` 33 in some runs,
  in others one of two checks fails - "the filter: blocks lit / dim" and "closed D2: its moment's frequency" (the
  moment answer without `mhz`) - the same on the page before this round's changes (`page_head`): the fake's timing,
  not the audio.
- Found on the way, the receiver's (fixed in `tl-rx` a97ff952): a live retune merged the lane's blocks into one
  (`k` 2-3) over the whole view - `bhLaneTrackAt` 0, nothing heard.

- On the receiver tip ee1da109 (merged; rebuilt, a fresh store - `fin12`): in step, gaps, pause, into the present
  23 of 23; the lane across a retune and the faults 10 of 10; the unreadable store's words 3 of 3.

Not tested here: a real store that cannot be opened (the page's side of point 26 by a stand-in only); points 21 -
25, 27, 28 beyond the runs above (the lanes' and the receiver's).

### The waveform: how it was tested (2026-12-15)

On 64c075cb (a `git archive` build; only docs changed after it), the
x86 dev machine, no hardware: a fake heimdall with a keyed FM scene (two VFOs, bursts of known deviation =
known audio levels), the receiver against it, the page in headless Chromium (muted). Scripts and outputs in the
job's scratch (`ub/w/e2e`, `ub/w/pg`, `ub/w/fk`, `ub/w/out/fin1_*`), not committed.

- **Levels** (`t_env`): for each VFO, asked by track and by lane (`L<vfo>`), at three zooms - 40 s in 2000
  columns (20 ms a column), 10 min in 1000, 30 min in 100 (wider than a second: the minute level) - every
  column inside a burst within 1 dB of the burst's known level (max 0.47 dB, mean -0.3 .. -0.4), every
  column between bursts `00`; answers under 1 ms. Against the decoded Opus itself the codes are reported only:
  Opus moves a peak by up to a few dB.
- **Restart** (`t_life before / after`): fine and coarse answers for both tracks and both lanes identical across
  a receiver restart. **Retune**: each VFO moved, new tracks; the lane follows (before: the old track, after:
  the new one), the old track has nothing after the retune. **Deletes**: `BRG_HIST_DELETE:T<track>` - its
  chunks, `env_min` and `env_dirty` rows gone, its answers `00`, the other track unchanged; `BRG_AUD_DELETE`
  - every subject `00` over the deleted hour.
- **30 days** (`gen30` + `t_30d`: 86 400 chunks of one track in the old format): marked in 84 ms at start,
  indexed in 28 s; while indexing every view answered in under 44 ms (`ok` false, the rest `--`), after it
  30 days in 11 ms (max 23), 7 days 3 ms, a day and less under 1 ms. **The limit** (`t_cap`, 500 -> 20 MB):
  37.1 -> 19.3 MB, no `env_min` minute without chunks, the trimmed part `00`, the kept part unchanged; with
  the receiver's own recording running no chunk dropped (`capdrop`: 0 in four runs, the build before the
  envelope 0; one earlier run of the envelope's build showed 120 dropped chunks during a trim and did not
  repeat).
- **The old forms** (`t_ident`): 804a3c4a and this build on copies of the same frozen store - all 28
  `BRG_AUD_Q` answers byte-identical (wall-clock fields masked); the status identical but for the new `env`
  key and the base branch's own `lanes` / `play` / `tracks_ver`. 804a3c4a opened and recorded into a store
  with the envelope's tables; its minutes then showed `01`.
- **The page on the real receivers** (`t_wave_rx`): this build - the strip at 22 px (1600 x 1000) and 36 px
  (2560 x 1440 maximised), the page's columns against the receiver's answer for the same pixels (0 off by
  more than a neighbour), the title, a press on the strip moving the playhead; 804a3c4a on the same store -
  blocks only, no `BRG_AUD_ENV` asked, the title's update note.
- **The page on the fake receiver** (`t_wave`, 90 of 90): at 1366 x 768, 1600 x 1000 small and maximised,
  2560 x 1440 and a phone, with sub-lanes, a range and a pick - the strip's place and height, nothing
  overlapping, the columns against the fake's truth, the title, press / drag (the playhead), Shift + drag (a
  range), the pick's subject, Mark's target on the strip, one question per view change (10 wheel steps: 1),
  none standing still, the LIVE re-ask, an older receiver, no audio (no strip). Budgets at 2560 x 1440 ratio
  2: a scrub step (pointer move and the whole frame) median 0.9 ms, max 1.4; the strip's own draw median 0.2
  ms, max 0.4. The lanes' (`t_ln`) and IDs' (`t_ids`) suites with the fake's audio: `t_ln` 31 of 33 (the
  same two "fallback" checks fail on the page before this change), `t_ids` 33 of 34 (the sub-lane count at
  1600 x 1000 small: one row fewer with the strip - bearing-history.md, the lanes' layout).

Not tested: a Pi (the CPU figures are x86); real radio audio (the scene's FM bursts only); the strip while a
recorded file plays through the replay (it keeps the old 4 px well there).

### The waveform on the LIVE cadence: merged and tested (2026-12-15)

`tl-base3` = the segmented axis (`tl-axis-s2`, which holds tl-wave 257062c0) + LIVE smooth (`tl-live-s1`); the page
merged without conflict, then the strip was moved onto the one cadence (827f628b). Clean TEST builds of the merge
(ebb0267b; the receiver is the same at 827f628b) and of 804a3c4a, the fake heimdall's keyed FM scene (three NBFM
VFOs, audio recorded), the live worker's measurement (`ua/L` copied: `meas.js` wraps `baWaveDraw` as a part - the
view end it drew with, its known end, its newest audio, any audio column past the store's final).

| run (90 s) | strip offset from the graph, device px max | audio past final (columns) | known end age med / max s | known end jump med / max s | questions / s (BRG_AUD_ENV) |
|---|---|---|---|---|---|
| D0 1600 x 1000, 10 min | 0.002 | 0 | 4.1 / 5.5 | 1.2 / 2.4 | 1.15 (0.78) |
| D0 2560 x 1440 dpr 2 max, 10 min | 0.006 | 0 | 4.1 / 5.3 | 1.0 / 2.3 | 1.20 (0.82) |
| D0 1600 x 1000, 1 h | 0.000 | 0 | 4.9 / 9.7 | 2.0 / 6.5 | 0.86 (0.48) |
| D0 phone, 10 min | 0.003 | 0 | 4.3 / 5.7 | 1.0 / 2.0 | 1.15 (0.78) |
| D1 (keyed) 1600, 10 min | - | 0 | 4.0 / 5.2 | 1.0 / 2.0 | 1.20 (0.82) |
| D1 (keyed) max, 10 min | - | 0 | 4.0 / 8.1 | 1.0 / 4.5 | - |
| 804a3c4a D0 1600 / max, 10 min | - | (BRG_AUD_Q blocks) | 3.5 / 5.7, 4.1 / 5.6 | 2.6 / 3.9, 1.6 / 2.8 | 0.81 / 0.95 (BRG_AUD_Q) |

`t_live.py` (the contract, with the strip's checks S1 - S3 added and C3's audio check taken from the strip when it is
drawn): 6 of 114 failed - every one S3, the strip's known end jumping more than max(2 device px, 1.5 s) + 0.25 in a
step: the store's `final` advances by chunks (HOLD 2 s, COMMIT 1 s), a jump of 2 s and once 4.5 s; drawing ahead of
it would show audio the store has not said it has. The line before it (tl-live): jumps up to 4.4 s, median 1.5 s.
`t_lt_true.py` 33 / 33 rows (merged receiver), 28 / 28 (804a3c4a) identical. `t_wave_rx`: 20 / 20 on each receiver.
Pictures (looked at): LIVE at 10 min, 1600 x 1000 and 2560 x 1440 maximised, 8 s apart - the strip's bursts under
the graph's bearing ticks, both growing at the right edge (`ub/w/pg/shots/live_f827f628b_*`).

Fake receiver on 827f628b: `t_wave` 90 / 90, `t_live_fb` 18 / 18; the live worker's L3 suites copied from `ua/`
(paths and ports moved): t_p1 14, t_p2 19, t_p3 31, t_ln 33, t_map 23, t_rng 23, t_ids 34, t_flt_ids 3,
t_retune_fb 6, t_from 8, t_nok 9, s_tr 50, s_lay 15, s_fit 90, t_ids_s3 6, t_play_pick 5, t_follow_fb 9,
t_pinch_fb 6, rb_smoke / rb_t1 - t3, fx t_f1_nok 9, t_f2_nav 13, t_f3_mark 17, t_f4 6, t_g1_stale 7, t_g2_file 9,
t_g4_words 9, t_g5 8, t_g5b 4, t_l1a_dup 7 - all passed; the budgets (t_budget_ln / map / ids) no event over budget.
With the fake's audio (the strip shown): t_ln 33 / 33 and t_ids 34 / 34 - the earlier "fallback" failures were a
stale copy of t_ln (from before the Earlier lanes became one lane a frequency), not the page; t_ids' sub-lane count at
1600 x 1000 small is ported to the strip's: two rows and "N more" (`t_ids_aud.py`).

Then (the orchestrator's acceptance of 69cdb5bb: 0.8 `BRG_AUD_ENV` a second in LIVE with recording off): the tail is
asked only while audio can arrive (section 8, *The waveform strip*, "Only while audio can arrive"). Questions per kind
in 30 s of LIVE (10 min view), on clean TEST builds (`t_wave_q_rx.py`; the scene's D0 keyed only in its first 45 s,
D1 always) and on the fake (`t_wave_q.py`):

| receiver | recording on, subject keyed | on, nothing keyed | recording off |
|---|---|---|---|
| merged (envelope), lane D1 / D0 / D1 | BRG_AUD_ENV 24, HIST_Q 6, IDQ 6 | ENV 0; all 0.40 / s; known to 6.4 s | ENV 0; all 0.33 / s; known to 0.6 s |
| 804a3c4a (BRG_AUD_Q) | BRG_AUD_Q 20, HIST_Q 6, IDQ 3 | AUD_Q 0; all 0.27 / s; known to 7.3 s | AUD_Q 0; all 0.23 / s; known to 1.5 s |
| fake (envelope) | ENV 20 | ENV 0; all 0.50 / s (its IDs' IDQ / IDT) | ENV 0; all 0.63 / s |

"Known to": how far before now the strip shows what is known - with nothing arriving, from the status' final. On the
fake the older receiver's three states cannot be run: its status gives the VFO no track in LIVE (a fake artefact; the
real 804a3c4a above). Also found and fixed: a lane at the present past its blocks had no track, so an older receiver's
strip asked `BRG_AUD_Q` for nothing new - `baWaveSubj` takes the lane VFO's track from the status. After it:
`t_wave` 90 / 90 (its PAST standing-still check allows the one 5 s re-ask of a view whose end is past the final while
audio arrives), `t_live_fb` 18 / 18.

### The envelope's writes, its backlog and the document: a review (2026-12-15)

A review of the receiver's envelope (W1) found three points; each fixed and measured on TEST builds of the
fix, of cbf2ff49 (the envelope before it) and of 804a3c4a (the writer before the envelope: 29a372d0's writer
is the same), x86 dev machine, the fake heimdall, no hardware. Scripts and outputs in the job's scratch
(`ub/rx`, `ub/w/e2e`, `ub/w/out/rx*`), not committed. The machine ran at load 30 - 47 from other jobs for
most of it: CPU and time figures are high-side.

1. **Bytes written** (section 3, *Bytes written*): the writer made the minute being recorded once a second.
   Now only ended minutes: 1 VFO 28.5 kB/s against 28.1 before the envelope (+1.6 %; cbf2ff49 41.0, +46 %);
   2 VFOs by WAL frames +2.6 % (cbf2ff49 +37 %). The reviewer's simulation with the fix's pattern
   (`walsim2.py`, 1800 s): +1.4 % (1 track), +1.0 % (2).
2. **A backlog** (an older store opened, every minute dirty): each pass sorted the whole of `env_dirty`
   (`ORDER BY m DESC` on the key `(track, m)`) and counted it - and as its 15 ms began before that query,
   a pass over a large backlog made ONE minute. The pass's own queries (`dirtysim2.py`): 1 000 / 100 000 /
   800 000 dirty rows 0.34 / 7.3 / 55.9 ms a pass before, 0.11 / 0.10 / 0.10 ms with `env_dirty_m` (made
   in 6 / 26 / 199 ms once). On the real builds (an old-format store of 8 tracks, `backlog.sh`, the writer's
   CPU over 30 s):

   | dirty minutes | cbf2ff49: `baud-store`, minutes made in 36 s | the fix |
   |---|---|---|
   | 1 000 | 0.7 ms/s, all | 0.3 ms/s, all |
   | 100 000 | 73 ms/s, 577 | 20 ms/s, 78 000 |
   | 800 000 | 343 ms/s, 104 | 20 ms/s, 72 000 |

   The 30-day store of 8 tracks (345 600 dirty minutes): the fix indexed it in 179 s; cbf2ff49 had made
   2 454 minutes after 600 s (a day's work). Across builds (`compat`, a store cbf2ff49 recorded): the fix
   added `env_dirty_m` at its open (logged) and recorded; then 804a3c4a recorded into it (118 chunks
   without an envelope, the triggers and the index kept up, `integrity_check` ok); then cbf2ff49 (its pass
   query now uses the index: `SCAN env_dirty USING COVERING INDEX env_dirty_m`); then the fix again - 804's
   minutes answered `01`, `integrity_check` ok after every step.
3. **The document**: `lvl` past `final` is `00`, not `--` (section 4, unchanged bytes); the wide path's real
   read cost and its measured worst case (section 4).

**The wire** (`t_envident.py`: every track and lanes L0 / L1 / L7, uniform questions from 30 days to 10 s at
2000 - 1 columns, odd offsets, the oldest edge, segmented questions; the answers as sent, `ms` and `final`
masked): stores at rest byte-identical between cbf2ff49 and the fix - the 2-VFO store each build indexed
itself (330 answers; the two `env_min` tables identical, SHA-1), and the 30-day 8-track store (737
answers; its 345 600 `env_min` rows: 3000 sampled against the chunks, 0 wrong, no minute with audio
without a row). A store being written: the minute being recorded now comes from its chunks on every
wide answer (before: from its `env_min` row between passes) - the same codes, so the same bytes; what can
differ is only under a backlog of more than 240 dirty minutes in the view: a reader makes the newest
first now (before: the oldest), so the `--` columns of an answer with `ok` false are its oldest, not its
newest.

**The earlier suites** on the fix: the limit (`t_cap`) 5 / 5; 30 days indexed in 22 s, answers worst 36 ms
(the indexing phase 82 ms worst at load 32 - 44 ms in W1's quiet run); `BRG_AUD_Q` against 804a3c4a
byte-identical (`t_ident`); restart (`t_life`) 16 / 16; `t_env` against the decoded audio 1916 of 2000
columns within 1 dB (max 0.95 dB). Not settled: `t_env`'s check against the scene's key times, and the
retune / track delete checks - at load 30 - 47 the Python fake heimdall falls behind real time (keys
land late, or nothing is stored for minutes), and cbf2ff49 on the same machine failed the same checks
(retune / deltrack identically; restart 8 of 16). To run again on a quiet machine. `t_env`'s status check
was ported (`audio.env` is 2 since the segmented axis).

### The mean level: how it was tested (2026-12-16; work order TL2_LOOK)

TEST builds `kdui_new` (this change) and `kdui_old` (06ad8efa, the build before it), scratch `ui/`, ports 29800 -
29849; a copy of the user's store (format 1, `meta env` 1, 1026 minutes, tracks 2 - 19) with synthetic tracks 9001 -
9003 (known packets across minute and chunk boundaries, a partly recorded second); the fake heimdall's FM scene (three
NBFM VFOs recording) where it says "recording"; the machine at load 15 - 70 from other jobs.

- **`avg` against a brute-force mean** (`t_avg.py`: each column's mean from the chunks' own codes, fine and coarse,
  uniform and segmented): fine 104 / 104 exact, coarse 56 / 56 within one code (0.24 dB: the per-second mean is kept
  as a code), `lvl` 160 / 160, segmented 25 / 25. The old receiver: 221 failures (no `avg`).
- **`lvl` unchanged**: 400 random questions (tracks and lanes, uniform and segmented, 2 s - 3 days, 1 - 2000
  columns), the old receiver's answers against the new one's on the same store: 400 / 400 `lvl` byte for byte, `ok`
  and `res` equal, every answer with `avg`. The 30-day 8-track store (`gen30.py`, 345 600 format-1 rows): 200 / 200
  during the upgrade (51 `ok` false: means not made yet - as designed) and 200 / 200 after it (0 `ok` differences).
- **The upgrade 1 -> 2 against a store indexed from scratch** (the user's store copy: one opened by this build and
  upgraded with recording on; one with its envelope tables dropped, made from scratch): 300 / 300 answers with `lvl`
  and `avg` identical; "level not kept" (`01`) in 102 answers of both.
- **With recording on**: the user's store's 1026 minutes in 1 s; the 30-day store's 345 600 minutes in 180 s, the
  three VFOs recording all through (180 s of audio on each, 314 chunks): `dropped` 0, `err` empty, `final` 6.3 s
  behind the wall clock during the upgrade and 4.6 s after it. `dropped` under load is the machine's, not the
  upgrade's: the old build on the same scene, 300 s at load 48 - 52, dropped 15 chunks (the A/B in the report).
- **The page** (`t_strip.py`, the strip's pixels read from the canvas, 1600 x 1000 at ratio 1 and 2, PAST over
  tracks 14 / 19 at 30 s / 2 min / 10 min): every drawn column's body 2 x half(mean) and its tint 2 x half(peak)
  device px, within 1 px a side: the base page 10 of 10 runs fail (no mean), this page 10 / 10 (1 784 columns at
  ratio 1 and 3 566 at ratio 2); on the old receiver (no `avg`) 10 / 10, the body from the peak, no tint.

### The RMS body: how it was tested (2026-12-16; work order TL2_LOOK, the review of its pictures)

TEST builds `kdui_new` (this change), `kdui_3d` (3d1c8778: the mean of peaks), `kdui_old` (06ad8efa) and `kdui_o29`
(29a372d0, before the envelope), scratch `ui/`, ports 29800 - 29849, the machine at load 20 - 70 from other jobs.
Real programme audio: three broadcast-FM recordings of the IQ library (SDRplay 88.11 MHz, IQEngine 90.9 MHz, SDRangel
99 MHz; local use only, nothing of them committed) FM-demodulated to 48 kHz (`ui/fm/progaudio.py`: 91 s, crest factor
per 20 ms 6.3 - 8.4 dB median) and put on the fake heimdall's carriers in place of its tones (`"audio"` in the scene),
received as WBFM (75 kHz deviation; the receiver's audio peaks at -0.5 dBFS, as on the user's FM recordings) and as
NBFM (2.5 kHz). Each recording: a copy of the user's store, 5 min recorded by 06ad8efa (peak only), then 6 - 8 min by
this build - old and new audio of the same lanes side by side.

- **The recorder against the PCM it was fed** (`ui/unit/t_rmsunit.cpp`: `bearing_audio.cpp` compiled in with
  `BAUD_TEST`, the real Opus encoder through `run_begin` / `run_frame`, the 91 s of programme audio at gains 1, 0.3,
  0.05, 0.002 with a run start, 0.5 s of digital silence and 0.2 s of full scale; per packet the brute force takes
  the samples the decoder gives back for it - input [i x frame - lookahead, (i + 1) x frame - lookahead), silence
  before the run): RMS codes 18 388 / 18 388 equal, peak codes 18 388 / 18 388 equal. Cost: the envelope's loops
  1.23 - 1.50 us a frame with and without the squares (difference -0.03 .. +0.002 us, three runs), `run_frame`
  151 - 164 us.
- **`avg` against a brute force** (`t_avg.py`, the store copy with synthetic tracks: 9001 - 9003 peak only as before;
  9004 chunks with RMS across a minute's edge and partly recorded seconds; 9005 peak-only and RMS chunks meeting inside
  a second and at a minute's edge, an `rms` of another length - an older build's cut -, an `rms` without `env`, RMS =
  peak; 9006 two hours of random chunks, a third peak only, a tenth without a level): this build fine 188 / 188
  exact, coarse 107 / 107 within one code, `lvl` 295 / 295, `pk` 295 / 295, segmented 45 / 45; the mixed columns
  (RMS and peak-only packets) fine 162 / 162 exact, coarse 1 180 / 1 180 within one code of the coarse rule (a
  peak-only second counts with its mean of peaks) - against the per-packet power mean 580 / 1 180 within one code,
  worst 21 codes on these random codes (2 - 255 within a second: far wider than audio); on the real recordings
  11 / 16 within one code, worst 4 codes (0.95 dB) - only the columns where the RMS began. Old audio unchanged: 14 757 peak-only columns among them, every one the mean of its peaks
  as before. 3d1c8778: fine 146 / 188, coarse 59 / 107, segmented 5 / 45, mixed fine 5 / 162 (no `pk`); 06ad8efa:
  fine 87 / 188, coarse 5 / 107, `lvl` 293 / 295 (two coarse columns its own way - not this change's; not looked
  into).
- **On the real recordings** (`t_real.py`: the tracks with RMS chunks, 30 s - 1 day views around the moment the RMS
  began, uniform and segmented, against the brute force): WBFM 48 / 48 questions (`lvl`, `pk`, fine exact, coarse
  within one code), NBFM 72 / 72 on the store three builds wrote (below). The body's level: WBFM -10.7 dBFS median
  from the RMS (0.29 of full scale; 9.0 dB under the peak) against -2.8 dBFS (0.72) from the peaks; NBFM -25.1 and
  -16.8 dBFS.
- **Older builds on a store this build wrote** (`t_compat.py`): 06ad8efa opened it (status `err` empty,
  `BRG_AUD_ENV` ok), recorded into it for 90 s and served a stretch across the first RMS chunk - 100 chunks, 2 980
  packets with an RMS and 1 464 without - byte for byte as stored; 29a372d0 the same (no envelope: `BRG_AUD_ENV`
  unanswered, as before), and recorded 60 s; this build then opened the file all three had written (06ad8efa had set
  `meta env` 1: its minutes made again in 3 s) and answered 72 / 72 as above.
- **`lvl` unchanged**: the old receiver's 400 answers on the user's store with 9001 - 9003 against this build's:
  400 / 400 byte for byte, `ok` and `res` equal. The 30-day store's upgrade with three VFOs recording: 200 / 200
  during it (51 `ok` false: as before) and 200 / 200 after, 345 600 minutes in 184 s, every chunk recorded meanwhile
  with its RMS (326), `final` 6.7 s behind the wall clock during and 4.3 s after; `dropped` 14 at load 46 - 70 (the
  old build dropped 15 and 5 on the same scene under load in the earlier A/B).
- **The page** (`t_strip.py`, both device ratios): 10 / 10 on the user's audio (every column `pk`: from the peaks)
  and 10 / 10 on the WBFM recordings (30 s and 2 min all RMS, 10 min both kinds); the titles say "RMS -10 dBFS" and
  "level -4 dBFS from the peaks (recorded before the receiver kept the RMS: drawn fuller)" (`t_tip.py`).
- Pictures (`ui/shots/wave_rms_*`, `wave_rmsD0a_*`, `wave_rmsD0b_*`: the always-on lane D1 and the keyed lane D0 at
  10 min / 2 min / 30 s, docked and maximised, old audio left, new right; `wave_try2_*`: the tint at 0.33 / 0.45 /
  0.55). Not tested: a Pi (the loops' cost on an A76 / A72 - the same loop shape as the peak's, vectorised), Windows
  and macOS builds (the change is portable C++: no platform code).
