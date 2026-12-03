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
  history is recording at that moment (same gates: `BRG_HIST` on, coherent
  mode, DoA on, the VFO's MUSIC on, not calibrating, the settings replay
  done, no `playback::active()`), while the VFO's squelch is open - with the
  squelch switched off that is all the time. A second with a bearing row
  whose squelch is open has audio; a second with no bearing row has none
  (pre-roll and hang below excepted).
- The same demodulators as the live audio (FM / AM / USB / LSB / CW ... and
  the decoded voice of a digital-voice plugin on a DIGITAL VFO). A VFO whose
  mode produces no audio records none.
- Independent of everything else that uses audio: nobody needs to listen
  (`AUDIO_VFO` off, no page open), the Recorder (`RECORDER_*`) and Voice to
  Text run at the same time unchanged, and the live audio is not altered.
- Pre-roll 300 ms before the squelch opened, hang 500 ms after it closed
  (constants; the squelch decision lags the signal).
- Opus, mono, 20 ms frames (960 samples at the 48 kHz decode rate, whatever
  the encoder's input rate), about 16 kbit/s voice settings (a constant in
  `config.hpp`; ~7 MB per hour of open squelch per VFO).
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
  itself has moved more than 250 ms for good (the sample clock's drift) -
  and then a new run starts with the next sample: nothing of an open squelch
  is dropped at a restart.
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
- Disk reserve 100 MiB free: below it nothing is written and the status'
  `audio.err` says so; recording resumes by itself.
- `BRG_HIST_DELETE:<vfo|-1>` also deletes the audio of the tracks it deletes.
- A crash or power cut loses at most the last ~5 s; the file opens again.
- The writer never blocks the decimation thread or the uWS loop (a bounded
  queue; what does not fit is dropped and counted in the status).

## 4. Commands and status

Control commands (uWS loop, `ControlHandler`):

| Command | Meaning |
|---|---|
| `BRG_AUD:<0\|1>` | Record audio with the bearing history. Default 0. Persisted as `brg_aud_enabled`. Echoed (`sync_cmd`). |
| `BRG_AUD_MB:<MB>` | Size limit, 20 - 100000, default 500. Persisted as `brg_aud_mb`. Values outside are clamped (`set_applied`). |
| `BRG_AUD_DELETE` | Delete all recorded audio. Not persisted. Refused during a playback. |

Both settings must be known before the first chunk could be written (the
bearing history pre-reads its own the same way), and the commands follow the
rules for `BRG_HIST` (who may send them, the assistant's read-only mode).

The `brg_hist` status gains one member; its presence tells a page that the
receiver has this feature (a page hides every audio control without it):

```
"audio": { "on": true|false, "mb": 500, "bytes": <used bytes>,
           "oldest": <epoch s of the oldest audio, 0 = none>,
           "newest": <epoch s of the newest audio, 0 = none>,
           "rec": [<vfo ids being recorded right now>],
           "dropped": <chunks dropped since start>, "err": "" }
```

Per page (transport level, answered to that socket only, like `BRG_HIST_Q`):

`BRG_AUD_Q:<req>:<track>:<t0_ms>:<t1_ms>` ->

```
{"brg_aud":{"req":<req>,"track":<track>,"t0":<t0_ms>,"t1":<t1_ms>,
            "res":<ms>,"runs":[[a_ms,b_ms],...]}}
```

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
  (`uiConfirm`, `BRG_AUD_DELETE`). Drawn from the status, hidden without
  `audio` in it.
- **Audio lane**: in the Bearings graph (the recording's graph and a
  replay's graph) a narrow lane on the time axis shows when audio exists for
  the VFO shown (`BRG_AUD_Q` for the visible range; asked again when the view
  changes, and while following the present).
- **Listening**: the replay's controls get an Audio toggle (remembered per
  browser). It is offered when the replay shows this receiver's own
  recording (a span of the recording; `src.kind === 'hist'`) and the status
  has `audio`. While it is on:
  - the replay runs at 1x (the speed control shows 1x and is disabled; the
    chosen speed returns when the toggle goes off);
  - the audio of the replay's track is heard in step with the playhead;
  - **Skip silence** (a second toggle, on by default): when the playhead
    has no audio for the next 2 s it jumps to 0.5 s before the next audio in
    the replay (no jump when there is none);
  - the page's live audio is silent in this browser (nothing is sent to the
    receiver) and returns when the replay pauses, ends, closes or the toggle
    goes off;
  - the page's volume control applies.
- **Select by ear**: a Select button (and a key) next to the Audio toggle
  adds the run of audio under the playhead (the stretch between two pauses,
  as `BRG_AUD_Q` reports it at `res` 1000) to the selected timeframes,
  through the existing selection functions - so everything a selection
  already drives follows. Pressed on an already selected run it removes that
  selection. Without audio under the playhead it does nothing.
- **Download** (the Export popover): the audio of the graph's span as a file
  (`fmt=ogg`).

Sync invariants (the page's part of "the audio lines up"):

- P1: while a replay plays with Audio on, the sample leaving the speakers
  was recorded at receiver time `lr.t` +- 150 ms. A larger error is corrected
  within 1 s (re-sync), never by playing at another pitch.
- P2: pause, seek, step, close, VFO change, a pointer scrubbing the graph,
  the toggle going off: sound from the old position stops within 100 ms and
  never resumes from a stale position.
- P3: nothing is heard for a time with no stored audio, and nothing while
  the replay is paused.
- P4: a hidden tab, a suspended AudioContext, a failed or slow fetch, a
  receiver without the feature or an older receiver never stall the replay's
  clock for more than the fetch timeout and never throw; the replay goes on
  silently and the toggle shows the fault.
- P5: memory stays bounded (decoded audio kept for at most 10 minutes of
  replay; fetches at most 60 s each, a few seconds ahead of the playhead).

## 6. Compatibility

- An older page with this receiver: nothing changes for it (the new status
  member is ignored, the commands are never sent).
- This page with an older receiver: no `audio` in the status - no audio
  control, no `BRG_AUD_Q`, no fetch.
- No binary WebSocket message type is added.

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
   audio in all); they are decoded (the page's own Opus decoder instance,
   reset at every flagged chunk, at the first chunk of an answer that was
   not a continuation and wherever decoding jumps) at most 4 s ahead (8 s
   in a hidden tab) and the decoded samples are dropped 3 s behind. After a
   start or a seek while playing the playhead waits for the audio under it
   to be known, at most 1.5 s; a late fetch is silence while the playhead
   goes on, and the sound joins at the right offset when it comes. Skip
   silence reads the fetched chunks where they are known and otherwise the
   `BRG_AUD_Q` runs of the replay (asked once per replay for its whole
   span).
   An answer near the present is known only up to now less 6 s
   (`BA_EDGE`): the receiver stores a run's newest seconds later (T3), so
   that stretch is asked again, once a second at most, as the playhead
   comes near. A play or a seek retries a failed fetch at once (not after
   its back-off) and drops a fetch still out for another stretch.
4. **The lane** (`baLaneDraw`) asks `BRG_AUD_Q` for the view and a quarter
   more on each side; again when the view leaves that, when the view is
   much narrower than what was asked, and every 2 s while following the
   present (`BA_LANE_LIVE`; at every frame it would sit at the rate limit).
   All questions go through one queue (`baQPump`): one out at a time, one
   every 250 ms at most, kinds by priority (Select > the replay's runs >
   the lane), a newer question of a kind replaces an unsent one, an answer
   to a question given up on (4 s) is dropped.

### The controls

- **Recording** (the Recording popover, `baRecRender`): the Audio switch
  (`BRG_AUD:<0|1>`; it shows the receiver's state, never ahead of it), the
  space used, of the limit (`BRG_AUD_MB`; the input shows the receiver's
  clamped value once its status echoes it) and Delete (`BRG_AUD_DELETE`,
  after a `uiConfirm`); the oldest / newest kept, chunks dropped and a
  fault (`err`, escaped) as notes. The switch is also in the popover's
  top line, beside the recording's own (not on a narrow screen, where the
  Audio row holds it).
- **The replay's strip** (`baStripHtml`, beside the replay's speed): Audio
  (speaker / mute; the `warn` icon and a tip saying why while it cannot
  sound - the page's audio not started or held by the browser, a fetch
  that failed), Skip silence and Select. With Audio on the speed is 1x and
  its control disabled. Audio and Skip are remembered per browser
  (localStorage `kraken_ba`). The live audio is silent while a session
  sounds.
- **Skip silence** (`baSkip`): when nothing is sounding and the next 2 s of
  the playhead hold no audio (the fetched chunks where they are known,
  else the replay's runs), jump to 0.5 s before the next audio - a seek,
  so a new session.
- **Select by ear** (S, `baSelect`): the run under the playhead (1 s
  resolution, from the replay's runs, else a `BRG_AUD_Q` around it -
  narrower while the answer is coarser, wider while the run is cut at the
  window's edge) into the selected timeframes; pressed on a selected one,
  out again. No audio under the playhead: nothing.
- **Download** (the Export popover, `baDownload`): the graph's span (a
  replay: the part the graph shows) of the chosen VFO as one Ogg Opus file
  (`fmt=ogg`); 404 says no audio, 413 more than 6 hours (zoom in).
- **The lane**: a thin band under the bearing strip in the Bearings graph,
  the runs in the palette's `--spec` on a `--s0` well; a run cut by a gap of the
  graph is drawn on both sides of the cut.
- A receiver without `audio` in its status: none of it - no control, no
  `BRG_AUD_Q`, no fetch; the replay is as before.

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
  and its newest audio at most ~7 s old.
