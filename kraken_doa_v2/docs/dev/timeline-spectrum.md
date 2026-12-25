# Timeline spectrum: the spectrum recorded for the Timeline

The user (2026-12-25): "build the recommended option and add it as an optional Rec button next to audio. Off by default.
Export as zip should hold it too. It would show the recorded VFO positions and bandwidths etc. Also when we are in
playback, I think the live spectrum should blank out with a black screen (unless we have a spectrum recordings) and live
audio should be muted for timeline recordings. Add an option to decide how fast the spectrum polling records at. Add an
option to keep the last 30 minutes in memory too."

(`bearing-spectrum.md` is another thing: the live spectrum's bearing colours.) Sections 1 - 6 are the contract between
the receiver and the page; 7 the receiver's design, 8 the page's.

## 1. What is recorded

The main display's spectrum in coherent mode (the KrakenSDR Wideband downconverter included), as the page shows it (dB
over the noise floor, 0 - 120 dB as u8, the spectrum views' scale). Not in independent, wideband scan or sweep mode, not
while a debug playback runs. A LINE is, per point, the largest value of the 50 ms ticks since the line before (a burst is
never lost). 2048 points over the whole band (`TSPEC_POINTS`, config.hpp; max-pooled as `build_spectrum_view` does).

Two keepers, independent of each other, both off by default:
- **Store** (`BRG_SPEC`): `timeline_spectrum.sqlite`, `BRG_SPEC_RATE` lines a second.
- **Memory** (`BRG_SPEC_RAM`): the last 30 minutes at 20 lines a second, compressed, lost at a restart or when switched off.

## 2. Commands (control handler; persisted; echoed like BRG_AUD's)

| Command | Setting key | Values, default |
|---|---|---|
| `BRG_SPEC:0\|1` | `brg_spec_enabled` | 0 |
| `BRG_SPEC_MB:<MB>` | `brg_spec_mb` | 20 - 100000, 500 (clamped as BRG_AUD_MB) |
| `BRG_SPEC_RATE:<n>` | `brg_spec_rate` | 1, 2, 5, 10 or 20 lines a second, 1 (anything else refused; a bad saved value: 1) |
| `BRG_SPEC_RAM:0\|1` | `brg_spec_ram` | 0 |
| `BRG_SPEC_DELETE` | - | every stored line and the memory; refused while a playback runs |

## 3. Status: `brg_hist.spectrum` (absent: an older receiver - the page shows no control)

`{"on":bool,"mb":500,"rate":1,"ram":bool,"bytes":N,"oldest":s,"newest":s,"rec":bool,"h_bytes":N,"final":ms,
"ram_bytes":N,"ram_from":ms,"dropped":N,"err":"..."}`
- `bytes` the store's size; `oldest` / `newest` its epoch seconds (0 none); `rec` lines are being stored now; `h_bytes`
  what an hour writes at the present rate, measured (before a minute of data: an estimate); `final` everything up to this
  wall ms can be asked for; `ram_from` the memory's first ms (0 none); `err` only with an error.
- Sent at once after a change of a switch, the rate, a limit, a deletion (as the audio's `status_changed`).

## 4. The container (KSP1) and a chunk (KSC1) - little-endian, the same bytes over HTTP and in a zip

    KSP1:  "KSP1" | u32 number of chunks | i64 next_ms | i64 final_ms | then per chunk: u32 length | the chunk
    KSC1:  "KSC1" | u32 json_len | JSON (UTF-8) | u32 raw_len | zlib stream (RFC 1950) of the payload
    payload (rows R, points N): R x u32 ms since t0 | R x u32 squelch-open bits (bit k: the k-th VFO of the row's list) |
                                R x N x u8 level (0..255 = 0..120 dB)

JSON: `{"v":1,"t0":ms,"t1":ms,"rows":R,"n":N,"rate":20,"center":Hz,"lo":Hz,"hi":Hz,"f0":Hz,"step":Hz,"marker":u8,
"gain":dB,"vfos":[[row,[{"id":0,"hz":Hz,"bw":Hz,"mode":"NFM","sq":bool,"sql":dB,"on":true,"dig":"dmr"?,"name":"..."?}]],..]}`
- Row j is at `t0 + ms[j]` (wall clock, UTC ms - the bearing rows' clock), rows in time order; `t1` = the last row's ms + 1.
- Point i at `f0 + i * step` (the middle of its pooled bins); `lo` / `hi` the whole band's first / last bin.
- `vfos`: the enabled VFOs from row `row` on; an entry for row 0 always, then one at every change. At most 32 VFOs.
  `mode` is the page's own word for the demodulator (as the decimator status has it).
- A chunk holds at most 60 s and one tuning: a new one at every change of centre, step, points, gain or rate, and after a
  gap of more than 3 line periods. Memory chunks: at most 10 s.
- `next_ms` (HTTP): 0, or where the next question should start (the answer was cut at its size). In a zip 0.

## 5. `GET /bearing_spectrum?t0=<ms>&t1=<ms>[&src=auto|disk|ram]`

The token, Origin and `X-Kraken-Export: 1` rules of `/bearing_audio`. 200: a KSP1 of the chunks overlapping [t0, t1), in
time order, the ones still being filled included (from memory, up to their last line). `auto` (default): the memory's
chunks where it has the time, the store's elsewhere. At most 6 h asked (400 beyond) and about 4 MB answered (then
`next_ms`). Nothing there: 200 with 0 chunks. 503: ask again. `Cache-Control: no-store`.

## 6. Files: saving a recording, Export, a loaded .zip

- A saved recording's / an export's zip holds `spectrum/spectrum_<YYYYMMDDTHHMMSS>Z.ksp`: KSP1 files of at most an hour
  each, stored (method 0), in time order; the span's stored chunks, and the memory's where the store has none. A chunk
  across an end of the span is cut to it.
- `manifest.json` gets `"spectrum":[{"file":..,"t0":ms,"t1":ms,"rows":N,"chunks":N,"bytes":N},..]` (no lines: the member
  is there and empty). An export of one VFO holds the whole band's spectrum too.
- The sizes shown before a save (Recordings' list, the export's estimate) count it. A zip written on ("continue writing")
  gets the lines recorded since as further files.
- The page reads them from the zip as it opens it; an older kraken_doa ignores them.
- Deleting a recording deletes its span; By time and the disk's reserve apply as to the audio; `BRG_HIST_DELETE:-1` (all)
  deletes it too, one frequency's deletion does not (the band is no one frequency's).

## 8. The page (kraken_doa.html, "TIMELINE SPECTRUM")

**Controls.** `#dr-spec` (the chip beside Audio) and `#dr-spec-box` (Recording settings), rendered from
`brg_hist.spectrum` by `tspRecRender`; what was clicked shows at once (`drPend*`), the status has the last word; hidden
without the member. The MB an hour beside each rate are worked out from `h_bytes` (1 kB a line before it is known). The
storage figures and `bhKeepCalc` count it. The recordings' list reads the spectrum's bytes as `sb` (beside `bb`, `ab`).

**One switch.** `tspSync` sets `tspOn = bhMapPastOn()`; it is called by the clock's one writer, the "REPLAYED" bar, a
loaded file, the mode, and before each live frame, always in the caller's own task: no frame of the other display is
painted. The past has boxes of its own over the pane (`#tsp-fp`, `#tsp-wf`, with their own uPlot, bars canvas and
`WaterfallDisplay`); the live ones are `visibility: hidden`, not drawn on, and only the live waterfall's lines go on in
memory (as `specCovered`), so LIVE continues at once. Live audio: gain 0 all the while (`baLiveMute`). The past boxes
handle the pointer themselves: the wheel zooms and a drag pans the recorded spectrum (its own `tsp.zoom`; `FFT_VIEW` is
untouched), a click says "Playback: go LIVE to tune", nothing tunes.

**The picture** (`tspDraw` -> `tspWalk`, `tspPic`, `tspWf`).
- Plot: standing, the recorded line at the playhead; playing, the newest waterfall row. At most 2 s or 2.5 line periods
  old, else black with "No spectrum recorded at this time".
- Waterfall: a recorded line is one row, as tall as a live line. A row stands for at least 50 ms of real time (50 ms x
  speed): lines closer than that are joined by their maximum, so bursts stay visible. The joined groups are fixed in
  time, so rows only move down. Paused, rows are single lines again. Gaps are black, as long as they were.
- Rows from before a retune are drawn at their own frequencies on the shown axis.
- Auto contrast is one range per chunk; a row's colours do not change as it moves.
- VFOs: `drawBox(pv)` and the waterfall's `drawOverlay` draw the recorded list. The name is `D<id> <mode or decoder>
  <name>`; a dot = squelch open, a pale bar = closed.

**Fetching** (`tspPump`): one request at a time: the playhead, then 8 s x speed ahead, then back to the waterfall's foot.
Chunks are decoded once into rows, joined on arrival when the speed allows, and kept up to 48 MB; the farthest go first.
`cov` holds what is known and how finely; the live edge is asked again each second. Answers for a place the playhead
left are dropped. Within one answer finer lines (the memory's) win over the store's. A 503 is asked again after 1 s,
other errors after 1 - 8 s.

**A loaded .zip**: `brcZipRead` lists `spectrum/*.ksp`; times come from the manifest, else from the names. A file's chunk
places are read on first use, then only the chunks needed. A damaged chunk or file gives one short message and is black.

**Tests** (headless Chromium, real mouse / touch events; a generator and reader written from sections 4 and 6):

| Test | What it checks |
|---|---|
| `t1` | LIVE -> past -> LIVE: screenshots and every frame's state, live audio's gain, clicks / drags / wheel send nothing that tunes, a retune and a resize meanwhile, the live waterfall kept |
| `t2` (1600, 1024) | plotted line and waterfall rows equal the generated ones: paused, 1x / 8x / 50x, a gap, a retune, memory over store, a drag |
| `t3` | each control's command, the status deciding, storage figures, delete, an older receiver, four widths |
| `t5` | reload, maximised, deletion, 503 / 500 / slow answers, 50x for minutes and 60 jumps within the memory limit, other modes |
| `t6` | a zip with spectrum (stored, deflated, no manifest rows), without, damaged; 8x and 500x |
| `t7` | the bar's longest words at four widths, a finger, the camera, the divider, with recorded audio |
| `r2`, `r3` | the real receiver: recorded, played, saved as one file, opened, deleted; a zip written on (`r3`) |
