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
