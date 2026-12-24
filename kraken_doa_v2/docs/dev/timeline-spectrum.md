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
