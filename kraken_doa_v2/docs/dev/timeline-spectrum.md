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

Two keepers, independent of each other:
- **Store** (`BRG_SPEC`): `timeline_spectrum.sqlite`, `BRG_SPEC_RATE` lines a second. On by default, 5 lines a second, since
  2026-12-28 (the user: "Default spectrum to ON, 5 lines a second"; before: off, 1). A saved setting stays as it is.
- **Memory** (`BRG_SPEC_RAM`): the last 30 minutes at 20 lines a second, compressed, lost at a restart or when switched off. Off by default.

## 2. Commands (control handler; persisted; echoed like BRG_AUD's)

| Command | Setting key | Values, default |
|---|---|---|
| `BRG_SPEC:0\|1` | `brg_spec_enabled` | 1 |
| `BRG_SPEC_MB:<MB>` | `brg_spec_mb` | 20 - 100000, 500 (clamped as BRG_AUD_MB). Acts no more since 2026-12-28: `BRG_TOTAL_MB` (bearing-history.md "One size limit") |
| `BRG_SPEC_RATE:<n>` | `brg_spec_rate` | 1, 2, 5, 10 or 20 lines a second, 5 (anything else refused; a bad saved value: 5) |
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

## 7. The receiver

`src/timeline_spectrum.cpp`, `include/timeline_spectrum.hpp` (namespace `tspec`), modelled on `bearing_audio.cpp`.

- **The tap** (`tspec::tap`, from the 50 ms spectrum timer on the uWS loop; returns at once with both keepers off): the
  main display max-pooled to `TSPEC_POINTS` as `build_spectrum_view` does, the VFO list and its squelch bits, the running
  max of the store's line. A finished line goes into a queue (at most 800 lines, then `dropped`). No compression, no
  file, no wait for the writer there.
- **What is no line**: a tick without a new FFT frame for 2 s (the stream stopped), or whose FFT was taken before the
  retune just asked for (at most 2 s). A retune, a gain change, a pause, a new rate end the line being made early, so no
  line mixes two tunings.
- **The writer** (thread `tspec-store`) fills one chunk for each keeper. A chunk ends as section 4 says, or at 300 rows
  (15 s at 20 lines a second, 30 s at 10): a crash loses the chunk being filled, `stop()` writes it.
- **The store**: `timeline_spectrum.sqlite` (WAL, 4 KB pages, `chunks(id, t, t_end, n, rate, data)`, a row a chunk), made
  with the first chunk, tied to the bearing store's id (another store's file is set aside as
  `timeline_spectrum.<id>.sqlite`). By size: the oldest go with the bearings' and the audio's at 95 % of the one total limit (until 2026-12-28: of its own), never the newest 60 s nor what a
  zip being written on still needs. Deleting everything removes the file.
- **By time**: the bearings' cut (as the audio), and never more than so many hours of spectrum - it is recorded without
  the bearings too. A short disk: the spectrum's minutes count with the audio's in the one cut.
- **Compression**: each chunk is made twice, zlib level 2 and Huffman codes alone, the smaller is kept. Bytes a line (us a
  line on the dev machine): FM band 1176 (61) and 1466 (31); noise with three signals 835 (76) and 671 (46). Level 6 saves
  2 - 8 % for 3 - 6 times the time. A chunk still being filled is packed with Huffman codes alone for an answer.
- **The reader** (thread `tspec-read`; at most 8 questions wait, then 503) joins the keepers: the preferred one's chunks
  whole, the other's cut to where it has none (gaps up to 1 s are not filled).
- **Files**: a `.ksp` file is at most an hour and about 16 MB (it is made in memory). Two that would begin in the same
  second: the later name is moved on by a second. Written on: each commit writes the session's last file again, longer,
  while its first line is still held; else it stays and a new one follows (the memory alone holds only 30 minutes).
- **VFOs**: `mode` is the receiver's word (`NBFM`, `WBFM`, `AM`, ...); `dig` the plugin's id, or `AUTO`; no `name` (the
  receiver has none). A squelch that is off counts as open. A recording's `BRG_REC_LIST` row has `sb`, its spectrum's bytes.
- Test hooks: `KRAKEN_TSPEC_TEST_RAM_S` (the memory's length); `KRAKEN_REC_TEST_FREE_MB` / `_DISK_MB` count this store too.

Measured 2026-12-25 (dev machine; a fake heimdall, 2.4 MHz, noise and three FM signals, three VFOs):

| | B a line | MB an hour (`h_bytes`) | written to disk, MB an hour | writer, ms CPU a second |
|---|---|---|---|---|
| 1 line/s | 853 | 3.2 | 8.8 | 0.20 |
| 2 | 830 | 6.1 | 10 | 0.27 |
| 5 | 836 | 15 | 21 | 0.40 |
| 10 | 866 | 31 | 36 | 0.73 |
| 20 | 904 | 66 | 165 | 1.1 |
| memory only | - | - | 0 | 1.0 |

- The tap: 12 - 17 us a tick, 0.3 ms CPU a second. (All CPU figures: about 5 times that on a Pi 4 - not measured there.)
- The memory after 30 minutes: 33 MB in `ram_bytes`, the process 40 MB larger (36,000 lines). A busy band packs to about 1.4 times this.

Tests (2026-12-25; own programs against a fake heimdall, the files read by an independent Python parser; each seen to fail
on a mutant):
- lines: the memory's equal the page's type 7 frames byte for byte, the store's their max; every rate; a VFO, bandwidth,
  mode, squelch, gain change and a retune land in the right row; squelch bits against keyed transmitters
- the route: limits, 403s, whole chunks, paging, the chunk being filled, `auto` across both keepers, hang-ups under load
- life: nothing on disk while off; settings, bad saved values, clean stop, `kill -9`, another store's file; size limit, By
  time, a small disk, the reserve; the deletions; a playback, independent mode; the memory's cap (hook, and one 33 min run)
- zip: export (all, one VFO), a recording, written on past the memory's length, an old zip without spectrum
- command storms of ~70 s under AddressSanitizer + UBSan (clean) and ThreadSanitizer (nothing in this code)

## 8. The page (kraken_doa.html, "TIMELINE SPECTRUM")

**Controls.** `#dr-spec` (the chip beside Audio) and `#dr-spec-box` (Setup Settings -> Timeline), rendered from
`brg_hist.spectrum` by `tspRecRender`; what was clicked shows at once (`drPend*`), the status has the last word; hidden
without the member. The MB an hour beside each rate are worked out from `h_bytes` (1 kB a line before it is known). The
storage figures and `bhKeepCalc` count it. The recordings' list reads the spectrum's bytes as `sb` (beside `bb`, `ab`).

**One switch.** `tspSync` sets `tspOn = bhMapPastOn()`; it is called by the clock's one writer, the "REPLAYED" bar, a
loaded file, the mode, and before each live frame, always in the caller's own task: no frame of the other display is
painted. The past has boxes of its own over the pane (`#tsp-fp`, `#tsp-wf`, with their own KPlot, bars canvas and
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

## 9. Final check (2026-12-26)

The disk: bearing-history.md, "The disk is never filled". The page:
- `tspZip` waits for a file's one index read (`f.ixp`): a second question during it had taken the half-read index for the
  whole and marked the place empty for good ("No spectrum recorded" in an opened zip). The index is read in one go
  (`tspIndex`, up to 64 MB): 0.26 s instead of 0.6 - 1.2 s for 320 chunks.
- `tspPut`: the growing chunk read again keeps its first contrast range (lines already drawn no longer change colour).
- Paused at 20x / 50x the fetch ahead no longer scales with the speed (a click at 50x: 4.1 MB -> 0.3 MB).
- The camera's caption uses the Timeline's clock (`bhClockOff`).
- LIVE, any page: the frequency digits and the spacing notes are written only when they change - they had been at every
  spectrum frame, each a layout (main thread 239 -> 166 ms a second, software drawing).
- A phone: the Timeline expanded scrolls to its top, so the restore button stays in sight.
